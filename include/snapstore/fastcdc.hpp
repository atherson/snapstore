#pragma once
// FastCDC content-defined chunking (Xia et al., USENIX ATC'16) using a 64-bit Gear rolling
// hash, normalized chunking with two masks, and "cut-point skipping" below the minimum size.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <istream>
#include <span>
#include <vector>

namespace snapstore {

struct ChunkerConfig {
    std::uint32_t min_size = 4 * 1024;
    std::uint32_t avg_size = 16 * 1024;  // must be a power of two
    std::uint32_t max_size = 64 * 1024;

    /// Throws std::invalid_argument unless 0 < min < avg < max, avg is a power of two >= 16,
    /// and max <= 64 MiB.
    void validate() const;
    bool operator==(const ChunkerConfig&) const = default;
};

class FastCdc {
public:
    using ChunkCallback = std::function<void(std::span<const std::uint8_t>)>;

    explicit FastCdc(const ChunkerConfig& cfg);
    [[nodiscard]] const ChunkerConfig& config() const noexcept { return cfg_; }

    /// Length of the first chunk of `data`. If data.size() <= min_size the whole input is one chunk.
    [[nodiscard]] std::size_t next_cut(std::span<const std::uint8_t> data) const noexcept;

    /// Splits an in-memory buffer; returns chunk lengths (they sum to data.size()).
    [[nodiscard]] std::vector<std::size_t> split(std::span<const std::uint8_t> data) const;

    /// Streams a file/stream through the chunker using a bounded buffer. The span passed to
    /// the callback is only valid for the duration of the call. Throws SourceError on read errors.
    void for_each_chunk(std::istream& in, const ChunkCallback& cb) const;

private:
    ChunkerConfig cfg_;
    std::uint64_t mask_small_;  // used before the average size: more 1-bits -> cuts are rarer
    std::uint64_t mask_large_;  // used after the average size:  fewer 1-bits -> cuts are likelier
};

}  // namespace snapstore
