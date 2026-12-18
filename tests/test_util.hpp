#pragma once
// Minimal dependency-free test harness plus helpers for building and comparing directory trees.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <span>
#include <string>
#include <vector>

namespace testutil {

namespace fs = std::filesystem;

inline int g_failures = 0;
inline int g_checks = 0;

struct TestCase {
    const char* name;
    void (*fn)();
};
inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> r;
    return r;
}
struct Registrar {
    Registrar(const char* n, void (*f)()) { registry().push_back({n, f}); }
};

#define TEST(name)                                          \
    static void name();                                     \
    static ::testutil::Registrar registrar_##name(#name, &name); \
    static void name()

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++::testutil::g_checks;                                                          \
        if (!(cond)) {                                                                   \
            ++::testutil::g_failures;                                                    \
            std::cerr << "    " << __FILE__ << ':' << __LINE__ << ": CHECK failed: " #cond "\n"; \
        }                                                                                \
    } while (0)

#define CHECK_EQ(a, b)                                                                   \
    do {                                                                                 \
        ++::testutil::g_checks;                                                          \
        if (!((a) == (b))) {                                                             \
            ++::testutil::g_failures;                                                    \
            std::cerr << "    " << __FILE__ << ':' << __LINE__ << ": CHECK_EQ failed: " #a " == " #b "\n"; \
        }                                                                                \
    } while (0)

#define CHECK_THROWS(expr)                                                               \
    do {                                                                                 \
        ++::testutil::g_checks;                                                          \
        bool threw_ = false;                                                             \
        try {                                                                            \
            (void)(expr);                                                                \
        } catch (...) {                                                                  \
            threw_ = true;                                                               \
        }                                                                                \
        if (!threw_) {                                                                   \
            ++::testutil::g_failures;                                                    \
            std::cerr << "    " << __FILE__ << ':' << __LINE__ << ": expected exception: " #expr "\n"; \
        }                                                                                \
    } while (0)

inline int run_all() {
    int failed_tests = 0;
    for (const TestCase& t : registry()) {
        const int before = g_failures;
        std::cerr << "[ RUN  ] " << t.name << "\n";
        try {
            t.fn();
        } catch (const std::exception& e) {
            ++g_failures;
            std::cerr << "    unexpected exception: " << e.what() << "\n";
        } catch (...) {
            ++g_failures;
            std::cerr << "    unexpected unknown exception\n";
        }
        if (g_failures == before) {
            std::cerr << "[  OK  ] " << t.name << "\n";
        } else {
            ++failed_tests;
            std::cerr << "[ FAIL ] " << t.name << "\n";
        }
    }
    std::cerr << "\n" << registry().size() - static_cast<std::size_t>(failed_tests) << "/" << registry().size()
              << " tests passed, " << g_checks << " checks\n";
    return failed_tests == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}

/// Self-deleting unique temporary directory.
class TempDir {
public:
    TempDir() {
        std::random_device rd;
        std::mt19937_64 g((static_cast<std::uint64_t>(rd()) << 32) ^ rd());
        path_ = fs::temp_directory_path() / ("snapstore-test-" + std::to_string(g()));
        fs::create_directories(path_);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    [[nodiscard]] const fs::path& path() const { return path_; }
    [[nodiscard]] fs::path operator/(const std::string& s) const { return path_ / s; }

private:
    fs::path path_;
};

inline std::vector<std::uint8_t> random_bytes(std::size_t n, std::uint64_t seed) {
    std::mt19937_64 g(seed);
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; i += 8) {
        const std::uint64_t x = g();
        for (std::size_t j = 0; j < 8 && i + j < n; ++j) v[i + j] = static_cast<std::uint8_t>(x >> (8 * j));
    }
    return v;
}

inline void write_bytes(const fs::path& p, std::span<const std::uint8_t> data) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!out) throw std::runtime_error("test helper: write failed " + p.string());
}

inline void write_text(const fs::path& p, const std::string& s) {
    write_bytes(p, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));
}

inline std::vector<std::uint8_t> slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

struct Node {
    char type = '?';  // f, d, l
    unsigned perms = 0;
    std::vector<std::uint8_t> data;
    std::string link;
    std::int64_t mtime_s = 0;
};

inline std::map<std::string, Node> read_tree(const fs::path& root) {
    std::map<std::string, Node> out;
    for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
        const fs::path p = it->path();
        const std::string rel = p.lexically_relative(root).generic_string();
        const auto st = fs::symlink_status(p);
        Node n;
        n.perms = static_cast<unsigned>(st.permissions()) & 0777U;
        if (fs::is_symlink(st)) {
            n.type = 'l';
            n.link = fs::read_symlink(p).generic_string();
            n.perms = 0;
        } else if (fs::is_directory(st)) {
            n.type = 'd';
        } else {
            n.type = 'f';
            n.data = slurp(p);
        }
        if (n.type != 'l') {
            const auto t = fs::last_write_time(p).time_since_epoch();
            n.mtime_s = std::chrono::duration_cast<std::chrono::seconds>(t).count();
        }
        out.emplace(rel, std::move(n));
    }
    return out;
}

/// Returns an empty string when the trees are identical (type, bytes, link targets, permissions
/// and - optionally - mtimes within 2 s), otherwise a description of the first difference.
inline std::string compare_trees(const fs::path& a, const fs::path& b, bool check_mtime = true) {
    const auto ta = read_tree(a);
    const auto tb = read_tree(b);
    for (const auto& [rel, na] : ta) {
        const auto it = tb.find(rel);
        if (it == tb.end()) return "missing in second tree: " + rel;
        const Node& nb = it->second;
        if (na.type != nb.type) return "type differs: " + rel;
        if (na.type == 'f' && na.data != nb.data) return "content differs: " + rel;
        if (na.type == 'l' && na.link != nb.link) return "symlink target differs: " + rel;
        if (na.perms != nb.perms) return "permissions differ: " + rel;
        if (check_mtime && na.type != 'l' && std::abs(na.mtime_s - nb.mtime_s) > 2) return "mtime differs: " + rel;
    }
    for (const auto& [rel, nb] : tb) {
        (void)nb;
        if (!ta.contains(rel)) return "extra in second tree: " + rel;
    }
    return {};
}

}  // namespace testutil
