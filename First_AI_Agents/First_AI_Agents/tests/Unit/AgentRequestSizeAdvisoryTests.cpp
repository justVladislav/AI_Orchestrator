// D3-1: pure tests of the request-size advisory. Literal numbers only: no session, no HTTP, no Qt, no SQLite, no file, no thread.
// Exit codes: 0 all passed, 1 a check failed, 3 an exception escaped.

#include "ai/application/agents/AgentRequestSizeAdvisory.hpp"
#include "ai/application/conversations/ChatContextAssembler.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace ai::application;
using ai::providers::RequestSizeFacts;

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

constexpr std::uint64_t kMax = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint64_t kMax32 = std::numeric_limits<std::uint32_t>::max();

RequestSizeFacts fact(std::uint64_t bytes, std::uint64_t turn = 0) { return RequestSizeFacts {true, bytes, turn}; }

// A fact whose estimated INPUT is exactly 9 tokens (3 bytes: 8 + 1), so a total is chosen through the reserved output alone.
RequestSizeFacts nineTokenFact() { return fact(3); }

AgentRequestSizeState stateFor(std::uint64_t total, std::uint64_t window)
{
    return assessAgentRequestSize(nineTokenFact(), total - 9, window).state;
}

const char* nameOf(AgentRequestSizeState state)
{
    switch (state) {
    case AgentRequestSizeState::Unknown: return "Unknown";
    case AgentRequestSizeState::WindowUnknown: return "WindowUnknown";
    case AgentRequestSizeState::Within: return "Within";
    case AgentRequestSizeState::Near: return "Near";
    case AgentRequestSizeState::Exceeds: return "Exceeds";
    }
    return "?";
}

void expectState(std::uint64_t total, std::uint64_t window, AgentRequestSizeState expected, const std::string& what)
{
    const auto actual = stateFor(total, window);
    check(actual == expected, what + ": total " + std::to_string(total) + " / window " + std::to_string(window) + " expected " + nameOf(expected) + " got " + nameOf(actual));
}

void estimatorTests()
{
    check(std::string(kAgentRequestSizeEstimatorVersion) == "bytes3-v1", "the estimator version is named");
    check(estimateChatTokensForBytes(0) == 9 && estimateChatTokensForBytes(1) == 9 && estimateChatTokensForBytes(2) == 9
              && estimateChatTokensForBytes(3) == 9 && estimateChatTokensForBytes(4) == 10 && estimateChatTokensForBytes(6) == 10
              && estimateChatTokensForBytes(7) == 11,
        "the byte estimator keeps the framing, the minimum of one and the rounding up");
    bool same = true;
    for (std::size_t n = 0; n <= 3000; ++n) same = same && estimateChatTokensForBytes(n) == estimateChatTokens(std::string(n, 'x'));
    check(same, "estimateChatTokens(text) is the byte estimator of text.size() for 0..3000 bytes");
    check(estimateChatTokensForBytes(kMax) == 8 + kMax / 3 + (kMax % 3 != 0 ? 1 : 0) && estimateChatTokensForBytes(kMax) < kMax / 2,
        "the largest byte count gives about MAX/3 and does not overflow");
}

void stateTests()
{
    // unavailable fact and undeclared window are their own states
    check(assessAgentRequestSize(RequestSizeFacts {}, 512, 4096).state == AgentRequestSizeState::Unknown, "an unavailable fact is Unknown");
    check(assessAgentRequestSize(RequestSizeFacts {false, 99999, 4}, 512, 4096).state == AgentRequestSizeState::Unknown, "an unavailable fact is Unknown whatever its numbers say");
    check(assessAgentRequestSize(RequestSizeFacts {}, 512, 0).state == AgentRequestSizeState::Unknown, "an unavailable fact with window 0 is still Unknown");
    const auto windowUnknown = assessAgentRequestSize(fact(300), 512, 0);
    check(windowUnknown.state == AgentRequestSizeState::WindowUnknown && windowUnknown.inputEstimateTokens == 108 && windowUnknown.totalEstimateTokens == 620,
        "a fact with window 0 is WindowUnknown and keeps its numbers");
    check(describeAgentRequestSize(windowUnknown).empty(), "WindowUnknown has no line");
    check(describeAgentRequestSize(assessAgentRequestSize(RequestSizeFacts {}, 512, 4096)).empty(), "Unknown has no line");

    // window 100: the boundaries of Near (>= 80, equality with the window included) and Exceeds (strictly above)
    expectState(79, 100, AgentRequestSizeState::Within, "window100");
    expectState(80, 100, AgentRequestSizeState::Near, "window100");
    expectState(99, 100, AgentRequestSizeState::Near, "window100");
    expectState(100, 100, AgentRequestSizeState::Near, "window100 (equal to the window is Near)");
    expectState(101, 100, AgentRequestSizeState::Exceeds, "window100");
    check(describeAgentRequestSize(assessAgentRequestSize(nineTokenFact(), 79 - 9, 100)).empty(), "Within has no line, no reassurance");

    // the integer threshold window - window/5 for other windows (the smallest possible total is 9)
    for (const std::uint64_t window : {1ull, 4ull, 5ull}) expectState(9, window, AgentRequestSizeState::Exceeds, "tiny window " + std::to_string(window));
    expectState(9, 9, AgentRequestSizeState::Near, "window 9");
    expectState(9, 10, AgentRequestSizeState::Near, "window 10 (threshold 8)");
    expectState(9, 11, AgentRequestSizeState::Near, "window 11 (threshold 9)");
    expectState(9, 12, AgentRequestSizeState::Within, "window 12 (threshold 10)");
    expectState(10, 12, AgentRequestSizeState::Near, "window 12");
    expectState(12, 12, AgentRequestSizeState::Near, "window 12");
    expectState(13, 12, AgentRequestSizeState::Exceeds, "window 12");

    // the largest window: threshold = MAX - MAX/5, an exact total of MAX is not an overflow
    const std::uint64_t threshold = kMax - kMax / 5;
    expectState(9, kMax, AgentRequestSizeState::Within, "window MAX");
    expectState(threshold - 1, kMax, AgentRequestSizeState::Within, "window MAX just below the threshold");
    expectState(threshold, kMax, AgentRequestSizeState::Near, "window MAX at the threshold");
    expectState(kMax, kMax, AgentRequestSizeState::Near, "window MAX, total exactly MAX");
    const auto exactMax = assessAgentRequestSize(nineTokenFact(), kMax - 9, kMax);
    check(exactMax.totalEstimateTokens == kMax && !exactMax.totalOverflowed && exactMax.state == AgentRequestSizeState::Near, "a total of exactly MAX is not an overflow");
    const auto aboveWindow = assessAgentRequestSize(nineTokenFact(), kMax - 9, kMax - 1);
    check(aboveWindow.state == AgentRequestSizeState::Exceeds && !aboveWindow.totalOverflowed, "exactly MAX over a window of MAX-1 is Exceeds without an overflow");

    // arithmetic safety: the largest body bytes with the largest uint32 output does NOT overflow (about MAX/3 + 2^32)
    const auto bigBody = assessAgentRequestSize(fact(kMax), kMax32, kMax);
    check(!bigBody.totalOverflowed && bigBody.inputEstimateTokens == 8 + kMax / 3 && bigBody.totalEstimateTokens == 8 + kMax / 3 + kMax32
              && bigBody.state == AgentRequestSizeState::Within,
        "bytes MAX with output UINT32_MAX is not saturated and stays inside a window of MAX");
    // a synthetic output of MAX saturates (not a real POST): the sum is clamped, flagged, and Exceeds whatever the window
    const auto saturated = assessAgentRequestSize(fact(kMax), kMax, kMax);
    check(saturated.totalOverflowed && saturated.totalEstimateTokens == kMax && saturated.state == AgentRequestSizeState::Exceeds, "a real overflow saturates, is flagged and is Exceeds");
    const auto saturatedSmall = assessAgentRequestSize(fact(9), kMax, kMax);
    check(saturatedSmall.totalOverflowed && saturatedSmall.totalEstimateTokens == kMax && saturatedSmall.state == AgentRequestSizeState::Exceeds, "a small body with a synthetic output of MAX is clamped, flagged and Exceeds");
}

void textTests()
{
    const auto nearCase = assessAgentRequestSize(fact(300), 4096, 5000);
    check(nearCase.state == AgentRequestSizeState::Near && nearCase.inputEstimateTokens == 108 && nearCase.totalEstimateTokens == 4204, "the Near fixture");
    check(describeAgentRequestSize(nearCase)
              == "Estimated request size is near the configured context window: input ~108 tokens + reserved output 4096 = 4204 of 5000 "
                 "(bytes/3 estimate, not measured; the server window may differ). Not blocked.",
        "the literal Near line: " + describeAgentRequestSize(nearCase));
    const auto exceeds = assessAgentRequestSize(fact(300), 4096, 4000);
    check(describeAgentRequestSize(exceeds)
              == "Estimated request size exceeds the configured context window: input ~108 tokens + reserved output 4096 = 4204 of 4000 "
                 "(bytes/3 estimate, not measured; the server window may differ). Not blocked.",
        "the literal Exceeds line: " + describeAgentRequestSize(exceeds));

    // length at the largest numbers, with and without the overflow wording, and with the Executor's attempt prefix
    const auto worstExceeds = assessAgentRequestSize(fact(kMax), kMax, kMax);
    const auto worstNear = assessAgentRequestSize(nineTokenFact(), kMax - 9, kMax);
    const auto big = describeAgentRequestSize(worstExceeds);
    const auto bigNear = describeAgentRequestSize(worstNear);
    check(!big.empty() && big.size() <= 280 && !bigNear.empty() && bigNear.size() <= 280,
        "the longest lines stay within 280 bytes, got " + std::to_string(big.size()) + " and " + std::to_string(bigNear.size()));
    check(("repair attempt 99: " + big).size() <= 320 && ("repair attempt 99: " + bigNear).size() <= 320, "...and with the Executor prefix within 320 bytes");
    check(big.find("at least ") != std::string::npos && big.find("not measured") != std::string::npos && big.find("Not blocked") != std::string::npos
              && big.find("server window may differ") != std::string::npos && big.find("configured") != std::string::npos,
        "the overflow line says at least, not measured, configured, may differ and not blocked");
    // the words that must never appear: a promise, a measured count or an upper bound
    check(big.find("measured token") == std::string::npos && big.find("fits") == std::string::npos && big.find("guarantee") == std::string::npos, "no promise wording");
}

void advisorTests()
{
    const auto lines = [](AgentRequestSizeAdvisor& advisor, const std::vector<std::pair<RequestSizeFacts, std::uint64_t>>& turns, std::uint64_t window) {
        std::vector<std::string> out;
        for (const auto& turn : turns) {
            if (const auto line = advisor.observe(turn.first, turn.second, window)) out.push_back(*line);
        }
        return out;
    };
    // window 100, nine-token input: totals chosen through the output
    const auto within = std::make_pair(nineTokenFact(), std::uint64_t {60});    // total 69
    const auto near1 = std::make_pair(nineTokenFact(), std::uint64_t {75});     // total 84
    const auto exceeds1 = std::make_pair(nineTokenFact(), std::uint64_t {110});  // total 119
    const auto missing = std::make_pair(RequestSizeFacts {}, std::uint64_t {75});

    {   // Near -> Within -> Near -> Exceeds -> Near: exactly two lines, only on a rise
        AgentRequestSizeAdvisor advisor;
        const auto out = lines(advisor, {near1, within, near1, exceeds1, near1}, 100);
        check(out.size() == 2, "Near, Within, Near, Exceeds, Near gives 2 lines, got " + std::to_string(out.size()));
        check(out.size() == 2 && out[0].find("is near the configured") != std::string::npos && out[1].find("exceeds the configured") != std::string::npos, "...the first says near, the second exceeds");
    }
    {   // Exceeds first: one line, nothing after (Near or Exceeds again, and a smaller request, add nothing)
        AgentRequestSizeAdvisor advisor;
        const auto out = lines(advisor, {exceeds1, near1, within, exceeds1, near1}, 100);
        check(out.size() == 1 && out[0].find("exceeds the configured") != std::string::npos, "Exceeds first gives 1 line");
    }
    {   // a missing fact is neither a line nor a reset
        AgentRequestSizeAdvisor advisor;
        const auto out = lines(advisor, {near1, missing, near1, missing, exceeds1}, 100);
        check(out.size() == 2, "a missing fact in between neither adds nor resets: 2 lines, got " + std::to_string(out.size()));
    }
    {   // never a line for Within, Unknown or an undeclared window
        AgentRequestSizeAdvisor advisor;
        check(lines(advisor, {within, missing, within}, 100).empty(), "Within and Unknown give no line");
        check(lines(advisor, {exceeds1, near1}, 0).empty(), "a window of 0 gives no line");
    }
    {   // a fresh session has its own accumulator
        AgentRequestSizeAdvisor first;
        AgentRequestSizeAdvisor second;
        check(lines(first, {exceeds1}, 100).size() == 1 && lines(second, {near1}, 100).size() == 1 && lines(second, {near1}, 100).empty(), "a new accumulator is independent of the old one");
    }
}

} // namespace

int main()
{
    try {
        estimatorTests();
        stateTests();
        textTests();
        advisorTests();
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
