#pragma once
// Error types and small filesystem / formatting helpers shared by all modules.

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace snapstore {

namespace fs = std::filesystem;

struct IoError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
/// A problem reading the *source* tree (non-fatal for a backup: the file is skipped with a warning).
struct SourceError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
/// Stored data does not match its hash / is missing.
struct CorruptionError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct Interrupted : std::runtime_error {
    Interrupted() : std::runtime_error("interrupted") {}
};

/// Set from a signal handler (SIGINT/SIGTERM); polled by long-running work.
inline std::atomic<bool> g_interrupt_flag{false};
static_assert(std::atomic<bool>::is_always_lock_free, "signal handler needs a lock-free atomic");
[[nodiscard]] inline bool interrupted() noexcept { return g_interrupt_flag.load(std::memory_order_relaxed); }

[[nodiscard]] std::uint64_t unix_time_ns();
[[nodiscard]] std::string human_bytes(std::uint64_t bytes);

[[nodiscard]] std::vector<std::uint8_t> read_file(const fs::path& path);

/// Writes `data` to a uniquely named temp file inside `tmp_dir`, then renames it onto
/// `final_path` (atomic on POSIX when both are on the same filesystem).
void write_file_atomic(const fs::path& tmp_dir, const fs::path& final_path, std::span<const std::uint8_t> data);

[[nodiscard]] std::int64_t file_time_to_unix_ns(fs::file_time_type t);
[[nodiscard]] fs::file_time_type unix_ns_to_file_time(std::int64_t ns);

}  // namespace snapstore
