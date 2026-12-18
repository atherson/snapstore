#pragma once
// Self-contained SHA-256 (FIPS 180-4). No external crypto dependency.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace snapstore {

using Digest = std::array<std::uint8_t, 32>;

class Sha256 {
public:
    Sha256() noexcept { reset(); }
    void reset() noexcept;
    void update(std::span<const std::uint8_t> data) noexcept;
    [[nodiscard]] Digest finalize() noexcept;
    [[nodiscard]] static Digest hash(std::span<const std::uint8_t> data) noexcept;

private:
    void transform(const std::uint8_t* block) noexcept;

    std::array<std::uint32_t, 8> state_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::uint64_t total_len_ = 0;
    std::size_t buffer_len_ = 0;
};

[[nodiscard]] std::string to_hex(std::span<const std::uint8_t> bytes);
/// Parses exactly 64 hex characters (either case). Returns nullopt on any malformed input.
[[nodiscard]] std::optional<Digest> digest_from_hex(std::string_view hex);

/// A SHA-256 digest is already uniformly distributed, so its first word is a fine hash-table key.
struct DigestHasher {
    std::size_t operator()(const Digest& d) const noexcept {
        std::size_t h;
        std::memcpy(&h, d.data(), sizeof h);
        return h;
    }
};

}  // namespace snapstore
