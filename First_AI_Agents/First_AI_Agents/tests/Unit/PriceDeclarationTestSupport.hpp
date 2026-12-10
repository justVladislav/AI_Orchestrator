#pragma once

// L2-1 test support (test-only, header-only, shared by PriceDeclaration_tests and SqlitePriceDeclaration_tests): ONE owner of a temporary
// leaf directory and of the report of a failed cleanup. Nothing here belongs to the product.
//
// Ownership rules:
//   - a leaf is captured by ONE atomic std::filesystem::create_directory whose result is checked: a candidate that already existed is never
//     accepted, never changed and never removed (another candidate is tried, a bounded number of times, then the constructor throws);
//   - only a leaf that THIS object created is ever released, and only after a guard over its components (absolute, direct child of the
//     expected absolute parent, feature prefix, not the parent itself, not a symlink/junction);
//   - setup that throws after the capture releases the leaf and lets the original exception go on;
//   - release()/the destructor are noexcept and idempotent; remove_all and exists have SEPARATE error codes; every failure is ONE fault in a
//     non-throwing sink (the process exit code of both executables then becomes non-zero) and is never swallowed or turned into terminate.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace price_declaration_test {

namespace fs = std::filesystem;

// Counts faults and keeps their text; report() never throws.
class FaultSink {
public:
    void report(const std::string& message) noexcept
    {
        count_.fetch_add(1);
        try {
            std::lock_guard lock(mutex_);
            messages_.push_back(message);
        } catch (...) {
        }
        try {
            std::cerr << "TEST-LEAF FAULT: " << message << '\n';
        } catch (...) {
        }
    }
    [[nodiscard]] int count() const noexcept { return count_.load(); }
    [[nodiscard]] std::vector<std::string> messages() const
    {
        std::lock_guard lock(mutex_);
        return messages_;
    }

private:
    std::atomic<int> count_ {0};
    mutable std::mutex mutex_;
    std::vector<std::string> messages_;
};

// The sink of every leaf that does not name another one. A non-zero count at the end of main makes the executable fail.
inline FaultSink& defaultFaults()
{
    static FaultSink sink;
    return sink;
}

// Test-only injection points (all optional); a control test of the helper itself uses them with a LOCAL sink.
struct LeafHooks {
    std::function<std::string(unsigned attempt)> candidateName;     // nullptr: a generated unique name
    std::function<void()> afterCapture;                              // runs right after the capture; may throw
    std::function<std::error_code(const fs::path&)> removeFault;     // a non-empty code = "remove_all failed" (nothing is removed)
    std::function<std::error_code(const fs::path&)> existsFault;     // a non-empty code = "exists failed"
};

struct LeafOptions {
    std::string prefix;                          // the feature prefix of the leaf name, required
    fs::path parent;                             // empty = std::filesystem::temp_directory_path()
    std::vector<std::string> subdirectories;     // direct children created inside the leaf (checked)
    FaultSink* sink {nullptr};                   // nullptr = defaultFaults()
    LeafHooks hooks;
};

class OwnedTempLeaf {
public:
    static constexpr unsigned kMaxAttempts = 8;

    explicit OwnedTempLeaf(LeafOptions options)
        : prefix_(std::move(options.prefix)), sink_(options.sink != nullptr ? options.sink : &defaultFaults()), hooks_(std::move(options.hooks))
    {
        if (prefix_.empty()) throw std::runtime_error("a test leaf needs a feature prefix");
        std::error_code ec;
        parent_ = options.parent.empty() ? fs::temp_directory_path(ec) : options.parent;
        if (ec) throw std::runtime_error("no temporary directory: " + ec.message());
        parent_ = fs::absolute(parent_, ec);
        if (ec) throw std::runtime_error("the temporary parent has no absolute form: " + ec.message());
        parent_ = parent_.lexically_normal();

        for (unsigned attempt = 0; attempt < kMaxAttempts && !captured_; ++attempt) {
            const std::string name = hooks_.candidateName ? hooks_.candidateName(attempt) : generatedName(attempt);
            const fs::path candidate = parent_ / name;
            std::string why;
            if (!mayRemove(candidate, parent_, prefix_, why)) throw std::runtime_error("the candidate name is not acceptable: " + why);
            std::error_code createError;
            const bool created = fs::create_directory(candidate, createError);
            if (createError) throw std::runtime_error("could not create the temporary leaf " + candidate.string() + ": " + createError.message());
            if (created) {
                root_ = candidate;
                captured_ = true;   // from here on this object owns exactly this directory
            }
            // not created = the name was already taken: it is somebody else's and stays exactly as it is
        }
        if (!captured_) throw std::runtime_error("no free temporary leaf name in " + std::to_string(kMaxAttempts) + " attempts under " + parent_.string());

        try {
            if (hooks_.afterCapture) hooks_.afterCapture();
            for (const std::string& child : options.subdirectories) {
                std::error_code childError;
                fs::create_directory(root_ / child, childError);
                if (childError) throw std::runtime_error("could not create " + child + " in the leaf: " + childError.message());
                if (!fs::is_directory(root_ / child, childError) || childError) throw std::runtime_error("the sub-directory is not there: " + child);
            }
        } catch (...) {
            release();   // frees ONLY the leaf captured above; a failure of that is a fault in the sink
            throw;       // the original exception goes on
        }
    }

    ~OwnedTempLeaf() { release(); }
    OwnedTempLeaf(const OwnedTempLeaf&) = delete;
    OwnedTempLeaf& operator=(const OwnedTempLeaf&) = delete;

    [[nodiscard]] const fs::path& path() const noexcept { return root_; }
    [[nodiscard]] bool owns() const noexcept { return captured_; }

    // Idempotent. Every failure is ONE fault; nothing is thrown.
    void release() noexcept
    {
        if (!captured_) return;
        captured_ = false;   // one attempt only: a repeated release or the destructor can never add a second fault
        try {
            std::string why;
            if (!mayRemove(root_, parent_, prefix_, why)) {
                sink_->report("refused to remove " + root_.string() + ": " + why);
                return;
            }
            // An injected fault replaces the real call (nothing is removed / nothing is asked); an empty injected code runs the real one.
            std::error_code removeError = hooks_.removeFault ? hooks_.removeFault(root_) : std::error_code {};
            if (!removeError) fs::remove_all(root_, removeError);
            if (removeError) {
                sink_->report("could not remove " + root_.string() + ": " + removeError.message());
                return;
            }
            std::error_code existsError = hooks_.existsFault ? hooks_.existsFault(root_) : std::error_code {};
            bool stillThere = false;
            if (!existsError) {
                // "Not found" is the ANSWER we want (some standard libraries also report it through the error code), not a failure.
                const fs::file_status status = fs::symlink_status(root_, existsError);
                if (existsError == std::errc::no_such_file_or_directory || status.type() == fs::file_type::not_found) {
                    existsError.clear();
                } else if (!existsError) {
                    stillThere = fs::exists(status);
                }
            }
            if (existsError) {
                sink_->report("could not check that " + root_.string() + " is gone: " + existsError.message());
            } else if (stillThere) {
                sink_->report(root_.string() + " still exists after remove_all");
            }
        } catch (const std::exception& error) {
            sink_->report(std::string("cleanup of ") + root_.string() + " threw: " + error.what());
        } catch (...) {
            sink_->report("cleanup of " + root_.string() + " threw");
        }
    }

    // The guard in front of every removal (also used for the candidate name). Pure over the components, plus one look at the leaf itself:
    // false for an empty, relative, parent-equal, foreign (not a direct child of `parent`), wrongly prefixed or symlink/junction path.
    [[nodiscard]] static bool mayRemove(const fs::path& leaf, const fs::path& parent, const std::string& prefix, std::string& why) noexcept
    {
        try {
            if (leaf.empty() || parent.empty() || prefix.empty()) { why = "empty path or prefix"; return false; }
            if (!leaf.is_absolute() || !parent.is_absolute()) { why = "a relative path"; return false; }
            fs::path normalLeaf = leaf.lexically_normal();
            if (!normalLeaf.has_filename()) normalLeaf = normalLeaf.parent_path();
            fs::path normalParent = parent.lexically_normal();
            if (!normalParent.has_filename()) normalParent = normalParent.parent_path();
            if (normalLeaf == normalParent) { why = "the leaf is the parent itself"; return false; }
            if (normalLeaf.parent_path() != normalParent) { why = "not a direct child of the expected parent"; return false; }
            if (normalLeaf.parent_path() == normalLeaf) { why = "a filesystem root"; return false; }
            const std::string name = normalLeaf.filename().string();
            if (name == "." || name == ".." || name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0) {
                why = "the name does not carry the feature prefix";
                return false;
            }
            std::error_code ec;
            const fs::file_status status = fs::symlink_status(normalLeaf, ec);
            if (!ec && (status.type() == fs::file_type::symlink
#ifdef _WIN32
                    || status.type() == fs::file_type::junction
#endif
                    )) {
                why = "a symlink or junction";
                return false;
            }
            return true;
        } catch (...) {
            why = "the path could not be examined";
            return false;
        }
    }

private:
    [[nodiscard]] std::string generatedName(unsigned attempt) const
    {
        static std::atomic<unsigned> counter {0};
#ifdef _WIN32
        const long long pid = _getpid();
#else
        const long long pid = getpid();
#endif
        return prefix_ + std::to_string(pid) + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-"
            + std::to_string(counter.fetch_add(1)) + (attempt == 0 ? std::string {} : "-r" + std::to_string(attempt));
    }

    std::string prefix_;
    FaultSink* sink_;
    LeafHooks hooks_;
    fs::path parent_;
    fs::path root_;
    bool captured_ {false};
};

} // namespace price_declaration_test
