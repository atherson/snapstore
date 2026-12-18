#include "snapstore/engine.hpp"

#include <chrono>
#include <fstream>
#include <future>
#include <thread>

#include "snapstore/thread_pool.hpp"

namespace snapstore {
namespace {

using Clock = std::chrono::steady_clock;

unsigned effective_threads(unsigned requested) {
    if (requested != 0) return requested;
    const unsigned hc = std::thread::hardware_concurrency();
    return hc != 0 ? hc : 4;
}

std::uint32_t perms_of(const fs::file_status& st) { return static_cast<std::uint32_t>(st.permissions()) & 0777U; }

struct FileOutcome {
    std::vector<ChunkRef> chunks;
    std::uint64_t size = 0;
    std::uint64_t new_chunks = 0;
    std::uint64_t new_bytes = 0;
    std::string source_error;  // non-empty: the file could not be read; skip it
};

// Source-side problems become a per-file warning. Repository-side problems (failed chunk
// writes) and interrupts propagate as exceptions and abort the whole backup, because other
// files may already have been deduplicated against a chunk that failed to persist.
FileOutcome process_file(const fs::path& path, const FastCdc& cdc, Repository& repo) {
    FileOutcome out;
    if (interrupted()) throw Interrupted();
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        out.source_error = "cannot open file";
        return out;
    }
    try {
        cdc.for_each_chunk(in, [&](std::span<const std::uint8_t> chunk) {
            if (interrupted()) throw Interrupted();
            const Digest d = Sha256::hash(chunk);
            if (repo.put_chunk(d, chunk)) {
                ++out.new_chunks;
                out.new_bytes += chunk.size();
            }
            out.chunks.push_back(ChunkRef{d, static_cast<std::uint32_t>(chunk.size())});
            out.size += chunk.size();
        });
    } catch (const SourceError& e) {
        out.source_error = e.what();
        out.chunks.clear();
        out.size = 0;
    }
    return out;
}

void restore_file(const Repository& repo, const fs::path& dest, const Entry& e) {
    {
        std::ofstream out(dest, std::ios::binary | std::ios::trunc);
        if (!out) throw IoError("cannot create " + dest.string());
        for (const ChunkRef& c : e.chunks) {
            if (interrupted()) throw Interrupted();
            const auto data = repo.read_chunk(c.hash);
            if (data.size() != c.length) throw CorruptionError("chunk length mismatch in " + e.path);
            out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
        out.flush();
        out.close();
        if (out.fail()) throw IoError("write failed: " + dest.string());
    }
    fs::permissions(dest, static_cast<fs::perms>(e.mode & 0777U), fs::perm_options::replace);
    std::error_code ec;
    fs::last_write_time(dest, unix_ns_to_file_time(e.mtime_ns), ec);  // best effort
}

}  // namespace

BackupResult backup(Repository& repo, const fs::path& source, const BackupOptions& opts) {
    const auto t0 = Clock::now();
    std::error_code ec;
    if (!fs::is_directory(source, ec)) throw std::runtime_error("source is not a directory: " + source.string());
    const fs::path root = fs::canonical(source);
    const fs::path repo_root = repo.root();

    const FastCdc cdc(repo.chunker_config());
    BackupResult res;
    std::vector<Entry> entries;
    struct Pending {
        std::size_t index;
        std::future<FileOutcome> fut;
    };
    std::vector<Pending> pending;
    // Declared after everything the tasks reference, so it is destroyed (and drained) first.
    ThreadPool pool(effective_threads(opts.threads));

    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    if (ec) throw std::runtime_error("cannot read " + root.string() + ": " + ec.message());
    const fs::recursive_directory_iterator end;

    auto advance = [&] {
        it.increment(ec);
        if (ec) {
            res.warnings.push_back("directory walk stopped early: " + ec.message());
            ec.clear();
            it = fs::recursive_directory_iterator();
        }
    };

    while (it != end) {
        if (interrupted()) throw Interrupted();
        const fs::path path = it->path();
        if (path == repo_root) {  // never back up the repository into itself
            it.disable_recursion_pending();
            advance();
            continue;
        }
        const std::string rel = path.lexically_relative(root).generic_string();
        const fs::file_status st = fs::symlink_status(path, ec);
        if (ec) {
            res.warnings.push_back(rel + ": " + ec.message());
            ec.clear();
            advance();
            continue;
        }
        if (!is_safe_relative_path(rel)) {
            res.warnings.push_back(rel + ": unsupported path, skipped");
            advance();
            continue;
        }

        Entry e;
        e.path = rel;
        e.mode = perms_of(st);
        if (fs::is_directory(st)) {
            e.type = EntryType::Directory;
            const auto mt = fs::last_write_time(path, ec);
            e.mtime_ns = ec ? 0 : file_time_to_unix_ns(mt);
            ec.clear();
            entries.push_back(std::move(e));
        } else if (fs::is_symlink(st)) {
            e.type = EntryType::Symlink;
            const fs::path target = fs::read_symlink(path, ec);
            if (ec) {
                res.warnings.push_back(rel + ": cannot read symlink: " + ec.message());
                ec.clear();
            } else {
                e.link_target = target.generic_string();
                entries.push_back(std::move(e));
            }
        } else if (fs::is_regular_file(st)) {
            e.type = EntryType::File;
            const auto mt = fs::last_write_time(path, ec);
            e.mtime_ns = ec ? 0 : file_time_to_unix_ns(mt);
            ec.clear();
            pending.push_back({entries.size(), pool.submit([&cdc, &repo, path] { return process_file(path, cdc, repo); })});
            entries.push_back(std::move(e));
        } else {
            res.warnings.push_back(rel + ": special file, skipped");
        }
        advance();
    }

    // Join every task first so that an exception below cannot leave work running against
    // objects that are about to be destroyed.
    for (auto& p : pending) p.fut.wait();

    std::vector<bool> drop(entries.size(), false);
    for (auto& p : pending) {
        FileOutcome o = p.fut.get();  // rethrows fatal (repository-side) errors
        Entry& e = entries[p.index];
        if (!o.source_error.empty()) {
            res.warnings.push_back(e.path + ": " + o.source_error);
            drop[p.index] = true;
            continue;
        }
        e.size = o.size;
        e.chunks = std::move(o.chunks);
        res.chunks_total += e.chunks.size();
        res.chunks_new += o.new_chunks;
        res.bytes_new += o.new_bytes;
        res.logical_bytes += e.size;
    }

    Manifest m;
    m.created_ns = unix_time_ns();
    m.chunker = repo.chunker_config();
    m.entries.reserve(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (drop[i]) continue;
        switch (entries[i].type) {
            case EntryType::File: ++res.files; break;
            case EntryType::Directory: ++res.directories; break;
            case EntryType::Symlink: ++res.symlinks; break;
        }
        m.entries.push_back(std::move(entries[i]));
    }
    m.canonicalize();
    if (interrupted()) throw Interrupted();
    res.snapshot_id = repo.save_snapshot(m);
    res.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
    return res;
}

RestoreResult restore(const Repository& repo, std::string_view snapshot, const fs::path& target,
                      const RestoreOptions& opts) {
    const auto t0 = Clock::now();
    RestoreResult res;
    res.snapshot_id = repo.resolve_snapshot_id(snapshot);
    const Manifest m = repo.load_snapshot(res.snapshot_id);

    std::error_code ec;
    if (fs::exists(target, ec)) {
        if (!fs::is_directory(target, ec)) throw std::runtime_error("restore target is not a directory: " + target.string());
        if (!fs::is_empty(target, ec)) throw std::runtime_error("restore target is not empty: " + target.string());
    } else {
        fs::create_directories(target);
    }
    const fs::path root = fs::canonical(target);

    // 1. Directories and parent directories (single-threaded, so workers never race on mkdir).
    for (const Entry& e : m.entries) {
        const fs::path p = root / e.path;
        fs::create_directories(e.type == EntryType::Directory ? p : p.parent_path());
        if (e.type == EntryType::Directory) ++res.directories;
    }

    // 2. Regular files in parallel. Symlinks are created only afterwards, so no manifest entry
    //    can ever be written *through* a symlink that the manifest itself created.
    {
        ThreadPool pool(effective_threads(opts.threads));
        std::vector<std::future<void>> futs;
        for (const Entry& e : m.entries) {
            if (e.type != EntryType::File) continue;
            futs.push_back(pool.submit([&repo, &root, &e] { restore_file(repo, root / e.path, e); }));
            ++res.files;
            res.bytes += e.size;
        }
        for (auto& f : futs) f.wait();
        for (auto& f : futs) f.get();
    }

    // 3. Symlinks.
    for (const Entry& e : m.entries) {
        if (e.type != EntryType::Symlink) continue;
        fs::create_symlink(e.link_target, root / e.path);
        ++res.symlinks;
    }

    // 4. Directory permissions and mtimes, deepest first, once nothing else will touch them.
    for (auto it = m.entries.rbegin(); it != m.entries.rend(); ++it) {
        if (it->type != EntryType::Directory) continue;
        const fs::path p = root / it->path;
        fs::permissions(p, static_cast<fs::perms>(it->mode & 0777U), fs::perm_options::replace);
        fs::last_write_time(p, unix_ns_to_file_time(it->mtime_ns), ec);  // best effort
    }

    res.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
    return res;
}

}  // namespace snapstore
