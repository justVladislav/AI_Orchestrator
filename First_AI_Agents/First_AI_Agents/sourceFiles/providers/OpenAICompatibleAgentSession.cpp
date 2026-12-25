#include "ai/providers/OpenAICompatibleAgentSession.hpp"

#include "ai/providers/OpenAICompatibleAgentCodec.hpp"
#include "ai/providers/ToolArgumentValidation.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

namespace ai::providers {

namespace {

namespace codec = agent_compat_detail;
using TurnResult = common::Result<ProviderAgentTurnResponse>;

constexpr std::chrono::milliseconds kConnectLimit {3000};
constexpr std::size_t kMaxResponseBytes = 8u * 1024u * 1024u;

TurnResult failure(const char* code, const char* message)
{
    return TurnResult::failure({code, message});
}

bool keyIsSendable(const std::string& key) noexcept
{
    if (key.empty()) return false;
    for (const unsigned char c : key) {
        if (c < 0x20 || c == 0x7F) return false;   // CR, LF, NUL and every other control character
    }
    return true;
}

bool contains(const std::vector<std::string>& names, const std::string& name)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

// A policy may name only advertised tools, each once (the caller maps a refusal to its own existing code).
bool policyIsValid(const NextTurnToolPolicy& policy, const std::vector<std::string>& declared)
{
    for (std::size_t i = 0; i < policy.allowedToolNames.size(); ++i) {
        if (!contains(declared, policy.allowedToolNames[i])) return false;
        for (std::size_t j = i + 1; j < policy.allowedToolNames.size(); ++j) {
            if (policy.allowedToolNames[i] == policy.allowedToolNames[j]) return false;
        }
    }
    return true;
}

// A transport that ended without a usable response. Fixed sentences only: neither the server nor the transport text is shown.
TurnResult transportFailure(const http::HttpResponse& response)
{
    // P2-1: the request queue declined the request before any transport was entered (its policy is not available)
    if (response.provesNotDispatched() && response.transportFailure == http::TransportFailure::Other) {
        return failure("provider.local_queue_unavailable", "The local request queue is not available; nothing was sent");
    }
    switch (response.transportFailure) {
    case http::TransportFailure::Cancelled:
        return failure("provider.cancelled", "The request was cancelled");
    case http::TransportFailure::TimedOut:
        return failure("provider.timeout", "The local model server did not answer in time");
    case http::TransportFailure::RefusedByPolicy:
        return failure("provider.address_policy_refused", "The connection was refused by the loopback-only address policy");
    case http::TransportFailure::ResponseTooLarge:
    case http::TransportFailure::BodyIncomplete:
        return failure("provider.invalid_response", "The local model server response was incomplete or too large");
    default:
        break;
    }
    return failure("provider.network_error", "The local model server could not be reached");
}

TurnResult statusFailure(int status)
{
    if (status == 401 || status == 403) return failure("provider.auth_failed", "The local model server refused the credentials");
    if (status == 429) return failure("provider.rate_limited", "The local model server is rate limiting requests");
    if (status == 404) {
        return failure("provider.endpoint_or_model_not_found", "The chat endpoint or the model was not found on the local model server");
    }
    return failure("provider.request_failed", "The local model server did not accept the request");
}

// ValidateInApplication, whole batch or nothing: the EXACT argument text of every call is checked against the schema of its own tool
// definition (the original one, never a copy that was edited). The first refusal carries its closed L4-c code. A call whose tool cannot
// be found is not skipped: the correlation is uncertain, so the answer fails closed.
//
// R1-B: on an argument-schema mismatch `diagnostic` (may be null) receives the DECLARED name of the offending tool (taken from `tools`, the
// application's own definition that the call matched exactly - never the model's text) and the violation kind and schema path. Any other
// refusal leaves it untouched.
common::Result<void> validateBatchArguments(
    const std::vector<application::AgentToolDefinition>& tools,
    const std::vector<application::AgentToolCall>& calls,
    FailedTurnDiagnostic* diagnostic)
{
    for (const auto& call : calls) {
        const auto tool = std::find_if(tools.begin(), tools.end(),
            [&](const application::AgentToolDefinition& definition) { return definition.name == call.toolName; });
        if (tool == tools.end()) {
            return common::Result<void>::failure({"provider.invalid_response", "The server response is not a usable assistant turn"});
        }
        ToolArgumentViolation violation;
        if (const auto checked = validateToolArguments(tool->inputSchemaJson, call.argumentsJson, &violation); !checked.success()) {
            if (diagnostic != nullptr && violation.kind != ToolArgumentViolationKind::None) {
                diagnostic->toolName = tool->name;
                diagnostic->violation = violation.kind;
                diagnostic->fieldPath = std::move(violation.path);
            }
            return checked;
        }
    }
    return common::Result<void>::ok();
}

} // namespace

OpenAICompatibleAgentSession::OpenAICompatibleAgentSession(
    std::string providerKind,
    std::string chatCompletionsUrl,
    std::optional<std::string> apiKey,
    std::shared_ptr<http::IHttpClient> transport)
    : OpenAICompatibleAgentSession(std::move(providerKind), std::move(chatCompletionsUrl), std::move(apiKey), std::move(transport),
          CompatibleToolSchemaPolicy::PreserveStrictRequirements)
{
}

OpenAICompatibleAgentSession::OpenAICompatibleAgentSession(
    std::string providerKind,
    std::string chatCompletionsUrl,
    std::optional<std::string> apiKey,
    std::shared_ptr<http::IHttpClient> transport,
    CompatibleToolSchemaPolicy schemaPolicy)
    : providerKind_(std::move(providerKind))
    , url_(std::move(chatCompletionsUrl))
    , apiKey_(std::move(apiKey))
    , transport_(std::move(transport))
    , schemaPolicy_(schemaPolicy)
{
}

bool OpenAICompatibleAgentSession::interrupted(const std::stop_token& stopToken) const noexcept
{
    if (stopToken.stop_requested()) return true;
    if (!deadlineExpired_) return false;
    try {
        return deadlineExpired_();
    } catch (...) {
        return true;   // a broken barrier is read as "expired", like a broken cancellation probe in the transport
    }
}

TurnResult OpenAICompatibleAgentSession::stopResponse(
    const models::TokenUsage& usage, TurnDispatch dispatch, bool usageExplicitlyReported)
{
    ProviderAgentTurnResponse response;
    response.finishReason = ProviderAgentFinishReason::StopRequested;
    response.turnIndex = turnIndex_;
    response.usage = usage;
    response.dispatch = dispatch;
    response.usageExplicitlyReported = usageExplicitlyReported;
    response.diagnostics.requestedMaxOutputTokens = maxOutputTokens_;
    state_ = State::Terminal;
    return TurnResult::ok(std::move(response));
}

FailedTurnFacts OpenAICompatibleAgentSession::takeFailedTurnFacts() noexcept
{
    FailedTurnFacts taken = std::move(facts_);
    facts_ = {};
    return taken;
}

RequestSizeFacts OpenAICompatibleAgentSession::takeRequestSizeFacts() noexcept
{
    const RequestSizeFacts taken = sizeFacts_;
    sizeFacts_ = {};
    return taken;
}

// Every public call starts a NEW set of facts: nothing is sent until runTurn() reaches its one send, so a refusal before it is NotSent; the
// send marks MaybeSent. A success carries its facts in the answer itself, so nothing is left behind for the getter.
TurnResult OpenAICompatibleAgentSession::beginSession(const ProviderAgentSessionRequest& request, std::stop_token stopToken)
{
    facts_ = FailedTurnFacts {TurnDispatch::NotSent, std::nullopt};
    sizeFacts_ = {};   // D3-1: an older, untaken size fact never describes this call
    auto result = beginImpl(request, std::move(stopToken));
    if (result.success()) facts_ = {};
    return result;
}

TurnResult OpenAICompatibleAgentSession::submitToolResults(
    std::vector<application::AgentToolResult> results,
    std::stop_token stopToken,
    std::optional<NextTurnToolPolicy> nextTurnPolicy)
{
    facts_ = FailedTurnFacts {TurnDispatch::NotSent, std::nullopt};
    sizeFacts_ = {};
    auto result = submitImpl(std::move(results), std::move(stopToken), std::move(nextTurnPolicy));
    if (result.success()) facts_ = {};
    return result;
}

TurnResult OpenAICompatibleAgentSession::beginImpl(const ProviderAgentSessionRequest& request, std::stop_token stopToken)
{
    if (state_ == State::Terminal) return failure("agent_session.already_terminal", "session has already finished");
    if (state_ != State::Idle) return failure("agent_session.invalid_state", "beginSession called after session was already started");

    // ---- admission: any refusal here leaves the session Idle and sends nothing ------------------------------------------------
    if (!isKnownCompatibleToolSchemaPolicy(schemaPolicy_)) {
        return failure("agent_session.schema_policy_invalid", "The tool schema policy is not a known guarantee");
    }
    if (!transport_) return failure("agent_session.transport_unavailable", "No transport is available for this session");
    if (providerKind_ != "local" && providerKind_ != "openai_compatible") {
        return failure("agent_session.invalid_provider_kind", "This adapter serves only the local and openai_compatible kinds");
    }
    if (url_.empty()) return failure("agent_session.request.empty_endpoint", "The chat endpoint address is empty");
    if (apiKey_.has_value() && !keyIsSendable(*apiKey_)) return failure("credential.invalid", "The stored credential cannot be sent");
    if (const auto valid = validateSessionRequest(request); !valid.success()) return TurnResult::failure(*valid.error());
    if (request.turnTimeout <= std::chrono::milliseconds::zero()) {
        return failure("agent_session.request.invalid_turn_timeout", "turnTimeout must be greater than zero");
    }
    if (!std::isfinite(request.temperature) || request.temperature < 0.0) {
        return failure("agent_session.request.invalid_temperature", "temperature must be a finite non-negative number");
    }
    if (schemaPolicy_ == CompatibleToolSchemaPolicy::ValidateInApplication) {
        // The caller replaced the provider-side guarantee by an application check: EVERY declared schema must be one the validator can
        // apply (strict or not, advertised on the first turn or not). This bounded check runs BEFORE the codec's ordinary JSON parse of
        // the schemas, so the L4-c size/depth/node limits protect the very first parse and a root that is not an object schema (or no
        // JSON at all) gets the closed L4-c code. Nothing is sent otherwise and the object stays Idle.
        for (const auto& tool : request.tools) {
            if (const auto checked = checkToolArgumentSchema(tool.inputSchemaJson); !checked.success()) {
                return TurnResult::failure(*checked.error());
            }
        }
    }
    std::vector<std::string> declared;
    for (const auto& tool : request.tools) declared.push_back(tool.name);
    if (const auto tools = codec::encodeTools(request.tools, {}, schemaPolicy_); !tools.success()) return TurnResult::failure(*tools.error());
    const NextTurnToolPolicy* firstPolicy = request.firstTurnToolPolicy.has_value() ? &*request.firstTurnToolPolicy : nullptr;
    if (firstPolicy != nullptr && !policyIsValid(*firstPolicy, declared)) {
        return failure("agent_session.invalid_first_turn_policy", "firstTurnToolPolicy names a tool never advertised to beginSession");
    }
    auto userMessage = codec::encodeUserMessage(request.userContent);
    if (!userMessage.success()) return TurnResult::failure(*userMessage.error());

    model_ = request.apiModelId;
    systemPrompt_ = request.systemPrompt;
    tools_ = request.tools;
    declaredNames_ = std::move(declared);
    maxOutputTokens_ = request.maxOutputTokens;
    temperature_ = request.temperature;
    maxTurns_ = request.maxTurns;
    maxTotalToolCalls_ = request.maxTotalToolCalls;
    maxToolCallsPerTurn_ = request.maxToolCallsPerTurn;
    turnTimeout_ = request.turnTimeout;
    deadlineExpired_ = request.deadlineExpired;
    disallowParallelToolCalls_ = request.disallowParallelToolCalls;
    turnIndex_ = 0;

    return runTurn({std::move(userMessage.value())},
        firstPolicy != nullptr ? firstPolicy->allowedToolNames : std::vector<std::string> {},
        disallowParallelToolCalls_ || (firstPolicy != nullptr && firstPolicy->disallowParallelToolCalls),
        std::move(stopToken));
}

TurnResult OpenAICompatibleAgentSession::submitImpl(
    std::vector<application::AgentToolResult> results,
    std::stop_token stopToken,
    std::optional<NextTurnToolPolicy> nextTurnPolicy)
{
    if (state_ == State::Idle) return failure("agent_session.not_started", "beginSession was never called");
    if (state_ == State::Terminal) return failure("agent_session.already_terminal", "session has already finished");

    // ---- correlation: exactly one result per pending call; a refusal changes nothing and the input can be corrected -------------
    if (results.empty()) return failure("agent_session.empty_tool_results", "no tool results were submitted");
    for (const auto& result : results) {
        const auto call = std::find_if(pendingCalls_.begin(), pendingCalls_.end(),
            [&](const application::AgentToolCall& pending) { return pending.callId == result.callId; });
        if (call == pendingCalls_.end()) return failure("agent_session.unknown_tool_result", "result references an unknown callId");
        if (call->toolName != result.toolName) return failure("agent_session.tool_name_mismatch", "result toolName does not match the call");
    }
    for (std::size_t i = 0; i < results.size(); ++i) {
        for (std::size_t j = i + 1; j < results.size(); ++j) {
            if (results[i].callId == results[j].callId) return failure("agent_session.duplicate_tool_result", "same callId submitted twice");
        }
    }
    for (const auto& call : pendingCalls_) {
        const bool answered = std::any_of(results.begin(), results.end(),
            [&](const application::AgentToolResult& result) { return result.callId == call.callId; });
        if (!answered) return failure("agent_session.missing_tool_result", "a required call has no result");
    }
    if (nextTurnPolicy.has_value() && !policyIsValid(*nextTurnPolicy, declaredNames_)) {
        return failure("agent_session.invalid_next_turn_policy", "nextTurnPolicy names a tool never advertised to beginSession");
    }

    // ---- the caller's turn allowance: no request is made once it is spent ---------------------------------------------------------
    if (turnIndex_ >= maxTurns_) {
        ProviderAgentTurnResponse response;
        response.finishReason = ProviderAgentFinishReason::MaxTurns;
        response.turnIndex = turnIndex_;
        response.diagnostics.requestedMaxOutputTokens = maxOutputTokens_;
        response.dispatch = TurnDispatch::NotSent;   // L4-h B1: a local allowance, no request was made for it
        state_ = State::Terminal;
        return TurnResult::ok(std::move(response));
    }

    // ---- the candidate history: the canonical wire order is the order of the pending calls ------------------------------------------
    std::vector<std::string> candidate = history_;
    for (const auto& call : pendingCalls_) {
        const auto result = std::find_if(results.begin(), results.end(),
            [&](const application::AgentToolResult& item) { return item.callId == call.callId; });
        auto message = codec::encodeToolResultMessage(*result);
        if (!message.success()) return TurnResult::failure(*message.error());
        candidate.push_back(std::move(message.value()));
    }

    return runTurn(std::move(candidate),
        nextTurnPolicy.has_value() ? nextTurnPolicy->allowedToolNames : std::vector<std::string> {},
        disallowParallelToolCalls_ || (nextTurnPolicy.has_value() && nextTurnPolicy->disallowParallelToolCalls),
        std::move(stopToken));
}

TurnResult OpenAICompatibleAgentSession::runTurn(
    std::vector<std::string> candidateHistory,
    const std::vector<std::string>& allowedNames,
    bool disableParallel,
    std::stop_token stopToken)
{
    // ---- build everything that can be refused BEFORE the state may change ---------------------------------------------------------------
    const bool hasTools = !declaredNames_.empty();
    std::string toolsJson;
    std::optional<std::string> forcedTool;
    std::vector<std::string> allowed;
    if (hasTools) {
        auto encoded = codec::encodeTools(tools_, allowedNames, schemaPolicy_);
        if (!encoded.success()) return TurnResult::failure(*encoded.error());
        toolsJson = std::move(encoded.value());
        allowed = allowedNames.empty() ? declaredNames_ : allowedNames;
        if (allowedNames.size() == 1) forcedTool = allowedNames.front();
    }
    const auto body = codec::buildRequestBody(
        model_, systemPrompt_, candidateHistory, toolsJson, forcedTool, disableParallel, maxOutputTokens_, temperature_);
    if (!body.success()) return TurnResult::failure(*body.error());

    // ---- a stop before the request: nothing is sent -----------------------------------------------------------------------------------
    if (interrupted(stopToken)) return stopResponse({}, TurnDispatch::NotSent, false);

    http::HttpRequest request;
    request.url = url_;
    request.method = "POST";
    request.headers = {{"Content-Type", "application/json"}};
    if (apiKey_.has_value()) request.headers["Authorization"] = "Bearer " + *apiKey_;
    request.body = body.value();
    request.connectTimeout = std::min(kConnectLimit, turnTimeout_);
    request.totalTimeout = turnTimeout_;
    request.cancellationRequested = [stop = stopToken, expired = deadlineExpired_] {
        if (stop.stop_requested()) return true;
        if (!expired) return false;
        try {
            return expired();
        } catch (...) {
            return true;
        }
    };
    request.connectPolicy = http::ConnectPolicy::LoopbackOnly;
    request.useEnvironmentProxy = false;
    request.allowRetry = false;
    request.maxResponseBytes = kMaxResponseBytes;

    // D3-1: the size of the body that is handed to the transport right now (its exact length, no second dump/parse/serialization) and the
    // index of this turn BEFORE the later increment. Numbers only; it stays after a success and after every failure from here on.
    sizeFacts_ = RequestSizeFacts {true, static_cast<std::uint64_t>(request.body.size()), static_cast<std::uint64_t>(turnIndex_)};

    // ---- the ONE send: from here on every failure ends the session; nothing is repeated or repaired ---------------------------------------
    // L4-h B1: from here the request MAY have left the process; only a refusal by the loopback-only policy proves that it did not.
    facts_ = FailedTurnFacts {TurnDispatch::MaybeSent, std::nullopt, {}};
    // R1-B: which turn this is, known as soon as the send is attempted. A failure of the very first reply and a failure of a turn that
    // answered a tool result look different in a report, and that difference is the one that tells a model that cannot start from a
    // model that cannot continue.
    facts_.diagnostic.available = true;
    facts_.diagnostic.turnIndex = static_cast<std::uint64_t>(turnIndex_);
    facts_.diagnostic.afterToolResult = turnIndex_ > 0;
    http::HttpResponse response;
    try {
        response = transport_->send(request);
    } catch (const std::exception&) {
        state_ = State::Terminal;
        return failure("provider.request_failed", "The chat request could not be completed");
    }
    if (response.hasTransportError()) {
        // NotSent only on PROOF: the loopback-only policy refused the connection, or a decorator stopped the request before it called the
        // inner transport (HttpResponse::provesNotDispatched(); a contradicting marker proves nothing). A cancellation or error AFTER the
        // inner transport was entered stays MaybeSent.
        const bool neverSent = response.transportFailure == http::TransportFailure::RefusedByPolicy || response.provesNotDispatched();
        if (neverSent) facts_.dispatch = TurnDispatch::NotSent;
        if (interrupted(stopToken)) {   // interrupted in flight: nothing usable arrived (usage of such a turn is not known)
            return stopResponse({}, neverSent ? TurnDispatch::NotSent : TurnDispatch::MaybeSent, false);
        }
        state_ = State::Terminal;
        return transportFailure(response);
    }
    if (!response.isSuccess()) {
        state_ = State::Terminal;
        return statusFailure(response.statusCode);
    }

    codec::TurnExpectation expectation;
    expectation.turnIndex = turnIndex_;
    expectation.declaredTools = declaredNames_;
    expectation.allowedTools = std::move(allowed);
    expectation.forcedTool = std::move(forcedTool);
    expectation.atMostOneCall = hasTools && disableParallel;
    expectation.requestedMaxOutputTokens = maxOutputTokens_;
    codec::DecodeFailureFacts decodeFacts;
    auto decoded = codec::decodeResponse(response.body, expectation, &decodeFacts);
    if (!decoded.success()) {
        state_ = State::Terminal;
        facts_.reportedUsage = decodeFacts.reportedUsage;   // only a tool-policy refusal after the strict usage read has any
        return TurnResult::failure(*decoded.error());
    }
    ProviderAgentTurnResponse& turn = decoded.value().response;
    turn.dispatch = TurnDispatch::MaybeSent;
    // From here on the answer is complete and its usage strictly valid: a refusal below keeps what was paid for, and nothing else of it.
    facts_.reportedUsage = turn.usage;

    if (const auto valid = validateTurnResponse(turn, turnIndex_, maxToolCallsPerTurn_); !valid.success()) {
        state_ = State::Terminal;
        return TurnResult::failure(*valid.error());
    }
    if (turn.finishReason == ProviderAgentFinishReason::ToolUse) {
        // The whole batch or nothing: more calls than the caller's remaining allowance are never released, and an id is never reused.
        if (turn.toolCalls.size() > maxTotalToolCalls_ - totalCalls_) {
            state_ = State::Terminal;
            return failure("agent_session.response.total_limit_exceeded", "tool call count exceeds maxTotalToolCalls");
        }
        for (const auto& call : turn.toolCalls) {
            if (seenCallIds_.count(call.callId) != 0) {
                state_ = State::Terminal;
                return failure("provider.invalid_response", "The server reused a tool call id");
            }
        }
    }

    // ---- ValidateInApplication: the exact arguments of every call, before any call can leave this object. One bad call refuses the whole
    // answer (no call is published, nothing is committed, nothing is repaired or re-sent). It has priority over a late stop, like every
    // other defect of the answer; the usage of the refused turn is carried by takeFailedTurnFacts() (L4-h B1), never by a result.
    if (schemaPolicy_ == CompatibleToolSchemaPolicy::ValidateInApplication && turn.finishReason == ProviderAgentFinishReason::ToolUse) {
        if (const auto checked = validateBatchArguments(tools_, turn.toolCalls, &facts_.diagnostic); !checked.success()) {
            state_ = State::Terminal;
            return TurnResult::failure(*checked.error());
        }
    }

    // ---- a stop that arrived while the complete answer was already in hand: keep what was paid for, release no call -----------------
    if (interrupted(stopToken)) return stopResponse(turn.usage, TurnDispatch::MaybeSent, true);

    // ---- accepted: only now does the candidate become the history ---------------------------------------------------------------------------
    history_ = std::move(candidateHistory);
    ++turnIndex_;
    if (turn.finishReason == ProviderAgentFinishReason::ToolUse) {
        history_.push_back(std::move(decoded.value().assistantMessageJson));
        pendingCalls_ = turn.toolCalls;
        totalCalls_ += turn.toolCalls.size();
        for (const auto& call : turn.toolCalls) seenCallIds_.insert(call.callId);
        state_ = State::WaitingForToolResults;
    } else {
        pendingCalls_.clear();
        state_ = State::Terminal;
    }
    return TurnResult::ok(std::move(turn));
}

} // namespace ai::providers
