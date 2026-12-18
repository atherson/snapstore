#pragma once
// Snapshot manifest: a compact, deterministic binary description of a directory tree.
// See README.md ("Manifest binary format") for the byte-level layout.

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "snapstore/bytes.hpp"
#include "snapstore/fastcdc.hpp"
#include "snapstore/sha256.hpp"

namespace snapstore {

inline constexpr std::array<std::uint8_t, 8> kManifestMagic{'S', 'N', 'A', 'P', 'M', 'N', 'F', 'T'};
inline constexpr std::uint16_t kManifestVersion = 1;

enum class EntryType : std::uint8_t { File = 0, Directory = 1, Symlink = 2 };

struct ChunkRef {
    Digest hash{};
    std::uint32_t length = 0;
    bool operator==(const ChunkRef&) const = default;
};

struct Entry {
    EntryType type = EntryType::File;
    std::string path;            // relative, '/'-separated, never absolute, no "." / ".." components
    std::uint32_t mode = 0;      // permission bits (0777 mask)
    std::int64_t mtime_ns = 0;   // nanoseconds since the Unix epoch (0 for symlinks)
    std::uint64_t size = 0;      // files: total byte length
    std::vector<ChunkRef> chunks;  // files only
    std::string link_target;     // symlinks only
    bool operator==(const Entry&) const = default;
};

struct Manifest {
    std::uint64_t created_ns = 0;
    ChunkerConfig chunker;
    std::vector<Entry> entries;

    /// Sorts entries by path (byte order). Throws std::logic_error on duplicate paths.
    void canonicalize();
    [[nodiscard]] std::uint64_t logical_size() const noexcept;

    /// Deterministic: equal Manifests always serialize to identical bytes. Entries must be canonical.
    [[nodiscard]] std::vector<std::uint8_t> serialize() const;
    /// Validates magic, version, checksum, structure and path safety. Throws FormatError.
    [[nodiscard]] static Manifest parse(std::span<const std::uint8_t> bytes);
    /// The snapshot ID is the trailing SHA-256 of a serialized manifest.
    [[nodiscard]] static Digest id_of(std::span<const std::uint8_t> bytes);
};

/// True for non-empty relative paths whose components are all non-empty and not "." or "..".
[[nodiscard]] bool is_safe_relative_path(std::string_view path);

}  // namespace snapstore
