#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>

#include <atomic>
#include <array>
#include <chrono>
#include <cstdio>
#include <future>
#include <stdexcept>
#include <thread>

#include "Comparison/ScanMode.h"
#include "Comparison/SingleVerify.h"
#include "Comparison/ConcurrentComparer.h"
#include "Comparison/FileComparator.h"
#include "Comparison/HashPhase.h"
#include "Comparison/MatchTable.h"
#include "Errors.h"
#include "Export/CsvExporter.h"
#include "Export/JsonExporter.h"
#include "Filesystem/FileIndex.h"
#include "Filesystem/AtomicOutput.h"
#include "Filesystem/FileIndexSerializer.h"
#include "Filesystem/MftEnumerator.h"
#include "Filesystem/PathUtil.h"
#include "Filesystem/Win32Enumerator.h"
#include "Hashing/HashCache.h"
#include "Hashing/PartialRead.h"
#include "Hashing/Sha256.h"
#include "Hashing/HashUtil.h"
#include "Profiling/DirTiming.h"
#include "Profiling/HashProfile.h"
#include "ScanController.h"
#include "ScanOrchestrator.h"
#include "Session/SessionStore.h"
#include "TestHarness.h"
#include "TestTree.h"
#include "Threading/ThreadPool.h"
#include "Util/StrictNumbers.h"

#include "TestHelpers.h"

namespace fs = std::filesystem;
using namespace bv;
using namespace bv::testutil;

// ---------------------------------------------------------------------------
// Phase 5: export CSV/JSON, binary snapshot, hash cache, offline compare

TEST("export: csv escaping, BOM and hex digests", [] {
    using namespace bv::exporting;
    ResultSet r;
    {
        FileResult p;
        p.status = Status::SizeMismatch;
        p.relativePath = L"sub,a\"b\nc.txt"; // comma, double quote, newline
        p.sizeSource = 10;
        p.sizeDest = 12;
        r.problems.push_back(p);
    }
    {
        FileResult p;
        p.status = Status::Extra;
        p.relativePath = L"p\u00e0\u00e8\u00e9.io"; // accents
        p.hasHashSource = true;
        p.hasHashDest = false;
        for (int i = 0; i < 32; ++i) p.hashSource[i] = static_cast<uint8_t>(i);
        r.problems.push_back(p);
    }
    {
        // CSV/DDE formula injection: a name that starts with '=', '+', '-' or
        // '@' must never be emitted bare, or a spreadsheet would evaluate it.
        FileResult p;
        p.status = Status::Missing;
        p.relativePath = L"=SUM(A1:A9).txt";
        r.problems.push_back(p);
    }
    {
        FileResult p;
        p.status = Status::Missing;
        p.relativePath = L"-cmd.xlsx";
        r.problems.push_back(p);
    }
    {
        FileResult p;
        p.status = Status::Missing;
        p.relativePath = L"@hdr";
        r.problems.push_back(p);
    }
    const std::wstring file = MakeTempDir() + L"\\out.csv";
    std::wstring err;
    CHECK(WriteCsv(file, r, err));
    const std::string bytes = ReadFileBytes(file);

    // UTF-8 BOM first, then the header row.
    CHECK(bytes.size() > 3 && bytes[0] == '\xEF' && bytes[1] == '\xBB' && bytes[2] == '\xBF');
    CHECK(bytes.find("status,path,size_source,size_destination,hash_source,hash_destination") !=
          std::string::npos);

    // RFC 4180: a field with comma/quote/newline is quoted with doubled quotes.
    CHECK(bytes.find("\"sub,a\"\"b\nc.txt\"") != std::string::npos);
    CHECK(bytes.find("DIM_DIVERSA,\"sub,a\"\"b\nc.txt\",10,12,") != std::string::npos);
    // Accented name survives as UTF-8, digest as lowercase hex.
    CHECK(bytes.find("p\xc3\xa0\xc3\xa8\xc3\xa9.io") != std::string::npos);
    CHECK(bytes.find("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f") !=
          std::string::npos);
    // Formula-injection cells are quoted with a leading apostrophe...
    CHECK(bytes.find("\"'=SUM(A1:A9).txt\"") != std::string::npos);
    CHECK(bytes.find("\"'-cmd.xlsx\"") != std::string::npos);
    CHECK(bytes.find("\"'@hdr\"") != std::string::npos);
    // ...and no bare formula prefix survives on any path cell.
    CHECK(bytes.find(",=SUM") == std::string::npos);
    CHECK(bytes.find(",-cmd") == std::string::npos);
    CHECK(bytes.find(",@hdr") == std::string::npos);
});

TEST("export: json escaping and no BOM", [] {
    using namespace bv::exporting;
    // Structural parser: brackets/braces balanced, strings closed, and NO
    // trailing comma (a ',' followed by ']' or '}' is invalid RFC 8259).
    const auto wellFormed = [](const std::string& s) -> bool {
        std::vector<char> stack;
        bool inStr = false;
        for (size_t i = 0; i < s.size(); ++i) {
            const char c = s[i];
            if (inStr) {
                if (c == '\\') { ++i; continue; }
                if (c == '"') inStr = false;
                continue;
            }
            if (c == '"') { inStr = true; continue; }
            if (c == '{' || c == '[') {
                stack.push_back(c);
            } else if (c == '}' || c == ']') {
                if (stack.empty()) return false;
                const char open = stack.back();
                if (open == '{' && c != '}') return false;
                if (open == '[' && c != ']') return false;
                stack.pop_back();
            } else if (c == ',') {
                size_t j = i + 1;
                while (j < s.size() && (s[j] == ' ' || s[j] == '\n' || s[j] == '\t' ||
                                        s[j] == '\r'))
                    ++j;
                if (j < s.size() && (s[j] == '}' || s[j] == ']')) return false;
            }
        }
        return stack.empty() && !inStr;
    };

    ResultSet r;
    {
        FileResult p;
        p.status = Status::ContentMismatch;
        p.relativePath = L"dir\\qu\"ote\\path\tfile.bin";
        p.sizeSource = 5;
        p.sizeDest = 5;
        r.problems.push_back(p);
    }
    {
        FileResult p;
        p.status = Status::Extra;
        p.relativePath = L"x\".txt";
        p.hasHashSource = true;
        for (int i = 0; i < 32; ++i) p.hashSource[i] = static_cast<uint8_t>(i);
        r.problems.push_back(p);
    }

    const std::wstring file = MakeTempDir() + L"\\out.json";
    std::wstring err;
    r.markIncomplete();
    r.listingGaps = 2;
    r.stats.suppressedUnderGaps = 4;
    CHECK(WriteJson(file, r, profiling::DirTimingReport{}, 0ull, VerifyInfo{}, err));
    const std::string bytes = ReadFileBytes(file);

    CHECK(bytes[0] == '{'); // no BOM, wrapping object
    CHECK(bytes.find("\"problems\":[") != std::string::npos);
    CHECK(bytes.find("\"complete\":false") != std::string::npos);
    CHECK(bytes.find("\"listing_gaps\":2") != std::string::npos);
    CHECK(bytes.find("\"suppressed_under_gaps\":4") != std::string::npos);
    CHECK(bytes.find("CONTENUTO_DIVERSO") != std::string::npos);
    // JSON escaping: quote, backslash, tab.
    CHECK(bytes.find("dir\\\\qu\\\"ote\\\\path\\tfile.bin") != std::string::npos);
    CHECK(bytes.find("\"size_source\":5,\"size_destination\":5") != std::string::npos);
    // RFC 8259: generated document must be structurally valid and, in
    // particular, must NOT end the last object with a trailing comma.
    CHECK(wellFormed(bytes));
    CHECK(bytes.find("},\n]") == std::string::npos);

    // Empty problems: still a valid document with an empty problems array.
    ResultSet empty;
    const std::wstring file2 = MakeTempDir() + L"\\out_empty.json";
    CHECK(WriteJson(file2, empty, profiling::DirTimingReport{}, 0ull, VerifyInfo{}, err));
    const std::string bytes2 = ReadFileBytes(file2);
    CHECK(wellFormed(bytes2));
    CHECK(bytes2.find("\"problems\":[") != std::string::npos);
    CHECK(bytes2.find("\"complete\":true") != std::string::npos);
    CHECK(bytes2.find("\"listing_gaps\":0") != std::string::npos);
    CHECK(bytes2.find("\"suppressed_under_gaps\":0") != std::string::npos);
});

TEST("atomic output: failed stream and abandoned write preserve previous file", [] {
    const auto dir = MakeTempDir();
    const auto file = dir + L"\\previous";
    CHECK(WriteFileBytes(file, "old", 3));
    std::wstring error;
    for (bool abandon : {false, true}) {
        {
            AtomicOutput output(file);
            output.stream << std::string(50000, 'x');
            CHECK(output.stream.good());
            CHECK(ReadFileBytes(file) == "old");
            if (!abandon) {
                output.stream.setstate(std::ios::badbit);
                CHECK(!output.commit(error));
                CHECK(!error.empty());
            }
        }
        CHECK(ReadFileBytes(file) == "old");
        CHECK(std::distance(fs::directory_iterator(dir), fs::directory_iterator{}) == 1);
    }
});

TEST("snapshot, cache and exports preserve old bytes on denied replacement", [] {
    const auto dir = MakeTempDir();
    const auto file = dir + L"\\out";
    std::wstring err;
    hashing::HashCache cache(file, err);
    FileIndex index(false);
    Win32Enumerator en;
    CHECK(index.build(dir, en).ok);
    const auto check = [&](auto write) {
        CHECK(WriteFileBytes(file, "old", 3));
        // Permit in-place writes but deny rename: truncating writers would lose data.
        HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        err.clear();
        CHECK(!write());
        CloseHandle(h);
        CHECK(!err.empty());
        CHECK(ReadFileBytes(file) == "old");
        CHECK(std::distance(fs::directory_iterator(dir), fs::directory_iterator{}) == 1);
        CHECK(write());
        CHECK(ReadFileBytes(file) != "old");
    };
    check([&] { return indexio::WriteSnapshot(file, index, dir, err); });
    check([&] { return cache.Save(err); });
    check([&] { return exporting::WriteCsv(file, {}, err); });
    check([&] { return exporting::WriteJson(file, {}, {}, 0, {}, err); });
});

TEST("snapshot: index round-trip preserves entries, hashes and case policy", [] {
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    fs::create_directories(src);
    CHECK(WriteFileBytes(src + L"\\a.txt", "hello world", 11));
    CHECK(WriteFileBytes(src + L"\\beta.bin", "12345", 5));

    FileIndex idx(false);
    {
        Win32Enumerator en;
        const auto br = idx.build(src, en);
        CHECK(br.ok);
    }
    CHECK_EQ(idx.size(), 2ull);
    idx.setHash(L"a.txt", {42, 43, 44});

    const std::wstring snap = dir + L"\\idx.bin";
    std::wstring err;
    CHECK(indexio::WriteSnapshot(snap, idx, src, err));
    CHECK(fs::exists(snap));

    FileIndex idx2(true); // wrong case policy on purpose: must be overridden
    std::wstring root;
    CHECK(indexio::ReadSnapshot(snap, idx2, root, err));
    CHECK_EQ(idx2.isCaseSensitive(), false);
    CHECK(root == src);
    CHECK_EQ(idx2.size(), 2ull);
    CHECK_EQ(idx2.hashCount(), 1ull);

    // Entries equal (path, size, mtime, attributes, fileId, type).
    CHECK(idx2.entries().size() == idx.entries().size());
    for (const auto& [key, e] : idx.entries()) {
        const auto it = idx2.entries().find(key);
        CHECK_MSG(it != idx2.entries().end(), "entry present after load");
        if (it != idx2.entries().end()) {
            CHECK(it->second.relativePath == e.relativePath);
            CHECK_EQ(it->second.size, e.size);
            CHECK_EQ(it->second.lastWriteTime, e.lastWriteTime);
            CHECK_EQ(it->second.attributes, e.attributes);
            CHECK_EQ(it->second.fileId, e.fileId);
            CHECK_EQ(it->second.isDirectory, e.isDirectory);
        }
    }
    CHECK(idx2.hashes() == idx.hashes());
});

TEST("snapshot: corrupt file is rejected cleanly", [] {
    const std::string junk = "not a snapshot at all, just some junk bytes";
    const std::wstring snap = MakeTempDir() + L"\\bad.bin";
    CHECK(WriteFileBytes(snap, junk.data(), junk.size()));

    FileIndex idx;
    std::wstring root, err;
    CHECK(!indexio::ReadSnapshot(snap, idx, root, err));
    CHECK(!err.empty());
});

TEST("snapshot: locked file aborts capture, preserves previous bytes and reports the row", [] {
    ScanOptions cap;
    cap.source = MakeTempDir();
    cap.snapshotOut = MakeTempDir() + L"\\snap";
    cap.mode = ScanMode::Content;
    cap.backend = EnumeratorBackend::Win32;
    cap.hashThreads = 2;
    CHECK(WriteFileBytes(cap.snapshotOut, "old", 3));
    const auto path = cap.source + L"\\locked";
    CHECK(WriteFileBytes(path, "abc", 3));
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    const auto r = ScanController(false).run(cap);
    CloseHandle(h);
    CHECK(!r.sourceOk && !r.snapshotWritten && !r.results.enumerationComplete);
    CHECK_EQ(r.results.problems.size(), 1ull);
    CHECK(r.results.problems.front().relativePath == L"locked");
    CHECK(ReadFileBytes(cap.snapshotOut) == "old");
});

TEST("snapshot: capture persists cache and preserves source spelling offline", [] {
    ScanOptions cap, off;
    const auto work = MakeTempDir();
    cap.source = MakeTempDir();
    off.destination = MakeTempDir();
    CHECK(WriteFileBytes(cap.source + L"\\Foo.txt", "a", 1));
    CHECK(WriteFileBytes(off.destination + L"\\foo.txt", "a", 1));
    cap.mode = off.mode = ScanMode::Content;
    cap.backend = off.backend = EnumeratorBackend::Win32;
    cap.hashCacheFile = work + L"\\cache";
    off.compareFrom = cap.snapshotOut = work + L"\\snap";
    cap.caseSensitive = true;
    CHECK(ScanController(true).run(cap).snapshotWritten);
    CHECK(fs::exists(cap.hashCacheFile));
    auto r = ScanController(false).run(off);
    CHECK_EQ(r.results.stats.identicalFiles, 1ull);
    CHECK(r.results.problems.empty());
});

TEST("sync: drive roots and exact targets rebase without touching the old tree", [] {
    CHECK(RebaseLinkTargetForWrite(L"D:\\real", L"D:\\", L"E:\\copy") == L"E:\\copy\\real");
    CHECK(RebaseLinkTargetForWrite(L"D:\\old", L"D:\\old", L"E:\\copy") == L"E:\\copy");
    CHECK(RebaseLinkTargetForWrite(L"D:\\older", L"D:\\old", L"E:\\copy") == L"D:\\older");
});

TEST("diagnostics: generator owns only a fresh child", [] {
    const auto dir = MakeTempDir();
    CHECK(WriteFileBytes(dir + L"\\mine", "yes", 3));
    const auto child = testgen::NewStressDirectory(dir);
    CHECK(!child.empty() && fs::path(child).parent_path() == fs::path(dir));
    CHECK(fs::remove(child));
    CHECK(ReadFileBytes(dir + L"\\mine") == "yes");
});

TEST("offline: compareFrom verifies content against snapshot digests", [] {
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\alpha.txt", "hello world", 11));
    CHECK(WriteFileBytes(src + L"\\beta.bin", "zebra", 5));
    fs::copy(src, dst, fs::copy_options::recursive);

    // Capture the source (Content mode embeds digests in the snapshot).
    ScanOptions cap;
    cap.source = src;
    cap.destination = src;
    cap.mode = ScanMode::Content;
    cap.hashThreads = 2;
    cap.snapshotOut = dir + L"\\src.bin";
    ScanReport r1 = ScanController(false).run(cap);
    CHECK(r1.snapshotWritten);
    CHECK_EQ(r1.results.stats.identicalFiles, 2ull);

    // Corrupt the destination's first file (same size, different bytes).
    CHECK(WriteFileBytes(dst + L"\\alpha.txt", "xxxxx world", 11));

    // Offline comparison: source device absent, digests come from snapshot.
    ScanOptions off;
    off.destination = dst;
    off.mode = ScanMode::Content;
    off.hashThreads = 2;
    off.compareFrom = dir + L"\\src.bin";
    ScanReport r2 = ScanController(false).run(off);
    CHECK(r2.sourceOk);
    CHECK(r2.usedSnapshot);
    CHECK(r2.modeUsed == ScanMode::Content); // digests present, real verification
    CHECK_EQ(r2.results.stats.sourceFiles, 2ull);
    CHECK_EQ(r2.results.stats.identicalFiles, 1ull);   // beta.bin
    CHECK_EQ(r2.results.stats.contentMismatch, 1ull);  // alpha.txt
    CHECK_EQ(r2.results.stats.missingFiles + r2.results.stats.extraFiles, 0ull);
});

TEST("offline: snapshot without hashes degrades content to size", [] {
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\alpha.txt", "hello world", 11));
    fs::copy(src, dst, fs::copy_options::recursive);

    // Presence-mode snapshot: entries only, no digests.
    ScanOptions cap;
    cap.source = src;
    cap.destination = src;
    cap.mode = ScanMode::Presence;
    cap.snapshotOut = dir + L"\\src.bin";
    CHECK(ScanController(false).run(cap).snapshotWritten);

    ScanOptions off;
    off.destination = dst;
    off.mode = ScanMode::Content;
    off.compareFrom = dir + L"\\src.bin";
    ScanReport r = ScanController(false).run(off);
    CHECK(r.usedSnapshot);
    CHECK(r.contentDegradedToSize);
    CHECK(r.modeUsed == ScanMode::Size); // degraded: only sizes are verifiable
    CHECK_EQ(r.results.stats.identicalFiles, 1ull); // same size counts as identical
});

TEST("snapshot: cancelled source hashing stores no all-zero digest", [] {
    // Bug regression: a hash job that bails on cancellation used to leave its
    // slot at the default all-zero digest, which was then written into the index
    // (and later persisted to the snapshot, misread as a content mismatch). A
    // skipped job must leave NO entry instead.
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    fs::create_directories(src);
    const int kFiles = 64;
    for (int i = 0; i < kFiles; ++i) {
        CHECK(WriteFileBytes(src + L"\\f" + std::to_wstring(i) + L".dat", "data", 4));
    }

    FileIndex index(false);
    {
        Win32Enumerator en;
        const auto br = index.build(src, en);
        CHECK(br.ok);
    }
    CHECK_EQ(index.size(), size_t{kFiles});

    // Positive control: with no cancellation every file is hashed with a real,
    // non-zero digest.
    {
        std::atomic_bool noCancel{false};
        std::atomic<size_t> hits{0};
        ThreadPool pool(1);
        HashSourceIndex(index, src, pool, &noCancel, nullptr, hits, nullptr);
        CHECK_EQ(index.hashCount(), size_t{kFiles});
        std::array<uint8_t, 32> zero{};
        for (const auto& kv : index.entries()) {
            if (kv.second.isDirectory) continue;
            std::array<uint8_t, 32> d{};
            CHECK(index.getHash(kv.second.relativePath, d));
            CHECK_MSG(d != zero, "a real hash must never be all-zero");
        }
    }

    // Cancelled mid-batch, deterministically. A "gate" job is submitted to the
    // pool before the batch and parks the single worker (the pool queue is FIFO,
    // so the gate is run before any hash job and blocks there). The
    // onBatchSubmitted seam fires only AFTER every hash job of the batch is
    // enqueued but BEFORE they are drained, so at that moment all 64 jobs are
    // submitted and none can have started. The seam then (1) sets the cancel
    // flag and (2) opens the gate. Every queued job that subsequently executes
    // therefore OBSERVES cancellation before it begins hashing and takes the
    // early-bailout path: no sleeps, no reliance on the worker being slower
    // than the submitting thread. The skipped-mid-batch path is exercised for
    // every file, so the index must hold no digest at all.
    FileIndex interrupted(false);
    {
        Win32Enumerator en;
        const auto br = interrupted.build(src, en);
        CHECK(br.ok);
    }
    {
        std::atomic_bool cancel{false};
        std::atomic<size_t> hits{0};
        ThreadPool pool(1);

        // The gate blocks the single worker until the seam opens it. `opened`
        // makes set_value idempotent: the seam opens the gate on the happy path,
        // and the RAII guard opens it on unwind (if the seam never ran, e.g. a
        // submission failure), so the worker -- and the pool destructor that
        // joins it -- can never hang.
        std::promise<void> gate;
        std::shared_future<void> gateOpens = gate.get_future();
        bool gateOpened = false;
        auto openGate = [&] {
            if (gateOpened) return;
            gateOpened = true;
            gate.set_value();
        };
        pool.submit([gateOpens] { gateOpens.wait(); });
        struct GateGuard {
            std::function<void()> open;
            ~GateGuard() { open(); }
        } gateGuard{openGate};

        std::function<void()> afterSubmit = [&] {
            cancel.store(true); // 1) cancellation first...
            openGate();         // 2) ...then let the queued jobs run: all bail
        };
        HashSourceIndex(interrupted, src, pool, &cancel, nullptr, hits, nullptr, afterSubmit);

        // Because no job can have started before the flag was set, every job was
        // skipped: the index must contain no digest entry at all.
        CHECK_MSG(interrupted.hashCount() == 0,
                  "a cancelled batch must skip every queued job, deterministically");
        std::array<uint8_t, 32> zero{};
        for (const auto& kv : interrupted.entries()) {
            if (kv.second.isDirectory) continue;
            std::array<uint8_t, 32> d{};
            if (interrupted.getHash(kv.second.relativePath, d)) {
                CHECK_MSG(d != zero, "an all-zero digest must never be stored");
            }
        }
    }
});

TEST("snapshot: cancelled capture is never written as a complete snapshot", [] {
    // Cancelling mid-capture (after the first hash batch) must not produce a
    // snapshot at all: an incomplete capture cannot be presented as a complete
    // one. Trace: HashSourceIndex -> report.sourceOk -> WriteSnapshot. The
    // destination pass is skipped too (guarded on report.sourceOk).
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    fs::create_directories(src);
    testgen::CreateStressTree(src, 300); // > one 256-file hash batch

    std::atomic_bool cancel{false};
    const std::wstring snap = dir + L"\\src.bin";
    ScanOptions opts;
    opts.source = src;
    opts.destination = src;
    opts.mode = ScanMode::Content;
    opts.hashThreads = 1;
    opts.snapshotOut = snap;
    opts.cancel = &cancel;
    opts.onProgress = [&](const ScanProgress& p) {
        if (p.phase == ScanPhase::Hashing) cancel.store(true);
    };

    const ScanReport r = ScanController(false).run(opts);
    CHECK(!r.snapshotWritten);
    CHECK(!r.sourceOk);
    CHECK_MSG(!fs::exists(snap), "an interrupted capture must not leave a snapshot on disk");
});

TEST("cache: second run reuses stored hashes without re-reading", [] {
    const auto tree = MakeTempDir();
    testgen::CreateStressTree(tree, 200); // 3 dirs x 100 files? -> 200 files total
    // The cache file must NOT live inside the scanned tree, or it would appear
    // as a new file on the second run.
    const std::wstring cache = MakeTempDir() + L"\\hash.bin";

    ScanOptions base;
    base.source = tree;
    base.destination = tree;
    base.mode = ScanMode::Content;
    base.hashThreads = 2;
    base.hashCacheFile = cache;

    ScanReport r1 = ScanController(false).run(base);
    CHECK_EQ(r1.results.stats.sourceFiles, r1.results.stats.identicalFiles);
    CHECK(fs::exists(cache)); // cache was written back

    ScanReport r2 = ScanController(false).run(base);
    CHECK_EQ(r2.results.stats.identicalFiles, r1.results.stats.identicalFiles);
    CHECK_MSG(r2.hashCacheHits > 0, "unchanged tree should be served from the cache");

    // The persisted file is loadable and carries entries.
    std::wstring err;
    hashing::HashCache loaded(cache, err);
    CHECK_MSG(loaded.size() > 0, "cache reloaded from disk");
});

TEST("cache: discard legacy keys and reject CRC errors or trailing bytes", [] {
    const auto file = MakeTempDir() + L"\\versions.bin";
    std::wstring err;
    hashing::HashCache cache(file, err);
    cache.Store(L"C:\\file", 1, 2, {}, 100, PartialPattern::Edges, FileVersion{3, 4, 5});
    CHECK(cache.Save(err));
    const auto valid = ReadFileBytes(file);
    CHECK(valid.size() > 16);
    if (valid.size() <= 16) return;
    for (char version : {1, 2}) {
        auto legacy = valid;
        legacy[4] = version;
        CHECK(WriteFileBytes(file, legacy.data(), legacy.size()));
        hashing::HashCache ignored(file, err);
        CHECK(err.empty());
        CHECK_EQ(ignored.size(), 0u);
    }
    for (bool trailingByte : {false, true}) {
        auto damaged = valid;
        if (trailingByte) damaged.push_back('\0');
        else damaged.back() ^= 1;
        CHECK(WriteFileBytes(file, damaged.data(), damaged.size()));
        hashing::HashCache rejected(file, err);
        CHECK(err.find(L"danneggiata") != std::wstring::npos);
        CHECK_EQ(rejected.size(), 0u);
    }
});

TEST("version: missing files and unusable identities never validate", [] {
    const auto file = MakeTempDir() + L"\\item";
    CHECK(WriteFileBytes(file, "x", 1));
    CHECK(!hashing::SameFileVersion(file, 1, 0, {}));
    CHECK(!hashing::SameFileVersion(file + L".absent", 1, 0, FileVersion{1, 2, 3}));
});

TEST("cache: persistence round-trip preserves digests and key semantics", [] {
    const std::wstring file = MakeTempDir() + L"\\hash_rt.bin";
    std::array<uint8_t, 32> d0;
    std::array<uint8_t, 32> d1;
    for (size_t i = 0; i < d0.size(); ++i) {
        d0[i] = static_cast<uint8_t>(i);
        d1[i] = static_cast<uint8_t>(255 - i);
    }
    {
        std::wstring err;
        hashing::HashCache c(file, err);
        CHECK(err.empty());
        c.Store(L"C:\\a\\b.txt", 100, 12345, d0, 100, PartialPattern::Edges);
        c.Store(L"C:\\a\\c.txt", 200, 99999, d1, 100, PartialPattern::Edges);
        CHECK_EQ(c.size(), 2ull);
        CHECK(c.Save(err));
        CHECK(err.empty());
    }
    // A fresh instance must reload exactly what was stored.
    std::wstring err;
    hashing::HashCache c2(file, err);
    CHECK(err.empty());
    CHECK_EQ(c2.size(), 2ull);
    std::array<uint8_t, 32> got{};
    CHECK(c2.Lookup(L"C:\\a\\b.txt", 100, 12345, got, 100, PartialPattern::Edges));
    CHECK(got == d0);
    CHECK(c2.Lookup(L"C:\\a\\c.txt", 200, 99999, got, 100, PartialPattern::Edges));
    CHECK(got == d1);
    // The key is (path, size, mtime): changing any component must miss.
    CHECK(!c2.Lookup(L"C:\\a\\b.txt", 101, 12345, got, 100, PartialPattern::Edges));
    CHECK(!c2.Lookup(L"C:\\a\\b.txt", 100, 12346, got, 100, PartialPattern::Edges));
    CHECK(!c2.Lookup(L"C:\\a\\other.txt", 100, 12345, got, 100, PartialPattern::Edges));
});

TEST("cache: corrupt file is rejected cleanly and can be rebuilt", [] {
    const std::wstring file = MakeTempDir() + L"\\hash_corrupt.bin";
    const char junk[] = "this-is-not-a-BVHC-cache-file-at-all-0123456789";
    CHECK(WriteFileBytes(file, junk, sizeof(junk) - 1));

    std::wstring err;
    hashing::HashCache c(file, err);
    CHECK_MSG(!err.empty(), "corrupt cache must be reported, not loaded");
    CHECK_EQ(c.size(), 0ull);

    // The cache is still usable and rewrites a valid file from scratch.
    std::array<uint8_t, 32> d{};
    d[0] = 0xAB;
    c.Store(L"C:\\x\\y.bin", 7, 42, d, 100, PartialPattern::Edges);
    CHECK(c.Save(err));
    CHECK(err.empty());

    std::wstring err2;
    hashing::HashCache c2(file, err2);
    CHECK(err2.empty());
    CHECK_EQ(c2.size(), 1ull);
    std::array<uint8_t, 32> got{};
    CHECK(c2.Lookup(L"C:\\x\\y.bin", 7, 42, got, 100, PartialPattern::Edges));
    CHECK(got[0] == 0xAB);
});

TEST("cache: concurrent Lookup/Store from many threads stays consistent", [] {
    // The cache is served by hash worker threads; hammer it from several
    // threads that Store unique entries and Lookup them back, then verify
    // every entry is present with the right digest. CHECK/FAIL must not run
    // from the workers, so the assertions happen on the main thread after the
    // joins (a race would surface as a crash, a lost entry, or a wrong digest).
    const std::wstring file = MakeTempDir() + L"\\hash_conc.bin";
    std::wstring err;
    hashing::HashCache cache(file, err);
    CHECK(err.empty());

    const int kThreads = 8;
    const int kEntriesEach = 250;
    std::atomic<int> lookupsOk{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < kEntriesEach; ++i) {
                const std::wstring path = L"C:\\conc\\t" + std::to_wstring(t) +
                                          L"\\f" + std::to_wstring(i) + L".dat";
                const uint64_t size = static_cast<uint64_t>(t * 1000 + i);
                const uint64_t mtime = static_cast<uint64_t>(i * 7 + t);
                std::array<uint8_t, 32> d{};
                d[0] = static_cast<uint8_t>(t);
                d[1] = static_cast<uint8_t>(i & 0xFF);
                cache.Store(path, size, mtime, d, 100, PartialPattern::Edges);

                std::array<uint8_t, 32> got{};
                if (cache.Lookup(path, size, mtime, got, 100, PartialPattern::Edges) &&
                    got == d) {
                    lookupsOk.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& w : workers) w.join();

    CHECK_EQ(cache.size(), static_cast<size_t>(kThreads * kEntriesEach));
    CHECK_MSG(lookupsOk.load() == kThreads * kEntriesEach,
              "every entry stored by a worker must be immediately lookable");

    // A fresh instance reloads the full, uncorrupted map.
    std::wstring errSave;
    CHECK(cache.Save(errSave));
    CHECK(errSave.empty());
    std::wstring err2;
    hashing::HashCache reloaded(file, err2);
    CHECK(err2.empty());
    CHECK_EQ(reloaded.size(), static_cast<size_t>(kThreads * kEntriesEach));
});

// ---------------------------------------------------------------------------
// Concurrent comparer: sharded match table, dual workers, outcome gating
// ---------------------------------------------------------------------------

namespace {

// Captures every entry Win32 finds under `root` (relative paths), for replaying
// through the fake enumerators below in any desired order.
std::vector<FileEntry> CaptureEntries(const std::wstring& root) {
    std::vector<FileEntry> out;
    Win32Enumerator en;
    const bool ok = en.enumerate(
        root, [&](FileEntry&& e) { out.push_back(std::move(e)); return true; },
        [](const ScanError&) {});
    CHECK(ok);
    return out;
}

std::unique_ptr<IFileEnumerator> MakeWin32Factory() {
    return std::unique_ptr<IFileEnumerator>(new Win32Enumerator());
}

// Plays a captured entry list back through the comparer. `before`/`after` run
// around the stream so tests can force a deterministic discovery order.
class ReplayEnumerator : public bv::IFileEnumerator {
public:
    ReplayEnumerator(std::vector<FileEntry> entries, std::function<void()> before = {},
                     std::function<void()> after = {})
        : entries_(std::move(entries)), before_(std::move(before)), after_(std::move(after)) {}
    bool enumerate(const std::wstring&, const EntryCallback& onEntry, const ErrorCallback&,
                   const ProgressCallback& onProgress, const std::atomic_bool* cancel) override {
        if (before_) before_();
        uint64_t files = 0, dirs = 0, bytes = 0;
        for (FileEntry& e : entries_) {
            if (cancel && cancel->load(std::memory_order_relaxed)) return false;
            if (e.isDirectory) {
                ++dirs;
            } else {
                ++files;
                bytes += e.size;
            }
            if (!onEntry(FileEntry(e))) return false;
            if (onProgress) onProgress(files, dirs, bytes, L"");
        }
        if (after_) after_();
        return true;
    }

private:
    std::vector<FileEntry> entries_;
    std::function<void()> before_, after_;
};

// Fails before emitting anything (stands in for the MFT back-end on a volume it
// cannot read). The comparer must fall back to the next factory, not fail.
class FailImmediatelyEnumerator : public bv::IFileEnumerator {
public:
    bool enumerate(const std::wstring&, const EntryCallback&, const ErrorCallback&,
                   const ProgressCallback&, const std::atomic_bool*) override {
        return false;
    }
};

// Emits the first `emitCount` captured entries, then reports a failure -- the
// incomplete-MFT shape: a stream produced before the scan went bad.
class FailAfterNEnumerator : public bv::IFileEnumerator {
public:
    FailAfterNEnumerator(std::vector<FileEntry> entries, size_t emitCount)
        : entries_(std::move(entries)), emitCount_(emitCount) {}
    bool enumerate(const std::wstring&, const EntryCallback& onEntry, const ErrorCallback&,
                   const ProgressCallback&, const std::atomic_bool*) override {
        size_t n = 0;
        for (FileEntry& e : entries_) {
            if (n >= emitCount_) break;
            ++n;
            if (!onEntry(FileEntry(e))) return false;
        }
        return false;
    }

private:
    std::vector<FileEntry> entries_;
    size_t emitCount_;
};

// Fails before emitting anything, but reports an error first -- the exact MFT
// shape that triggered the stale-error bug: the failed attempt's onError is
// staged and must be DROPPED when a Win32 fallback then succeeds.
class FailImmediatelyWithErrorEnumerator : public bv::IFileEnumerator {
public:
    explicit FailImmediatelyWithErrorEnumerator(bv::ScanError err)
        : err_(std::move(err)) {}
    bool enumerate(const std::wstring&, const EntryCallback&, const ErrorCallback& onError,
                   const ProgressCallback&, const std::atomic_bool*) override {
        onError(err_);
        return false;
    }

private:
    bv::ScanError err_;
};

// Emits `emitCount` entries, reports an error, then fails -- the incomplete-MFT
// shape that ALSO leaves an error behind (the attempt is the final outcome, so
// its error must stay visible in the sink).
class FailAfterNWithErrorEnumerator : public bv::IFileEnumerator {
public:
    FailAfterNWithErrorEnumerator(std::vector<FileEntry> entries, size_t emitCount,
                                  bv::ScanError err)
        : entries_(std::move(entries)), emitCount_(emitCount), err_(std::move(err)) {}
    bool enumerate(const std::wstring&, const EntryCallback& onEntry, const ErrorCallback& onError,
                   const ProgressCallback&, const std::atomic_bool*) override {
        size_t n = 0;
        for (FileEntry& e : entries_) {
            if (n >= emitCount_) break;
            ++n;
            if (!onEntry(FileEntry(e))) return false;
        }
        onError(err_);
        return false;
    }

private:
    std::vector<FileEntry> entries_;
    size_t emitCount_;
    bv::ScanError err_;
};

// Emits its entries, counting each one (so another enumerator can gate on "this
// side has produced enough"), stops early as soon as `cancel` is set, and if it
// reaches the end of the stream first, waits for cancellation before reporting
// it -- so a test can deterministically end this side as Cancelled while the
// other side is still enumerating. The per-entry cancel check makes this the
// mid-stream cancellation shape for the content-overlap tests.
class CountingCancelAwareEnumerator : public bv::IFileEnumerator {
public:
    CountingCancelAwareEnumerator(std::vector<FileEntry> entries, std::atomic<int>* emitted,
                                  const std::atomic_bool* cancel)
        : entries_(std::move(entries)), emitted_(emitted), cancel_(cancel) {}
    bool enumerate(const std::wstring&, const EntryCallback& onEntry, const ErrorCallback&,
                   const ProgressCallback&, const std::atomic_bool*) override {
        for (FileEntry& e : entries_) {
            if (cancel_ && cancel_->load(std::memory_order_acquire)) return false;
            if (emitted_) emitted_->fetch_add(1, std::memory_order_relaxed);
            if (!onEntry(FileEntry(e))) return false;
        }
        if (cancel_) {
            while (!cancel_->load(std::memory_order_acquire)) std::this_thread::yield();
        }
        return false; // cancellation was requested during the walk
    }

private:
    std::vector<FileEntry> entries_;
    std::atomic<int>* emitted_;
    const std::atomic_bool* cancel_;
};

// Runs the concurrent comparer against two real trees. Both sides default to
// Win32; callers can inject custom enumerator factories / a whole fallback chain.
ConcurrentComparer::Result RunConcurrent(
    const std::wstring& src, const std::wstring& dst, ScanMode mode,
    bool caseSensitive = false, unsigned int hashThreads = 2,
    ConcurrentComparer::SourceKind sourceKind = ConcurrentComparer::SourceKind::Live,
    std::vector<ConcurrentComparer::EnumeratorFactory> srcFactories = {},
    std::vector<ConcurrentComparer::EnumeratorFactory> dstFactories = {},
    FileIndex* fromIndex = nullptr, const std::atomic_bool* cancel = nullptr) {
    if (srcFactories.empty()) srcFactories.push_back(MakeWin32Factory);
    if (dstFactories.empty()) dstFactories.push_back(MakeWin32Factory);
    bv::ThreadPool pool(hashThreads);
    ConcurrentComparer cmp(caseSensitive, mode, /*acceptMft=*/false, src, dst, sourceKind,
                           fromIndex, cancel);
    return cmp.runWithFactories(std::move(srcFactories), std::move(dstFactories), pool);
}

TEST("concurrent comparer: throwing enumerator leaves an incomplete result", [] {
    auto fail = []() -> std::unique_ptr<IFileEnumerator> {
        throw std::runtime_error("injected enumerator startup failure");
    };
    const auto src = MakeTempDir(), dst = MakeTempDir();
    CHECK(WriteFileBytes(src + L"\\file", "abc", 3));
    auto result = RunConcurrent(src, dst, ScanMode::Size, false, 0,
                                ConcurrentComparer::SourceKind::Live, {}, {fail});
    CHECK(result.destinationStatus == ConcurrentComparer::WorkerStatus::Failed);
    CHECK(!result.results.enumerationComplete);
    CHECK_EQ(result.results.stats.missingFiles, 0ull);
    CHECK(!result.notes.empty());
});

bool SameResults(const ResultSet& a, const ResultSet& b) {
    const Stats& x = a.stats;
    const Stats& y = b.stats;
    if (x.sourceFiles != y.sourceFiles || x.sourceDirs != y.sourceDirs) return false;
    if (x.destFiles != y.destFiles || x.destDirs != y.destDirs) return false;
    if (x.identicalFiles != y.identicalFiles || x.identicalDirs != y.identicalDirs) return false;
    if (x.missingFiles != y.missingFiles || x.missingDirs != y.missingDirs) return false;
    if (x.extraFiles != y.extraFiles || x.extraDirs != y.extraDirs) return false;
    if (x.sizeMismatch != y.sizeMismatch || x.contentMismatch != y.contentMismatch) return false;
    if (x.readErrors != y.readErrors || x.accessDenied != y.accessDenied) return false;
    if (x.changedDuringScan != y.changedDuringScan) return false;
    if (x.bytesSource != y.bytesSource || x.bytesDest != y.bytesDest) return false;
    if (a.problems.size() != b.problems.size()) return false;
    for (size_t i = 0; i < a.problems.size(); ++i) {
        const FileResult& p = a.problems[i];
        const FileResult& q = b.problems[i];
        if (p.status != q.status || p.isDirectory != q.isDirectory) return false;
        if (p.relativePath != q.relativePath) return false;
        if (p.sizeSource != q.sizeSource || p.sizeDest != q.sizeDest) return false;
    }
    return true;
}

} // namespace

TEST("matchtable: paired inserts match and remove, and both orders converge", [] {
    // shardBits=2 -> 4 shards; 40 keys force several entries per shard, so the
    // same-shard lock path and intra-map matching are exercised.
    std::vector<std::wstring> keys;
    for (int i = 0; i < 40; ++i) keys.push_back(L"k" + std::to_wstring(i));

    bv::MatchTable t(2);
    std::vector<bv::MatchTable::Outcome> outcomes;
    for (const auto& k : keys) {
        FileEntry e;
        e.relativePath = k;
        FileEntry peer;
        outcomes.push_back(t.insert(k, 0, std::move(e), peer));
    }
    for (const auto& k : keys) {
        FileEntry e;
        e.relativePath = k;
        FileEntry peer;
        outcomes.push_back(t.insert(k, 1, std::move(e), peer));
    }
    CHECK_EQ(t.remaining().size(), 0ull);
    CHECK_EQ(std::count(outcomes.begin(), outcomes.end(), bv::MatchTable::Outcome::Inserted), 40);
    CHECK_EQ(std::count(outcomes.begin(), outcomes.end(), bv::MatchTable::Outcome::Matched), 40);

    // Reverse order (destination first): same net outcome.
    bv::MatchTable t2(2);
    for (const auto& k : keys) {
        FileEntry e;
        e.relativePath = k;
        FileEntry peer;
        t2.insert(k, 1, std::move(e), peer);
    }
    for (const auto& k : keys) {
        FileEntry e;
        e.relativePath = k;
        FileEntry peer;
        t2.insert(k, 0, std::move(e), peer);
    }
    CHECK_EQ(t2.remaining().size(), 0ull);
});

TEST("matchtable: same-side duplicate key replaces (last wins, like FileIndex)", [] {
    bv::MatchTable t(2);
    FileEntry a;
    a.relativePath = L"x";
    FileEntry peer;
    CHECK(t.insert(L"x", 0, std::move(a), peer) == bv::MatchTable::Outcome::Inserted);
    FileEntry b;
    b.relativePath = L"x";
    CHECK(t.insert(L"x", 0, std::move(b), peer) == bv::MatchTable::Outcome::Replaced);
    CHECK_EQ(t.pendingCount(), 1ull);
    const auto rem = t.remaining();
    CHECK_EQ(rem.size(), 1ull);
    if (rem.size() == 1) CHECK(rem[0].second.relativePath == L"x");
});

TEST("matchtable: per-side pending counts and peaks track inserts and matches", [] {
    bv::MatchTable t(2);
    FileEntry peer;
    const auto ins = [&](const wchar_t* k, int side) {
        FileEntry e;
        e.relativePath = k;
        return t.insert(k, side, std::move(e), peer);
    };
    CHECK(ins(L"a1", 0) == bv::MatchTable::Outcome::Inserted);
    CHECK(ins(L"a2", 0) == bv::MatchTable::Outcome::Inserted);
    CHECK(ins(L"b1", 1) == bv::MatchTable::Outcome::Inserted);
    CHECK_EQ(t.pendingCount(), 3ull);
    CHECK_EQ(t.pendingSideA(), 2ull);
    CHECK_EQ(t.pendingSideB(), 1ull);
    CHECK_EQ(t.peakSideA(), 2ull);
    CHECK_EQ(t.peakSideB(), 1ull);
    CHECK_EQ(t.peakTotal(), 3ull);
    // Cross-side match consumes the STORED side (A here); the matching B
    // insert was never stored, so B is unchanged.
    CHECK(ins(L"a1", 1) == bv::MatchTable::Outcome::Matched);
    CHECK_EQ(t.pendingSideA(), 1ull);
    CHECK_EQ(t.pendingSideB(), 1ull);
    CHECK_EQ(t.pendingCount(), 2ull);
    // Peaks never shrink on match.
    CHECK_EQ(t.peakSideA(), 2ull);
    CHECK_EQ(t.peakTotal(), 3ull);
    // Same-side replace: counts untouched.
    CHECK(ins(L"a2", 0) == bv::MatchTable::Outcome::Replaced);
    CHECK_EQ(t.pendingSideA(), 1ull);
    CHECK_EQ(t.pendingCount(), 2ull);
    CHECK_EQ(t.highWater(), 1ull << 20);
});

TEST("matchtable: throttle engagements and waits are observed without parking", [] {
    // highWater=2: the third source insert takes the throttle path. With side
    // 1 already done the predicate passes immediately, so nothing parks but
    // the engagement is still counted (with ~zero wait).
    bv::MatchTable t(2, /*highWater=*/2);
    t.setSideDone(1);
    FileEntry peer;
    const auto ins = [&](const wchar_t* k, int side) {
        FileEntry e;
        e.relativePath = k;
        return t.insert(k, side, std::move(e), peer);
    };
    CHECK(ins(L"a", 0) == bv::MatchTable::Outcome::Inserted);
    CHECK(ins(L"b", 0) == bv::MatchTable::Outcome::Inserted);
    CHECK_EQ(t.throttleEngagements(), 0ull);
    CHECK(ins(L"c", 0) == bv::MatchTable::Outcome::Inserted);
    CHECK_EQ(t.throttleEngagements(), 1ull);
    CHECK_EQ(t.throttleWaiters(), 0ull);
    CHECK(t.throttleMaxWaitTicks() <= t.throttleWaitTicks());
    CHECK_EQ(t.highWater(), 2ull);
    // The table stays functional: a late peer still matches.
    CHECK(ins(L"a", 1) == bv::MatchTable::Outcome::Matched);
    CHECK_EQ(t.pendingSideA(), 2ull);
});

TEST("progress: comparer ticks carry live match gauges and the threshold", [] {
    // Source-only tree (empty destination): nothing ever matches, so side A
    // stays pending while the comparer drains it. Deterministic: the root
    // completion tick already follows the first stored insert.
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src + L"\\sub");
    for (int i = 0; i < 10; ++i) {
        CHECK(WriteFileBytes(src + L"\\sub\\f" + std::to_wstring(i) + L".dat", "data", 4));
    }
    fs::create_directories(dst);

    ScanOptions opts;
    opts.source = src;
    opts.destination = dst;
    opts.mode = ScanMode::Presence;
    opts.backend = EnumeratorBackend::Win32;
    uint64_t maxA = 0;
    uint64_t maxPeakA = 0;
    uint64_t hw = 0;
    uint64_t ticks = 0;
    opts.onProgress = [&](const bv::ScanProgress& p) {
        ++ticks;
        maxA = std::max(maxA, p.matchPendingA);
        maxPeakA = std::max(maxPeakA, p.matchPeakA);
        if (p.matchHighWater != 0) hw = p.matchHighWater;
    };
    ScanController ctrl(false);
    const ScanReport r = ctrl.run(opts);
    CHECK(r.sourceOk && r.destinationOk);
    CHECK(ticks > 0);
    CHECK_EQ(hw, 1ull << 20); // default threshold published on comparer ticks
    CHECK_MSG(maxA > 0, "source-only tree must show pending A while draining");
    CHECK(maxPeakA >= maxA);
});

TEST("matchtable: one-sided backpressure never deadlocks while matching (tight high-water)", [] {
    // highWater=1 forces the source worker (side 0) to park at essentially every
    // insert and rely on the destination (side 1) - which is never gated - to
    // release it. If the old two-sided gate were still present this would hang.
    const int N = 2000;
    bv::MatchTable t(6, /*highWater=*/1);
    std::thread src([&] {
        for (int i = 0; i < N; ++i) {
            const std::wstring k = L"k" + std::to_wstring(i);
            FileEntry e;
            e.relativePath = k;
            FileEntry peer;
            t.insert(k, 0, std::move(e), peer);
        }
        t.setSideDone(0); // worker finished: signal completion (as runEnumWorker does)
    });
    std::thread dst([&] {
        for (int i = 0; i < N; ++i) {
            const std::wstring k = L"k" + std::to_wstring(i);
            FileEntry e;
            e.relativePath = k;
            FileEntry peer;
            t.insert(k, 1, std::move(e), peer);
        }
        t.setSideDone(1);
    });
    src.join();
    dst.join();
    CHECK_EQ(t.remaining().size(), 0ull); // every key matched and removed
});

TEST("matchtable: source flooded past limit with no peer still completes (no deadlock)", [] {
    // Both sides hold the SAME fully disjoint key sets, far above the high-water
    // mark, with the source likely to flood first: the source parks on the gate,
    // the destination - never gated - finishes and releases it via setSideDone.
    // This is the exact scenario that would deadlock a symmetric gate.
    const int N = 5000;
    bv::MatchTable t(6, /*highWater=*/4);
    std::thread src([&] {
        for (int i = 0; i < N; ++i) {
            const std::wstring k = L"s" + std::to_wstring(i);
            FileEntry e;
            e.relativePath = k;
            FileEntry peer;
            t.insert(k, 0, std::move(e), peer);
        }
        t.setSideDone(0);
    });
    std::thread dst([&] {
        for (int i = 0; i < N; ++i) {
            const std::wstring k = L"d" + std::to_wstring(i);
            FileEntry e;
            e.relativePath = k;
            FileEntry peer;
            t.insert(k, 1, std::move(e), peer);
        }
        t.setSideDone(1);
    });
    src.join();
    dst.join();
    CHECK_EQ(t.remaining().size(), size_t{2} * N); // all entries persisted (missing+extra)
});

TEST("matchtable: parked source wakes on a match (capacity freed without setSideDone)", [] {
    // highWater=1: the source stores "a" (pending=1), then its very next insert
    // parks. The destination then matches "a" (pending -> 0); that match must
    // wake the parked source WITHOUT setSideDone - the source proceeds, stores
    // "b", and only then is done. The park is observed deterministically via
    // throttleWaiters() (the source is "parked" exactly while that counter is
    // 1), never via a sleep, so this has no timing race. A lost wakeup or a
    // notify issued under the shard lock would hang the source here.
    bv::MatchTable t(2, /*highWater=*/1);
    std::atomic<bool> dstMatched{false};
    std::atomic<bool> srcStoredB{false};

    std::thread src([&] {
        FileEntry a;
        a.relativePath = L"a";
        FileEntry peer;
        t.insert(L"a", 0, std::move(a), peer); // pending 1 -> next insert parks
        FileEntry b;
        b.relativePath = L"b";
        t.insert(L"b", 0, std::move(b), peer); // parked until pending drops below 1
        srcStoredB.store(true, std::memory_order_release);
        t.setSideDone(0);
    });
    std::thread dst([&] {
        while (t.throttleWaiters() == 0) std::this_thread::yield();
        // Deterministic: the source is parked before the match happens, so the
        // wake must come from the match's notify_one, not from completion.
        FileEntry a;
        a.relativePath = L"a";
        FileEntry peer;
        dstMatched.store(t.insert(L"a", 1, std::move(a), peer) == bv::MatchTable::Outcome::Matched,
                         std::memory_order_release);
        // Intentionally delay setSideDone(1) until the source resumed: the wake
        // had to come from the match, proving capacity release wakes a waiter.
        while (!srcStoredB.load(std::memory_order_acquire)) std::this_thread::yield();
        t.setSideDone(1);
    });
    src.join();
    dst.join();

    CHECK(dstMatched.load(std::memory_order_acquire));
    CHECK(srcStoredB.load(std::memory_order_acquire));
    // "a" was consumed; "b" (source-only) remains pending until finalization.
    CHECK_EQ(t.pendingCount(), 1ull);
    const auto rem = t.remaining();
    CHECK_EQ(rem.size(), 1ull);
    if (rem.size() == 1) CHECK(rem[0].second.relativePath == L"b");
});

TEST("matchtable: cancellation wakes a parked source (destination setSideDone path)", [] {
    // The source fills the table (highWater=1, stored "a") and parks on "b".
    // Cancellation is then requested while it is parked; the destination
    // observes the flag and stops, calling setSideDone - the existing
    // cancellation path - which must wake the source (its predicate sees
    // cancel_), so it finishes instead of blocking on backpressure forever.
    bv::MatchTable t(2, /*highWater=*/1);
    std::atomic_bool cancel{false};
    t.setCancel(&cancel);
    std::atomic<bool> srcCompleted{false};

    std::thread src([&] {
        FileEntry a;
        a.relativePath = L"a";
        FileEntry peer;
        t.insert(L"a", 0, std::move(a), peer); // pending 1
        FileEntry b;
        b.relativePath = L"b";
        t.insert(L"b", 0, std::move(b), peer); // parks
        srcCompleted.store(true, std::memory_order_release);
        t.setSideDone(0);
    });
    std::thread dst([&] {
        while (t.throttleWaiters() == 0) std::this_thread::yield();
        cancel.store(true, std::memory_order_release);
        t.setSideDone(1); // destination sees cancellation and stops
    });
    src.join();
    dst.join();

    CHECK(srcCompleted.load(std::memory_order_acquire)); // no hang: source woke and finished
});

TEST("matchtable: match-and-remove decreases pending by exactly one", [] {
    // Accounting property: a cross-side match consumes the stored peer without
    // ever temporarily bumping the counter (old_count -> old_count - 1), and
    // the incoming entry is not stored.
    bv::MatchTable t(2);
    FileEntry e;
    e.relativePath = L"a";
    FileEntry peer;
    CHECK(t.insert(L"a", 0, std::move(e), peer) == bv::MatchTable::Outcome::Inserted);
    CHECK_EQ(t.pendingCount(), 1ull);
    e.relativePath = L"b";
    CHECK(t.insert(L"b", 0, std::move(e), peer) == bv::MatchTable::Outcome::Inserted);
    CHECK_EQ(t.pendingCount(), 2ull);
    e.relativePath = L"a";
    CHECK(t.insert(L"a", 1, std::move(e), peer) == bv::MatchTable::Outcome::Matched);
    CHECK(peer.relativePath == L"a");
    CHECK_EQ(t.pendingCount(), 1ull);
    CHECK_EQ(t.remaining().size(), 1ull);
});

TEST("concurrent comparer: identical fixtures are all-identical, no errors", [] {
    const auto dir = MakeTempDir();
    testgen::CreateFixture(dir);
    const auto r = RunConcurrent(dir, dir, ScanMode::Presence);
    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    const auto& s = r.results.stats;
    CHECK_EQ(s.identicalFiles, 6ull);
    CHECK_EQ(s.identicalDirs, 24ull);
    CHECK_EQ(s.missingFiles + s.extraFiles + s.missingDirs + s.extraDirs, 0ull);
    CHECK(r.results.problems.empty());
});

TEST("concurrent comparer: differing trees report missing and extra", [] {
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const auto r = RunConcurrent(dir + L"\\src", dir + L"\\dst", ScanMode::Presence);
    const auto& s = r.results.stats;
    CHECK_EQ(s.identicalFiles, 4ull);
    CHECK_EQ(s.identicalDirs, 1ull);
    CHECK_EQ(s.missingFiles, 1ull);
    CHECK_EQ(s.missingDirs, 1ull);
    CHECK_EQ(s.extraFiles, 1ull);
    CHECK_EQ(s.extraDirs, 1ull);
    CHECK_EQ(s.sizeMismatch, 0ull);
    CHECK_EQ(s.readErrors + s.accessDenied, 0ull);
});

TEST("concurrent comparer: size mode flags size mismatches", [] {
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const auto r = RunConcurrent(dir + L"\\src", dir + L"\\dst", ScanMode::Size);
    const auto& s = r.results.stats;
    CHECK_EQ(s.identicalFiles, 3ull);
    CHECK_EQ(s.sizeMismatch, 1ull);
    CHECK_EQ(s.missingFiles, 1ull);
    CHECK_EQ(s.extraFiles, 1ull);
    CHECK_EQ(s.missingDirs, 1ull);
    CHECK_EQ(s.extraDirs, 1ull);
});

TEST("concurrent comparer: content mode hashes and detects same-size mismatch", [] {
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const auto r = RunConcurrent(dir + L"\\src", dir + L"\\dst", ScanMode::Content);
    const auto& s = r.results.stats;
    CHECK_EQ(s.identicalFiles, 2ull);
    CHECK_EQ(s.contentMismatch, 1ull);
    CHECK_EQ(s.sizeMismatch, 1ull);
    CHECK_EQ(s.missingFiles, 1ull);
    CHECK_EQ(s.extraFiles, 1ull);
    CHECK_EQ(s.missingDirs, 1ull);
    CHECK_EQ(s.extraDirs, 1ull);
});

TEST("concurrent comparer: thousands of files pair across shards", [] {
    const auto dir = MakeTempDir();
    testgen::CreateStressTree(dir + L"\\src", 1000);
    fs::copy(dir + L"\\src", dir + L"\\dst", fs::copy_options::recursive);
    const auto r = RunConcurrent(dir + L"\\src", dir + L"\\dst", ScanMode::Presence);
    CHECK_EQ(r.results.stats.identicalFiles, 1000ull);
    CHECK_EQ(r.results.stats.identicalDirs, 100ull);
    CHECK_EQ(r.results.stats.missingFiles + r.results.stats.extraFiles +
                 r.results.stats.missingDirs + r.results.stats.extraDirs, 0ull);
});

TEST("concurrent comparer: discovery order does not change the outcome", [] {
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    const auto srcEntries = CaptureEntries(src);
    const auto dstEntries = CaptureEntries(dst);

    ConcurrentComparer::Result first;
    ConcurrentComparer::Result second;
    bv::ThreadPool pool(0);

    {
        // Order 1: the source is fully enumerated (and inserted) before the
        // destination worker may emit a single entry.
        std::atomic<bool> srcDone{false};
        auto srcFac = [&] {
            return std::unique_ptr<IFileEnumerator>(new ReplayEnumerator(
                srcEntries, {},
                [&] { srcDone.store(true, std::memory_order_release); }));
        };
        auto dstFac = [&] {
            return std::unique_ptr<IFileEnumerator>(new ReplayEnumerator(
                dstEntries,
                [&] {
                    while (!srcDone.load(std::memory_order_acquire))
                        std::this_thread::yield();
                },
                {}));
        };
        ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                               ConcurrentComparer::SourceKind::Live, nullptr);
        first = cmp.runWithFactories(srcFac, dstFac, pool);
    }
    {
        // Order 2: symmetric, destination fully inserted before source.
        std::atomic<bool> dstDone{false};
        auto srcFac = [&] {
            return std::unique_ptr<IFileEnumerator>(new ReplayEnumerator(
                srcEntries,
                [&] {
                    while (!dstDone.load(std::memory_order_acquire))
                        std::this_thread::yield();
                },
                {}));
        };
        auto dstFac = [&] {
            return std::unique_ptr<IFileEnumerator>(new ReplayEnumerator(
                dstEntries, {},
                [&] { dstDone.store(true, std::memory_order_release); }));
        };
        ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                               ConcurrentComparer::SourceKind::Live, nullptr);
        second = cmp.runWithFactories(srcFac, dstFac, pool);
    }

    CHECK(first.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(first.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(second.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(second.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK_MSG(SameResults(first.results, second.results),
              "order must not affect the logical results");
    CHECK_EQ(first.results.stats.missingFiles, 1ull);
    CHECK_EQ(first.results.stats.extraFiles, 1ull);
});

TEST("concurrent comparer: async hashing verifies a large identical tree", [] {
    const auto dir = MakeTempDir();
    const size_t count = 300; // > one 256-candidate hash batch: two waitAll rounds
    testgen::CreateStressTree(dir + L"\\src", count);
    fs::copy(dir + L"\\src", dir + L"\\dst", fs::copy_options::recursive);
    const auto r = RunConcurrent(dir + L"\\src", dir + L"\\dst", ScanMode::Content,
                                 false, 2);
    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK_EQ(r.results.stats.identicalFiles, count);
    CHECK_EQ(r.results.stats.contentMismatch, 0ull);
    CHECK(r.results.problems.empty());
});

TEST("concurrent comparer: hash workers always use their own candidate", [] {
    // Guards against hash-phase tasks that lose track of which candidate they
    // were submitted for (e.g. by capturing a loop-local reference). Every file
    // has a distinct path AND a distinct payload of the SAME size, so every
    // pair becomes a Content-mode candidate; a task hashing the wrong file
    // would flip identical/contentMismatch counts or report the wrong path.
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    const size_t count = 600; // > two 256-candidate batches: real parallel overlap
    const size_t size = 4096; // uniform size -> every pair is a candidate
    std::vector<std::string> payloads(count);
    for (size_t i = 0; i < count; ++i) {
        std::string body = "file-" + std::to_string(i) + "-|";
        while (body.size() < size) body += static_cast<char>('a' + ((i + body.size()) % 26));
        payloads[i] = std::move(body);
        const std::wstring name = L"f" + std::to_wstring(i) + L".dat";
        CHECK(WriteFileBytes(src + L"\\" + name, payloads[i].data(), payloads[i].size()));
        CHECK(WriteFileBytes(dst + L"\\" + name, payloads[i].data(), payloads[i].size()));
    }
    // Corrupt exactly one destination file (same size) so exactly one pair is
    // a content mismatch and its path is known in advance.
    std::string broken = payloads[0];
    broken[broken.size() / 2] = 'X';
    CHECK(WriteFileBytes(dst + L"\\f0.dat", broken.data(), broken.size()));

    const auto r = RunConcurrent(src, dst, ScanMode::Content, false, 4);
    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK_EQ(r.results.stats.identicalFiles, count - 1);
    CHECK_EQ(r.results.stats.contentMismatch, 1ull);
    CHECK_EQ(r.results.stats.sizeMismatch, 0ull);
    CHECK_EQ(r.results.stats.missingFiles + r.results.stats.extraFiles, 0ull);
    CHECK_EQ(r.results.problems.size(), 1ull);
    if (r.results.problems.size() == 1) {
        CHECK(r.results.problems[0].status == Status::ContentMismatch);
        CHECK(r.results.problems[0].relativePath == L"f0.dat");
    }
});

TEST("concurrent comparer: >batch content overlap is correct, deterministic, progress-consistent", [] {
    // 600 same-size files on both sides: several 256-candidate batches are
    // submitted while both workers are still enumerating (live A + live B). The
    // overlapped run must match the serial reference exactly, and hash progress
    // must never report done > total or a regressing count, ending at done ==
    // total == every candidate.
    const auto dir = MakeTempDir();
    const size_t count = 600; // > kHashBatchSize (256): several overlapping batches
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    testgen::CreateStressTree(src, count);
    fs::copy(src, dst, fs::copy_options::recursive);

    ConcurrentComparer::Result serial;
    {
        bv::ThreadPool pool(0); // synchronous submit: no overlap, a reference
        ConcurrentComparer cmp(false, ScanMode::Content, false, src, dst,
                               ConcurrentComparer::SourceKind::Live, nullptr);
        serial = cmp.runWithFactories(MakeWin32Factory, MakeWin32Factory, pool);
    }

    std::vector<std::pair<uint64_t, uint64_t>> emissions;
    bool invariantOk = true;
    ConcurrentComparer::Result parallel;
    {
        bv::ThreadPool pool(4);
        ConcurrentComparer cmp(false, ScanMode::Content, false, src, dst,
                               ConcurrentComparer::SourceKind::Live, nullptr);
        auto onHashProgress = [&](uint64_t done, uint64_t total) {
            if (done > total) invariantOk = false; // never more done than discovered
            if (!emissions.empty()) {
                if (done < emissions.back().first) invariantOk = false;   // done is monotone
                if (total < emissions.back().second) invariantOk = false; // total is monotone
            }
            emissions.emplace_back(done, total);
        };
        parallel = cmp.runWithFactories(MakeWin32Factory, MakeWin32Factory, pool,
                                        {}, onHashProgress);
    }

    CHECK(parallel.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(parallel.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK_EQ(parallel.results.stats.identicalFiles, count);
    CHECK(parallel.results.problems.empty());
    CHECK_MSG(SameResults(serial.results, parallel.results),
              "overlapped hashing must not change the logical results");
    CHECK_MSG(invariantOk, "hash progress violated done<=total or monotonicity");
    CHECK(!emissions.empty());
    // The last emission (after the final drain) reports a fully completed run.
    CHECK_EQ(emissions.back().first, count);
    CHECK_EQ(emissions.back().second, count);
});

TEST("concurrent comparer: FromIndex content overlap verifies a large tree against the live destination",
     [] {
    // Offline source (FromIndex): digests come from the index, the destination
    // is read live. 600 candidates again exceed the batch size, so batches are
    // submitted while the destination is still enumerating. Only the
    // destination is ever touched for hashing.
    const auto dir = MakeTempDir();
    const size_t count = 600;
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    testgen::CreateStressTree(src, count);
    fs::copy(src, dst, fs::copy_options::recursive);

    FileIndex idx(false);
    {
        Win32Enumerator en;
        const auto br = idx.build(src, en);
        CHECK(br.ok);
    }
    for (const auto& [key, e] : idx.entries()) {
        if (e.isDirectory) continue;
        std::array<uint8_t, 32> digest;
        CHECK(hashing::Sha256File(src + L"\\" + e.relativePath, digest) == hashing::HashStatus::Ok);
        idx.setHash(e.relativePath, digest);
    }
    CHECK_EQ(idx.hashCount(), count);

    bv::ThreadPool pool(4);
    ConcurrentComparer cmp(false, ScanMode::Content, false, src, dst,
                           ConcurrentComparer::SourceKind::FromIndex, &idx);
    const auto r = cmp.runWithFactories(MakeWin32Factory, MakeWin32Factory, pool);

    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK_EQ(r.results.stats.identicalFiles, count);
    CHECK_EQ(r.results.stats.contentMismatch, 0ull);
    CHECK(r.results.problems.empty());
});

TEST("concurrent comparer: cancel mid-content-hash drains submitted jobs, fabricates no verdicts", [] {
    // Cancellation is requested while content candidates are still being hashed
    // on a live pool. Both workers must stop promptly, the run must return
    // (submitted hash jobs drain -- no deadlock in the bounded in-flight wait),
    // and no missing/extra may be fabricated from a partial walk.
    const auto dir = MakeTempDir();
    const size_t count = 600;
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    testgen::CreateStressTree(src, count);
    fs::copy(src, dst, fs::copy_options::recursive);
    const auto srcEntries = CaptureEntries(src);
    const auto dstEntries = CaptureEntries(dst);

    std::atomic_bool cancel{false};
    std::atomic<int> destEmitted{0};
    bv::ThreadPool pool(4);
    ConcurrentComparer cmp(false, ScanMode::Content, false, src, dst,
                           ConcurrentComparer::SourceKind::Live, nullptr, &cancel);
    // The destination emits entries (counting them) and stops as soon as cancel
    // is set. The source emits everything and only then requests cancellation,
    // parked behind a FIFO gate job in the hash pool: with 600 files and at most
    // 100 directories, the first 400 emitted entries always include >= 256 file
    // candidates, so one full hash batch is guaranteed to already be enqueued
    // before the gate is submitted. The pool runs tasks in submission order, so
    // the gate fires only once every earlier hash job -- the whole first batch --
    // has completed and committed its verdict: cancellation is never signalled
    // before at least one batch is classified, and any batch submitted after the
    // gate observes the flag and takes the early-bailout path.
    auto srcFac = [&] {
        return std::unique_ptr<IFileEnumerator>(new ReplayEnumerator(
            srcEntries, {},
            [&] {
                while (destEmitted.load(std::memory_order_acquire) < 400)
                    std::this_thread::yield();
                std::promise<void> gateDone;
                std::future<void> done = gateDone.get_future();
                pool.submit([&] {
                    cancel.store(true, std::memory_order_release);
                    gateDone.set_value();
                });
                done.wait();
            }));
    };
    auto dstFac = [&] {
        return std::unique_ptr<IFileEnumerator>(
            new CountingCancelAwareEnumerator(dstEntries, &destEmitted, &cancel));
    };
    const auto r = cmp.runWithFactories(std::move(srcFac), std::move(dstFac), pool);

    // Cancellation was requested during the walk (the source sets it as its
    // final act), so neither side is a clean Success: both report Cancelled.
    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Cancelled);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Cancelled);
    CHECK_EQ(r.results.stats.missingFiles + r.results.stats.missingDirs +
                 r.results.stats.extraFiles + r.results.stats.extraDirs, 0ull);
    CHECK_MSG(r.results.stats.identicalFiles > 0,
              "content pairs submitted before cancellation must still be classified");
});

TEST("concurrent comparer: destination failure with submitted hashes drains without hanging", [] {
    // The destination emits enough entries to submit content-hash work and then
    // reports an incomplete scan. The already-submitted hash jobs must drain,
    // the run must return, and the failed side's partial walk must not fabricate
    // missing/extra verdicts.
    const auto dir = MakeTempDir();
    const size_t count = 600;
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    testgen::CreateStressTree(src, count);
    fs::copy(src, dst, fs::copy_options::recursive);
    const auto dstEntries = CaptureEntries(dst);

    bv::ThreadPool pool(4);
    ConcurrentComparer cmp(false, ScanMode::Content, false, src, dst,
                           ConcurrentComparer::SourceKind::Live, nullptr);
    auto dstFac = [&] {
        return std::unique_ptr<IFileEnumerator>(
            new FailAfterNEnumerator(dstEntries, dstEntries.size()));
    };
    const auto r = cmp.runWithFactories(MakeWin32Factory, std::move(dstFac), pool);

    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Failed);
    CHECK_EQ(r.results.stats.missingFiles + r.results.stats.missingDirs +
                 r.results.stats.extraFiles + r.results.stats.extraDirs, 0ull);
});

TEST("concurrent comparer: FromIndex source verifies against a live destination", [] {
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";

    FileIndex idx(false);
    {
        Win32Enumerator en;
        const auto br = idx.build(src, en);
        CHECK(br.ok);
    }
    const auto r = RunConcurrent(src, dst, ScanMode::Presence,
                                 false, 0, ConcurrentComparer::SourceKind::FromIndex,
                                 {}, {}, &idx);
    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    const auto& s = r.results.stats;
    CHECK_EQ(s.identicalFiles, 4ull);
    CHECK_EQ(s.missingFiles, 1ull);
    CHECK_EQ(s.missingDirs, 1ull);
    CHECK_EQ(s.extraFiles, 1ull);
    CHECK_EQ(s.extraDirs, 1ull);
});

TEST("concurrent comparer: pre-emission failure falls back to the next enumerator", [] {
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";

    // Stands in for "MFT unusable": fails before emitting anything, so the side
    // must transparently retry with the Win32 enumerator that follows it.
    std::vector<ConcurrentComparer::EnumeratorFactory> srcFacs;
    srcFacs.push_back([] { return std::unique_ptr<IFileEnumerator>(new FailImmediatelyEnumerator()); });
    srcFacs.push_back(MakeWin32Factory);
    std::vector<ConcurrentComparer::EnumeratorFactory> dstFacs;
    dstFacs.push_back(MakeWin32Factory);

    bv::ThreadPool pool(0);
    ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                           ConcurrentComparer::SourceKind::Live, nullptr);
    const auto r = cmp.runWithFactories(std::move(srcFacs), std::move(dstFacs), pool);

    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    const auto& s = r.results.stats;
    CHECK_EQ(s.identicalFiles, 4ull);
    CHECK_EQ(s.missingFiles, 1ull);
    CHECK_EQ(s.missingDirs, 1ull);
    CHECK_EQ(s.extraFiles, 1ull);
    CHECK_EQ(s.extraDirs, 1ull);
});

TEST("concurrent comparer: discarded failed attempt leaves no stale error in the sink", [] {
    // Regression test for the MFT -> Win32 fallback: an MFT-like enumerator that
    // reports an error and then fails BEFORE emitting any entry is completely
    // discarded in favour of the Win32 back-end that follows it. Its error must
    // NOT survive as a permanent result after the Win32 fallback succeeds --
    // otherwise a healthy filesystem would look like it failed.
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";

    bv::ScanError mftErr;
    mftErr.path = L"";
    mftErr.message = L"MFT scan incomplete: directory $INDEX_ALLOCATION unreadable (record 5)";
    mftErr.winError = ERROR_INVALID_DATA;

    std::vector<ConcurrentComparer::EnumeratorFactory> srcFacs;
    srcFacs.push_back([&] {
        return std::unique_ptr<IFileEnumerator>(new FailImmediatelyWithErrorEnumerator(mftErr));
    });
    srcFacs.push_back(MakeWin32Factory);
    std::vector<ConcurrentComparer::EnumeratorFactory> dstFacs;
    dstFacs.push_back(MakeWin32Factory);

    bv::ThreadPool pool(0);
    ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                           ConcurrentComparer::SourceKind::Live, nullptr);
    const auto r = cmp.runWithFactories(std::move(srcFacs), std::move(dstFacs), pool);

    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    const auto& s = r.results.stats;
    CHECK_EQ(s.identicalFiles, 4ull);
    CHECK_EQ(s.missingFiles, 1ull);
    CHECK_EQ(s.missingDirs, 1ull);
    CHECK_EQ(s.extraFiles, 1ull);
    CHECK_EQ(s.extraDirs, 1ull);
    CHECK_MSG(s.readErrors == 0 && s.accessDenied == 0,
              "the discarded MFT attempt's error must not survive a Win32 fallback");
    for (const FileResult& p : r.results.problems) {
        CHECK_MSG(p.status != Status::ReadError && p.status != Status::AccessDenied,
                  "no stale error from the discarded attempt may reach the results");
    }
});

TEST("concurrent comparer: terminal failure keeps its error in the sink", [] {
    // The counterpart: when a FailedEmpty attempt has NO fallback left, the
    // side genuinely failed and its error is the only explanation -- it MUST be
    // kept in the sink.
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";

    bv::ScanError err;
    err.path = L"";
    err.message = L"root path is not accessible";
    err.winError = ERROR_PATH_NOT_FOUND;

    bv::ThreadPool pool(0);
    ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                           ConcurrentComparer::SourceKind::Live, nullptr);
    auto srcFac = [&] {
        return std::unique_ptr<IFileEnumerator>(new FailImmediatelyWithErrorEnumerator(err));
    };
    const auto r = cmp.runWithFactories(std::move(srcFac), MakeWin32Factory, pool);

    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Failed);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK_EQ(r.results.stats.readErrors, 1ull);
    CHECK_EQ(r.results.stats.accessDenied, 0ull);
    bool found = false;
    for (const FileResult& p : r.results.problems) {
        if (p.status == Status::ReadError) {
            found = true;
            CHECK(p.relativePath == L"");
        }
    }
    CHECK_MSG(found, "the terminal failure's error must be visible in the results");
});

TEST("safety: a late listing error overrides a backend success flag", [] {
    struct Partial : IFileEnumerator {
        bool enumerate(const std::wstring&, const EntryCallback& entry,
                       const ErrorCallback& error, const ProgressCallback&,
                       const std::atomic_bool*) override {
            FileEntry first;
            first.relativePath = L"seen";
            entry(std::move(first));
            error({L"", L"Error while reading directory", ERROR_READ_FAULT});
            return true; // simulate the old Win32 behaviour after a partial listing
        }
    };
    const auto src = MakeTempDir(), dst = MakeTempDir();
    CHECK(WriteFileBytes(dst + L"\\keep", "x", 1));
    bv::ThreadPool pool(0);
    ConcurrentComparer cmp(false, ScanMode::Size, false, src, dst,
                           ConcurrentComparer::SourceKind::Live, nullptr);
    const auto r = cmp.runWithFactories([] { return std::make_unique<Partial>(); },
                                        MakeWin32Factory, pool);
    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Failed);
    CHECK(!r.results.enumerationComplete);
    CHECK_EQ(r.results.stats.readErrors, 1ull);
    CHECK_EQ(r.results.stats.extraFiles + r.results.stats.missingFiles, 0ull);

    Partial backend;
    bv::FileIndex index;
    CHECK(!index.build(src, backend).ok);
    std::wstring err;
    const auto file = dst + L"\\keep";
    CHECK(!bv::indexio::WriteSnapshot(file, index, src, err));
    CHECK(ReadFileBytes(file) == "x");
});

TEST("concurrent comparer: emitted-then-failed attempt keeps its error in the sink", [] {
    // FailedWithEntries: the attempt emitted entries (too late to fall back), so
    // it is the final outcome and its error describes a real, incomplete scan.
    // The error must stay visible, and no missing/extra may be fabricated.
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    const auto srcEntries = CaptureEntries(src);

    bv::ScanError err;
    err.path = L"sub";
    err.message = L"MFT scan incomplete: index child record missing or sequence mismatch";
    err.winError = ERROR_INVALID_DATA;

    bv::ThreadPool pool(0);
    ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                           ConcurrentComparer::SourceKind::Live, nullptr);
    auto srcFac = [&] {
        return std::unique_ptr<IFileEnumerator>(
            new FailAfterNWithErrorEnumerator(srcEntries, srcEntries.size(), err));
    };
    const auto r = cmp.runWithFactories(std::move(srcFac), MakeWin32Factory, pool);

    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Failed);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK_EQ(r.results.stats.identicalFiles, 4ull);
    CHECK_EQ(r.results.stats.missingFiles + r.results.stats.missingDirs +
                 r.results.stats.extraFiles + r.results.stats.extraDirs, 0ull);
    CHECK_EQ(r.results.stats.readErrors, 1ull);
    bool found = false;
    for (const FileResult& p : r.results.problems) {
        if (p.status == Status::ReadError) {
            found = true;
            CHECK(p.relativePath == L"sub");
        }
    }
    CHECK_MSG(found, "the incomplete scan's error must be visible in the results");
});

TEST("concurrent comparer: emitted-then-failed side reports no missing/extra", [] {
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    const auto srcEntries = CaptureEntries(src);
    const auto dstEntries = CaptureEntries(dst);

    // Source emits its whole stream, then reports an incomplete scan. The pairs
    // already matched are retained, but nothing may be reported missing/extra.
    bv::ThreadPool pool(0);
    ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                           ConcurrentComparer::SourceKind::Live, nullptr);
    auto srcFac = [&] {
        return std::unique_ptr<IFileEnumerator>(
            new FailAfterNEnumerator(srcEntries, srcEntries.size()));
    };
    const auto r = cmp.runWithFactories(std::move(srcFac), MakeWin32Factory, pool);

    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Failed);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK_EQ(r.results.stats.identicalFiles, 4ull); // a, d, e, sub\f
    CHECK_EQ(r.results.stats.missingFiles, 0ull);
    CHECK_EQ(r.results.stats.missingDirs, 0ull);
    CHECK_EQ(r.results.stats.extraFiles, 0ull);
    CHECK_EQ(r.results.stats.extraDirs, 0ull);
    CHECK(r.results.problems.empty());
});

TEST("concurrent comparer: failed destination after emitting reports no missing/extra", [] {
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    const auto dstEntries = CaptureEntries(dst);

    bv::ThreadPool pool(0);
    ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                           ConcurrentComparer::SourceKind::Live, nullptr);
    auto dstFac = [&] {
        return std::unique_ptr<IFileEnumerator>(
            new FailAfterNEnumerator(dstEntries, dstEntries.size()));
    };
    const auto r = cmp.runWithFactories(MakeWin32Factory, std::move(dstFac), pool);

    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Failed);
    CHECK_EQ(r.results.stats.identicalFiles, 4ull);
    CHECK_EQ(r.results.stats.missingFiles + r.results.stats.missingDirs +
                 r.results.stats.extraFiles + r.results.stats.extraDirs, 0ull);
});

TEST("concurrent comparer: cancel before start skips missing/extra reporting", [] {
    const auto dir = MakeTempDir();
    testgen::CreateStressTree(dir + L"\\src", 60);
    fs::copy(dir + L"\\src", dir + L"\\dst", fs::copy_options::recursive);

    std::atomic_bool cancel{true};
    bv::ThreadPool pool(0);
    ConcurrentComparer cmp(false, ScanMode::Presence, false, dir + L"\\src", dir + L"\\dst",
                           ConcurrentComparer::SourceKind::Live, nullptr, &cancel);
    const auto r = cmp.runWithFactories(MakeWin32Factory, MakeWin32Factory, pool);

    CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Cancelled);
    CHECK(r.destinationStatus == ConcurrentComparer::WorkerStatus::Cancelled);
    CHECK_EQ(r.results.stats.missingFiles + r.results.stats.missingDirs +
                 r.results.stats.extraFiles + r.results.stats.extraDirs, 0ull);
});

TEST("concurrent comparer: fallback and partial scans produce user-facing notes", [] {
    const auto dir = MakeTempDir();
    testgen::CreateDifferingTrees(dir);
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";

    // (1) Pre-emission failure (MFT stand-in) -> transparent Win32 fallback.
    {
        std::vector<ConcurrentComparer::EnumeratorFactory> srcFacs;
        srcFacs.push_back(
            [] { return std::unique_ptr<IFileEnumerator>(new FailImmediatelyEnumerator()); });
        srcFacs.push_back(MakeWin32Factory);
        std::vector<ConcurrentComparer::EnumeratorFactory> dstFacs;
        dstFacs.push_back(MakeWin32Factory);

        bv::ThreadPool pool(0);
        ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                               ConcurrentComparer::SourceKind::Live, nullptr);
        const auto r = cmp.runWithFactories(std::move(srcFacs), std::move(dstFacs), pool);
        CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Success);
        CHECK_MSG(!r.notes.empty(), "a transparent fallback must be reported to the user");
    }

    // (2) Emitted-then-failed (incomplete MFT shape) -> Failed with a note, and
    //     still no missing/extra fabricated verdicts.
    {
        const auto srcEntries = CaptureEntries(src);
        const auto dstEntries = CaptureEntries(dst);
        bv::ThreadPool pool(0);
        ConcurrentComparer cmp(false, ScanMode::Presence, false, src, dst,
                               ConcurrentComparer::SourceKind::Live, nullptr);
        auto srcFac = [&] {
            return std::unique_ptr<IFileEnumerator>(
                new FailAfterNEnumerator(srcEntries, srcEntries.size()));
        };
        const auto r = cmp.runWithFactories(std::move(srcFac), MakeWin32Factory, pool);
        CHECK(r.sourceStatus == ConcurrentComparer::WorkerStatus::Failed);
        CHECK_MSG(!r.notes.empty(), "an incomplete scan must be reported to the user");
        CHECK_EQ(r.results.stats.missingFiles + r.results.stats.missingDirs +
                     r.results.stats.extraFiles + r.results.stats.extraDirs, 0ull);
        (void)dstEntries;
    }
});

// ---------------------------------------------------------------------------
// Slowest directories (Profiling/DirTiming): exact list top-N, Space-Saving
// hash aggregation, live/offline/report integration, JSON section.

TEST("dirtiming: DirTopN keeps the exact top-N within its bound", [] {
    profiling::DirTopN top(5);
    for (int i = 0; i < 50; ++i) {
        top.add(L"dir" + std::to_wstring(i), static_cast<double>(i));
    }
    const auto v = top.sorted();
    CHECK_EQ(v.size(), 5ull);
    // Exact descending order of the five largest values.
    for (size_t k = 0; k < v.size(); ++k) {
        CHECK_EQ(v[k].seconds, static_cast<double>(49 - k));
    }
    CHECK(!top.empty());
    profiling::DirTopN none(5);
    CHECK(none.empty());
});

TEST("dirtiming: DirParent extracts the containing directory", [] {
    CHECK(profiling::DirParent(L"C:\\a\\b.txt") == L"C:\\a");
    CHECK(profiling::DirParent(L"C:\\a\\sub\\") == L"C:\\a\\sub");
    CHECK(profiling::DirParent(L"nodir") == L"");
});

TEST("dirtiming: hash aggregation reaches top-N through many small files", [] {
    // The core Space-Saving case: no single contribution of "agg" (1.0 each)
    // ever beats the standing values, yet the directory's SUM (20.0) must
    // still win the top. A per-file admission threshold would lose it.
    profiling::DirHashTop top(/*displayN=*/3, /*counters=*/8);
    for (int i = 0; i < 8; ++i) {
        top.add(profiling::Side::Source, L"big" + std::to_wstring(i), 5.0); // full
    }
    for (int i = 0; i < 20; ++i) {
        top.add(profiling::Side::Source, L"agg", 1.0); // 20 x 1.0 = 20.0 total
    }
    top.add(profiling::Side::Source, L"solo", 10.0);
    const auto v = top.top(0);
    CHECK_EQ(v.size(), 3ull);
    CHECK_MSG(v[0].dir == L"agg", "summed directory must head the top");
    CHECK(v[0].seconds == 25.0); // 5.0 carried error + 20 x 1.0
    CHECK(v[1].dir == L"solo");
    CHECK(v[1].seconds == 15.0); // 5.0 carried error + 10.0
    CHECK(top.tracked(0) <= 8ull);
});

TEST("dirtiming: hash top stays bounded with many distinct directories", [] {
    profiling::DirHashTop top(/*displayN=*/3, /*counters=*/8);
    for (int i = 0; i < 500; ++i) {
        top.add(profiling::Side::Dest, L"d" + std::to_wstring(i), 1.0 + (i % 7));
    }
    CHECK(top.top(1).size() <= 3ull);
    CHECK_MSG(top.tracked(1) <= 8ull, "live counters must never exceed the budget");
    CHECK(top.empty(0)); // side A untouched
});

TEST("dirtiming: live content scan times both sides (Win32)", [] {
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src + L"\\sub");
    CHECK(WriteFileBytes(src + L"\\sub\\a.txt", "hello world, hello", 18));
    CHECK(WriteFileBytes(src + L"\\sub\\b.txt", "second file here!", 17));
    fs::copy(src, dst, fs::copy_options::recursive);

    ScanOptions opts;
    opts.source = src;
    opts.destination = dst;
    opts.mode = ScanMode::Content;
    opts.hashThreads = 2;
    opts.backend = EnumeratorBackend::Win32; // deterministic: no MFT walk column
    const ScanReport r = ScanController(false).run(opts);
    CHECK(r.sourceOk && r.destinationOk);
    CHECK_EQ(r.results.stats.identicalFiles, 2ull);
    CHECK(!r.dirTiming.listA.empty());
    CHECK(!r.dirTiming.listB.empty());
    CHECK(r.dirTiming.walkA.empty() && r.dirTiming.walkB.empty());
    CHECK(!r.dirTiming.hashA.empty());
    CHECK(!r.dirTiming.hashB.empty());
});

TEST("dirtiming: offline compare leaves side A untimed", [] {
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src + L"\\sub");
    CHECK(WriteFileBytes(src + L"\\sub\\a.txt", "hello world, hello", 18));
    fs::copy(src, dst, fs::copy_options::recursive);

    ScanOptions cap;
    cap.source = src;
    cap.destination = src;
    cap.mode = ScanMode::Content;
    cap.hashThreads = 2;
    cap.backend = EnumeratorBackend::Win32;
    cap.snapshotOut = dir + L"\\src.bin";
    CHECK(ScanController(false).run(cap).snapshotWritten);

    ScanOptions off;
    off.destination = dst;
    off.mode = ScanMode::Content;
    off.hashThreads = 2;
    off.backend = EnumeratorBackend::Win32;
    off.compareFrom = dir + L"\\src.bin";
    const ScanReport r = ScanController(false).run(off);
    CHECK(r.usedSnapshot);
    // The A side comes from the index, not the filesystem: no timings.
    CHECK(r.dirTiming.listA.empty());
    CHECK(r.dirTiming.walkA.empty());
    CHECK(r.dirTiming.hashA.empty());
    CHECK(!r.dirTiming.listB.empty());
    CHECK(!r.dirTiming.hashB.empty()); // destination files really hashed
});

TEST("dirtiming: snapshot capture times side A (enumeration + hashing)", [] {
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    fs::create_directories(src + L"\\sub");
    CHECK(WriteFileBytes(src + L"\\sub\\a.txt", "hello world, hello", 18));

    ScanOptions cap;
    cap.source = src;
    cap.destination = src;
    cap.mode = ScanMode::Content;
    cap.hashThreads = 2;
    cap.backend = EnumeratorBackend::Win32;
    cap.snapshotOut = dir + L"\\src.bin";
    const ScanReport r = ScanController(false).run(cap);
    CHECK(r.snapshotWritten);
    CHECK(!r.dirTiming.listA.empty()); // source tree really enumerated
    CHECK(!r.dirTiming.hashA.empty()); // digests really computed for capture
});

TEST("dirtiming: json export carries the slowest_dirs section", [] {
    ResultSet r;
    {
        FileResult p;
        p.status = Status::Extra;
        p.relativePath = L"new.bin";
        r.problems.push_back(p);
    }
    profiling::DirTimingReport t;
    t.listB.push_back({L"sub", 0.012});
    t.hashB.push_back({L"sub", 0.34});

    const std::wstring file = MakeTempDir() + L"\\slow.json";
    std::wstring err;
    VerifyInfo v;
    v.percentRequested = 50;
    v.percentEffective = 50;
    v.pattern = PartialPattern::Center;
    v.patternRandom = true;
    CHECK(exporting::WriteJson(file, r, t, 7, v, err));
    const std::string bytes = ReadFileBytes(file);
    CHECK(bytes.find("\"problems\":[") != std::string::npos);
    CHECK(bytes.find("\"slowest_dirs\":{") != std::string::npos);
    CHECK(bytes.find("\"list_b\":[{\"dir\":\"sub\"") != std::string::npos);
    CHECK(bytes.find("\"hash_b\":[{\"dir\":\"sub\"") != std::string::npos);
    CHECK(bytes.find("\"hash_cache_hits\":7") != std::string::npos);
    CHECK(bytes.find("\"status\":\"EXTRA\"") != std::string::npos);
    CHECK(bytes.find("\"verify\":{\"mode\":\"partial\"") != std::string::npos);
    CHECK(bytes.find("\"percent_requested\":50") != std::string::npos);
    CHECK(bytes.find("\"pattern\":\"center\"") != std::string::npos);
    CHECK(bytes.find("\"random\":true") != std::string::npos);
});

// ---------------------------------------------------------------------------
// Partial content verification (percent/pattern sampling).

TEST("partial: ComputePartialReadPlan thresholds and block math", [] {
    using bv::partial::ComputePartialReadPlan;
    using bv::PartialPattern;
    const uint64_t MiB = 1048576ull;
    // Rule 1: at/below 2 MiB always reads fully, any percent/pattern.
    CHECK(ComputePartialReadPlan(2 * MiB - 1, 50, PartialPattern::Edges).isFullRead);
    CHECK(ComputePartialReadPlan(2 * MiB, 50, PartialPattern::Center).isFullRead);
    // Rule 2: percent 100 is always a full read, both patterns.
    CHECK(ComputePartialReadPlan(10 * MiB, 100, PartialPattern::Edges).isFullRead);
    CHECK(ComputePartialReadPlan(10 * MiB, 100, PartialPattern::Center).isFullRead);
    // Edges 100 MiB @50%: 25 MiB head from zero + 25 MiB tail ending at EOF.
    {
        const auto p = ComputePartialReadPlan(100 * MiB, 50, PartialPattern::Edges);
        CHECK(!p.isFullRead);
        CHECK_EQ(p.off1, 0ull);
        CHECK_EQ(p.len1, 25 * MiB);
        CHECK_EQ(p.len2, 25 * MiB);
        CHECK_EQ(p.off2 + p.len2, 100 * MiB);
    }
    // Odd total goes to the head: 100 MiB @51% -> 26 head + 25 tail.
    {
        const auto p = ComputePartialReadPlan(100 * MiB, 51, PartialPattern::Edges);
        CHECK(!p.isFullRead);
        CHECK_EQ(p.len1, 26 * MiB);
        CHECK_EQ(p.len2, 25 * MiB);
        CHECK_EQ(p.off2 + p.len2, 100 * MiB);
    }
    // Round-half-up in integers: 3 MiB @50% is 1.5 -> 2 blocks.
    {
        const auto p = ComputePartialReadPlan(3 * MiB, 50, PartialPattern::Edges);
        CHECK(!p.isFullRead);
        CHECK_EQ(p.len1, MiB);
        CHECK_EQ(p.len2, MiB);
        CHECK_EQ(p.off2, 2 * MiB);
    }
    // Round down: 3 MiB @49% is 1.47 -> 1 block (head only, no second block).
    {
        const auto p = ComputePartialReadPlan(3 * MiB, 49, PartialPattern::Edges);
        CHECK(!p.isFullRead);
        CHECK_EQ(p.len1, MiB);
        CHECK_EQ(p.len2, 0ull);
    }
    // Zero guard: 3 MiB @1% is 0.03 -> 1 block, never zero.
    {
        const auto p = ComputePartialReadPlan(100 * MiB, 1, PartialPattern::Edges);
        CHECK(!p.isFullRead);
        CHECK_EQ(p.len1, MiB);
        CHECK_EQ(p.len2, 0ull);
    }
    // Collapse: 3 MiB @99% is 2.97 -> 3 blocks covering the file -> full.
    CHECK(ComputePartialReadPlan(3 * MiB, 99, PartialPattern::Edges).isFullRead);
    CHECK(ComputePartialReadPlan(3 * MiB, 99, PartialPattern::Center).isFullRead);
    // Center: 10 MiB @40% -> 4 blocks starting at 3 MiB (single block).
    {
        const auto p = ComputePartialReadPlan(10 * MiB, 40, PartialPattern::Center);
        CHECK(!p.isFullRead);
        CHECK_EQ(p.off1, 3 * MiB);
        CHECK_EQ(p.len1, 4 * MiB);
        CHECK_EQ(p.len2, 0ull);
    }
    // Center odd side-excess stays BEFORE the centre: 11 MiB, 4 blocks.
    {
        const auto p = ComputePartialReadPlan(11 * MiB, 40, PartialPattern::Center);
        CHECK(!p.isFullRead);
        CHECK_EQ(p.off1, 4 * MiB);
        CHECK_EQ(p.len1, 4 * MiB);
    }
    // Center on a non-multiple size discretizes like the truncated size.
    {
        const auto a = ComputePartialReadPlan(10 * MiB + 12345, 40, PartialPattern::Center);
        const auto b = ComputePartialReadPlan(10 * MiB, 40, PartialPattern::Center);
        CHECK_EQ(a.off1, b.off1);
        CHECK_EQ(a.len1, b.len1);
    }
    // Effective level: full plans normalize to 100/Edges whatever was asked.
    {
        const auto full = ComputePartialReadPlan(10 * MiB, 100, PartialPattern::Center);
        const auto e = bv::partial::EffectiveLevel(full, 50, PartialPattern::Center);
        CHECK_EQ(e.percent, 100);
        CHECK(e.pattern == PartialPattern::Edges);
        const auto part = ComputePartialReadPlan(10 * MiB, 50, PartialPattern::Center);
        const auto e2 = bv::partial::EffectiveLevel(part, 50, PartialPattern::Center);
        CHECK_EQ(e2.percent, 50);
        CHECK(e2.pattern == PartialPattern::Center);
    }
});

TEST("partial: ComputePartialReadPlan is pure (bit-identical on repeat)", [] {
    using bv::partial::ComputePartialReadPlan;
    const auto a = ComputePartialReadPlan(123456789ull, 37, bv::PartialPattern::Edges);
    const auto b = ComputePartialReadPlan(123456789ull, 37, bv::PartialPattern::Edges);
    CHECK_EQ(a.off1, b.off1);
    CHECK_EQ(a.len1, b.len1);
    CHECK_EQ(a.off2, b.off2);
    CHECK_EQ(a.len2, b.len2);
    CHECK(a.isFullRead == b.isFullRead);
    const auto c = ComputePartialReadPlan(123456789ull, 37, bv::PartialPattern::Center);
    const auto d = ComputePartialReadPlan(123456789ull, 37, bv::PartialPattern::Center);
    CHECK_EQ(c.off1, d.off1);
    CHECK_EQ(c.len1, d.len1);
});

TEST("partial: MakeKey normalizes percent-100 across patterns (critical)", [] {
    // The easiest mistake to make by distraction: a full read keyed under the
    // pattern that happened to be requested with it. Both MUST collide.
    const auto kFullEdges =
        hashing::HashCache::MakeKey(L"C:\\f\\a.bin", 100, 12345, 100, PartialPattern::Edges);
    const auto kFullCenter =
        hashing::HashCache::MakeKey(L"C:\\f\\a.bin", 100, 12345, 100, PartialPattern::Center);
    CHECK(kFullEdges == kFullCenter);
    // ... while a genuinely partial key must stay distinct from the full one.
    const auto kPart =
        hashing::HashCache::MakeKey(L"C:\\f\\a.bin", 100, 12345, 50, PartialPattern::Edges);
    CHECK(kPart != kFullEdges);
});

namespace {

// Builds the center-difference fixture shared by the Edges/Center end-to-end
// tests: 4 MiB files, identical edges, different middle.
void MakeCenterDiffFixture(const std::wstring& dir, std::wstring& src, std::wstring& dst) {
    src = dir + L"\\src";
    dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    const size_t n = 4 * 1024 * 1024;
    std::string head(1024 * 1024, 'H');
    std::string midA(2 * 1024 * 1024, 'A');
    std::string midB(2 * 1024 * 1024, 'B');
    std::string tail(1024 * 1024, 'T');
    CHECK(WriteFileBytes(src + L"\\f.bin", (head + midA + tail).c_str(), n));
    CHECK(WriteFileBytes(dst + L"\\f.bin", (head + midB + tail).c_str(), n));
}

void RunPartialCompare(const std::wstring& src, const std::wstring& dst, int percent,
                       PartialPattern pattern, ScanReport& out) {
    ScanOptions opts;
    opts.source = src;
    opts.destination = dst;
    opts.mode = ScanMode::Content;
    opts.hashThreads = 2;
    opts.backend = EnumeratorBackend::Win32;
    opts.verifyLevel.percent = percent;
    opts.verifyLevel.pattern = pattern;
    out = ScanController(false).run(opts);
}

} // namespace

TEST("partial: Edges misses a center-only difference (expected false negative)", [] {
    // At 50% Edges samples exactly [0,1 MiB) + [3 MiB,4 MiB): no difference
    // found. This miss is the CORRECT heuristic behaviour, not a bug.
    const auto dir = MakeTempDir();
    std::wstring src, dst;
    MakeCenterDiffFixture(dir, src, dst);
    ScanReport r;
    RunPartialCompare(src, dst, 50, PartialPattern::Edges, r);
    CHECK(r.sourceOk && r.destinationOk);
    CHECK_EQ(r.verify.percentEffective, 50);
    CHECK_EQ(r.results.stats.identicalPartialFiles, 1ull);
    CHECK_EQ(r.results.stats.identicalFiles, 0ull);
    CHECK(r.results.problems.empty());
});

TEST("partial: Center catches the difference Edges misses", [] {
    const auto dir = MakeTempDir();
    std::wstring src, dst;
    MakeCenterDiffFixture(dir, src, dst);
    ScanReport r;
    RunPartialCompare(src, dst, 50, PartialPattern::Center, r);
    CHECK(r.sourceOk && r.destinationOk);
    CHECK_EQ(r.verify.percentEffective, 50);
    CHECK(r.verify.pattern == PartialPattern::Center);
    CHECK_EQ(r.results.stats.contentMismatchPartial, 1ull);
    CHECK_EQ(r.results.stats.contentMismatch, 0ull);
    CHECK_EQ(r.results.problems.size(), 1ull);
    const FileResult& p = r.results.problems[0];
    CHECK(p.status == Status::ContentMismatchPartial);
    CHECK_EQ(p.verifiedPercent, 50); // effective, never nominal-or-Random
    CHECK(p.verifiedPattern == PartialPattern::Center);
});

TEST("partial: Random resolves once per run and applies uniformly", [] {
    // Three fully-different files (same size): a mismatch under EITHER
    // concrete pattern, so every row is stored and its pattern observable.
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    const size_t n = 3 * 1024 * 1024;
    for (int i = 0; i < 3; ++i) {
        const std::wstring name = L"\\f" + std::to_wstring(i) + L".bin";
        CHECK(WriteFileBytes(src + name, std::string(n, 'A').c_str(), n));
        CHECK(WriteFileBytes(dst + name, std::string(n, 'B').c_str(), n));
    }
    ScanReport r;
    RunPartialCompare(src, dst, 50, PartialPattern::Random, r);
    CHECK(r.sourceOk && r.destinationOk);
    CHECK(r.verify.patternRandom);
    CHECK_EQ(r.verify.percentEffective, 50);
    CHECK_EQ(r.results.problems.size(), 3ull);
    // Uniformity: one concrete pattern for the whole run, never a mix and
    // never the Random literal.
    PartialPattern first = PartialPattern::Random;
    for (const FileResult& p : r.results.problems) {
        CHECK(p.status == Status::ContentMismatchPartial);
        CHECK_EQ(p.verifiedPercent, 50);
        CHECK(p.verifiedPattern != PartialPattern::Random);
        if (first == PartialPattern::Random) first = p.verifiedPattern;
        CHECK(p.verifiedPattern == first);
    }
    CHECK(first == r.verify.pattern); // rows agree with the run record
});

TEST("partial: percent 100 is byte-identical to a full Content run", [] {
    // Two snapshot captures (default level vs explicit 100/Edges) must embed
    // bit-identical digests per path: no regression when partial is off.
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    fs::create_directories(src + L"\\sub");
    CHECK(WriteFileBytes(src + L"\\sub\\a.txt", "hello world, hello", 18));
    const size_t big = 3 * 1024 * 1024;
    CHECK(WriteFileBytes(src + L"\\sub\\big.bin", std::string(big, 'Q').c_str(), big));

    ScanOptions cap1;
    cap1.source = src;
    cap1.destination = src;
    cap1.mode = ScanMode::Content;
    cap1.hashThreads = 2;
    cap1.backend = EnumeratorBackend::Win32;
    cap1.snapshotOut = dir + L"\\s1.bin";
    CHECK(ScanController(false).run(cap1).snapshotWritten);

    ScanOptions cap2 = cap1;
    cap2.snapshotOut = dir + L"\\s2.bin";
    cap2.verifyLevel.percent = 100;
    cap2.verifyLevel.pattern = PartialPattern::Edges;
    CHECK(ScanController(false).run(cap2).snapshotWritten);

    FileIndex a(false), b(false);
    std::wstring err, root;
    CHECK(indexio::ReadSnapshot(dir + L"\\s1.bin", a, root, err));
    CHECK(indexio::ReadSnapshot(dir + L"\\s2.bin", b, root, err));
    CHECK_EQ(a.size(), b.size());
    size_t compared = 0;
    for (const auto& kv : a.entries()) {
        if (kv.second.isDirectory) continue; // directories carry no digest
        std::array<uint8_t, 32> da{}, db{};
        CHECK(a.getHash(kv.second.relativePath, da));
        CHECK_MSG(b.getHash(kv.second.relativePath, db), "same paths in both snapshots");
        CHECK(da == db);
        ++compared;
    }
    CHECK(compared == 2ull); // both files actually compared, not vacuous
});

TEST("partial: below-threshold files share the full cache key", [] {
    // Small files (< 2 MiB) always read fully: a partial-50 run stores under
    // the 100/Edges key, so a later full run hits the cache for every file.
    // Separate src/dst trees: with source == destination the two sides share
    // absolute paths (and cache keys) by construction.
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src + L"\\sub");
    CHECK(WriteFileBytes(src + L"\\sub\\a.txt", "hello world, hello", 18));
    CHECK(WriteFileBytes(src + L"\\sub\\b.txt", "second file here!", 17));
    fs::copy(src, dst, fs::copy_options::recursive);
    const std::wstring cache = MakeTempDir() + L"\\hash.bin";

    ScanOptions run1;
    run1.source = src;
    run1.destination = dst;
    run1.mode = ScanMode::Content;
    run1.hashThreads = 2;
    run1.backend = EnumeratorBackend::Win32;
    run1.hashCacheFile = cache;
    run1.verifyLevel.percent = 50;
    run1.verifyLevel.pattern = PartialPattern::Edges;
    const ScanReport r1 = ScanController(false).run(run1);
    CHECK_EQ(r1.hashCacheHits, 0ull); // first run: nothing cached yet
    CHECK_EQ(r1.results.stats.identicalFiles, 2ull); // read fully: full verdicts
    CHECK_EQ(r1.results.stats.identicalPartialFiles, 0ull);

    ScanOptions run2 = run1;
    run2.verifyLevel.percent = 100;
    const ScanReport r2 = ScanController(false).run(run2);
    CHECK_EQ(r2.results.stats.identicalFiles, 2ull);
    CHECK_MSG(r2.hashCacheHits == 4ull, "partial-50 digests must be found under the full key");
    CHECK_EQ(r2.results.stats.readErrors, 0ull);
});

TEST("partial: full-mode json marks the verify section complete", [] {
    ResultSet r;
    profiling::DirTimingReport t;
    VerifyInfo v; // defaults: full, 100, Edges, not random
    const std::wstring file = MakeTempDir() + L"\\full.json";
    std::wstring err;
    CHECK(exporting::WriteJson(file, r, t, 0, v, err));
    const std::string bytes = ReadFileBytes(file);
    CHECK(bytes.find("\"verify\":{\"mode\":\"full\"") != std::string::npos);
    CHECK(bytes.find("\"percent_requested\":100") != std::string::npos);
});

// ---------------------------------------------------------------------------
// Single-file re-verification ("Riscansiona")
// ---------------------------------------------------------------------------

namespace {

bv::SingleVerifyRequest MakeSingleReq(const std::wstring& rel, const std::wstring& src,
                                      const std::wstring& dst) {
    bv::SingleVerifyRequest r;
    r.relativePath = rel;
    r.sourceRoot = src;
    r.destRoot = dst;
    r.mode = bv::ScanMode::Content;
    r.verify.percent = 100;
    r.verify.pattern = bv::PartialPattern::Edges;
    r.cache = nullptr;
    r.cancel = nullptr;
    return r;
}

} // namespace

TEST("singleverify: missing file created identical is recognized", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\f.bin", "content-A", 9));
    // dst lacks f.bin now; user copies it over (identical).
    CHECK(WriteFileBytes(dst + L"\\f.bin", "content-A", 9));
    const bv::SingleVerifyOutcome out = bv::VerifySingleFile(MakeSingleReq(L"f.bin", src, dst));
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::Identical);
    CHECK(out.result.relativePath == L"f.bin");
});

TEST("singleverify: missing file created different is a mismatch", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\f.bin", "content-A", 9));
    CHECK(WriteFileBytes(dst + L"\\f.bin", "content-B", 9)); // same size, differs
    const bv::SingleVerifyOutcome out = bv::VerifySingleFile(MakeSingleReq(L"f.bin", src, dst));
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::ContentMismatch);
});

TEST("singleverify: replaced file verifies identical at 100%", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\f.bin", "content-A", 9));
    CHECK(WriteFileBytes(dst + L"\\f.bin", "content-B", 9));
    // User replaces the destination copy with an identical one.
    CHECK(WriteFileBytes(dst + L"\\f.bin", "content-A", 9));
    const bv::SingleVerifyOutcome out = bv::VerifySingleFile(MakeSingleReq(L"f.bin", src, dst));
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::Identical);
});

TEST("singleverify: modified file is detected", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\f.bin", "content-A", 9));
    CHECK(WriteFileBytes(dst + L"\\f.bin", "content-A", 9));
    // User modifies the destination copy (same size, different bytes).
    CHECK(WriteFileBytes(dst + L"\\f.bin", "content-Z", 9));
    const bv::SingleVerifyOutcome out = bv::VerifySingleFile(MakeSingleReq(L"f.bin", src, dst));
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::ContentMismatch);
});

TEST("singleverify: deleted file becomes missing", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\f.bin", "content-A", 9));
    CHECK(WriteFileBytes(dst + L"\\f.bin", "content-A", 9));
    std::error_code ec;
    fs::remove(dst + L"\\f.bin", ec);
    CHECK(!ec);
    const bv::SingleVerifyOutcome out = bv::VerifySingleFile(MakeSingleReq(L"f.bin", src, dst));
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::Missing);
});

TEST("singleverify: size mismatch performs no content hash", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\f.bin", "content-A", 9));
    CHECK(WriteFileBytes(dst + L"\\f.bin", "longer-content-B", 16));
    std::wstring cacheErr;
    hashing::HashCache cache(MakeTempDir() + L"\\c.bin", cacheErr);
    bv::SingleVerifyRequest req = MakeSingleReq(L"f.bin", src, dst);
    req.cache = &cache; // would gain an entry iff anything were hashed
    const bv::SingleVerifyOutcome out = bv::VerifySingleFile(req);
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::SizeMismatch);
    CHECK_EQ(cache.size(), 0ull);
});

TEST("singleverify: percent honored, not the original scan's", [] {
    // Center-only difference on 4 MiB files: 50% Edges sees nothing
    // (IdenticalPartial), 100% sees the difference (ContentMismatch).
    const std::wstring dir = MakeTempDir();
    std::wstring src, dst;
    MakeCenterDiffFixture(dir, src, dst);
    bv::SingleVerifyRequest half = MakeSingleReq(L"f.bin", src, dst);
    half.verify.percent = 50;
    half.verify.pattern = bv::PartialPattern::Edges;
    const bv::SingleVerifyOutcome oHalf = bv::VerifySingleFile(half);
    CHECK(!oHalf.cancelled);
    CHECK(oHalf.result.status == bv::Status::IdenticalPartial);
    const bv::SingleVerifyOutcome oFull = bv::VerifySingleFile(MakeSingleReq(L"f.bin", src, dst));
    CHECK(!oFull.cancelled);
    CHECK(oFull.result.status == bv::Status::ContentMismatch);
});

TEST("singleverify: pattern honored, center catches what edges miss", [] {
    const std::wstring dir = MakeTempDir();
    std::wstring src, dst;
    MakeCenterDiffFixture(dir, src, dst);
    bv::SingleVerifyRequest req = MakeSingleReq(L"f.bin", src, dst);
    req.verify.percent = 50;
    req.verify.pattern = bv::PartialPattern::Center;
    const bv::SingleVerifyOutcome out = bv::VerifySingleFile(req);
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::ContentMismatchPartial);
    CHECK_EQ(out.result.verifiedPercent, 50);
    CHECK(out.result.verifiedPattern == bv::PartialPattern::Center);
});

TEST("singleverify: random resolves independently, never literally", [] {
    for (int i = 0; i < 20; ++i) {
        const bv::PartialPattern p = bv::ResolveRandomOnce();
        CHECK(p == bv::PartialPattern::Edges || p == bv::PartialPattern::Center);
    }
    // End to end through the orchestrator worker: a Random rescan of two
    // different files resolves to one concrete pattern (never Random).
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    const size_t n = 3 * 1024 * 1024; // above the 2 MiB full-read threshold
    CHECK(WriteFileBytes(src + L"\\f.bin", std::string(n, 'A').c_str(), n));
    CHECK(WriteFileBytes(dst + L"\\f.bin", std::string(n, 'B').c_str(), n));
    bv::ScanOrchestrator orch;
    bv::ScanOrchestrator::SingleVerifyParams p;
    p.relativePath = L"f.bin";
    p.sourceRoot = src;
    p.destRoot = dst;
    p.percent = 50;
    p.pattern = bv::PartialPattern::Random;
    CHECK(orch.requestSingleVerify(p));
    bv::SingleVerifyOutcome out;
    bool got = false;
    for (int i = 0; i < 400 && !got; ++i) {
        if (orch.takeSingleVerifyResult(out)) got = true;
        else std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(got);
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::ContentMismatchPartial);
    CHECK(out.result.verifiedPattern == bv::PartialPattern::Edges ||
          out.result.verifiedPattern == bv::PartialPattern::Center);
    CHECK_EQ(out.result.verifiedPercent, 50);
    {
        const auto st = orch.snapshot();
        CHECK(!st.verifyRunning);
    }
    orch.shutdown();
});

TEST("verify-selection: interruption keeps completed rows and leaves the rest untouched", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\resolved.txt", "a", 1));
    CHECK(WriteFileBytes(dst + L"\\resolved.txt", "a", 1));
    CHECK(WriteFileBytes(src + L"\\missing.txt", "b", 1));

    std::promise<void> finished;
    auto done = finished.get_future();
    std::atomic_bool published{false};
    bv::ScanOrchestrator orch;
    orch.setProgressCallback([&] {
        const auto st = orch.snapshot();
        if (st.verifyRunning && st.verifyPath == L"interrupted.txt") orch.stop();
        if (!st.verifyRunning && st.verifyDone == 2 && !published.exchange(true)) {
            finished.set_value();
        }
    });

    bv::ScanOrchestrator::SingleVerifyParams settings;
    settings.sourceRoot = src;
    settings.destRoot = dst;
    settings.percent = 0;
    CHECK(orch.requestVerifySelection(settings,
                                      {L"resolved.txt", L"missing.txt", L"interrupted.txt"}));
    CHECK(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    bv::ScanOrchestrator::VerifyReport report;
    CHECK(orch.takeVerifyReport(report));
    CHECK_EQ(report.total, 3ull);
    CHECK(report.cancelled);
    CHECK(!report.failed);
    CHECK_EQ(report.rows.size(), 2ull);
    CHECK(report.rows[0].relativePath == L"resolved.txt");
    CHECK(report.rows[0].status == bv::Status::Identical);
    CHECK(report.rows[1].relativePath == L"missing.txt");
    CHECK(report.rows[1].status == bv::Status::Missing);
    CHECK(!orch.snapshot().cancelled);
    CHECK(!orch.takeVerifyReport(report));
    orch.shutdown();
});

TEST("singleverify: both sides gone is a readable error, not a crash", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    const bv::SingleVerifyOutcome out = bv::VerifySingleFile(MakeSingleReq(L"f.bin", src, dst));
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::ReadError);
});

TEST("singleverify: apply replaces rows, removes identicals, fixes stats", [] {
    bv::ResultSet set;
    bv::FileResult oldRow;
    oldRow.status = bv::Status::Missing;
    oldRow.relativePath = L"f.bin";
    oldRow.fullPath = L"C:\\src\\f.bin";
    oldRow.sizeSource = 9;
    set.problems.push_back(oldRow);
    set.stats.missingFiles = 1;

    // Missing -> ContentMismatch: row replaced, counters moved.
    bv::FileResult fresh;
    fresh.status = bv::Status::ContentMismatch;
    fresh.relativePath = L"f.bin";
    fresh.fullPath = L"C:\\src\\f.bin";
    CHECK(bv::ApplySingleResult(set, fresh));
    CHECK_EQ(set.problems.size(), 1ull);
    CHECK(set.problems[0].status == bv::Status::ContentMismatch);
    CHECK_EQ(set.stats.missingFiles, 0ull);
    CHECK_EQ(set.stats.contentMismatch, 1ull);

    // ContentMismatch -> Identical: row removed, identical counted.
    bv::FileResult done;
    done.status = bv::Status::Identical;
    done.relativePath = L"f.bin";
    CHECK(bv::ApplySingleResult(set, done));
    CHECK(set.problems.empty());
    CHECK_EQ(set.stats.contentMismatch, 0ull);
    CHECK_EQ(set.stats.identicalFiles, 1ull);

    // Stale outcome (row already gone): ignored, stats untouched.
    CHECK(!bv::ApplySingleResult(set, done));
    CHECK_EQ(set.stats.identicalFiles, 1ull);

    // Saturating counters: a present-but-uncounted row must not wrap.
    bv::FileResult orphan;
    orphan.status = bv::Status::Extra;
    orphan.relativePath = L"g.bin";
    set.problems.push_back(orphan);
    CHECK_EQ(set.stats.extraFiles, 0ull);
    bv::FileResult fixed;
    fixed.status = bv::Status::SizeMismatch;
    fixed.relativePath = L"g.bin";
    CHECK(bv::ApplySingleResult(set, fixed));
    CHECK_EQ(set.stats.extraFiles, 0ull);
    CHECK_EQ(set.stats.sizeMismatch, 1ull);
});

TEST("singleverify: metadata error preserves the healthy side's size", [] {
    const auto dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src + L"\\sub");
    fs::create_directories(dst + L"\\sub");
    CHECK(WriteFileBytes(src + L"\\sub\\f.bin", "content-A", 9));
    CHECK(WriteFileBytes(dst + L"\\sub\\f.bin", "content-A", 9));

    // Deny listing on B's parent: B's metadata becomes unreadable while A is
    // fine. Probe first: if the OS does not report ACCESS_DENIED, skip (same
    // convention as the other icacls tests) instead of asserting blindly.
    const std::wstring dstSub = dst + L"\\sub";
    if (!DenyListAccess(dstSub)) {
        test::Skip("icacls non disponibile");
        RestoreAccess(dstSub);
        return;
    }
    ScopeGuard restoreB{[&] { RestoreAccess(dstSub); }};
    {
        const DWORD attrs = GetFileAttributesW((dstSub + L"\\f.bin").c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_ACCESS_DENIED) {
            test::Skip("ACL denial non applicata");
            return;
        }
    }
    {
        const bv::SingleVerifyOutcome out =
            bv::VerifySingleFile(MakeSingleReq(L"sub\\f.bin", src, dst));
        CHECK(!out.cancelled);
        CHECK(out.result.status == bv::Status::AccessDenied);
        CHECK_EQ(out.result.sizeSource, 9ull); // A healthy: preserved
        CHECK_EQ(out.result.sizeDest, 0ull);   // B failed: default, never invented
    }

    // Mirror: A denied, B healthy.
    const std::wstring srcSub = src + L"\\sub";
    RestoreAccess(dstSub);
    if (!DenyListAccess(srcSub)) {
        test::Skip("icacls non disponibile");
        RestoreAccess(srcSub);
        return;
    }
    ScopeGuard restoreA{[&] { RestoreAccess(srcSub); }};
    {
        const DWORD attrs = GetFileAttributesW((srcSub + L"\\f.bin").c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_ACCESS_DENIED) {
            test::Skip("ACL denial non applicata");
            return;
        }
    }
    const bv::SingleVerifyOutcome out =
        bv::VerifySingleFile(MakeSingleReq(L"sub\\f.bin", src, dst));
    CHECK(!out.cancelled);
    CHECK(out.result.status == bv::Status::AccessDenied);
    CHECK_EQ(out.result.sizeSource, 0ull);
    CHECK_EQ(out.result.sizeDest, 9ull); // B healthy: preserved
});

TEST("singleverify: internal worker error is a consumable read error", [] {
    // Unit contract of the worker catch path (a throw can never be injected
    // cleanly, so the builder itself is tested): coherent ReadError carrying
    // the detail, consumable by the GUI like any other outcome.
    bv::SingleVerifyRequest req;
    req.relativePath = L"f.bin";
    req.sourceRoot = L"C:\\src";
    req.destRoot = L"C:\\dst";
    const bv::FileResult withWhat = bv::MakeInternalVerifyError(req, "boom");
    CHECK(withWhat.status == bv::Status::ReadError);
    CHECK(withWhat.relativePath == L"f.bin");
    CHECK(withWhat.fullPath == L"C:\\dst\\f.bin"); // both-failed fallback convention
    CHECK(!withWhat.errorMessage.empty());
    CHECK(withWhat.errorMessage.find(L"boom") != std::wstring::npos);
    const bv::FileResult noWhat = bv::MakeInternalVerifyError(req, nullptr);
    CHECK(noWhat.status == bv::Status::ReadError);
    CHECK(!noWhat.errorMessage.empty()); // unknown: still explicit, never silent

    // The GUI consumes it like any ReadError: row replaced, stats fixed.
    bv::ResultSet set;
    bv::FileResult oldRow;
    oldRow.status = bv::Status::Missing;
    oldRow.relativePath = L"f.bin";
    set.problems.push_back(oldRow);
    set.stats.missingFiles = 1;
    CHECK(bv::ApplySingleResult(set, withWhat));
    CHECK_EQ(set.problems.size(), 1ull);
    CHECK(set.problems[0].status == bv::Status::ReadError);
    CHECK_EQ(set.stats.missingFiles, 0ull);
    CHECK_EQ(set.stats.readErrors, 1ull);
});

int main() {
    const int rc = test::Summary();
    CleanupTempDirs();
    return rc;
}
