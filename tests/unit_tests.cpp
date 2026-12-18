// Unit tests: SHA-256 vectors, FastCDC properties, byte codec, manifest codec, thread pool.

#include <atomic>
#include <numeric>
#include <set>
#include <sstream>

#include "snapstore/bytes.hpp"
#include "snapstore/fastcdc.hpp"
#include "snapstore/manifest.hpp"
#include "snapstore/sha256.hpp"
#include "snapstore/thread_pool.hpp"
#include "test_util.hpp"

using namespace snapstore;
using namespace testutil;

namespace {
std::string sha_hex(std::string_view s) {
    return to_hex(Sha256::hash(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size())));
}
}  // namespace

TEST(sha256_known_vectors) {
    CHECK_EQ(sha_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK_EQ(sha_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK_EQ(sha_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
             "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK_EQ(sha_hex(std::string(1'000'000, 'a')), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(sha256_incremental_matches_oneshot) {
    const auto data = random_bytes(100'000, 7);
    const Digest expected = Sha256::hash(data);
    std::mt19937_64 g(1);
    for (int round = 0; round < 20; ++round) {
        Sha256 h;
        std::size_t pos = 0;
        while (pos < data.size()) {
            const std::size_t n = std::min<std::size_t>(g() % 200 + 1, data.size() - pos);
            h.update(std::span<const std::uint8_t>(data).subspan(pos, n));
            pos += n;
        }
        CHECK(h.finalize() == expected);
    }
    // Lengths around the 55/56/63/64-byte padding boundaries.
    for (std::size_t n = 50; n < 140; ++n) {
        const auto d = random_bytes(n, n);
        Sha256 h;
        h.update(std::span<const std::uint8_t>(d).first(n / 2));
        h.update(std::span<const std::uint8_t>(d).subspan(n / 2));
        CHECK(h.finalize() == Sha256::hash(d));
    }
}

TEST(hex_roundtrip) {
    const Digest d = Sha256::hash(random_bytes(10, 1));
    const auto back = digest_from_hex(to_hex(d));
    CHECK(back.has_value());
    CHECK(back && *back == d);
    CHECK(!digest_from_hex("zz").has_value());
    CHECK(!digest_from_hex(std::string(64, 'g')).has_value());
    CHECK(digest_from_hex(std::string(64, 'A')).has_value());
}

TEST(chunker_config_validation) {
    CHECK_THROWS(FastCdc(ChunkerConfig{0, 1024, 4096}));
    CHECK_THROWS(FastCdc(ChunkerConfig{1024, 1024, 4096}));
    CHECK_THROWS(FastCdc(ChunkerConfig{512, 3000, 8192}));  // avg not a power of two
    CHECK_THROWS(FastCdc(ChunkerConfig{512, 4096, 4096}));
    CHECK_THROWS(FastCdc(ChunkerConfig{1024, 4096, 1U << 27}));
    FastCdc ok(ChunkerConfig{1024, 4096, 16384});
    CHECK_EQ(ok.config().avg_size, 4096U);
}

TEST(chunker_respects_bounds_and_covers_input) {
    for (const ChunkerConfig cfg : {ChunkerConfig{4096, 16384, 65536}, ChunkerConfig{256, 1024, 4096}, ChunkerConfig{64, 256, 1024}}) {
        const FastCdc cdc(cfg);
        const auto data = random_bytes(3'000'000, 42);
        const auto lens = cdc.split(data);
        CHECK_EQ(std::accumulate(lens.begin(), lens.end(), std::size_t{0}), data.size());
        for (std::size_t i = 0; i < lens.size(); ++i) {
            CHECK(lens[i] <= cfg.max_size);
            if (i + 1 < lens.size()) CHECK(lens[i] >= cfg.min_size);
        }
        CHECK(lens == cdc.split(data));  // deterministic
        const double mean = static_cast<double>(data.size()) / static_cast<double>(lens.size());
        CHECK(mean > cfg.avg_size * 0.5 && mean < cfg.avg_size * 2.0);
    }
}

TEST(chunker_edge_cases) {
    const FastCdc cdc(ChunkerConfig{4096, 16384, 65536});
    CHECK(cdc.split({}).empty());
    const std::vector<std::uint8_t> one(1, 0xAB);
    CHECK_EQ(cdc.split(one).size(), std::size_t{1});
    const std::vector<std::uint8_t> zeros(1'000'000, 0);  // degenerate input must still obey max_size
    for (const std::size_t n : cdc.split(zeros)) CHECK(n >= 1 && n <= 65536);
    std::istringstream empty_stream{std::string()};
    int calls = 0;
    cdc.for_each_chunk(empty_stream, [&](std::span<const std::uint8_t>) { ++calls; });
    CHECK_EQ(calls, 0);
}

TEST(chunker_streaming_matches_in_memory) {
    const FastCdc cdc(ChunkerConfig{4096, 16384, 65536});
    for (const std::size_t size : {std::size_t{0}, std::size_t{1}, std::size_t{4096}, std::size_t{65537}, std::size_t{3'500'000}}) {
        const auto data = random_bytes(size, size + 1);
        const std::string s(reinterpret_cast<const char*>(data.data()), data.size());
        std::istringstream in(s);
        std::vector<std::size_t> streamed;
        std::vector<std::uint8_t> rebuilt;
        cdc.for_each_chunk(in, [&](std::span<const std::uint8_t> c) {
            streamed.push_back(c.size());
            rebuilt.insert(rebuilt.end(), c.begin(), c.end());
        });
        CHECK(streamed == cdc.split(data));
        CHECK(rebuilt == data);
    }
}

TEST(chunker_resynchronizes_after_insertion) {
    // The defining property of CDC: inserting bytes only disturbs chunks near the edit.
    const FastCdc cdc(ChunkerConfig{4096, 16384, 65536});
    const auto a = random_bytes(2'000'000, 99);
    std::vector<std::uint8_t> b = a;
    const auto ins = random_bytes(37, 5);
    b.insert(b.begin() + 1'000'000, ins.begin(), ins.end());

    auto chunk_set = [&](const std::vector<std::uint8_t>& d) {
        std::set<Digest> s;
        std::size_t pos = 0;
        for (const std::size_t n : cdc.split(d)) {
            s.insert(Sha256::hash(std::span<const std::uint8_t>(d).subspan(pos, n)));
            pos += n;
        }
        return s;
    };
    const auto sa = chunk_set(a);
    const auto sb = chunk_set(b);
    std::size_t shared = 0;
    for (const auto& d : sa) shared += sb.contains(d) ? 1 : 0;
    CHECK(static_cast<double>(shared) / static_cast<double>(sa.size()) > 0.9);
}

TEST(byte_codec_roundtrip) {
    ByteWriter w;
    const std::uint64_t vals[] = {0, 1, 127, 128, 300, 16383, 16384, 0xFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL};
    for (auto v : vals) w.varint(v);
    w.u8(0xAB);
    w.u16(0xBEEF);
    w.u32(0xDEADBEEF);
    w.u64(0x0123456789ABCDEFULL);
    w.str("héllo");
    ByteReader r(w.data());
    for (auto v : vals) CHECK_EQ(r.varint(), v);
    CHECK_EQ(r.u8(), 0xAB);
    CHECK_EQ(r.u16(), 0xBEEF);
    CHECK_EQ(r.u32(), 0xDEADBEEFU);
    CHECK_EQ(r.u64(), 0x0123456789ABCDEFULL);
    CHECK_EQ(r.str(), "héllo");
    CHECK_EQ(r.remaining(), std::size_t{0});
    CHECK_THROWS(r.u8());
    const std::vector<std::uint8_t> bad(11, 0xFF);  // unterminated varint
    ByteReader rb(bad);
    CHECK_THROWS(rb.varint());
    ByteWriter w2;
    w2.varint(1000);  // claims 1000 bytes of string data, provides none
    ByteReader r2(w2.data());
    CHECK_THROWS(r2.str());
}

namespace {
Manifest sample_manifest() {
    Manifest m;
    m.created_ns = 1'700'000'000'123'456'789ULL;
    m.chunker = ChunkerConfig{1024, 4096, 16384};
    Entry d;
    d.type = EntryType::Directory;
    d.path = "dir";
    d.mode = 0755;
    d.mtime_ns = 5;
    Entry f;
    f.type = EntryType::File;
    f.path = "dir/file.bin";
    f.mode = 0644;
    f.mtime_ns = 123456789;
    f.chunks = {{Sha256::hash(random_bytes(10, 1)), 1000}, {Sha256::hash(random_bytes(10, 2)), 2500}};
    f.size = 3500;
    Entry e;
    e.type = EntryType::File;
    e.path = "empty";
    e.mode = 0600;
    Entry l;
    l.type = EntryType::Symlink;
    l.path = "link";
    l.link_target = "dir/file.bin";
    l.mode = 0777;
    m.entries = {d, f, e, l};
    m.canonicalize();
    return m;
}

void reseal(std::vector<std::uint8_t>& blob) {
    blob.resize(blob.size() - 32);
    const Digest d = Sha256::hash(blob);
    blob.insert(blob.end(), d.begin(), d.end());
}
}  // namespace

TEST(manifest_roundtrip_is_deterministic) {
    const Manifest m = sample_manifest();
    const auto a = m.serialize();
    const auto b = sample_manifest().serialize();
    CHECK(a == b);
    CHECK_EQ(std::string(reinterpret_cast<const char*>(a.data()), 8), "SNAPMNFT");
    const Manifest back = Manifest::parse(a);
    CHECK(back.entries == m.entries);
    CHECK_EQ(back.created_ns, m.created_ns);
    CHECK(back.chunker == m.chunker);
    CHECK(back.serialize() == a);
    CHECK_EQ(back.logical_size(), std::uint64_t{3500});
    CHECK(Manifest::id_of(a) == Sha256::hash(std::span<const std::uint8_t>(a).first(a.size() - 32)));
}

TEST(manifest_rejects_malformed_input) {
    const auto good = sample_manifest().serialize();

    CHECK_THROWS(Manifest::parse({}));
    CHECK_THROWS(Manifest::parse(std::span<const std::uint8_t>(good).first(good.size() - 1)));
    CHECK_THROWS(Manifest::parse(std::span<const std::uint8_t>(good).first(40)));

    auto flipped = good;  // any bit flip must be caught by the checksum
    flipped[good.size() / 2] ^= 0x01;
    CHECK_THROWS(Manifest::parse(flipped));

    auto bad_magic = good;  // valid checksum, wrong magic
    bad_magic[0] = 'X';
    reseal(bad_magic);
    CHECK_THROWS(Manifest::parse(bad_magic));

    auto bad_version = good;
    bad_version[8] = 9;
    reseal(bad_version);
    CHECK_THROWS(Manifest::parse(bad_version));

    auto trailing = good;  // extra byte before the trailer
    trailing.insert(trailing.end() - 32, 0x00);
    reseal(trailing);
    CHECK_THROWS(Manifest::parse(trailing));
}

TEST(manifest_rejects_path_traversal) {
    CHECK(is_safe_relative_path("a/b/c.txt"));
    CHECK(is_safe_relative_path("..hidden/x"));
    CHECK(!is_safe_relative_path(""));
    CHECK(!is_safe_relative_path("/etc/passwd"));
    CHECK(!is_safe_relative_path("a/../b"));
    CHECK(!is_safe_relative_path(".."));
    CHECK(!is_safe_relative_path("a//b"));
    CHECK(!is_safe_relative_path("a/"));
    CHECK(!is_safe_relative_path("./a"));

    Manifest m;
    m.chunker = ChunkerConfig{1024, 4096, 16384};
    Entry d;
    d.type = EntryType::Directory;
    d.path = "xy";
    d.mode = 0755;
    m.entries = {d};
    auto blob = m.serialize();
    const auto it = std::search(blob.begin(), blob.end(), std::begin("xy"), std::end("xy") - 1);
    CHECK(it != blob.end());
    *it = '.';
    *(it + 1) = '.';
    reseal(blob);
    CHECK_THROWS(Manifest::parse(blob));  // "..": correct checksum, hostile path
}

TEST(manifest_serialize_requires_canonical_order) {
    Manifest m = sample_manifest();
    std::swap(m.entries.front(), m.entries.back());
    CHECK_THROWS(m.serialize());
    m.entries.push_back(m.entries.front());
    CHECK_THROWS(m.canonicalize());  // duplicate path
}

TEST(thread_pool_runs_all_tasks) {
    ThreadPool pool(4);
    std::vector<std::future<int>> futs;
    for (int i = 0; i < 1000; ++i) futs.push_back(pool.submit([i] { return i * 2; }));
    long long sum = 0;
    for (auto& f : futs) sum += f.get();
    CHECK_EQ(sum, 999LL * 1000LL);
}

TEST(thread_pool_propagates_exceptions) {
    ThreadPool pool(2);
    auto f = pool.submit([]() -> int { throw std::runtime_error("boom"); });
    CHECK_THROWS(f.get());
    CHECK_EQ(pool.submit([] { return 7; }).get(), 7);  // pool still healthy
}

TEST(thread_pool_drains_queue_on_destruction) {
    std::atomic<int> counter{0};
    {
        ThreadPool pool(2);
        for (int i = 0; i < 200; ++i) (void)pool.submit([&counter] { counter.fetch_add(1); });
    }  // destructor must finish all queued work
    CHECK_EQ(counter.load(), 200);
}

int main() { return testutil::run_all(); }
