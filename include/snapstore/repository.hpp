#pragma once
// On-disk repository: a Git-style sharded content-addressable chunk store plus snapshot manifests.
//
//   <repo>/snapstore.repo          magic + version + chunker parameters
//   <repo>/objects/ab/cdef...      chunk bytes, named by the SHA-256 of their content
//   <repo>/snapshots/<id>.snap     serialized manifests (<id> = manifest SHA-256)
//   <repo>/tmp/                    staging area for atomic writes

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "snapstore/fastcdc.hpp"
#include "snapstore/manifest.hpp"
#include "snapstore/sha256.hpp"
#include "snapstore/util.hpp"

namespace snapstore {

struct SnapshotInfo {
    std::string id;
    std::uint64_t created_ns = 0;
    std::uint64_t entry_count = 0;
    std::uint64_t file_count = 0;
    std::uint64_t logical_size = 0;
};

struct RepoStats {
    std::uint64_t snapshot_count = 0;
    std::uint64_t file_refs = 0;      // files summed over all snapshots
    std::uint64_t chunk_refs = 0;     // chunk references summed over all snapshots
    std::uint64_t logical_size = 0;   // bytes that full, non-deduplicated copies of every snapshot would need
    std::uint64_t unique_chunks = 0;  // objects on disk
    std::uint64_t chunk_bytes = 0;    // bytes of the object store
    std::uint64_t manifest_bytes = 0; // bytes of all snapshot manifests

    [[nodiscard]] std::uint64_t physical_size() const noexcept { return chunk_bytes + manifest_bytes; }
    [[nodiscard]] double dedup_ratio() const noexcept {
        return physical_size() == 0 ? 0.0 : static_cast<double>(logical_size) / static_cast<double>(physical_size());
    }
};

struct VerifyReport {
    std::uint64_t chunks_checked = 0;
    std::uint64_t snapshots_checked = 0;
    std::uint64_t orphan_chunks = 0;  // unreferenced (e.g. left by an interrupted backup); harmless
    std::vector<std::string> problems;
    [[nodiscard]] bool ok() const noexcept { return problems.empty(); }
};

class Repository {
public:
    /// Creates a new repository. `root` must not exist or must be an empty directory.
    static Repository init(const fs::path& root, const ChunkerConfig& cfg);
    static Repository open(const fs::path& root);

    Repository(const Repository&) = delete;
    Repository& operator=(const Repository&) = delete;

    [[nodiscard]] const fs::path& root() const noexcept { return root_; }
    [[nodiscard]] const ChunkerConfig& chunker_config() const noexcept { return cfg_; }

    // --- chunk store (thread-safe) ---------------------------------------------------------
    /// Stores a chunk if it is not already present. Returns true if this call stored it.
    /// Safe to call concurrently; each distinct chunk is written exactly once.
    bool put_chunk(const Digest& hash, std::span<const std::uint8_t> data);
    [[nodiscard]] bool has_chunk(const Digest& hash) const;
    /// Reads a chunk and verifies its SHA-256. Throws CorruptionError on a missing/damaged chunk.
    [[nodiscard]] std::vector<std::uint8_t> read_chunk(const Digest& hash) const;

    // --- snapshots ---------------------------------------------------------------------------
    /// Persists a manifest and returns its snapshot ID (64 hex chars).
    std::string save_snapshot(const Manifest& manifest);
    /// Accepts a full ID, a unique prefix of >= 4 hex chars, or "latest".
    [[nodiscard]] std::string resolve_snapshot_id(std::string_view spec) const;
    [[nodiscard]] Manifest load_snapshot(std::string_view spec) const;
    [[nodiscard]] std::vector<SnapshotInfo> list_snapshots() const;  // oldest first

    [[nodiscard]] RepoStats stats() const;
    [[nodiscard]] VerifyReport verify() const;

private:
    Repository(fs::path root, const ChunkerConfig& cfg);

    [[nodiscard]] fs::path object_path(const Digest& d) const;
    [[nodiscard]] fs::path snapshot_path(const std::string& id) const;

    fs::path root_;
    ChunkerConfig cfg_;
    mutable std::mutex index_mutex_;
    std::unordered_set<Digest, DigestHasher> index_;  // every chunk known to exist (or being written)
};

}  // namespace snapstore
