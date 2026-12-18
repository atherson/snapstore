// snapstore - deduplicating snapshot backups (FastCDC + SHA-256, zero dependencies).

#include <charconv>
#include <csignal>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>

#include "snapstore/engine.hpp"

namespace {

using namespace snapstore;

constexpr int kExitOk = 0;
constexpr int kExitError = 1;
constexpr int kExitUsage = 2;
constexpr int kExitWarnings = 3;
constexpr int kExitInterrupted = 130;

void on_signal(int) { g_interrupt_flag.store(true, std::memory_order_relaxed); }

void print_usage(std::ostream& os) {
    os << "snapstore " << "1.0.0" << " - deduplicating snapshot backups (FastCDC + SHA-256)\n\n"
       << "Usage:\n"
       << "  snapstore init    <repo> [--min SIZE] [--avg SIZE] [--max SIZE]\n"
       << "  snapstore backup  <repo> <source_dir> [-j N]\n"
       << "  snapstore restore <repo> <snapshot_id|latest> <target_dir> [-j N]\n"
       << "  snapstore stats   <repo>\n"
       << "  snapstore list    <repo>\n"
       << "  snapstore verify  <repo>\n\n"
       << "Options:\n"
       << "  --min/--avg/--max  chunk sizes (default 4K/16K/64K; avg must be a power of two; K/M suffixes allowed)\n"
       << "  -j, --threads N    worker threads (default: hardware concurrency)\n"
       << "  -h, --help         show this help\n\n"
       << "Snapshot ids may be abbreviated to any unique prefix of at least 4 hex characters.\n"
       << "Exit codes: 0 ok, 1 error, 2 usage, 3 backup completed with warnings, 130 interrupted.\n";
}

struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Args {
    std::vector<std::string> positional;
    std::map<std::string, std::string> options;
};

Args parse_args(int argc, char** argv, int first, const std::set<std::string>& allowed) {
    Args a;
    for (int i = first; i < argc; ++i) {
        std::string s = argv[i];
        if (s == "-j") s = "--threads";
        if (s.rfind("--", 0) == 0) {
            if (!allowed.contains(s)) throw UsageError("unknown option " + s);
            if (i + 1 >= argc) throw UsageError("option " + s + " needs a value");
            a.options[s] = argv[++i];
        } else {
            a.positional.push_back(std::move(s));
        }
    }
    return a;
}

void expect_positional(const Args& a, std::size_t n) {
    if (a.positional.size() != n) throw UsageError("expected " + std::to_string(n) + " positional argument(s)");
}

std::uint64_t parse_size(const std::string& text) {
    std::uint64_t v = 0;
    const char* b = text.data();
    const char* e = b + text.size();
    const auto [p, ec] = std::from_chars(b, e, v);
    if (ec != std::errc{} || p == b) throw UsageError("invalid size '" + text + "'");
    std::uint64_t mult = 1;
    if (p != e) {
        if (e - p != 1) throw UsageError("invalid size '" + text + "'");
        switch (*p) {
            case 'k': case 'K': mult = 1ULL << 10; break;
            case 'm': case 'M': mult = 1ULL << 20; break;
            case 'g': case 'G': mult = 1ULL << 30; break;
            default: throw UsageError("invalid size suffix in '" + text + "'");
        }
    }
    if (v > (0xFFFFFFFFULL / mult)) throw UsageError("size too large: " + text);
    return v * mult;
}

unsigned parse_threads(const Args& a) {
    const auto it = a.options.find("--threads");
    if (it == a.options.end()) return 0;
    const std::uint64_t n = parse_size(it->second);
    if (n == 0 || n > 1024) throw UsageError("--threads must be in 1..1024");
    return static_cast<unsigned>(n);
}

std::string format_time(std::uint64_t ns) {
    const std::time_t t = static_cast<std::time_t>(ns / 1'000'000'000ULL);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S UTC", &tm);
    return buf;
}

std::string bytes_exact(std::uint64_t b) { return human_bytes(b) + " (" + std::to_string(b) + " bytes)"; }

int cmd_init(int argc, char** argv) {
    const Args a = parse_args(argc, argv, 2, {"--min", "--avg", "--max"});
    expect_positional(a, 1);
    ChunkerConfig cfg;
    if (a.options.contains("--min")) cfg.min_size = static_cast<std::uint32_t>(parse_size(a.options.at("--min")));
    if (a.options.contains("--avg")) cfg.avg_size = static_cast<std::uint32_t>(parse_size(a.options.at("--avg")));
    if (a.options.contains("--max")) cfg.max_size = static_cast<std::uint32_t>(parse_size(a.options.at("--max")));
    const Repository repo = Repository::init(a.positional[0], cfg);
    std::cout << "Initialized empty snapstore repository in " << repo.root().string() << "\n"
              << "  chunk sizes: min " << human_bytes(cfg.min_size) << ", avg " << human_bytes(cfg.avg_size)
              << ", max " << human_bytes(cfg.max_size) << "\n";
    return kExitOk;
}

int cmd_backup(int argc, char** argv) {
    const Args a = parse_args(argc, argv, 2, {"--threads"});
    expect_positional(a, 2);
    Repository repo = Repository::open(a.positional[0]);
    BackupOptions opts;
    opts.threads = parse_threads(a);
    const BackupResult r = backup(repo, a.positional[1], opts);
    for (const auto& w : r.warnings) std::cerr << "warning: " << w << "\n";
    std::cout << "Snapshot " << r.snapshot_id << "\n"
              << "  files: " << r.files << ", directories: " << r.directories << ", symlinks: " << r.symlinks << "\n"
              << "  read:  " << bytes_exact(r.logical_bytes) << " in " << r.chunks_total << " chunks\n"
              << "  new:   " << bytes_exact(r.bytes_new) << " in " << r.chunks_new << " chunks ("
              << (r.chunks_total - r.chunks_new) << " chunks deduplicated)\n"
              << "  time:  " << std::fixed << std::setprecision(2) << r.seconds << " s";
    if (r.seconds > 0) std::cout << " (" << human_bytes(static_cast<std::uint64_t>(static_cast<double>(r.logical_bytes) / r.seconds)) << "/s)";
    std::cout << "\n";
    if (!r.warnings.empty()) {
        std::cerr << r.warnings.size() << " warning(s): snapshot is missing the entries listed above\n";
        return kExitWarnings;
    }
    return kExitOk;
}

int cmd_restore(int argc, char** argv) {
    const Args a = parse_args(argc, argv, 2, {"--threads"});
    expect_positional(a, 3);
    const Repository repo = Repository::open(a.positional[0]);
    RestoreOptions opts;
    opts.threads = parse_threads(a);
    const RestoreResult r = restore(repo, a.positional[1], a.positional[2], opts);
    std::cout << "Restored snapshot " << r.snapshot_id << " to " << a.positional[2] << "\n"
              << "  files: " << r.files << ", directories: " << r.directories << ", symlinks: " << r.symlinks << "\n"
              << "  data:  " << bytes_exact(r.bytes) << " in " << std::fixed << std::setprecision(2) << r.seconds << " s\n";
    return kExitOk;
}

int cmd_stats(int argc, char** argv) {
    const Args a = parse_args(argc, argv, 2, {});
    expect_positional(a, 1);
    const Repository repo = Repository::open(a.positional[0]);
    const RepoStats s = repo.stats();
    const ChunkerConfig& c = repo.chunker_config();
    std::cout << "Repository        : " << repo.root().string() << "\n"
              << "Chunk size        : min " << human_bytes(c.min_size) << " / avg " << human_bytes(c.avg_size)
              << " / max " << human_bytes(c.max_size) << "\n"
              << "Snapshots         : " << s.snapshot_count << "\n"
              << "Files (all snaps) : " << s.file_refs << "\n"
              << "Logical size      : " << bytes_exact(s.logical_size) << "\n"
              << "Physical size     : " << bytes_exact(s.physical_size()) << "\n"
              << "  chunk store     : " << bytes_exact(s.chunk_bytes) << " in " << s.unique_chunks << " unique chunks\n"
              << "  manifests       : " << bytes_exact(s.manifest_bytes) << "\n"
              << "Chunk references  : " << s.chunk_refs << "\n";
    if (s.physical_size() == 0) {
        std::cout << "Dedup ratio       : n/a (empty repository)\n";
    } else {
        const double saved = s.logical_size >= s.physical_size()
                                 ? 100.0 * (1.0 - static_cast<double>(s.physical_size()) / static_cast<double>(s.logical_size))
                                 : 0.0;
        std::cout << std::fixed << std::setprecision(2) << "Dedup ratio       : " << s.dedup_ratio() << "x\n"
                  << "Space saved       : " << std::setprecision(1) << saved << "%\n";
    }
    return kExitOk;
}

int cmd_list(int argc, char** argv) {
    const Args a = parse_args(argc, argv, 2, {});
    expect_positional(a, 1);
    const Repository repo = Repository::open(a.positional[0]);
    const auto snaps = repo.list_snapshots();
    if (snaps.empty()) {
        std::cout << "No snapshots.\n";
        return kExitOk;
    }
    for (const auto& s : snaps)
        std::cout << s.id << "  " << format_time(s.created_ns) << "  " << s.file_count << " files  " << human_bytes(s.logical_size) << "\n";
    return kExitOk;
}

int cmd_verify(int argc, char** argv) {
    const Args a = parse_args(argc, argv, 2, {});
    expect_positional(a, 1);
    const Repository repo = Repository::open(a.positional[0]);
    const VerifyReport r = repo.verify();
    std::cout << "Checked " << r.chunks_checked << " chunks and " << r.snapshots_checked << " snapshots";
    if (r.orphan_chunks != 0) std::cout << " (" << r.orphan_chunks << " unreferenced chunks)";
    std::cout << "\n";
    if (r.ok()) {
        std::cout << "Repository is healthy.\n";
        return kExitOk;
    }
    for (const auto& p : r.problems) std::cerr << "problem: " << p << "\n";
    std::cerr << r.problems.size() << " problem(s) found\n";
    return kExitError;
}

}  // namespace

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);
    if (argc < 2) {
        print_usage(std::cerr);
        return kExitUsage;
    }
    const std::string cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        print_usage(std::cout);
        return kExitOk;
    }
    if (cmd == "--version") {
        std::cout << "snapstore 1.0.0\n";
        return kExitOk;
    }
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    try {
        if (cmd == "init") return cmd_init(argc, argv);
        if (cmd == "backup") return cmd_backup(argc, argv);
        if (cmd == "restore") return cmd_restore(argc, argv);
        if (cmd == "stats") return cmd_stats(argc, argv);
        if (cmd == "list") return cmd_list(argc, argv);
        if (cmd == "verify") return cmd_verify(argc, argv);
        std::cerr << "snapstore: unknown command '" << cmd << "'\n\n";
        print_usage(std::cerr);
        return kExitUsage;
    } catch (const UsageError& e) {
        std::cerr << "snapstore: " << e.what() << "\n\n";
        print_usage(std::cerr);
        return kExitUsage;
    } catch (const Interrupted&) {
        std::cerr << "snapstore: interrupted\n";
        return kExitInterrupted;
    } catch (const std::exception& e) {
        std::cerr << "snapstore: error: " << e.what() << "\n";
        return kExitError;
    }
}
