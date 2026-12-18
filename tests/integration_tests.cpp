// Integration tests: full backup -> modify -> incremental backup -> restore -> byte-for-byte
// comparison, plus corruption detection, concurrency determinism and the real CLI binary.

#include <cstdlib>
#include <sstream>

#include "snapstore/engine.hpp"
#include "test_util.hpp"

using namespace snapstore;
using namespace testutil;

namespace {

std::string g_cli;  // path to the snapstore executable (argv[1])

constexpr ChunkerConfig kDefaultCfg{4 * 1024, 16 * 1024, 64 * 1024};

/// Builds a varied tree: empty/1-byte/boundary-sized/multi-MiB files, nested dirs, an empty
/// directory, unusual names, executable bits, and valid + dangling symlinks.
void make_tree(const fs::path& root) {
    fs::create_directories(root / "sub" / "deep" / "nested");
    fs::create_directories(root / "emptydir");
    write_text(root / "a.txt", "hello snapstore\n");
    write_bytes(root / "empty.bin", {});
    write_bytes(root / "one.bin", random_bytes(1, 1));
    write_bytes(root / "exact.bin", random_bytes(16 * 1024, 2));
    write_bytes(root / "big.bin", random_bytes(3 * 1024 * 1024, 3));
    fs::copy_file(root / "big.bin", root / "copy_of_big.bin");  // whole-file duplicate
    write_bytes(root / "sub" / "deep" / "nested" / "file.dat", random_bytes(100'000, 4));
    write_text(root / "sub" / "script.sh", "#!/bin/sh\necho hi\n");
    fs::permissions(root / "sub" / "script.sh",
                    fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec | fs::perms::others_read | fs::perms::others_exec);
    write_text(root / "name with spaces & \xC3\xBCn\xC3\xAF.txt", "unicode name\n");
    // 256 KiB random block repeated 6x: a lot of intra-file duplication.
    const auto block = random_bytes(256 * 1024, 5);
    std::vector<std::uint8_t> rep;
    for (int i = 0; i < 6; ++i) rep.insert(rep.end(), block.begin(), block.end());
    write_bytes(root / "repeated.bin", rep);
    fs::create_symlink("a.txt", root / "link_to_a");
    fs::create_symlink("does/not/exist", root / "dangling");
}

BackupResult do_backup(Repository& repo, const fs::path& src, unsigned threads = 4) {
    BackupOptions o;
    o.threads = threads;
    return backup(repo, src, o);
}

void do_restore(const Repository& repo, const std::string& id, const fs::path& dst) {
    RestoreOptions o;
    o.threads = 4;
    (void)restore(repo, id, dst, o);
}

fs::path first_object(const fs::path& repo_root) {
    for (const auto& de : fs::recursive_directory_iterator(repo_root / "objects"))
        if (de.is_regular_file()) return de.path();
    return {};
}

int run_cli(const std::string& args, const fs::path& log) {
    const std::string cmd = "\"" + g_cli + "\" " + args + " > \"" + log.string() + "\" 2>&1";
    return std::system(cmd.c_str());
}

std::string read_text(const fs::path& p) {
    const auto v = slurp(p);
    return std::string(v.begin(), v.end());
}

}  // namespace

TEST(roundtrip_full_tree) {
    TempDir tmp;
    make_tree(tmp / "src");
    Repository repo = Repository::init(tmp / "repo", kDefaultCfg);
    const BackupResult r = do_backup(repo, tmp / "src");
    CHECK(r.warnings.empty());
    CHECK_EQ(r.snapshot_id.size(), std::size_t{64});
    CHECK(r.files >= 10);
    CHECK(r.chunks_new < r.chunks_total);  // copy_of_big.bin and repeated.bin must dedup

    do_restore(repo, r.snapshot_id, tmp / "out");
    const std::string diff = compare_trees(tmp / "src", tmp / "out");
    if (!diff.empty()) std::cerr << "    diff: " << diff << "\n";
    CHECK(diff.empty());
    CHECK(fs::is_symlink(tmp / "out" / "dangling"));
    CHECK(fs::is_directory(tmp / "out" / "emptydir"));
}

TEST(incremental_backup_modify_restore) {
    TempDir tmp;
    const fs::path src = tmp / "src";
    make_tree(src);
    Repository repo = Repository::init(tmp / "repo", kDefaultCfg);

    const BackupResult s1 = do_backup(repo, src);
    fs::copy(src, tmp / "src_v1", fs::copy_options::recursive | fs::copy_options::copy_symlinks);

    // Mutations: insert bytes mid-file (shifts all later content), append, edit small file,
    // add a file, delete a file, add a directory.
    {
        auto big = slurp(src / "big.bin");
        const auto ins = random_bytes(123, 777);
        big.insert(big.begin() + 1'500'000, ins.begin(), ins.end());
        write_bytes(src / "big.bin", big);
        auto rep = slurp(src / "repeated.bin");
        const auto extra = random_bytes(5000, 888);
        rep.insert(rep.end(), extra.begin(), extra.end());
        write_bytes(src / "repeated.bin", rep);
        write_text(src / "a.txt", "hello snapstore, now edited\n");
        write_bytes(src / "added" / "new.bin", random_bytes(50'000, 999));
        fs::remove(src / "one.bin");
    }
    const BackupResult s2 = do_backup(repo, src);

    CHECK(s1.snapshot_id != s2.snapshot_id);
    // ~7 MiB of data changed by < 1 MiB worth of edits: only chunks near the edits are new.
    // (a.txt + new.bin + a few chunks around the two edits.)
    CHECK(s2.bytes_new < 400 * 1024);
    CHECK(s2.chunks_new < 20);
    CHECK(s2.chunks_total > s2.chunks_new * 5);

    // Both snapshots restore exactly, via id prefix and via "latest".
    do_restore(repo, s1.snapshot_id.substr(0, 12), tmp / "out1");
    do_restore(repo, "latest", tmp / "out2");
    CHECK(compare_trees(tmp / "src_v1", tmp / "out1", /*check_mtime=*/false).empty());
    const std::string d2 = compare_trees(src, tmp / "out2");
    if (!d2.empty()) std::cerr << "    diff: " << d2 << "\n";
    CHECK(d2.empty());
    CHECK(!fs::exists(tmp / "out2" / "one.bin"));
    CHECK(fs::exists(tmp / "out1" / "one.bin"));

    // Stats reflect deduplication across snapshots.
    const RepoStats st = repo.stats();
    CHECK_EQ(st.snapshot_count, std::uint64_t{2});
    CHECK(st.logical_size > 2 * 10'000'000ULL / 2);
    CHECK(st.dedup_ratio() > 2.0);
    CHECK(st.physical_size() < st.logical_size);
    CHECK(repo.verify().ok());

    // Re-running with no changes stores nothing new.
    const BackupResult s3 = do_backup(repo, src);
    CHECK_EQ(s3.chunks_new, std::uint64_t{0});
    CHECK_EQ(s3.bytes_new, std::uint64_t{0});
}

TEST(reopened_repository_deduplicates) {
    TempDir tmp;
    make_tree(tmp / "src");
    {
        Repository repo = Repository::init(tmp / "repo", kDefaultCfg);
        (void)do_backup(repo, tmp / "src");
    }
    Repository again = Repository::open(tmp / "repo");  // index is rebuilt from disk
    const BackupResult r = do_backup(again, tmp / "src");
    CHECK_EQ(r.chunks_new, std::uint64_t{0});
    CHECK_EQ(again.list_snapshots().size(), std::size_t{2});  // every backup creates a snapshot
}

TEST(parallel_backup_is_deterministic_and_race_free) {
    TempDir tmp;
    make_tree(tmp / "src");
    for (int i = 0; i < 40; ++i)
        write_bytes(tmp / "src" / "many" / ("f" + std::to_string(i) + ".bin"), random_bytes(70'000 + static_cast<std::size_t>(i) * 13, 100 + static_cast<std::uint64_t>(i % 5)));

    Repository r1 = Repository::init(tmp / "repo1", kDefaultCfg);
    Repository r8 = Repository::init(tmp / "repo8", kDefaultCfg);
    const BackupResult a = do_backup(r1, tmp / "src", 1);
    const BackupResult b = do_backup(r8, tmp / "src", 8);
    CHECK_EQ(a.chunks_total, b.chunks_total);
    CHECK_EQ(a.chunks_new, b.chunks_new);  // each distinct chunk stored exactly once, regardless of scheduling
    CHECK_EQ(a.bytes_new, b.bytes_new);
    CHECK(r1.load_snapshot(a.snapshot_id).entries == r8.load_snapshot(b.snapshot_id).entries);
    CHECK_EQ(r1.stats().unique_chunks, r8.stats().unique_chunks);
    CHECK_EQ(r8.stats().unique_chunks, b.chunks_new);
    CHECK(r8.verify().ok());
    CHECK(r8.verify().problems.empty());
    // No staging files may be left behind.
    CHECK(fs::is_empty(tmp / "repo8" / "tmp"));
}

TEST(custom_small_chunk_sizes) {
    TempDir tmp;
    make_tree(tmp / "src");
    Repository repo = Repository::init(tmp / "repo", ChunkerConfig{256, 1024, 4096});
    const BackupResult r = do_backup(repo, tmp / "src");
    CHECK(r.chunks_total > 1000);
    do_restore(repo, "latest", tmp / "out");
    CHECK(compare_trees(tmp / "src", tmp / "out").empty());
}

TEST(corruption_is_detected_not_restored) {
    TempDir tmp;
    make_tree(tmp / "src");
    Repository repo = Repository::init(tmp / "repo", kDefaultCfg);
    const BackupResult r = do_backup(repo, tmp / "src");
    CHECK(repo.verify().ok());

    const fs::path victim = first_object(tmp / "repo");
    CHECK(!victim.empty());
    auto bytes = slurp(victim);
    bytes[bytes.size() / 2] ^= 0xFF;
    write_bytes(victim, bytes);

    CHECK_THROWS(restore(repo, r.snapshot_id, tmp / "out"));
    const VerifyReport rep = repo.verify();
    CHECK(!rep.ok());

    // A missing chunk is also reported.
    fs::remove(victim);
    CHECK(!repo.verify().ok());
}

TEST(corrupt_manifest_is_rejected) {
    TempDir tmp;
    make_tree(tmp / "src");
    Repository repo = Repository::init(tmp / "repo", kDefaultCfg);
    const BackupResult r = do_backup(repo, tmp / "src");
    const fs::path snap = tmp / "repo" / "snapshots" / (r.snapshot_id + ".snap");
    auto bytes = slurp(snap);
    bytes[bytes.size() / 3] ^= 0x10;
    write_bytes(snap, bytes);
    CHECK_THROWS(repo.load_snapshot(r.snapshot_id));
    CHECK(!repo.verify().ok());
}

TEST(restore_safety_checks) {
    TempDir tmp;
    make_tree(tmp / "src");
    Repository repo = Repository::init(tmp / "repo", kDefaultCfg);
    const BackupResult r = do_backup(repo, tmp / "src");

    write_text(tmp / "occupied" / "keep.txt", "do not clobber");
    CHECK_THROWS(restore(repo, r.snapshot_id, tmp / "occupied"));
    CHECK_EQ(read_text(tmp / "occupied" / "keep.txt"), "do not clobber");

    CHECK_THROWS(restore(repo, "ffff", tmp / "x"));        // no such snapshot
    CHECK_THROWS(restore(repo, "zz", tmp / "x"));          // malformed id
    CHECK_THROWS(Repository::init(tmp / "repo", kDefaultCfg));  // non-empty directory
    CHECK_THROWS(Repository::open(tmp / "src"));           // not a repository

    fs::create_directories(tmp / "empty_target");          // existing empty dir is fine
    do_restore(repo, r.snapshot_id, tmp / "empty_target");
    CHECK(compare_trees(tmp / "src", tmp / "empty_target").empty());
}

TEST(repository_inside_source_is_not_backed_up_into_itself) {
    TempDir tmp;
    make_tree(tmp / "src");
    Repository repo = Repository::init(tmp / "src" / ".snaprepo", kDefaultCfg);
    const BackupResult r1 = do_backup(repo, tmp / "src");
    const BackupResult r2 = do_backup(repo, tmp / "src");
    CHECK_EQ(r1.files, r2.files);
    CHECK_EQ(r2.chunks_new, std::uint64_t{0});
    for (const Entry& e : repo.load_snapshot("latest").entries) CHECK(e.path.rfind(".snaprepo", 0) != 0);
}

TEST(source_must_be_a_directory) {
    TempDir tmp;
    Repository repo = Repository::init(tmp / "repo", kDefaultCfg);
    write_text(tmp / "file.txt", "x");
    CHECK_THROWS(backup(repo, tmp / "file.txt"));
    CHECK_THROWS(backup(repo, tmp / "nope"));
    CHECK(repo.list_snapshots().empty());
}

TEST(empty_source_directory_roundtrip) {
    TempDir tmp;
    fs::create_directories(tmp / "src");
    Repository repo = Repository::init(tmp / "repo", kDefaultCfg);
    const BackupResult r = do_backup(repo, tmp / "src");
    CHECK_EQ(r.files, std::uint64_t{0});
    do_restore(repo, "latest", tmp / "out");
    CHECK(fs::is_empty(tmp / "out"));
}

TEST(cli_end_to_end) {
    if (g_cli.empty()) {
        std::cerr << "    (skipped: no CLI path given)\n";
        return;
    }
    TempDir tmp;
    make_tree(tmp / "src");
    const std::string repo = "\"" + (tmp / "repo").string() + "\"";
    const std::string src = "\"" + (tmp / "src").string() + "\"";
    const std::string out = "\"" + (tmp / "out").string() + "\"";
    const fs::path log = tmp / "log.txt";

    CHECK_EQ(run_cli("init " + repo + " --min 2K --avg 8K --max 32K", log), 0);
    CHECK(read_text(log).find("Initialized") != std::string::npos);
    CHECK(run_cli("init " + repo, log) != 0);  // refuses to re-init

    CHECK_EQ(run_cli("backup " + repo + " " + src + " -j 3", log), 0);
    CHECK(read_text(log).find("Snapshot ") != std::string::npos);

    write_text(tmp / "src" / "a.txt", "modified after first backup\n");
    CHECK_EQ(run_cli("backup " + repo + " " + src, log), 0);

    CHECK_EQ(run_cli("stats " + repo, log), 0);
    const std::string stats = read_text(log);
    CHECK(stats.find("Logical size") != std::string::npos);
    CHECK(stats.find("Physical size") != std::string::npos);
    CHECK(stats.find("Dedup ratio") != std::string::npos);
    CHECK(stats.find("Snapshots         : 2") != std::string::npos);

    CHECK_EQ(run_cli("list " + repo, log), 0);
    CHECK_EQ(run_cli("verify " + repo, log), 0);
    CHECK_EQ(run_cli("restore " + repo + " latest " + out, log), 0);
    const std::string diff = compare_trees(tmp / "src", tmp / "out");
    if (!diff.empty()) std::cerr << "    diff: " << diff << "\n";
    CHECK(diff.empty());

    CHECK(run_cli("restore " + repo + " latest " + out, log) != 0);        // target not empty
    CHECK(run_cli("restore " + repo + " deadbeef " + out + "2", log) != 0); // unknown snapshot
    CHECK(run_cli("backup " + repo, log) != 0);                            // usage error
    CHECK(run_cli("frobnicate", log) != 0);
    CHECK(run_cli("init " + repo + "x --avg 3000", log) != 0);             // avg not a power of two
}

int main(int argc, char** argv) {
    if (argc > 1) g_cli = argv[1];
    return testutil::run_all();
}
