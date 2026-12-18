#include "snapstore/repository.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <unordered_map>

#include "snapstore/bytes.hpp"

namespace snapstore {
namespace {

constexpr std::array<std::uint8_t, 8> kRepoMagic{'S', 'N', 'A', 'P', 'R', 'E', 'P', 'O'};
constexpr std::uint16_t kRepoVersion = 1;
constexpr const char* kConfigName = "snapstore.repo";
constexpr const char* kSnapExt = ".snap";

std::vector<std::uint8_t> encode_config(const ChunkerConfig& c) {
    ByteWriter w;
    w.bytes(kRepoMagic);
    w.u16(kRepoVersion);
    w.u16(0);
    w.u32(c.min_size);
    w.u32(c.avg_size);
    w.u32(c.max_size);
    return w.take();
}

ChunkerConfig decode_config(std::span<const std::uint8_t> bytes) {
    ByteReader r(bytes);
    const auto magic = r.bytes(kRepoMagic.size());
    if (!std::equal(magic.begin(), magic.end(), kRepoMagic.begin())) throw FormatError("not a snapstore repository (bad magic)");
    const std::uint16_t version = r.u16();
    if (version != kRepoVersion) throw FormatError("unsupported repository version " + std::to_string(version));
    (void)r.u16();
    ChunkerConfig c;
    c.min_size = r.u32();
    c.avg_size = r.u32();
    c.max_size = r.u32();
    try {
        c.validate();
    } catch (const std::invalid_argument& e) {
        throw FormatError(std::string("invalid repository chunker parameters: ") + e.what());
    }
    return c;
}

std::string shard_name(unsigned i) {
    static constexpr char kDigits[] = "0123456789abcdef";
    return std::string{kDigits[i >> 4], kDigits[i & 0xF]};
}

void ensure_layout(const fs::path& root) {
    fs::create_directories(root / "snapshots");
    fs::create_directories(root / "tmp");
    // All 256 shards are created up front so concurrent writers never race on mkdir.
    for (unsigned i = 0; i < 256; ++i) fs::create_directories(root / "objects" / shard_name(i));
}

bool is_hex(std::string_view s) {
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
}

/// Visits every well-formed object file: fn(path, digest, size).
template <class Fn>
void for_each_object(const fs::path& root, Fn&& fn) {
    for (unsigned i = 0; i < 256; ++i) {
        const std::string shard = shard_name(i);
        const fs::path dir = root / "objects" / shard;
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        for (const auto& de : fs::directory_iterator(dir)) {
            if (!de.is_regular_file()) continue;
            const auto d = digest_from_hex(shard + de.path().filename().string());
            if (!d) continue;  // ignore foreign files
            fn(de.path(), *d, static_cast<std::uint64_t>(de.file_size()));
        }
    }
}

template <class Fn>
void for_each_snapshot_file(const fs::path& root, Fn&& fn) {
    std::vector<fs::path> files;
    for (const auto& de : fs::directory_iterator(root / "snapshots"))
        if (de.is_regular_file() && de.path().extension() == kSnapExt) files.push_back(de.path());
    std::sort(files.begin(), files.end());
    for (const auto& p : files) fn(p);
}

}  // namespace

Repository::Repository(fs::path root, const ChunkerConfig& cfg) : root_(std::move(root)), cfg_(cfg) {
    for_each_object(root_, [this](const fs::path&, const Digest& d, std::uint64_t) { index_.insert(d); });
}

Repository Repository::init(const fs::path& root, const ChunkerConfig& cfg) {
    cfg.validate();
    std::error_code ec;
    if (fs::exists(root, ec)) {
        if (!fs::is_directory(root, ec)) throw IoError(root.string() + " exists and is not a directory");
        if (!fs::is_empty(root, ec)) throw IoError(root.string() + " is not empty; refusing to initialize");
    }
    fs::create_directories(root);
    ensure_layout(root);
    write_file_atomic(root / "tmp", root / kConfigName, encode_config(cfg));
    return Repository(fs::canonical(root), cfg);
}

Repository Repository::open(const fs::path& root) {
    std::error_code ec;
    if (!fs::is_regular_file(root / kConfigName, ec)) throw IoError(root.string() + " is not a snapstore repository");
    const ChunkerConfig cfg = decode_config(read_file(root / kConfigName));
    ensure_layout(root);
    return Repository(fs::canonical(root), cfg);
}

fs::path Repository::object_path(const Digest& d) const {
    const std::string hex = to_hex(d);
    return root_ / "objects" / hex.substr(0, 2) / hex.substr(2);
}

fs::path Repository::snapshot_path(const std::string& id) const { return root_ / "snapshots" / (id + kSnapExt); }

bool Repository::put_chunk(const Digest& hash, std::span<const std::uint8_t> data) {
    {
        // Reserve the hash under the lock; only the thread that inserted it writes the object.
        std::lock_guard lk(index_mutex_);
        if (!index_.insert(hash).second) return false;
    }
    try {
        write_file_atomic(root_ / "tmp", object_path(hash), data);
    } catch (...) {
        std::lock_guard lk(index_mutex_);
        index_.erase(hash);
        throw;
    }
    return true;
}

bool Repository::has_chunk(const Digest& hash) const {
    std::lock_guard lk(index_mutex_);
    return index_.contains(hash);
}

std::vector<std::uint8_t> Repository::read_chunk(const Digest& hash) const {
    std::vector<std::uint8_t> data;
    try {
        data = read_file(object_path(hash));
    } catch (const IoError&) {
        throw CorruptionError("missing chunk " + to_hex(hash));
    }
    if (Sha256::hash(data) != hash) throw CorruptionError("chunk " + to_hex(hash) + " failed its integrity check");
    return data;
}

std::string Repository::save_snapshot(const Manifest& manifest) {
    const std::vector<std::uint8_t> bytes = manifest.serialize();
    const std::string id = to_hex(Manifest::id_of(bytes));
    write_file_atomic(root_ / "tmp", snapshot_path(id), bytes);
    return id;
}

std::vector<SnapshotInfo> Repository::list_snapshots() const {
    std::vector<SnapshotInfo> out;
    for_each_snapshot_file(root_, [&](const fs::path& p) {
        const auto bytes = read_file(p);
        SnapshotInfo info;
        info.id = to_hex(Manifest::id_of(bytes));
        if (info.id != p.stem().string()) throw FormatError("snapshot file name does not match its checksum: " + p.string());
        const Manifest m = Manifest::parse(bytes);
        info.created_ns = m.created_ns;
        info.entry_count = m.entries.size();
        for (const Entry& e : m.entries)
            if (e.type == EntryType::File) ++info.file_count;
        info.logical_size = m.logical_size();
        out.push_back(std::move(info));
    });
    std::sort(out.begin(), out.end(), [](const SnapshotInfo& a, const SnapshotInfo& b) {
        return a.created_ns != b.created_ns ? a.created_ns < b.created_ns : a.id < b.id;
    });
    return out;
}

std::string Repository::resolve_snapshot_id(std::string_view spec) const {
    if (spec == "latest") {
        const auto all = list_snapshots();
        if (all.empty()) throw std::runtime_error("repository has no snapshots");
        return all.back().id;
    }
    std::string prefix(spec);
    std::transform(prefix.begin(), prefix.end(), prefix.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (prefix.size() < 4 || prefix.size() > 64 || !is_hex(prefix))
        throw std::runtime_error("invalid snapshot id '" + std::string(spec) + "' (need >= 4 hex chars or 'latest')");
    std::vector<std::string> matches;
    for_each_snapshot_file(root_, [&](const fs::path& p) {
        const std::string stem = p.stem().string();
        if (stem.compare(0, prefix.size(), prefix) == 0) matches.push_back(stem);
    });
    if (matches.empty()) throw std::runtime_error("no snapshot matches '" + std::string(spec) + "'");
    if (matches.size() > 1) throw std::runtime_error("snapshot id '" + std::string(spec) + "' is ambiguous");
    return matches.front();
}

Manifest Repository::load_snapshot(std::string_view spec) const {
    const std::string id = resolve_snapshot_id(spec);
    const auto bytes = read_file(snapshot_path(id));
    if (to_hex(Manifest::id_of(bytes)) != id) throw FormatError("snapshot " + id + " does not match its checksum");
    return Manifest::parse(bytes);
}

RepoStats Repository::stats() const {
    RepoStats s;
    for_each_snapshot_file(root_, [&](const fs::path& p) {
        const auto bytes = read_file(p);
        const Manifest m = Manifest::parse(bytes);
        ++s.snapshot_count;
        s.manifest_bytes += bytes.size();
        for (const Entry& e : m.entries) {
            if (e.type != EntryType::File) continue;
            ++s.file_refs;
            s.chunk_refs += e.chunks.size();
            s.logical_size += e.size;
        }
    });
    for_each_object(root_, [&](const fs::path&, const Digest&, std::uint64_t size) {
        ++s.unique_chunks;
        s.chunk_bytes += size;
    });
    return s;
}

VerifyReport Repository::verify() const {
    VerifyReport rep;
    std::unordered_map<Digest, std::uint64_t, DigestHasher> sizes;
    std::unordered_set<Digest, DigestHasher> referenced;

    for_each_object(root_, [&](const fs::path& p, const Digest& d, std::uint64_t size) {
        ++rep.chunks_checked;
        try {
            if (Sha256::hash(read_file(p)) != d) rep.problems.push_back("corrupt chunk " + to_hex(d));
            else sizes.emplace(d, size);
        } catch (const std::exception& e) {
            rep.problems.push_back("unreadable chunk " + to_hex(d) + ": " + e.what());
        }
    });

    for_each_snapshot_file(root_, [&](const fs::path& p) {
        ++rep.snapshots_checked;
        try {
            const auto bytes = read_file(p);
            if (to_hex(Manifest::id_of(bytes)) != p.stem().string())
                rep.problems.push_back("snapshot " + p.stem().string() + ": file name does not match checksum");
            const Manifest m = Manifest::parse(bytes);
            for (const Entry& e : m.entries) {
                for (const ChunkRef& c : e.chunks) {
                    referenced.insert(c.hash);
                    const auto it = sizes.find(c.hash);
                    if (it == sizes.end())
                        rep.problems.push_back("snapshot " + p.stem().string() + ": " + e.path + " references missing/corrupt chunk " + to_hex(c.hash));
                    else if (it->second != c.length)
                        rep.problems.push_back("snapshot " + p.stem().string() + ": " + e.path + " chunk " + to_hex(c.hash) + " has wrong length");
                }
            }
        } catch (const std::exception& e) {
            rep.problems.push_back("snapshot " + p.stem().string() + ": " + e.what());
        }
    });

    for (const auto& kv : sizes)
        if (!referenced.contains(kv.first)) ++rep.orphan_chunks;
    return rep;
}

}  // namespace snapstore
