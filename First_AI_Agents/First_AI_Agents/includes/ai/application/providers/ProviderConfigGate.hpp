#pragma once

// L1-3a: ProviderConfigGate - the change-detection primitive of design section 3.5 (rule M).
//
// Per provider id the gate keeps ONE atomic 64-bit word that encodes the pair (epoch, mutating):
//   * mutating - how many mutation scopes are open right now (a counter, not a flag);
//   * epoch    - bumped by every scope on opening AND on closing, so any scope, even one that changed nothing,
//                makes a previously read state differ.
// A reader takes both parts from a single atomic load (GateState). Comparing two GateStates compares both parts.
//
// This is a DETECTOR, not a lock and not a transaction: scopes of the same or of different providers run concurrently,
// nothing here blocks I/O, and it does not make any repository or credential store thread safe. Callers (the later
// rules C/A/P of section 3.5) decide what to do with a changed or busy state. Nothing here reads the catalog, loads a
// credential or admits a network request. It is not wired into any service yet.
//
// ---- encoding and range (decided before the implementation, no silent wrap anywhere) ----------------------------------
//   word = (epoch << 16) | mutating          epoch: 48 bits (max 2^48-1),  mutating: 16 bits (max 65 535)
// Transitions are compare-and-swap loops (not fetch_add) so that a refused transition changes nothing:
//   open  (epoch+1, mutating+1) is refused (std::overflow_error from the MutationScope constructor, state unchanged)
//         when mutating is already 65 535, or when epoch + mutating + 2 would exceed 2^48-1;
//   close (epoch+1, mutating-1) can therefore never overflow: the invariant  epoch + mutating <= 2^48-1  holds in every
//         reachable state (open adds 2 and checks it, close keeps the sum), so the epoch headroom for every pending close
//         is reserved when its scope opens. A close with mutating == 0 cannot happen through MutationScope; it would mean
//         memory corruption, and the noexcept destructor terminates rather than continue with a corrupt counter.
// The mutating counter never carries into the epoch, the epoch never wraps and never repeats, and nothing underflows.
// 2^48 epoch steps are not reachable in practice (a provider would need ~1.4e14 completed mutations); if it ever happened
// that provider's configuration could no longer be mutated until restart - a deliberate fail-closed state.
//
// ---- memory ordering ------------------------------------------------------------------------------------------------
// Every access is sequentially consistent (the default). A MutationScope's opening RMW is therefore ordered before the
// side effects its owner performs afterwards, and its closing RMW after them; a reader's load is ordered against both in
// the one total order. The 'secret read after the scope opened is followed by a gate read that sees the scope' argument of
// section 3.5 additionally relies on the credential store ordering its own write before a later read of it; the gate
// provides only the ordered words.
//
// ---- lifetime -------------------------------------------------------------------------------------------------------
// A gate must outlive every MutationScope created from it. Entries are never removed while the gate exists, and an entry
// never moves (rehashing the registry does not invalidate the handle a scope holds), so a scope's destructor does no map
// lookup, no locking and no allocation.

#include "ai/application/catalog/ProviderCatalogTypes.hpp"

#include <cstdint>
#include <memory>
#include <optional>

namespace ai::application {

/// One atomic snapshot of a provider's gate word. Equality compares both parts.
struct GateState {
    std::uint64_t epoch {0};
    std::uint32_t mutating {0};

    [[nodiscard]] bool operator==(const GateState&) const noexcept = default;
};

/// Pure arithmetic of the gate word (exposed so the range rules can be tested without opening billions of scopes).
namespace provider_gate {

inline constexpr unsigned kMutatingBits = 16;
inline constexpr std::uint64_t kMutatingMax = (std::uint64_t {1} << kMutatingBits) - 1;          // 65 535
inline constexpr std::uint64_t kEpochMax = (std::uint64_t {1} << (64 - kMutatingBits)) - 1;       // 2^48 - 1

/// Precondition: state.epoch <= kEpochMax and state.mutating <= kMutatingMax.
[[nodiscard]] constexpr std::uint64_t pack(const GateState& state) noexcept
{
    return (state.epoch << kMutatingBits) | state.mutating;
}

[[nodiscard]] constexpr GateState unpack(std::uint64_t word) noexcept
{
    return GateState {word >> kMutatingBits, static_cast<std::uint32_t>(word & kMutatingMax)};
}

/// The word after opening a scope, or nothing when the transition is refused (see the range rules above).
[[nodiscard]] constexpr std::optional<std::uint64_t> wordAfterOpen(std::uint64_t word) noexcept
{
    const GateState state = unpack(word);
    if (state.mutating >= kMutatingMax) return std::nullopt;
    if (state.epoch + state.mutating + 2 > kEpochMax) return std::nullopt;
    return pack(GateState {state.epoch + 1, state.mutating + 1});
}

/// The word after closing a scope, or nothing when no scope is open (an impossible state through MutationScope).
[[nodiscard]] constexpr std::optional<std::uint64_t> wordAfterClose(std::uint64_t word) noexcept
{
    const GateState state = unpack(word);
    if (state.mutating == 0) return std::nullopt;
    if (state.epoch >= kEpochMax) return std::nullopt;   // unreachable while the invariant holds; never wraps if it did
    return pack(GateState {state.epoch + 1, state.mutating - 1});
}

struct GateEntry;   // one atomic word; defined in the .cpp, never moves once created

} // namespace provider_gate

class MutationScope;

class ProviderConfigGate {
public:
    ProviderConfigGate();
    ~ProviderConfigGate();

    ProviderConfigGate(const ProviderConfigGate&) = delete;
    ProviderConfigGate& operator=(const ProviderConfigGate&) = delete;
    ProviderConfigGate(ProviderConfigGate&&) = delete;
    ProviderConfigGate& operator=(ProviderConfigGate&&) = delete;

    /// The current (epoch, mutating) of `id` from one atomic load. A provider the gate has never seen is {0, 0}.
    /// Reading never changes the epoch and never opens a mutation. The registry lock is held only for the lookup.
    [[nodiscard]] GateState read(const ProviderId& id) const;

private:
    friend class MutationScope;

    /// Finds or creates the stable entry of `id` (short lock). May throw std::bad_alloc; then nothing changed.
    [[nodiscard]] provider_gate::GateEntry* entryFor(const ProviderId& id);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// RAII mutation area. The constructor opens it - one atomic transition (epoch+1, mutating+1) - BEFORE returning, so it
/// is meant to be created before the first side effect of a mutation. The destructor closes it on every path (success,
/// early return, exception, rollback) with one atomic transition (epoch+1, mutating-1); it is noexcept and does no
/// allocation, lookup or locking. Scopes of one id nest and overlap independently: closing an inner scope does not make
/// an outer period idle. Not copyable and not movable (no double close is possible). The gate must outlive the scope.
///
/// Throws std::bad_alloc if the registry entry cannot be created and std::overflow_error if the id's range is exhausted
/// (see the range rules); in both cases no scope is open and the gate state is unchanged.
class MutationScope {
public:
    MutationScope(ProviderConfigGate& gate, const ProviderId& id);
    ~MutationScope() noexcept;

    MutationScope(const MutationScope&) = delete;
    MutationScope& operator=(const MutationScope&) = delete;
    MutationScope(MutationScope&&) = delete;
    MutationScope& operator=(MutationScope&&) = delete;

private:
    provider_gate::GateEntry* entry_;
};

} // namespace ai::application
