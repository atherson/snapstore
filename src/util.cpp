#include "snapstore/util.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <random>
#include <system_error>

namespace snapstore {

std::uint64_t unix_time_ns() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

std::string human_bytes(std::uint64_t bytes) {
    static constexpr const char* kUnits[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
    double v = static_cast<double>(bytes);
    std::size_t u = 0;
    while (v >= 1024.0 && u + 1 < std::size(kUnits)) {
        v /= 1024.0;
        ++u;
    }
    char buf[48];
    if (u == 0)
        std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(bytes));
    else
        std::snprintf(buf, sizeof buf, "%.2f %s", v, kUnits[u]);
    return buf;
}

std::vector<std::uint8_t> read_file(const fs::path& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) throw IoError("cannot stat " + path.string() + ": " + ec.message());
    std::ifstream in(path, std::ios::binary);
    if (!in) throw IoError("cannot open " + path.string());
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (static_cast<std::size_t>(in.gcount()) != data.size()) throw IoError("short read on " + path.string());
    return data;
}

namespace {
std::string unique_tmp_name() {
    static const std::uint64_t nonce = [] {
        std::random_device rd;
        return (static_cast<std::uint64_t>(rd()) << 32) ^ rd();
    }();
    static std::atomic<std::uint64_t> counter{0};
    char buf[64];
    std::snprintf(buf, sizeof buf, "%016llx-%llu.tmp", static_cast<unsigned long long>(nonce),
                  static_cast<unsigned long long>(counter.fetch_add(1, std::memory_order_relaxed)));
    return buf;
}
}  // namespace

void write_file_atomic(const fs::path& tmp_dir, const fs::path& final_path, std::span<const std::uint8_t> data) {
    const fs::path tmp = tmp_dir / unique_tmp_name();
    try {
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) throw IoError("cannot create " + tmp.string());
            out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
            out.flush();
            out.close();
            if (out.fail()) throw IoError("write failed: " + tmp.string());
        }
        fs::rename(tmp, final_path);
    } catch (...) {
        std::error_code ec;
        fs::remove(tmp, ec);
        throw;
    }
}

// libstdc++ >= 11 implements C++20 clock_cast; other standard libraries fall back to a
// one-time offset between the two clocks (accurate to well under a millisecond).
#if defined(__cpp_lib_chrono) && __cpp_lib_chrono >= 201907L && !defined(SNAPSTORE_FORCE_CLOCK_FALLBACK)
std::int64_t file_time_to_unix_ns(fs::file_time_type t) {
    const auto s = std::chrono::clock_cast<std::chrono::system_clock>(t);
    return std::chrono::duration_cast<std::chrono::nanoseconds>(s.time_since_epoch()).count();
}
fs::file_time_type unix_ns_to_file_time(std::int64_t ns) {
    const std::chrono::sys_time<std::chrono::nanoseconds> s{std::chrono::nanoseconds(ns)};
    return std::chrono::time_point_cast<fs::file_time_type::duration>(
        std::chrono::clock_cast<fs::file_time_type::clock>(s));
}
#else
namespace {
std::chrono::nanoseconds clock_offset() {
    static const auto off = [] {
        const auto f = fs::file_time_type::clock::now();
        const auto s = std::chrono::system_clock::now();
        return std::chrono::duration_cast<std::chrono::nanoseconds>(s.time_since_epoch()) -
               std::chrono::duration_cast<std::chrono::nanoseconds>(f.time_since_epoch());
    }();
    return off;
}
}  // namespace
std::int64_t file_time_to_unix_ns(fs::file_time_type t) {
    return (std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()) + clock_offset()).count();
}
fs::file_time_type unix_ns_to_file_time(std::int64_t ns) {
    return fs::file_time_type(
        std::chrono::duration_cast<fs::file_time_type::duration>(std::chrono::nanoseconds(ns) - clock_offset()));
}
#endif

}  // namespace snapstore
