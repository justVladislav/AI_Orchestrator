#pragma once

// L4-h C1 follow-up (design section 103.1): a temporary directory a test OWNS, with an observable cleanup.
//
//  - The leaf is created exclusively: std::filesystem::create_directory reports whether THIS call created it. A candidate that already
//    exists is never adopted and never touched; the next candidate name is tried (bounded), and if none is free the constructor throws.
//  - Creating the sub-directories is checked. A failure after the leaf was acquired releases only that leaf and throws (the error is
//    not masked).
//  - Cleanup deletes ONLY the acquired leaf, and only after a component-wise check that it is an absolute direct child of the agreed
//    temp parent whose name starts with the agreed prefix (no "..", not the parent, not a root, not a sibling or a deeper path). A path
//    that fails the check is refused (a fault), never deleted.
//  - Cleanup is noexcept and idempotent. A remove_all error, an exists() error or a leftover leaf is ONE fault in the sink, never thrown
//    (the destructor may run while an exception unwinds). The error of the removal is not erased by a later exists(). A second finish()
//    or the destructor after finish() adds nothing.
//  - finish() returns true only when the leaf is gone and nothing failed, so a test can state the result AFTER the objects that use the
//    directory (runtime, bridge) are destroyed. The destructor calls finish() for the exceptional paths.
// The seams (naming, create/remove/exists) exist only so a test can drive ONE artificial failure of the helper itself; production code
// never sees this header.

#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace ai::ui::test_support {

// Where fixture faults are counted. The shared sink lives for the whole process, so it outlives every directory object.
class FaultSink {
public:
    void report(const std::string& message)
    {
        messages_.push_back(message);
    }
    [[nodiscard]] std::size_t count() const noexcept { return messages_.size(); }
    [[nodiscard]] const std::vector<std::string>& messages() const noexcept { return messages_; }

    static FaultSink& shared()
    {
        static FaultSink sink;
        return sink;
    }

private:
    std::vector<std::string> messages_;
};

class OwnedTempDirectory {
public:
    struct Seams {
        std::function<void(const std::filesystem::path&, std::error_code&)> createDirectories;
        std::function<void(const std::filesystem::path&, std::error_code&)> removeAll;
        std::function<bool(const std::filesystem::path&, std::error_code&)> exists;
    };
    struct Options {
        // empty: std::filesystem::temp_directory_path()
        std::filesystem::path parent;
        std::vector<std::string> subdirectories {"state"};
        FaultSink* sink {nullptr};
        Seams seams;
        // empty: a random suffix
        std::function<std::string(int)> naming;
    };

    explicit OwnedTempDirectory(std::string prefix)
        : OwnedTempDirectory(std::move(prefix), Options {})
    {
    }

    OwnedTempDirectory(std::string prefix, Options options)
        : prefix_(std::move(prefix))
        , sink_(options.sink != nullptr ? options.sink : &FaultSink::shared())
        , seams_(std::move(options.seams))
    {
        if (prefix_.empty()) throw std::runtime_error("OwnedTempDirectory: an empty prefix");
        std::error_code ec;
        parent_ = options.parent.empty() ? std::filesystem::temp_directory_path(ec) : options.parent;
        if (ec) throw std::runtime_error("OwnedTempDirectory: no temp directory: " + ec.message());
        parent_ = std::filesystem::absolute(parent_, ec);
        if (ec || !parent_.is_absolute()) throw std::runtime_error("OwnedTempDirectory: the parent is not absolute");
        if (!std::filesystem::is_directory(parent_, ec)) throw std::runtime_error("OwnedTempDirectory: the parent is not a directory");

        constexpr int kAttempts = 32;
        for (int attempt = 0; attempt < kAttempts; ++attempt) {
            const std::string name = options.naming ? options.naming(attempt) : prefix_ + randomSuffix();
            const std::filesystem::path candidate = parent_ / name;
            if (!isOwnedChild(parent_, candidate, prefix_)) throw std::runtime_error("OwnedTempDirectory: a candidate name is not an owned child: " + name);
            std::error_code createError;
            const bool created = std::filesystem::create_directory(candidate, createError);
            if (createError) throw std::runtime_error("OwnedTempDirectory: cannot create the leaf: " + createError.message());
            if (!created) continue;   // somebody else's: never adopted, never touched
            leaf_ = candidate;
            acquired_ = true;
            break;
        }
        if (!acquired_) throw std::runtime_error("OwnedTempDirectory: no free candidate name");

        try {
            for (const std::string& relative : options.subdirectories) makeSubdirectory(relative);
        } catch (...) {
            // Only the leaf that was just acquired is released; the original error stays the error.
            static_cast<void>(finish());
            throw;
        }
    }

    ~OwnedTempDirectory() { static_cast<void>(finish()); }
    OwnedTempDirectory(const OwnedTempDirectory&) = delete;
    OwnedTempDirectory& operator=(const OwnedTempDirectory&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return leaf_; }
    [[nodiscard]] std::filesystem::path file(const std::string& relative) const { return leaf_ / relative; }
    [[nodiscard]] bool finished() const noexcept { return finished_; }

    // Creates (and checks) a sub-directory below the leaf; throws on any failure.
    void makeSubdirectory(const std::string& relative)
    {
        if (!acquired_ || finished_) throw std::runtime_error("OwnedTempDirectory: not owned any more");
        const std::filesystem::path target = leaf_ / relative;
        std::error_code ec;
        if (seams_.createDirectories) seams_.createDirectories(target, ec);
        else std::filesystem::create_directories(target, ec);
        if (ec) throw std::runtime_error("OwnedTempDirectory: cannot create " + relative + ": " + ec.message());
        std::error_code probe;
        if (!std::filesystem::is_directory(target, probe) || probe) throw std::runtime_error("OwnedTempDirectory: " + relative + " is not a directory");
    }

    // The ONLY place that deletes. Returns true when the leaf is gone and nothing failed. noexcept, idempotent.
    bool finish() noexcept
    {
        if (finished_) return clean_;
        finished_ = true;
        if (!acquired_) return clean_;
        try {
            std::string problem;
            if (!isOwnedChild(parent_, leaf_, prefix_)) {
                problem = "refused to delete a path that is not an owned direct child of the temp parent: " + leaf_.string();
            } else {
                std::error_code removeError;
                if (seams_.removeAll) seams_.removeAll(leaf_, removeError);
                else std::filesystem::remove_all(leaf_, removeError);
                std::error_code existsError;
                const bool still = seams_.exists ? seams_.exists(leaf_, existsError) : std::filesystem::exists(leaf_, existsError);
                if (removeError) problem += "remove_all failed: " + removeError.message() + "; ";
                if (existsError) problem += "exists failed: " + existsError.message() + "; ";
                else if (still) problem += "the leaf is still there; ";
                if (!problem.empty()) problem = "cleanup of " + leaf_.string() + ": " + problem;
            }
            if (!problem.empty()) {
                clean_ = false;
                sink_->report(problem);
            }
        } catch (...) {
            clean_ = false;
            try {
                sink_->report("cleanup of " + leaf_.string() + ": an exception escaped the cleanup");
            } catch (...) {
            }
        }
        return clean_;
    }

    // true only for an ABSOLUTE direct child of `parent` named prefix + something, with no ".." and no root/parent confusion. Component-wise.
    [[nodiscard]] static bool isOwnedChild(const std::filesystem::path& parent, const std::filesystem::path& leaf, const std::string& prefix)
    {
        if (prefix.empty() || parent.empty() || leaf.empty()) return false;
        if (!parent.is_absolute() || !leaf.is_absolute()) return false;
        for (const auto& part : parent) if (part == "..") return false;
        for (const auto& part : leaf) if (part == "..") return false;
        std::filesystem::path normalLeaf = leaf.lexically_normal();
        std::filesystem::path normalParent = parent.lexically_normal();
        if (!normalParent.has_filename()) normalParent = normalParent.parent_path();
        // a root (a drive or "/") is never an acceptable parent of something that is deleted recursively
        if (normalParent.empty() || normalParent == normalParent.root_path()) return false;
        if (!normalLeaf.has_filename()) return false;
        if (normalLeaf.parent_path() != normalParent) return false;
        const std::string name = normalLeaf.filename().string();
        return name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0;
    }

private:
    static std::string randomSuffix()
    {
        std::random_device device;
        std::mt19937_64 engine((static_cast<unsigned long long>(device()) << 32) ^ device());
        constexpr char digits[] = "0123456789abcdef";
        std::string value;
        for (int i = 0; i < 16; ++i) value.push_back(digits[engine() % 16]);
        return value;
    }

    std::string prefix_;
    FaultSink* sink_ {nullptr};
    Seams seams_;
    std::filesystem::path parent_;
    std::filesystem::path leaf_;
    bool acquired_ {false};
    bool finished_ {false};
    bool clean_ {true};
};

} // namespace ai::ui::test_support
