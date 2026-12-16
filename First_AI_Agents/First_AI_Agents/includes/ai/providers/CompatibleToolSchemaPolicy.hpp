#pragma once

// L4-d: the explicit choice, made when a local / openai_compatible session or factory is CREATED, of WHICH guarantee the caller accepts for
// tool input schemas. No JSON, no Qt, no IO. The value is held by value for the lifetime of the object that received it: there is no setter,
// no global, no environment switch and no automatic detection, and a session never changes it after a refusal or an HTTP failure.
//
//   PreserveStrictRequirements (default of every pre-existing constructor)
//       A tool whose AgentToolDefinition::strictInputSchema is true needs PROVIDER-ENFORCED schema conformance. A local server does not
//       confirm that, so such a tool is refused before any request (agent_session.strict_schema_unsupported). Nothing is validated by the
//       application here; non-strict tools are sent as they always were.
//
//   ValidateInApplication
//       The caller explicitly accepts a DIFFERENT guarantee for the SAME unchanged definitions (strict ones included): the exact schema is
//       sent as ordinary function parameters (never marked provider-strict, never trimmed), and the application checks EVERY returned tool
//       call's exact argument text against the schema of its tool (ai::providers::validateToolArguments) before any call is handed to an
//       executor. This does NOT promise that the server only generates valid values - an invalid answer is refused as a whole, never
//       repaired, never retried with a weaker schema. It is not a fallback after an error and not implied by "local".

namespace ai::providers {

enum class CompatibleToolSchemaPolicy {
    PreserveStrictRequirements,
    ValidateInApplication
};

// False for any value that is not one of the two named guarantees (for example an out-of-range cast): never read as an opt-in.
[[nodiscard]] constexpr bool isKnownCompatibleToolSchemaPolicy(CompatibleToolSchemaPolicy policy) noexcept
{
    return policy == CompatibleToolSchemaPolicy::PreserveStrictRequirements || policy == CompatibleToolSchemaPolicy::ValidateInApplication;
}

} // namespace ai::providers
