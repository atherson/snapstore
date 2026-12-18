# snapstore

**Deduplicating snapshot backups in modern C++20 — content-defined chunking (FastCDC), a content-addressable object store, and zero third-party dependencies.**

Traditional backups copy a whole file when a few bytes change. `snapstore` splits every file into variable-sized chunks at *content-defined* boundaries, stores each unique chunk exactly once (named by its SHA-256), and describes each snapshot with a small binary manifest. Editing the middle of a 32 MiB file re-stores a couple of chunks, not 32 MiB.

```
$ snapstore init   ~/backups
$ snapstore backup ~/backups ~/projects     # first run: everything is new
$ snapstore backup ~/backups ~/projects     # later runs: only changed chunks are stored
$ snapstore stats  ~/backups
$ snapstore restore ~/backups latest /tmp/restored
```

## Highlights

- **FastCDC** with a Gear rolling hash, normalized chunking and cut-point skipping; configurable min/avg/max sizes (default 4 KiB / 16 KiB / 64 KiB).
- **Self-contained SHA-256** (FIPS 180-4, verified against NIST vectors). No OpenSSL, no Boost, no package manager: `cmake` and a C++20 compiler are enough.
- **Parallel pipeline** on a fixed-size `std::jthread` pool with `std::stop_token` shutdown; thread-safe chunk index guarantees each distinct chunk is written exactly once.
- **Git-style sharded object store** (`objects/ab/cdef…`) with atomic writes (temp file + rename).
- **Compact, deterministic, checksummed binary manifests** with magic bytes and a version header. The snapshot ID *is* the manifest's SHA-256.
- **Integrity everywhere:** every chunk is re-hashed on restore; manifests are verified on load; `snapstore verify` audits the whole repository.
- **Hardened restore:** manifest paths are validated (no absolute paths, no `..`), symlinks are created last so nothing is ever written *through* one, and the target must be empty.
- **RAII throughout**, no raw `new`/`delete`; builds clean with `-Wall -Wextra -Wpedantic -Werror -O3`.
- Test suite (unit + integration + CLI) passes under the normal build, **AddressSanitizer + UBSan**, and **ThreadSanitizer**.

## Build

Requirements: CMake ≥ 3.16 and a C++20 compiler with `<jthread>`/`<stop_token>` (developed and tested with GCC 13.3 on Linux).

```bash
cmake -S . -B build            # Release (-O3) by default
cmake --build build -j
ctest --test-dir build --output-on-failure
sudo cmake --install build     # optional: installs `snapstore` into <prefix>/bin
```

Useful options: `-DSNAPSTORE_WERROR=ON`, `-DSNAPSTORE_SANITIZER=address` or `=thread` (use `-DCMAKE_BUILD_TYPE=Debug` with them).

## Usage

```
snapstore init    <repo> [--min SIZE] [--avg SIZE] [--max SIZE]
snapstore backup  <repo> <source_dir> [-j N]
snapstore restore <repo> <snapshot_id|latest> <target_dir> [-j N]
snapstore stats   <repo>
snapstore list    <repo>
snapstore verify  <repo>
```

- Sizes accept `K`/`M`/`G` suffixes; `--avg` must be a power of two. Chunk parameters are fixed per repository at `init` (changing them would defeat deduplication).
- Snapshot IDs are 64 hex characters; any unique prefix of ≥ 4 characters or the word `latest` works.
- `restore` refuses to write into a non-empty directory.
- Exit codes: `0` ok · `1` error · `2` usage · `3` backup finished but some files were unreadable (listed as warnings; the snapshot omits them) · `130` interrupted (Ctrl-C). An interrupted backup never writes a snapshot.

### Example session

A 134 MiB tree (4×24 MiB "videos", a 32 MiB database file, 300 small source files) was backed up. Then 4 KiB were **inserted into the middle** of the database, three source files were appended to, and one file was added. Measured on a 1-vCPU Linux sandbox:

```
$ snapstore backup repo src
Snapshot b423ed82…
  read:  133.88 MiB in 7680 chunks
  new:   133.88 MiB in 7680 chunks (0 chunks deduplicated)
  time:  1.01 s (132.99 MiB/s)

$ snapstore backup repo src          # after the edits
Snapshot add26cf9…
  read:  133.90 MiB in 7681 chunks
  new:   90.53 KiB in 7 chunks (7674 chunks deduplicated)

$ snapstore stats repo
Snapshots         : 2
Logical size      : 267.78 MiB (280791170 bytes)
Physical size     : 134.50 MiB (141031498 bytes)
  chunk store     : 133.97 MiB (140480644 bytes) in 7687 unique chunks
  manifests       : 537.94 KiB (550854 bytes)
Dedup ratio       : 1.99x
Space saved       : 49.8%
```

`restore latest` followed by `diff -r` against the source reported no differences. (With *N* snapshots of a slowly changing tree the ratio approaches *N*×.)

*Logical size* is what full, non-deduplicated copies of every snapshot would occupy; *physical size* is the object store plus manifests; *dedup ratio* = logical ÷ physical.

## How it works

### Content-defined chunking (FastCDC)

Fixed-size chunking fails on insertions: add one byte at the start of a file and every later block shifts, so nothing matches the previous backup. Content-defined chunking instead places boundaries where the *data itself* says so, so boundaries move with the content and re-synchronize right after an edit.

`snapstore` implements FastCDC (Xia et al., USENIX ATC '16) with three ideas:

1. **Gear rolling hash.** For each byte `b`: `fp = (fp << 1) + GEAR[b]`, where `GEAR` is a table of 256 random 64-bit words. One shift, one add, one table lookup per byte; no multiplications or sliding-window bookkeeping. Because of the left shift, a byte's influence leaves the fingerprint after 64 steps, so `fp` depends only on the last 64 bytes. The table is generated at compile time from a fixed SplitMix64 seed, so chunk boundaries are identical on every machine and build.
2. **Cut-point skipping.** No boundary is allowed before `min_size`, so those bytes are not hashed at all. It speeds chunking and removes tiny chunks.
3. **Normalized chunking.** A cut happens when `(fp & mask) == 0`. Before reaching the average size a *stricter* mask (`log2(avg)+2` one-bits) is used, afterwards a *looser* mask (`log2(avg)−2` bits). Chunk sizes cluster around `avg_size` instead of following the long-tailed exponential distribution of a single mask, which improves deduplication and bounds metadata. `max_size` forces a cut.

```
next_cut(data):
    if len <= min:  return len
    limit  = min(len, max);  normal = min(avg, limit)
    fp = 0
    for i in [min, normal):  fp = (fp<<1) + GEAR[data[i]];  if (fp & MASK_STRICT) == 0: return i+1
    for i in [normal, limit): fp = (fp<<1) + GEAR[data[i]]; if (fp & MASK_LOOSE ) == 0: return i+1
    return limit
```

Implementation notes: masks are taken from the *high* bits of `fp` (the bits that mix the longest history); the fingerprint restarts at zero at `min_size` after each cut, so a boundary depends only on the bytes since the previous boundary. Files are streamed through a bounded buffer (≥ 1 MiB per worker), and the streaming and in-memory paths are tested to produce identical boundaries.

### Pipeline

```
 walk tree ──► [ thread pool: one task per file ] ──► collect results ──► manifest ──► snapshots/<id>.snap
                 read ► FastCDC ► SHA-256 ► put_chunk(hash, bytes)
                                              │  mutex-guarded index: first thread to insert a hash
                                              │  writes objects/ab/cdef… (tmp file + atomic rename)
```

- Files are chunked, hashed and stored in parallel; the chunk index is a `std::unordered_set` behind a mutex that is held only for the insert, never during I/O.
- The manifest is written **last** and atomically. A crashed or interrupted backup can leave unreferenced chunks (reported by `verify` as harmless "unreferenced chunks") but never a snapshot pointing at missing data.
- Unreadable *source* files become warnings (exit code 3). Failed *repository* writes abort the backup, because another file may already have been deduplicated against the chunk that failed to persist.

### Repository layout

```
repo/
├── snapstore.repo            "SNAPREPO", version, min/avg/max chunk size
├── objects/
│   ├── 00/ … ff/             256 shards, created up front (no mkdir races)
│   │   └── <62 hex chars>    raw chunk bytes; name = SHA-256 minus its first byte
├── snapshots/
│   └── <64 hex>.snap         serialized manifest; name = its own SHA-256
└── tmp/                      staging for atomic writes
```

### Manifest binary format (v1)

All integers are little-endian. `varint` is unsigned LEB128. Entries are sorted by path (byte order), so equal trees always produce byte-identical manifests.

```
Header (40 bytes)
  0   8   magic            "SNAPMNFT"
  8   2   version          u16 = 1
  10  2   flags            u16 = 0 (reserved, must be 0)
  12  8   created_ns       u64  Unix time in nanoseconds
  20  4   chunk_min        u32
  24  4   chunk_avg        u32
  28  4   chunk_max        u32
  32  8   entry_count      u64

Entry × entry_count
  1       type             0 = file, 1 = directory, 2 = symlink
  var     path_len         varint
  …       path             UTF-8 bytes, '/'-separated, relative
  var     mode             varint, permission bits (0777 mask)
  8       mtime_ns         i64 as u64, ns since epoch (0 for symlinks)
  then, by type:
    file:     varint size, varint chunk_count,
              chunk_count × { 32-byte SHA-256, varint length }
    dir:      (nothing)
    symlink:  varint target_len, target bytes

Trailer (32 bytes)
  SHA-256 of every preceding byte  ── this is also the snapshot ID
```

`parse` rejects: wrong magic/version/flags, checksum mismatch, truncated or trailing data, unsorted or duplicate paths, unsafe paths (`/abs`, `..`, `.`, empty components), invalid chunker parameters, per-file chunk lengths that do not sum to the file size, and counts that exceed the remaining input (so a hostile manifest cannot trigger huge allocations). Cost: about 35 bytes per chunk reference (≈ 0.2 % of the data at 16 KiB average chunks) plus path and metadata per entry — the demo above: 538 KiB of manifests for two 134 MiB snapshots.

## Complexity

Let *N* = bytes in the source, *F* = files, *C* ≈ *N* / avg_size chunks, *U* = unique chunks in the repository, *p* = worker threads, *S* = snapshots.

| Operation | Time | Memory |
|---|---|---|
| Chunk one buffer (FastCDC) | O(n): one shift/add/lookup per byte after `min_size`; no backtracking | O(1) beyond the I/O buffer |
| Hash (SHA-256) | O(n) | O(1) |
| `backup` | O(*N*) bytes read, hashed and chunked, plus O(*C*) expected-O(1) index lookups; O(*N*/*p*) wall time when CPU-bound and *F* ≥ *p* | O(*p* · max(1 MiB, 2·max_size)) buffers + O(*U*) index (32-byte key + hash-set node, roughly 60–70 B per unique chunk) + O(*C* + *F*) manifest under construction |
| `restore` | O(*N*): every chunk is read and re-hashed | O(*p* · max_size) |
| `stats` / `list` | O(total manifest size) + one `stat` per object (`stats`) | O(one manifest) |
| `verify` | O(physical size): re-hashes every object | O(*U*) |
| Space on disk | ≤ one copy of each unique chunk + ≈ 35 B/chunk-reference per snapshot | |

Per-byte throughput is dominated by SHA-256 (portable C++, no SHA-NI/AVX) and disk I/O. The example above ran at roughly 100–130 MiB/s end to end on a single vCPU.

## Testing

`ctest` runs two executables (no test framework dependency):

- **`unit`** — SHA-256 NIST vectors and incremental/one-shot equivalence across padding boundaries; FastCDC bounds, determinism, average size, streaming ≡ in-memory, and **resynchronization after an insertion**; byte codec/varint edge cases; manifest round-trip determinism and rejection of truncated, bit-flipped, wrong-magic, wrong-version, trailing-garbage and path-traversal manifests; thread pool task execution, exception propagation and drain-on-destruction.
- **`integration`** — builds a varied tree (empty/1-byte/boundary-sized/multi-MiB files, nested and empty directories, Unicode names, exec bits, valid and dangling symlinks), then:
  backup → **modify** (mid-file insertion, append, edit, add, delete) → **incremental backup** (asserts only a handful of chunks are new) → restore both snapshots → **byte-for-byte comparison** of content, types, link targets, permissions and mtimes. Also covers: 1 vs 8 threads produce identical manifests and exactly-once chunk storage; re-opened repositories deduplicate; corrupted chunks and manifests are detected and never restored; restore safety checks; a repository placed inside the source tree; and the real CLI binary end to end (init/backup/stats/list/verify/restore and error exit codes).

## Design notes and limitations

- **Durability:** objects and manifests are written via temp file + atomic rename, but not `fsync`ed; a power loss shortly after a backup can lose that backup (`verify` will say so). Adding `fsync` is a small change in `write_file_atomic`.
- **No incremental scan:** every backup re-reads and re-hashes all source data (simple and robust; no reliance on mtimes). Skipping unchanged files by size+mtime would make no-change runs near-instant.
- **Parallelism is per file:** one huge file is chunked by a single thread. Splitting very large files into regions would need boundary reconciliation.
- **No retention/GC yet:** there is no `prune`/`delete`; unreferenced chunks from interrupted runs are only reported by `verify`.
- **No compression or encryption** of chunks; objects are raw bytes.
- **Metadata:** stores type, permission bits, mtime and symlink targets. Ownership, xattrs/ACLs and hard-link identity are not preserved; sockets/FIFOs/devices are skipped with a warning.
- **Platforms:** developed and tested on Linux with GCC 13; POSIX semantics (rename atomicity, symlinks) are assumed. The `file_clock` conversion has a fallback for standard libraries without C++20 `clock_cast`; the fallback compiles but has not been run on libc++.
- **Concurrent processes:** writes are idempotent (identical content → identical object name) and use unique temp names, so two backup processes on one repository should not corrupt each other, but this is not covered by tests.

## Project layout

```
snapstore/
├── CMakeLists.txt
├── README.md  LICENSE  .gitignore
├── .github/workflows/ci.yml
├── include/snapstore/
│   ├── bytes.hpp         little-endian + varint reader/writer (bounds-checked)
│   ├── util.hpp          errors, atomic file writes, formatting, time helpers
│   ├── sha256.hpp        SHA-256 + hex helpers
│   ├── fastcdc.hpp       chunker (Gear hash, normalized chunking)
│   ├── thread_pool.hpp   std::jthread pool
│   ├── manifest.hpp      snapshot manifest model + binary codec
│   ├── repository.hpp    object store, snapshots, stats, verify
│   └── engine.hpp        backup() / restore()
├── src/                  implementations + main.cpp (CLI)
└── tests/                test_util.hpp, unit_tests.cpp, integration_tests.cpp
```
