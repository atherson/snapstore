#include "snapstore/manifest.hpp"

#include <algorithm>
#include <stdexcept>

namespace snapstore {
namespace {
constexpr std::size_t kHeaderSize = 8 + 2 + 2 + 8 + 12 + 8;  // magic, version, flags, created, chunker, count
constexpr std::size_t kMinEntrySize = 1 + 1 + 1 + 1 + 8;     // type, path len, >=1 path byte, mode, mtime
constexpr std::size_t kTrailerSize = 32;
constexpr std::size_t kChunkRefMinSize = 32 + 1;
}  // namespace

bool is_safe_relative_path(std::string_view p) {
    if (p.empty() || p.front() == '/') return false;
    std::size_t i = 0;
    while (i <= p.size()) {
        std::size_t j = p.find('/', i);
        if (j == std::string_view::npos) j = p.size();
        const std::string_view comp = p.substr(i, j - i);
        if (comp.empty() || comp == "." || comp == ".." || comp.find('\0') != std::string_view::npos) return false;
        i = j + 1;
    }
    return true;
}

void Manifest::canonicalize() {
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.path < b.path; });
    for (std::size_t i = 1; i < entries.size(); ++i)
        if (entries[i - 1].path == entries[i].path) throw std::logic_error("duplicate manifest path: " + entries[i].path);
}

std::uint64_t Manifest::logical_size() const noexcept {
    std::uint64_t total = 0;
    for (const Entry& e : entries)
        if (e.type == EntryType::File) total += e.size;
    return total;
}

std::vector<std::uint8_t> Manifest::serialize() const {
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!is_safe_relative_path(entries[i].path)) throw std::logic_error("unsafe manifest path: " + entries[i].path);
        if (i > 0 && !(entries[i - 1].path < entries[i].path)) throw std::logic_error("manifest entries are not canonical");
    }
    ByteWriter w;
    w.bytes(kManifestMagic);
    w.u16(kManifestVersion);
    w.u16(0);  // flags, reserved
    w.u64(created_ns);
    w.u32(chunker.min_size);
    w.u32(chunker.avg_size);
    w.u32(chunker.max_size);
    w.u64(entries.size());
    for (const Entry& e : entries) {
        w.u8(static_cast<std::uint8_t>(e.type));
        w.str(e.path);
        w.varint(e.mode & 0777U);
        w.u64(static_cast<std::uint64_t>(e.mtime_ns));
        switch (e.type) {
            case EntryType::File: {
                std::uint64_t sum = 0;
                for (const ChunkRef& c : e.chunks) sum += c.length;
                if (sum != e.size) throw std::logic_error("file size does not match chunk lengths: " + e.path);
                w.varint(e.size);
                w.varint(e.chunks.size());
                for (const ChunkRef& c : e.chunks) {
                    w.bytes(c.hash);
                    w.varint(c.length);
                }
                break;
            }
            case EntryType::Directory:
                break;
            case EntryType::Symlink:
                w.str(e.link_target);
                break;
        }
    }
    const Digest checksum = Sha256::hash(w.data());
    w.bytes(checksum);
    return w.take();
}

Digest Manifest::id_of(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kTrailerSize) throw FormatError("manifest too short");
    Digest d{};
    std::copy(bytes.end() - kTrailerSize, bytes.end(), d.begin());
    return d;
}

Manifest Manifest::parse(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kHeaderSize + kTrailerSize) throw FormatError("manifest too short");
    const auto body = bytes.first(bytes.size() - kTrailerSize);
    if (Sha256::hash(body) != id_of(bytes)) throw FormatError("manifest checksum mismatch");

    ByteReader r(body);
    const auto magic = r.bytes(kManifestMagic.size());
    if (!std::equal(magic.begin(), magic.end(), kManifestMagic.begin())) throw FormatError("bad manifest magic");
    const std::uint16_t version = r.u16();
    if (version != kManifestVersion) throw FormatError("unsupported manifest version " + std::to_string(version));
    if (r.u16() != 0) throw FormatError("unsupported manifest flags");

    Manifest m;
    m.created_ns = r.u64();
    m.chunker.min_size = r.u32();
    m.chunker.avg_size = r.u32();
    m.chunker.max_size = r.u32();
    try {
        m.chunker.validate();
    } catch (const std::invalid_argument& e) {
        throw FormatError(std::string("invalid chunker parameters: ") + e.what());
    }

    const std::uint64_t count = r.u64();
    if (count > r.remaining() / kMinEntrySize) throw FormatError("entry count exceeds manifest size");
    m.entries.reserve(static_cast<std::size_t>(count));

    for (std::uint64_t i = 0; i < count; ++i) {
        Entry e;
        const std::uint8_t type = r.u8();
        if (type > static_cast<std::uint8_t>(EntryType::Symlink)) throw FormatError("unknown entry type");
        e.type = static_cast<EntryType>(type);
        e.path = r.str();
        if (!is_safe_relative_path(e.path)) throw FormatError("unsafe path in manifest: " + e.path);
        if (!m.entries.empty() && !(m.entries.back().path < e.path))
            throw FormatError("manifest entries not strictly sorted at: " + e.path);
        e.mode = static_cast<std::uint32_t>(r.varint());
        if (e.mode > 0777U) throw FormatError("invalid mode bits");
        e.mtime_ns = static_cast<std::int64_t>(r.u64());
        switch (e.type) {
            case EntryType::File: {
                e.size = r.varint();
                const std::uint64_t nchunks = r.varint();
                if (nchunks > r.remaining() / kChunkRefMinSize) throw FormatError("chunk count exceeds manifest size");
                e.chunks.reserve(static_cast<std::size_t>(nchunks));
                std::uint64_t sum = 0;
                for (std::uint64_t c = 0; c < nchunks; ++c) {
                    ChunkRef ref;
                    const auto h = r.bytes(ref.hash.size());
                    std::copy(h.begin(), h.end(), ref.hash.begin());
                    const std::uint64_t len = r.varint();
                    if (len == 0 || len > m.chunker.max_size) throw FormatError("chunk length out of range");
                    ref.length = static_cast<std::uint32_t>(len);
                    sum += len;
                    e.chunks.push_back(ref);
                }
                if (sum != e.size) throw FormatError("file size does not match chunk lengths: " + e.path);
                break;
            }
            case EntryType::Directory:
                break;
            case EntryType::Symlink:
                e.link_target = r.str();
                break;
        }
        m.entries.push_back(std::move(e));
    }
    if (r.remaining() != 0) throw FormatError("trailing bytes in manifest");
    return m;
}

}  // namespace snapstore
