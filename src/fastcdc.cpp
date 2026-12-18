#include "snapstore/fastcdc.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <stdexcept>

#include "snapstore/util.hpp"

namespace snapstore {
namespace {

// Gear table: 256 pseudo-random 64-bit words from SplitMix64 with a fixed seed. Because the
// table is derived at compile time from a constant, chunk boundaries are identical on every
// machine and in every build - a hard requirement for cross-run deduplication.
constexpr std::uint64_t splitmix64(std::uint64_t& state) noexcept {
    state += 0x9E3779B97F4A7C15ULL;
    std::uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

constexpr std::array<std::uint64_t, 256> make_gear_table() noexcept {
    std::array<std::uint64_t, 256> t{};
    std::uint64_t s = 0x5EED5EED1234ABCDULL;
    for (auto& v : t) v = splitmix64(s);
    return t;
}
constexpr std::array<std::uint64_t, 256> kGear = make_gear_table();

// With fp = (fp << 1) + gear[b], bit i of fp depends on the last i+1 bytes only. Testing the
// *high* bits therefore gives a long, well-mixed window (up to 64 bytes).
constexpr std::uint64_t top_mask(unsigned bits) noexcept { return ~std::uint64_t{0} << (64U - bits); }

constexpr std::size_t kMinIoBuffer = 1U << 20;  // 1 MiB read buffer per chunking thread

}  // namespace

void ChunkerConfig::validate() const {
    if (min_size == 0 || !(min_size < avg_size) || !(avg_size < max_size))
        throw std::invalid_argument("chunk sizes must satisfy 0 < min < avg < max");
    if (!std::has_single_bit(avg_size) || avg_size < 16)
        throw std::invalid_argument("average chunk size must be a power of two >= 16");
    if (max_size > (1U << 26)) throw std::invalid_argument("maximum chunk size must be <= 64 MiB");
}

FastCdc::FastCdc(const ChunkerConfig& cfg) : cfg_(cfg) {
    cfg_.validate();
    const auto bits = static_cast<unsigned>(std::countr_zero(cfg_.avg_size));
    // Normalization level 2: 2 extra bits before the target size, 2 fewer after it.
    mask_small_ = top_mask(bits + 2);
    mask_large_ = top_mask(bits - 2);
}

std::size_t FastCdc::next_cut(std::span<const std::uint8_t> data) const noexcept {
    const std::size_t len = data.size();
    if (len <= cfg_.min_size) return len;

    const std::size_t limit = std::min<std::size_t>(len, cfg_.max_size);
    const std::size_t normal = std::min<std::size_t>(cfg_.avg_size, limit);
    const std::uint8_t* p = data.data();

    std::uint64_t fp = 0;
    std::size_t i = cfg_.min_size;  // cut-point skipping: no boundary can occur before min_size
    for (; i < normal; ++i) {
        fp = (fp << 1) + kGear[p[i]];
        if ((fp & mask_small_) == 0) return i + 1;
    }
    for (; i < limit; ++i) {
        fp = (fp << 1) + kGear[p[i]];
        if ((fp & mask_large_) == 0) return i + 1;
    }
    return limit;
}

std::vector<std::size_t> FastCdc::split(std::span<const std::uint8_t> data) const {
    std::vector<std::size_t> out;
    while (!data.empty()) {
        const std::size_t n = next_cut(data);
        out.push_back(n);
        data = data.subspan(n);
    }
    return out;
}

void FastCdc::for_each_chunk(std::istream& in, const ChunkCallback& cb) const {
    const std::size_t cap = std::max<std::size_t>(kMinIoBuffer, std::size_t{cfg_.max_size} * 2);
    std::vector<std::uint8_t> buf(cap);
    std::size_t begin = 0;
    std::size_t end = 0;
    bool eof = false;

    for (;;) {
        // Keep at least max_size bytes buffered (or everything that is left) so that every
        // cut decision sees the same data it would see on an in-memory buffer.
        if (!eof && end - begin < cfg_.max_size) {
            if (begin != 0) {
                std::memmove(buf.data(), buf.data() + begin, end - begin);
                end -= begin;
                begin = 0;
            }
            const std::size_t want = cap - end;
            in.read(reinterpret_cast<char*>(buf.data() + end), static_cast<std::streamsize>(want));
            const auto got = static_cast<std::size_t>(in.gcount());
            if (in.bad() || (in.fail() && !in.eof())) throw SourceError("read error");
            end += got;
            if (got < want) eof = true;
        }
        if (begin == end) break;
        const std::size_t len = next_cut(std::span<const std::uint8_t>(buf.data() + begin, end - begin));
        cb(std::span<const std::uint8_t>(buf.data() + begin, len));
        begin += len;
    }
}

}  // namespace snapstore
