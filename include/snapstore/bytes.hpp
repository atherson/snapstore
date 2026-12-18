#pragma once
// Little-endian byte writer/reader with LEB128 varints. The reader is fully
// bounds-checked: malformed input throws FormatError and never reads out of range.

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace snapstore {

struct FormatError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class ByteWriter {
public:
    void u8(std::uint8_t v) { buf_.push_back(v); }
    void u16(std::uint16_t v) { le(v, 2); }
    void u32(std::uint32_t v) { le(v, 4); }
    void u64(std::uint64_t v) { le(v, 8); }

    void varint(std::uint64_t v) {
        while (v >= 0x80U) {
            buf_.push_back(static_cast<std::uint8_t>(v | 0x80U));
            v >>= 7;
        }
        buf_.push_back(static_cast<std::uint8_t>(v));
    }

    void bytes(std::span<const std::uint8_t> s) { buf_.insert(buf_.end(), s.begin(), s.end()); }

    void str(std::string_view s) {
        varint(s.size());
        bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));
    }

    [[nodiscard]] const std::vector<std::uint8_t>& data() const noexcept { return buf_; }
    [[nodiscard]] std::vector<std::uint8_t> take() noexcept { return std::move(buf_); }

private:
    void le(std::uint64_t v, int n) {
        for (int i = 0; i < n; ++i) buf_.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    std::vector<std::uint8_t> buf_;
};

class ByteReader {
public:
    explicit ByteReader(std::span<const std::uint8_t> d) noexcept : d_(d) {}

    std::uint8_t u8() {
        need(1);
        return d_[pos_++];
    }
    std::uint16_t u16() { return static_cast<std::uint16_t>(le(2)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(le(4)); }
    std::uint64_t u64() { return le(8); }

    std::uint64_t varint() {
        std::uint64_t v = 0;
        for (unsigned shift = 0; shift <= 63; shift += 7) {
            const std::uint8_t b = u8();
            v |= static_cast<std::uint64_t>(b & 0x7FU) << shift;
            if ((b & 0x80U) == 0) return v;
        }
        throw FormatError("varint too long");
    }

    std::span<const std::uint8_t> bytes(std::size_t n) {
        need(n);
        auto s = d_.subspan(pos_, n);
        pos_ += n;
        return s;
    }

    std::string str() {
        const std::uint64_t n = varint();
        if (n > remaining()) throw FormatError("string length exceeds input");
        const auto s = bytes(static_cast<std::size_t>(n));
        return std::string(reinterpret_cast<const char*>(s.data()), s.size());
    }

    [[nodiscard]] std::size_t remaining() const noexcept { return d_.size() - pos_; }

private:
    void need(std::size_t n) const {
        if (n > d_.size() - pos_) throw FormatError("unexpected end of data");
    }
    std::uint64_t le(int n) {
        need(static_cast<std::size_t>(n));
        std::uint64_t v = 0;
        for (int i = 0; i < n; ++i) v |= static_cast<std::uint64_t>(d_[pos_++]) << (8 * i);
        return v;
    }
    std::span<const std::uint8_t> d_;
    std::size_t pos_ = 0;
};

}  // namespace snapstore
