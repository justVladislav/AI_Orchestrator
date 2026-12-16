#include "ai/application/providers/ProviderConfigGate.hpp"

#include <atomic>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

namespace ai::application {

namespace provider_gate {

// The whole state of one provider: a single atomic word (see the header for the encoding). The entry lives behind a
// unique_ptr in the registry, so its address is stable for the lifetime of the gate.
struct GateEntry {
    std::atomic<std::uint64_t> word {0};
};

} // namespace provider_gate

struct ProviderConfigGate::Impl {
    mutable std::mutex mutex;   // guards only the map structure: lookup/creation, never a scope's lifetime
    std::unordered_map<ProviderId, std::unique_ptr<provider_gate::GateEntry>> entries;
};

ProviderConfigGate::ProviderConfigGate()
    : impl_(std::make_unique<Impl>())
{
}

ProviderConfigGate::~ProviderConfigGate() = default;

GateState ProviderConfigGate::read(const ProviderId& id) const
{
    const provider_gate::GateEntry* entry = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto found = impl_->entries.find(id);
        if (found != impl_->entries.end()) {
            entry = found->second.get();
        }
    }
    // A never-seen provider is in the initial state; an entry, once created, is never removed, so no epoch is ever reused.
    if (entry == nullptr) {
        return GateState {};
    }
    return provider_gate::unpack(entry->word.load());
}

provider_gate::GateEntry* ProviderConfigGate::entryFor(const ProviderId& id)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    auto found = impl_->entries.find(id);
    if (found == impl_->entries.end()) {
        // Allocate first, insert second: if either throws, no entry was added.
        auto created = std::make_unique<provider_gate::GateEntry>();
        found = impl_->entries.emplace(id, std::move(created)).first;
    }
    return found->second.get();
}

MutationScope::MutationScope(ProviderConfigGate& gate, const ProviderId& id)
    : entry_(nullptr)
{
    provider_gate::GateEntry* entry = gate.entryFor(id);   // may throw; nothing is open yet

    std::uint64_t current = entry->word.load();
    for (;;) {
        const std::optional<std::uint64_t> next = provider_gate::wordAfterOpen(current);
        if (!next.has_value()) {
            // Refused without changing anything: the destructor will not run for a constructor that throws.
            throw std::overflow_error("ProviderConfigGate: mutation or epoch range exhausted");
        }
        if (entry->word.compare_exchange_weak(current, *next)) {
            break;   // opened: (epoch+1, mutating+1) in one transition
        }
        // `current` now holds the freshly observed word; retry with it.
    }
    entry_ = entry;
}

MutationScope::~MutationScope() noexcept
{
    std::uint64_t current = entry_->word.load();
    for (;;) {
        const std::optional<std::uint64_t> next = provider_gate::wordAfterClose(current);
        if (!next.has_value()) {
            // Cannot happen through this class (every scope is opened exactly once and closed exactly once): a counter
            // that is already zero or an exhausted epoch means corrupted memory. Do not continue with a broken gate.
            std::terminate();
        }
        if (entry_->word.compare_exchange_weak(current, *next)) {
            return;   // closed: (epoch+1, mutating-1) in one transition
        }
    }
}

} // namespace ai::application
