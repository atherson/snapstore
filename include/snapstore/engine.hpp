#pragma once
// High-level operations: parallel backup of a directory tree and exact restore of a snapshot.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "snapstore/repository.hpp"

namespace snapstore {

struct BackupOptions {
    unsigned threads = 0;  // 0 = hardware concurrency
};

struct BackupResult {
    std::string snapshot_id;
    std::uint64_t files = 0;
    std::uint64_t directories = 0;
    std::uint64_t symlinks = 0;
    std::uint64_t logical_bytes = 0;  // bytes read from the source
    std::uint64_t chunks_total = 0;
    std::uint64_t chunks_new = 0;     // chunks that were not already in the repository
    std::uint64_t bytes_new = 0;      // bytes added to the object store
    double seconds = 0.0;
    std::vector<std::string> warnings;  // unreadable files etc.; the snapshot omits those entries
};

struct RestoreOptions {
    unsigned threads = 0;
};

struct RestoreResult {
    std::string snapshot_id;
    std::uint64_t files = 0;
    std::uint64_t directories = 0;
    std::uint64_t symlinks = 0;
    std::uint64_t bytes = 0;
    double seconds = 0.0;
};

/// Chunks, hashes and stores every regular file under `source` (files are processed in
/// parallel), then writes a snapshot manifest. The manifest is written last, so an interrupted
/// or failed backup never produces a snapshot that references missing chunks.
BackupResult backup(Repository& repo, const fs::path& source, const BackupOptions& opts = {});

/// Recreates the snapshot under `target`, which must not exist or must be an empty directory.
/// Every chunk is re-hashed while reading, so silent corruption is detected, not restored.
RestoreResult restore(const Repository& repo, std::string_view snapshot, const fs::path& target,
                      const RestoreOptions& opts = {});

}  // namespace snapstore
