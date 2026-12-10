// L3-a: the OpenAI-compatible Chat Completions adapter over a FAKE http::IHttpClient. No socket, no network, no catalog, no
// credential store, no GUI. Expected request bytes and response bodies are LITERAL text written here, never produced by the
// production serializer. Non-ASCII text is built from explicit UTF-8 byte escapes and the JSON backslash from 0x5C, so the
// source does not depend on the compiler's source charset or on an editor decoding \u escapes.
//
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/backend/ProviderClientTranslation.hpp"
#include "ai/http/IHttpClient.hpp"
#include "ai/providers/OpenAICompatibleChatProvider.hpp"
#include "ai/providers/OpenAICompatibleChatResponseParser.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace ai;
using providers::OpenAICompatibleChatProvider;
using providers::chat_completions_detail::readChatCompletionResponse;

int failures = 0;
int checks = 0;

void check(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << what << '\n';
    }
}

const std::string kBackslash(1, '\x5C');   // a JSON escape character, spelled by value

// UTF-8 byte sequences: "Pri" in Cyrillic (D0 9F D1 80 D0 B8), an emoji (F0 9F 98 80), and Cyrillic ZHE (D0 96).
const std::string kCyr = "\xD0\x9F\xD1\x80\xD0\xB8";
const std::string kEmoji = "\xF0\x9F\x98\x80";
const std::string kZhe = "\xD0\x96";

// ---- the fake transport --------------------------------------------------------------------------------------------------
class FakeHttp final : public http::IHttpClient {
public:
    std::vector<http::HttpRequest> requests;
    std::function<http::HttpResponse(const http::HttpRequest&)> reply;

    http::HttpResponse send(const http::HttpRequest& request) override
    {
        requests.push_back(request);
        return reply(request);
    }
};

http::HttpResponse okResponse(const std::string& body, int status = 200)
{
    http::HttpResponse response;
    response.statusCode = status;
    response.body = body;
    return response;
}

http::HttpResponse transportError(http::TransportFailure cause)
{
    http::HttpResponse response;
    response.errorMessage = "transport failure text that must never be shown";
    response.transportFailure = cause;
    return response;
}

models::ModelRequest chatRequest()
{
    models::ModelRequest request;
    request.messages = {{models::MessageRole::System, "SYSTEM-TEXT"}, {models::MessageRole::User, "USER-TEXT"}};
    request.options.model = "gemma-test";
    request.options.temperature = 0.2;
    request.options.maxOutputTokens = 512;
    request.options.timeouts.totalTimeout = std::chrono::milliseconds {30000};
    return request;
}

const std::string kGoodBody =
    R"json({"id":"chatcmpl-1","object":"chat.completion","model":"server-echo","choices":[{"index":0,"message":{"role":"assistant","content":"Hello"},"finish_reason":"stop"}],"usage":{"prompt_tokens":11,"completion_tokens":7,"total_tokens":18}})json";

const std::string kUrl = "http://127.0.0.1:8080/prefix/v1/chat/completions";

// ---- 1. the literal request ----------------------------------------------------------------------------------------------
void requestBytesTests()
{
    FakeHttp http;
    http.reply = [](const http::HttpRequest&) { return okResponse(kGoodBody); };
    OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);

    models::ModelRequest request;
    request.messages = {
        {models::MessageRole::System, "Be brief."},
        {models::MessageRole::User, kCyr + " \"quoted\"\nline2 " + kBackslash + " end\ttab " + kEmoji},
        {models::MessageRole::Assistant, kCyr + "!"},
        {models::MessageRole::User, "Next"},
    };
    request.options.model = "gemma-test";
    request.options.temperature = 0.2;
    request.options.maxOutputTokens = 512;
    request.options.timeouts.totalTimeout = std::chrono::milliseconds {30000};
    const auto result = provider.generateDetailed(request, http);

    check(http.requests.size() == 1, "exactly one send");
    if (http.requests.size() != 1) return;
    const http::HttpRequest& sent = http.requests[0];

    const std::string expected = std::string(R"json({"max_tokens":512,"messages":[{"content":"Be brief.","role":"system"},{"content":")json")
        + kCyr + " " + kBackslash + "\"quoted" + kBackslash + "\"" + kBackslash + "nline2 " + kBackslash + kBackslash + " end" + kBackslash + "ttab " + kEmoji
        + R"json(","role":"user"},{"content":")json" + kCyr + R"json(!","role":"assistant"},{"content":"Next","role":"user"}],"model":"gemma-test","stream":false,"temperature":0.2})json";
    check(sent.body == expected, "the literal request body, got: " + sent.body);
    check(sent.url == kUrl, "the URL is used exactly as given");
    check(sent.method == "POST", "POST");
    check(sent.headers.size() == 1 && sent.headers.count("Content-Type") == 1 && sent.headers.at("Content-Type") == "application/json",
        "without a key only Content-Type is sent (no Authorization)");
    check(sent.connectPolicy == http::ConnectPolicy::LoopbackOnly, "LoopbackOnly");
    check(!sent.useEnvironmentProxy, "no environment proxy");
    check(!sent.allowRetry, "no retry");
    check(sent.connectTimeout == std::optional<std::chrono::milliseconds>(std::chrono::milliseconds {3000}), "3 s connect timeout");
    check(sent.totalTimeout == std::optional<std::chrono::milliseconds>(std::chrono::milliseconds {30000}) && !sent.disableTotalTimeout,
        "the total timeout of the options");
    check(sent.maxResponseBytes == std::optional<std::size_t>(8u * 1024u * 1024u), "8 MiB response cap");
    check(result.errorCode.empty() && result.response.success, "the request succeeded");
}

void keyAndTimeoutTests()
{
    {
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) { return okResponse(kGoodBody); };
        OpenAICompatibleChatProvider provider("openai_compatible", kUrl, std::string("k-123 abc"));
        auto request = chatRequest();
        request.options.timeouts.disableTotalTimeout = true;
        request.options.timeouts.totalTimeout.reset();
        const auto result = provider.generateDetailed(request, http);
        check(http.requests.size() == 1 && result.response.success, "a keyed request is sent once");
        if (http.requests.size() == 1) {
            const auto& headers = http.requests[0].headers;
            check(headers.size() == 2 && headers.at("Authorization") == "Bearer k-123 abc" && headers.at("Content-Type") == "application/json",
                "the exact Authorization header");
            check(http.requests[0].disableTotalTimeout && !http.requests[0].totalTimeout.has_value(),
                "disableTotalTimeout is passed through and no total deadline is set");
        }
    }
    {
        FakeHttp http;   // typed timeouts are the only source: a metadata override is ignored
        http.reply = [](const http::HttpRequest&) { return okResponse(kGoodBody); };
        OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);
        auto request = chatRequest();
        request.options.metadata = {{"http.total_timeout_seconds", "1"}, {"openai.endpoint", "http://evil.invalid/x"}, {"endpoint", "http://evil.invalid/y"}};
        request.options.timeouts.connectTimeout = std::chrono::milliseconds {9};
        (void)provider.generateDetailed(request, http);
        check(http.requests.size() == 1 && http.requests[0].url == kUrl && http.requests[0].totalTimeout == std::optional<std::chrono::milliseconds>(std::chrono::milliseconds {30000})
                  && http.requests[0].connectTimeout == std::optional<std::chrono::milliseconds>(std::chrono::milliseconds {3000}),
            "metadata cannot override the URL or the timeouts, the connect timeout is fixed at 3 s");
    }
}

// ---- 2. the parser matrix ------------------------------------------------------------------------------------------------
struct Row {
    std::string name;
    std::string body;
    std::string code;          // expected errorCode, empty = success
    std::uint64_t in {0};
    std::uint64_t out {0};
    std::string text;
};

std::string completion(const std::string& choiceMessageExtra, const std::string& finish, const std::string& content, const std::string& usage)
{
    return R"json({"choices":[{"index":0,"message":{"role":"assistant","content":)json" + content + choiceMessageExtra +
           R"json(},"finish_reason":)json" + finish + "}]" + (usage.empty() ? std::string {} : ",\"usage\":" + usage) + "}";
}

std::string usageOf(const std::string& prompt, const std::string& completionTokens, const std::string& total = {})
{
    return "{\"prompt_tokens\":" + prompt + ",\"completion_tokens\":" + completionTokens + (total.empty() ? std::string {} : ",\"total_tokens\":" + total) + "}";
}

void parserTests()
{
    const std::string stop = "\"stop\"";
    const std::string hello = "\"Hello\"";
    const std::string u = usageOf("11", "7", "18");
    const std::string maxU = "18446744073709551615";

    const std::vector<Row> rows = {
        // ---- success -------------------------------------------------------------------------------------------------------
        {"ok with total", kGoodBody, "", 11, 7, "Hello"},
        {"ok without total", completion("", stop, hello, usageOf("11", "7")), "", 11, 7, "Hello"},
        {"ok explicit zeros", completion("", stop, hello, usageOf("0", "0", "0")), "", 0, 0, "Hello"},
        {"ok uint64 maximum prompt", completion("", stop, hello, usageOf(maxU, "0", maxU)), "", 18446744073709551615ULL, 0, "Hello"},
        {"ok maximum without total (no sum is required)", completion("", stop, hello, usageOf(maxU, "1")), "", 18446744073709551615ULL, 1, "Hello"},
        {"ok reasoning_content is not content", completion(",\"reasoning_content\":\"thinking\"", stop, hello, u), "", 11, 7, "Hello"},
        {"ok null tool_calls and function_call are absent", completion(",\"tool_calls\":null,\"function_call\":null", stop, hello, u), "", 11, 7, "Hello"},
        {"ok an empty tool_calls list holds no call", completion(",\"tool_calls\":[]", stop, hello, u), "", 11, 7, "Hello"},
        {"ok unknown fields are ignored", R"json({"extra":1,"choices":[{"index":0,"logprobs":null,"message":{"role":"assistant","content":"Hello","refusal":null},"finish_reason":"stop"}],"usage":{"prompt_tokens":11,"completion_tokens":7,"prompt_tokens_details":{"cached_tokens":3}}})json", "", 11, 7, "Hello"},
        {"ok a JSON unicode escape is decoded", completion("", stop, "\"A" + kBackslash + "u0416\"", u), "", 11, 7, "A" + kZhe},
        {"ok whitespace-only content is still content", completion("", stop, "\" \"", u), "", 11, 7, " "},

        // ---- structure -----------------------------------------------------------------------------------------------------
        {"empty body", "", "provider.invalid_response"},
        {"truncated JSON", "{\"choices\":[", "provider.invalid_response"},
        {"array root", "[]", "provider.invalid_response"},
        {"null root", "null", "provider.invalid_response"},
        {"no choices", R"json({"usage":{"prompt_tokens":1,"completion_tokens":1}})json", "provider.invalid_response"},
        {"empty choices", R"json({"choices":[]})json", "provider.invalid_response"},
        {"two choices", R"json({"choices":[{"message":{"role":"assistant","content":"a"},"finish_reason":"stop"},{"message":{"role":"assistant","content":"b"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1,"completion_tokens":1}})json", "provider.invalid_response"},
        {"choices is an object", R"json({"choices":{"message":{}}})json", "provider.invalid_response"},
        {"choice is not an object", R"json({"choices":[1]})json", "provider.invalid_response"},
        {"no message", R"json({"choices":[{"finish_reason":"stop"}]})json", "provider.invalid_response"},
        {"message is a string", R"json({"choices":[{"message":"x","finish_reason":"stop"}]})json", "provider.invalid_response"},
        {"role user", R"json({"choices":[{"message":{"role":"user","content":"x"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1,"completion_tokens":1}})json", "provider.invalid_response"},
        {"role missing", R"json({"choices":[{"message":{"content":"x"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1,"completion_tokens":1}})json", "provider.invalid_response"},
        {"role in another case", R"json({"choices":[{"message":{"role":"Assistant","content":"x"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1,"completion_tokens":1}})json", "provider.invalid_response"},

        // ---- tools ---------------------------------------------------------------------------------------------------------
        {"tool_calls with finish tool_calls", completion(",\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"f\",\"arguments\":\"{}\"}}]", "\"tool_calls\"", "null", u), "provider.tools_unsupported"},
        {"tool_calls with finish stop", completion(",\"tool_calls\":[{\"id\":\"c1\"}]", stop, hello, u), "provider.tools_unsupported"},
        {"function_call object", completion(",\"function_call\":{\"name\":\"f\",\"arguments\":\"{}\"}", stop, hello, u), "provider.tools_unsupported"},
        {"finish tool_calls alone", completion("", "\"tool_calls\"", hello, u), "provider.tools_unsupported"},
        {"finish function_call alone", completion("", "\"function_call\"", hello, u), "provider.tools_unsupported"},
        {"tools outrank length", completion(",\"tool_calls\":[{\"id\":\"c1\"}]", "\"length\"", hello, u), "provider.tools_unsupported"},
        {"structure outranks tools", R"json({"choices":[{"message":{"role":"user","tool_calls":[{"id":"c1"}]},"finish_reason":"tool_calls"}]})json", "provider.invalid_response"},

        // ---- finish_reason -------------------------------------------------------------------------------------------------
        {"length with content", completion("", "\"length\"", hello, u), "provider.max_output_tokens"},
        {"length with empty content and no usage", completion("", "\"length\"", "\"\"", ""), "provider.max_output_tokens"},
        {"length outranks usage", completion("", "\"length\"", hello, usageOf("-1", "\"x\"")), "provider.max_output_tokens"},
        {"finish missing", R"json({"choices":[{"message":{"role":"assistant","content":"x"}}],"usage":{"prompt_tokens":1,"completion_tokens":1}})json", "provider.invalid_response"},
        {"finish null", completion("", "null", hello, u), "provider.invalid_response"},
        {"finish number", completion("", "1", hello, u), "provider.invalid_response"},
        {"finish content_filter", completion("", "\"content_filter\"", hello, u), "provider.invalid_response"},
        {"finish upper case", completion("", "\"STOP\"", hello, u), "provider.invalid_response"},
        {"finish empty", completion("", "\"\"", hello, u), "provider.invalid_response"},

        // ---- content -------------------------------------------------------------------------------------------------------
        {"content null", completion("", stop, "null", u), "provider.invalid_response"},
        {"content empty", completion("", stop, "\"\"", u), "provider.invalid_response"},
        {"content a number", completion("", stop, "5", u), "provider.invalid_response"},
        {"content parts array", completion("", stop, "[{\"type\":\"text\",\"text\":\"x\"}]", u), "provider.invalid_response"},
        {"reasoning only", R"json({"choices":[{"message":{"role":"assistant","reasoning_content":"thinking"},"finish_reason":"stop"}],"usage":{"prompt_tokens":1,"completion_tokens":1}})json", "provider.invalid_response"},
        {"content outranks usage", completion("", stop, "\"\"", ""), "provider.invalid_response"},

        // ---- usage ---------------------------------------------------------------------------------------------------------
        {"usage absent", completion("", stop, hello, ""), "provider.usage_unavailable"},
        {"usage null", completion("", stop, hello, "null"), "provider.usage_unavailable"},
        {"usage array", completion("", stop, hello, "[1,2]"), "provider.usage_unavailable"},
        {"usage empty object", completion("", stop, hello, "{}"), "provider.usage_unavailable"},
        {"only prompt_tokens", completion("", stop, hello, "{\"prompt_tokens\":5}"), "provider.usage_unavailable"},
        {"only completion_tokens", completion("", stop, hello, "{\"completion_tokens\":5}"), "provider.usage_unavailable"},
        {"only total_tokens", completion("", stop, hello, "{\"total_tokens\":5}"), "provider.usage_unavailable"},
        {"prompt as a string", completion("", stop, hello, usageOf("\"5\"", "7")), "provider.usage_unavailable"},
        {"prompt a fraction", completion("", stop, hello, usageOf("5.5", "7")), "provider.usage_unavailable"},
        {"prompt 5.0", completion("", stop, hello, usageOf("5.0", "7")), "provider.usage_unavailable"},
        {"prompt an exponent", completion("", stop, hello, usageOf("1e2", "7")), "provider.usage_unavailable"},
        {"prompt negative", completion("", stop, hello, usageOf("-1", "7")), "provider.usage_unavailable"},
        {"prompt boolean", completion("", stop, hello, usageOf("true", "7")), "provider.usage_unavailable"},
        {"prompt null", completion("", stop, hello, usageOf("null", "7")), "provider.usage_unavailable"},
        {"prompt above uint64", completion("", stop, hello, usageOf("18446744073709551616", "7")), "provider.usage_unavailable"},
        {"completion negative", completion("", stop, hello, usageOf("5", "-7")), "provider.usage_unavailable"},
        {"completion a string", completion("", stop, hello, usageOf("5", "\"7\"")), "provider.usage_unavailable"},
        {"total mismatch", completion("", stop, hello, usageOf("11", "7", "19")), "provider.usage_unavailable"},
        {"total smaller", completion("", stop, hello, usageOf("11", "7", "17")), "provider.usage_unavailable"},
        {"total a string", completion("", stop, hello, usageOf("11", "7", "\"18\"")), "provider.usage_unavailable"},
        {"total a fraction", completion("", stop, hello, usageOf("11", "7", "18.0")), "provider.usage_unavailable"},
        {"total null", completion("", stop, hello, usageOf("11", "7", "null")), "provider.usage_unavailable"},
        {"total negative", completion("", stop, hello, usageOf("11", "7", "-18")), "provider.usage_unavailable"},
        {"sum overflows and total claims the wrapped value", completion("", stop, hello, usageOf(maxU, "1", "0")), "provider.usage_unavailable"},
        {"sum overflows and total claims the maximum", completion("", stop, hello, usageOf(maxU, "1", maxU)), "provider.usage_unavailable"},
    };

    for (const Row& row : rows) {
        const auto reading = readChatCompletionResponse(row.body);
        check(reading.errorCode == row.code, row.name + ": code '" + reading.errorCode + "' expected '" + row.code + "'");
        if (row.code.empty()) {
            check(reading.text == row.text && reading.usage.inputTokens == row.in && reading.usage.outputTokens == row.out,
                row.name + ": the content and the exact counters");
            check(reading.usage.cacheCreationInputTokens == 0 && reading.usage.cacheReadInputTokens == 0 && reading.usage.longContext.empty()
                      && !reading.usage.cacheCreationDuration.known && reading.usage.accountingTrusted,
                row.name + ": nothing backend-derived or cache-related is filled");
        } else {
            check(reading.text.empty() && reading.usage.inputTokens == 0 && reading.usage.outputTokens == 0,
                row.name + ": a refused body publishes neither content nor counters");
        }
    }
}

// ---- 3. typed failures through the provider ------------------------------------------------------------------------------
void failureMappingTests()
{
    struct Transport {
        http::TransportFailure cause;
        const char* code;
    };
    const std::vector<Transport> transports = {
        {http::TransportFailure::Cancelled, "provider.cancelled"},
        {http::TransportFailure::TimedOut, "provider.timeout"},
        {http::TransportFailure::RefusedByPolicy, "provider.address_policy_refused"},
        {http::TransportFailure::ResponseTooLarge, "provider.invalid_response"},
        {http::TransportFailure::BodyIncomplete, "provider.invalid_response"},
        {http::TransportFailure::ConnectFailed, "provider.network_error"},
        {http::TransportFailure::NameNotResolved, "provider.network_error"},
        {http::TransportFailure::TlsFailed, "provider.network_error"},
        {http::TransportFailure::Other, "provider.network_error"},
        {http::TransportFailure::CallbackFailed, "provider.network_error"},
        {http::TransportFailure::None, "provider.network_error"},   // an error text without a typed cause
    };
    const std::string secrets[] = {"SYSTEM-TEXT", "USER-TEXT", "TOP-SECRET-KEY", "SERVER-BODY-LEAK", "transport failure text"};

    auto noLeak = [&](const std::string& message, const std::string& label) {
        for (const std::string& secret : secrets) check(message.find(secret) == std::string::npos, label + ": the message does not contain '" + secret + "'");
        check(!message.empty(), label + ": the message is a fixed sentence");
    };

    for (const Transport& transport : transports) {
        FakeHttp http;
        http.reply = [&](const http::HttpRequest&) { return transportError(transport.cause); };
        OpenAICompatibleChatProvider provider("local", kUrl, std::string("TOP-SECRET-KEY"));
        const auto result = provider.generateDetailed(chatRequest(), http);
        const std::string label = std::string("transport ") + transport.code;
        check(result.errorCode == transport.code && !result.response.success, label + ": the code, got " + result.errorCode);
        check(http.requests.size() == 1, label + ": exactly one send, no retry");
        check(result.response.text.empty() && result.response.provider == "local" && result.response.model == "gemma-test", label + ": the trusted provider/model, no text");
        noLeak(result.response.errorMessage, label);
    }

    // A transport error outranks a received 200 and its body.
    {
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) {
            auto response = transportError(http::TransportFailure::BodyIncomplete);
            response.statusCode = 200;
            response.body = kGoodBody;
            return response;
        };
        OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);
        const auto result = provider.generateDetailed(chatRequest(), http);
        check(result.errorCode == "provider.invalid_response" && !result.response.success && result.response.text.empty(),
            "HTTP 200 with a transport error is the transport failure, the body is not published");
    }

    struct Status {
        int status;
        const char* code;
    };
    const std::vector<Status> statuses = {
        {401, "provider.auth_failed"}, {403, "provider.auth_failed"}, {429, "provider.rate_limited"},
        {404, "provider.endpoint_or_model_not_found"}, {400, "provider.request_failed"}, {405, "provider.request_failed"},
        {408, "provider.request_failed"}, {500, "provider.request_failed"}, {502, "provider.request_failed"},
        {503, "provider.request_failed"}, {301, "provider.request_failed"}, {302, "provider.request_failed"},
        {307, "provider.request_failed"}, {100, "provider.request_failed"},
    };
    for (const Status& status : statuses) {
        FakeHttp http;
        http.reply = [&](const http::HttpRequest&) { return okResponse("{\"error\":\"SERVER-BODY-LEAK TOP-SECRET-KEY USER-TEXT\"}", status.status); };
        OpenAICompatibleChatProvider provider("openai_compatible", kUrl, std::string("TOP-SECRET-KEY"));
        const auto result = provider.generateDetailed(chatRequest(), http);
        const std::string label = "HTTP " + std::to_string(status.status);
        check(result.errorCode == status.code && !result.response.success, label + ": the code, got " + result.errorCode);
        check(http.requests.size() == 1, label + ": exactly one send, no retry, no redirect follow");
        noLeak(result.response.errorMessage, label);
    }

    // A 2xx whose body is unusable.
    for (const int status : {200, 201, 204}) {
        FakeHttp http;
        http.reply = [&](const http::HttpRequest&) { return okResponse("", status); };
        OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);
        const auto result = provider.generateDetailed(chatRequest(), http);
        check(result.errorCode == "provider.invalid_response" && !result.response.success, "an empty " + std::to_string(status) + " body is an invalid response");
    }

    // The parser codes reach the caller with the fixed sentences and never publish content.
    {
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) {
            return okResponse(R"json({"choices":[{"message":{"role":"assistant","content":"SERVER-BODY-LEAK"},"finish_reason":"stop"}]})json");
        };
        OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);
        const auto result = provider.generateDetailed(chatRequest(), http);
        check(result.errorCode == "provider.usage_unavailable" && !result.response.success && result.response.text.empty()
                  && result.response.usage.inputTokens == 0 && result.response.usage.outputTokens == 0,
            "an answer without usage is refused and its content is not published");
        noLeak(result.response.errorMessage, "usage_unavailable");
        check(result.response.errorMessage.find("token usage") != std::string::npos, "the sentence explains that complete token usage is required");
    }

    // The success carries the TRUSTED provider and model, never the echoed ones.
    {
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) { return okResponse(kGoodBody); };
        OpenAICompatibleChatProvider provider("openai_compatible", kUrl, std::nullopt);
        const auto result = provider.generateDetailed(chatRequest(), http);
        check(result.errorCode.empty() && result.response.success && result.response.text == "Hello" && result.response.errorMessage.empty(), "success");
        check(result.response.provider == "openai_compatible" && result.response.model == "gemma-test", "provider and model come from the trusted side (the body said server-echo)");
        check(provider.name() == "openai_compatible", "name() is the kind");
        check(result.response.usage.inputTokens == 11 && result.response.usage.outputTokens == 7, "the usage");
    }

    // A throwing transport is normalised, its text is not shown.
    {
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) -> http::HttpResponse { throw std::runtime_error("TOP-SECRET-KEY exploded USER-TEXT"); };
        OpenAICompatibleChatProvider provider("local", kUrl, std::string("TOP-SECRET-KEY"));
        const auto result = provider.generateDetailed(chatRequest(), http);
        check(result.errorCode == "provider.request_failed" && !result.response.success, "an exception becomes provider.request_failed");
        noLeak(result.response.errorMessage, "exception");
    }

    // generate() is a thin view of the same single call.
    {
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) { return okResponse(kGoodBody); };
        OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);
        // generate() uses the real transport, so only its refusal path (no send) may be exercised here.
        auto request = chatRequest();
        request.options.cancellationRequested = [] { return true; };
        const auto response = provider.generate(request);
        check(!response.success && response.provider == "local", "generate() reaches the same provider without a network call when cancelled");
    }
}

// ---- 4. refusals before any transport, cancellation ---------------------------------------------------------------------
void refusalAndCancellationTests()
{
    struct Case {
        std::string name;
        std::function<void(models::ModelRequest&)> mutate;
        std::optional<std::string> key;
        std::string url;
        std::string code;
    };
    const std::vector<Case> cases = {
        {"empty model", [](models::ModelRequest& r) { r.options.model.clear(); }, std::nullopt, kUrl, "provider.request_failed"},
        {"no messages", [](models::ModelRequest& r) { r.messages.clear(); }, std::nullopt, kUrl, "provider.request_failed"},
        {"a tool message", [](models::ModelRequest& r) { r.messages.push_back({models::MessageRole::Tool, "x"}); }, std::nullopt, kUrl, "provider.request_failed"},
        {"an unknown role", [](models::ModelRequest& r) { r.messages.push_back({static_cast<models::MessageRole>(42), "x"}); }, std::nullopt, kUrl, "provider.request_failed"},
        {"stream requested", [](models::ModelRequest& r) { r.options.stream = true; }, std::nullopt, kUrl, "provider.request_failed"},
        {"max_tokens zero", [](models::ModelRequest& r) { r.options.maxOutputTokens = 0; }, std::nullopt, kUrl, "provider.request_failed"},
        {"temperature NaN", [](models::ModelRequest& r) { r.options.temperature = std::nan(""); }, std::nullopt, kUrl, "provider.request_failed"},
        {"temperature infinite", [](models::ModelRequest& r) { r.options.temperature = std::numeric_limits<double>::infinity(); }, std::nullopt, kUrl, "provider.request_failed"},
        {"temperature negative", [](models::ModelRequest& r) { r.options.temperature = -0.1; }, std::nullopt, kUrl, "provider.request_failed"},
        {"text that is not UTF-8", [](models::ModelRequest& r) { r.messages.back().content = "bad \xFF\xFE bytes"; }, std::nullopt, kUrl, "provider.request_failed"},
        {"no URL", [](models::ModelRequest&) {}, std::nullopt, "", "provider.request_failed"},
        {"a key with CRLF", [](models::ModelRequest&) {}, std::string("abc\r\nX-Evil: 1"), kUrl, "credential.invalid"},
        {"a key with LF", [](models::ModelRequest&) {}, std::string("abc\ndef"), kUrl, "credential.invalid"},
        {"a key with NUL", [](models::ModelRequest&) {}, std::string("abc\0def", 7), kUrl, "credential.invalid"},
        {"a key with a tab", [](models::ModelRequest&) {}, std::string("abc\tdef"), kUrl, "credential.invalid"},
        {"a key with DEL", [](models::ModelRequest&) {}, std::string("abc\x7F" "def"), kUrl, "credential.invalid"},
        {"an empty key is never an anonymous request", [](models::ModelRequest&) {}, std::string(), kUrl, "credential.invalid"},
    };
    for (const Case& c : cases) {
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) { return okResponse(kGoodBody); };
        OpenAICompatibleChatProvider provider("local", c.url, c.key);
        auto request = chatRequest();
        c.mutate(request);
        const auto result = provider.generateDetailed(request, http);
        check(http.requests.empty(), c.name + ": nothing reached the transport");
        check(!result.response.success && result.errorCode == c.code, c.name + ": the code, got " + result.errorCode);
        check(result.response.errorMessage.find("USER-TEXT") == std::string::npos && result.response.errorMessage.find("abc") == std::string::npos,
            c.name + ": no prompt or key in the message");
    }

    // A pre-cancelled call sends nothing and never calls the transport.
    {
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) { return okResponse(kGoodBody); };
        OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);
        auto request = chatRequest();
        int probes = 0;
        request.options.cancellationRequested = [&probes] { ++probes; return true; };
        const auto result = provider.generateDetailed(request, http);
        check(http.requests.empty() && probes >= 1, "a pre-cancel is seen before the send");
        check(result.errorCode == "provider.cancelled" && !result.response.success, "provider.cancelled");
    }
    // The probe is handed to the transport and the typed Cancelled becomes provider.cancelled.
    {
        FakeHttp http;
        bool probeSeen = false;
        http.reply = [&](const http::HttpRequest& sent) {
            probeSeen = static_cast<bool>(sent.cancellationRequested) && !sent.cancellationRequested();
            return transportError(http::TransportFailure::Cancelled);
        };
        OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);
        auto request = chatRequest();
        request.options.cancellationRequested = [] { return false; };
        const auto result = provider.generateDetailed(request, http);
        check(probeSeen, "the cancellation probe of the options reaches the HTTP request");
        check(http.requests.size() == 1 && result.errorCode == "provider.cancelled", "an in-flight cancel is provider.cancelled after exactly one send");
    }
    // A late cancellation after a complete success is the caller's decision: the provider keeps the paid answer.
    {
        FakeHttp http;
        bool cancelled = false;
        http.reply = [&](const http::HttpRequest&) { cancelled = true; return okResponse(kGoodBody); };
        OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);
        auto request = chatRequest();
        request.options.cancellationRequested = [&cancelled] { return cancelled; };
        const auto result = provider.generateDetailed(request, http);
        check(http.requests.size() == 1 && result.errorCode.empty() && result.response.success, "a cancel after a complete answer does not erase it here (the client wrapper decides)");
    }
    // The production overload builds and owns its own HttpClient; a pre-cancel proves it without any network call.
    {
        OpenAICompatibleChatProvider provider("local", kUrl, std::nullopt);
        auto request = chatRequest();
        request.options.cancellationRequested = [] { return true; };
        const auto result = provider.generateDetailed(request);
        check(result.errorCode == "provider.cancelled", "the production overload also checks the cancellation before the send");
    }
}

// ---- 5. the provider inside the product's common observed client ------------------------------------------------------------
// The same wrapper the factory builds (GenerateProviderClient): the stop token becomes the cancellation probe of the request, a
// late stop after a COMPLETE answer keeps that answer as discardedResponse, and nothing is ever sent twice.
void observedClientTests()
{
    using backend::provider_client_detail::GenerateProviderClient;
    const auto makeClient = [](FakeHttp& http) {
        auto provider = std::make_shared<OpenAICompatibleChatProvider>("local", kUrl, std::nullopt);
        return GenerateProviderClient("local", [provider, &http](const models::ModelRequest& modelRequest) {
            auto detailed = provider->generateDetailed(modelRequest, http);
            return std::make_pair(std::move(detailed.response), std::move(detailed.errorCode));
        });
    };
    const auto chat = [] {
        application::ProviderChatRequest request;
        request.apiModelId = "gemma-test";
        request.systemPrompt = "SYS-PROMPT";
        request.userContent = "USR-CONTENT";
        request.maxOutputTokens = 512;
        request.disableTotalTimeout = true;
        return request;
    };

    {   // a normal call: one send, roles and fields as ChatService supplies them
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) { return okResponse(kGoodBody); };
        auto client = makeClient(http);
        const auto outcome = client.sendObserved(chat(), std::stop_token {});
        check(outcome.result.success() && outcome.result.value().content == "Hello" && !outcome.discardedResponse.has_value(), "a normal answer");
        check(outcome.result.success() && outcome.result.value().usage.inputTokens == 11 && outcome.result.value().usage.outputTokens == 7, "its usage");
        check(http.requests.size() == 1, "exactly one send");
        if (http.requests.size() == 1) {
            const std::string& body = http.requests[0].body;
            check(body.find("\"role\":\"system\"") != std::string::npos && body.find("SYS-PROMPT") != std::string::npos
                      && body.find("\"role\":\"user\"") != std::string::npos && body.find("USR-CONTENT") != std::string::npos
                      && body.find("\"max_tokens\":512") != std::string::npos && body.find("\"model\":\"gemma-test\"") != std::string::npos,
                "the system prompt and the user content reach the wire with their roles");
            check(http.requests[0].disableTotalTimeout, "disableTotalTimeout of the chat request is honoured");
        }
    }
    {   // a stop BEFORE the call: nothing is sent
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) { return okResponse(kGoodBody); };
        auto client = makeClient(http);
        std::stop_source stop;
        stop.request_stop();
        const auto outcome = client.sendObserved(chat(), stop.get_token());
        check(!outcome.result.success() && outcome.result.error()->code == "provider.cancelled" && !outcome.discardedResponse.has_value() && http.requests.empty(),
            "a pre-cancel sends nothing and keeps nothing");
    }
    {   // a stop AFTER a complete answer: provider.cancelled, the paid answer kept as discardedResponse, no second send
        FakeHttp http;
        std::stop_source stop;
        http.reply = [&stop](const http::HttpRequest&) {
            stop.request_stop();
            return okResponse(kGoodBody);
        };
        auto client = makeClient(http);
        const auto outcome = client.sendObserved(chat(), stop.get_token());
        check(!outcome.result.success() && outcome.result.error()->code == "provider.cancelled", "a late stop is provider.cancelled");
        check(outcome.discardedResponse.has_value() && outcome.discardedResponse->content == "Hello" && outcome.discardedResponse->usage.inputTokens == 11
                  && outcome.discardedResponse->usage.outputTokens == 7,
            "the complete answer and its usage survive as discardedResponse");
        check(http.requests.size() == 1, "no second send");
        const auto legacy = client.send(chat(), stop.get_token());
        check(!legacy.success() && legacy.error()->code == "provider.cancelled", "send() is the same cancelled view");
    }
    {   // the stop token IS the cancellation probe of the HTTP request
        FakeHttp http;
        std::stop_source stop;
        bool probeBefore = true;
        bool probeAfter = false;
        http.reply = [&](const http::HttpRequest& sent) {
            probeBefore = sent.cancellationRequested && sent.cancellationRequested();
            stop.request_stop();
            probeAfter = sent.cancellationRequested && sent.cancellationRequested();
            return transportError(http::TransportFailure::Cancelled);
        };
        auto client = makeClient(http);
        const auto outcome = client.sendObserved(chat(), stop.get_token());
        check(!probeBefore && probeAfter, "the probe follows the stop token");
        check(!outcome.result.success() && outcome.result.error()->code == "provider.cancelled" && !outcome.discardedResponse.has_value(),
            "a transport-level cancel carries no payload");
    }
    {   // a refused answer is a typed failure and never a discardedResponse, even with a stop
        FakeHttp http;
        std::stop_source stop;
        http.reply = [&stop](const http::HttpRequest&) {
            stop.request_stop();
            return okResponse(R"json({"choices":[{"message":{"role":"assistant","content":"x"},"finish_reason":"stop"}]})json");
        };
        auto client = makeClient(http);
        const auto outcome = client.sendObserved(chat(), stop.get_token());
        check(!outcome.result.success() && outcome.result.error()->code == "provider.cancelled" && !outcome.discardedResponse.has_value(),
            "an unusable answer is never captured as discardedResponse");
    }
    {   // the typed code survives the wrapper
        FakeHttp http;
        http.reply = [](const http::HttpRequest&) {
            return okResponse(R"json({"choices":[{"message":{"role":"assistant","content":"x"},"finish_reason":"stop"}]})json");
        };
        auto client = makeClient(http);
        const auto outcome = client.sendObserved(chat(), std::stop_token {});
        check(!outcome.result.success() && outcome.result.error()->code == "provider.usage_unavailable", "provider.usage_unavailable reaches the caller unchanged");
        const auto cached = [&] {
            auto request = chat();
            request.promptCache.mode = models::PromptCacheMode::EphemeralOneHour;
            return client.sendObserved(request, std::stop_token {});
        }();
        check(!cached.result.success() && cached.result.error()->code == "provider.prompt_cache_unsupported" && http.requests.size() == 1,
            "prompt caching is refused for the local kind before any further call");
    }
}

} // namespace

int main()
{
    try {
        requestBytesTests();
        keyAndTimeoutTests();
        parserTests();
        failureMappingTests();
        refusalAndCancellationTests();
        observedClientTests();
        std::cout << "checks=" << checks << " failures=" << failures << '\n';
        return failures == 0 ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "EXCEPTION: " << error.what() << '\n';
        return 3;
    } catch (...) {
        std::cerr << "UNKNOWN EXCEPTION\n";
        return 3;
    }
}
