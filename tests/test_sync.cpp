// Tests for the Sync module: path containment, plan building (A->B),
// execution end-to-end (files, dirs, links, guards, cancel, error policy)
// and ResultSet integration via ApplySingleResult.

#include <chrono>
#include <filesystem>
#include <random>
#include <sstream>
#include <string>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "Comparison/SingleVerify.h"
#include "Filesystem/PathUtil.h"
#include "Filesystem/ReparsePoint.h"
#include "Filesystem/Win32Enumerator.h"
#include "Hashing/Sha256.h"
#include "ScanOrchestrator.h"
#include "Sync/SyncConfirm.h"
#include "Sync/SyncExecutor.h"
#include "Sync/SyncFs.h"
#include "Sync/SyncPath.h"
#include "Sync/SyncPlan.h"
#include "TestHarness.h"
#include "TestHelpers.h"

using namespace bv;
using namespace bv::sync;
using namespace bv::testutil;
namespace fs = std::filesystem;

namespace {

FileResult MakeRow(Status st, const std::wstring& rel, bool isDir = false,
                   uint64_t sizeSrc = 0, uint64_t sizeDst = 0,
                   ReparseKind kind = ReparseKind::None) {
    FileResult r;
    r.status = st;
    r.relativePath = rel;
    r.isDirectory = isDir;
    r.sizeSource = sizeSrc;
    r.sizeDest = sizeDst;
    r.reparseKind = kind;
    // Present-side nature, like the real classifiers: Missing rows carry the
    // source side, Extra rows the destination side, mismatches both as files.
    if (st == Status::Missing) {
        r.srcIsDirectory = isDir;
        r.srcReparseKind = kind;
    } else if (st == Status::Extra) {
        r.dstIsDirectory = isDir;
    } else {
        r.srcIsDirectory = isDir;
        r.srcReparseKind = kind;
        r.dstIsDirectory = isDir;
    }
    return r;
}

// Mismatch row with asymmetric sides (file <-> dir, link transitions).
FileResult MakeMismatchRow(const std::wstring& rel, bool srcIsDir, ReparseKind srcKind,
                           bool dstIsDir, ReparseKind dstKind, uint64_t sizeSrc = 0,
                           uint64_t sizeDst = 0,
                           Status st = Status::SizeMismatch) {
    FileResult r;
    r.status = st;
    r.relativePath = rel;
    r.isDirectory = false;
    r.srcIsDirectory = srcIsDir;
    r.srcReparseKind = srcKind;
    r.reparseKind = dstKind;
    r.dstIsDirectory = dstIsDir;
    r.sizeSource = sizeSrc;
    r.sizeDest = sizeDst;
    return r;
}

std::string ReadAll(const std::wstring& path) {
    return ReadFileBytes(path);
}

} // namespace

TEST("safety: nested live roots block scan and every sync before any deletion", [] {
    const auto parent = MakeTempDir(), child = parent + L"\\foto";
    CHECK(fs::create_directory(child));
    CHECK(WriteFileBytes(child + L"\\x.jpg", "keep", 4));
    CHECK(WriteFileBytes(parent + L"\\other", "safe", 4));
    for (bool reverse : {true, false}) {
        const auto& a = reverse ? child : parent;
        const auto& b = reverse ? parent : child;
        ScanOrchestrator orch;
        orch.setSource(a);
        orch.setDest(b);
        CHECK(!orch.startLiveScan());
        CHECK(!orch.snapshot().running);
        CHECK(orch.snapshot().statusNote.find(L"contiene") != std::wstring::npos);
        const auto extra = MakeRow(Status::Extra, reverse ? L"foto\\x.jpg" : L"x.jpg", false, 0, 4);
        ResultSet rows;
        rows.problems.push_back(extra);
        for (const auto& plan : {BuildSyncPlan(rows, a, b),
                                 BuildSingleActionPlan(extra, ManualOp::DeleteAtDst, a, b, false),
                                 BuildSelectionPlan(rows, {extra.relativePath}, a, b, false)}) {
            CHECK(!plan.actions.empty());
            const auto report = ExecutePlan(plan, nullptr);
            CHECK(report.rootsRejected);
            CHECK_EQ(report.failedCount, 1u);
            CHECK_EQ(report.doneCount, 0u);
            CHECK(ReadAll(child + L"\\x.jpg") == "keep");
        }
    }
    CHECK(ReadAll(parent + L"\\other") == "safe");
    CHECK(!pathutil::LiveRootError(parent, child + L"\\..").empty());
    bool unavailable = false;
    CHECK(!pathutil::LiveRootError(child, L"", &unavailable).empty());
    CHECK(unavailable);
    CHECK(!pathutil::LiveRootError(child, child, &unavailable).empty());
    CHECK(!unavailable);
    CHECK(pathutil::LiveRootError(child, parent + L"\\foto2").empty());
});

TEST("safety: aliases of a parent directory also block nested sync", [] {
    const auto dir = MakeTempDir(), alias = MakeTempDir() + L"\\alias";
    CHECK(fs::create_directory(dir + L"\\sub"));
    if (!CreateJunction(alias, dir)) {
        test::Skip("junction unavailable");
        return;
    }
    CHECK(!pathutil::LiveRootError(alias, dir + L"\\sub").empty());
    CHECK(!pathutil::LiveRootError(alias + L"\\sub", dir).empty());
});

TEST("sync: single destructive actions require explicit confirmation on the correct side", [] {
    const auto warning = [](const FileResult& row, ManualOp op, bool reverse = false) {
        return SingleActionWarning(BuildSingleActionPlan(row, op, L"C:\\A", L"C:\\B", reverse));
    };
    CHECK(warning(MakeRow(Status::Missing, L"x"), ManualOp::CopyToDst).empty());
    CHECK(warning(MakeRow(Status::Extra, L"x"), ManualOp::DeleteAtDst).find(L"C:\\B\\x") != std::wstring::npos);
    CHECK(warning(MakeRow(Status::Extra, L"x", false, 0, 0, ReparseKind::SymlinkFile),
                  ManualOp::DeleteAtDst).find(L"solo il link") != std::wstring::npos);
    CHECK(warning(MakeRow(Status::Extra, L"x", true), ManualOp::DeleteAtDst).find(L"vuota") != std::wstring::npos);
    const auto replace = warning(MakeRow(Status::SizeMismatch, L"x"), ManualOp::ReplaceToDst, true);
    CHECK(replace.find(L"C:\\A\\x") < replace.find(L"C:\\B\\x"));
    CHECK(replace.find(L"C:\\B\\x") != std::wstring::npos);
});

TEST("sync: flush failure preserves old file, OFF bypasses flush, ON preserves read-only", [] {
    const auto a = MakeTempDir(), b = MakeTempDir();
    const auto src = a + L"\\x", dst = b + L"\\x";
    CHECK(WriteFileBytes(src, "new!", 4));
    CHECK(WriteFileBytes(dst, "old", 3));
    CHECK(SetFileAttributesW(src.c_str(), FILE_ATTRIBUTE_READONLY));
    const auto plan = BuildSyncPlan(RunScan(a,b,ScanMode::Size).results,a,b);
    CHECK(plan.forceFlush);
    CHECK_EQ(plan.actions.size(), 1u);
    if (plan.actions.empty()) return;
    std::wstring error;
    uint32_t code = 0;
    int calls = 0;
    const auto failFlush = [&](void*) { ++calls; return ERROR_DISK_FULL; };
    CHECK(!CopyFileStaged(a,src,b,dst,plan.actions.front(),nullptr,error,&code,{},true,failFlush));
    CHECK_EQ(calls, 1);
    CHECK_EQ(code, static_cast<uint32_t>(ERROR_DISK_FULL));
    CHECK(error.find(L"Flush") != std::wstring::npos);
    CHECK(ReadAll(dst) == "old");
    CHECK(std::distance(fs::directory_iterator(b), fs::directory_iterator{}) == 1);
    CHECK(CopyFileStaged(a,src,b,dst,plan.actions.front(),nullptr,error,&code,{},false,failFlush));
    CHECK_EQ(calls, 1);
    CHECK(ReadAll(dst) == "new!");
    CHECK(SetFileAttributesW(dst.c_str(), FILE_ATTRIBUTE_NORMAL));
    CHECK(DeleteFileW(dst.c_str()));
    const auto copy = BuildSyncPlan(RunScan(a,b,ScanMode::Size).results,a,b);
    CHECK_EQ(ExecutePlan(copy,nullptr).doneCount, 1u);
    CHECK(ReadAll(dst) == "new!");
    CHECK(GetFileAttributesW(dst.c_str()) & FILE_ATTRIBUTE_READONLY);
    CHECK(GetFileAttributesW(src.c_str()) & FILE_ATTRIBUTE_READONLY);
});

TEST("sync: source locked for writing reports Windows sharing violation", [] {
    const auto a = MakeTempDir(), b = MakeTempDir();
    const auto src = a + L"\\x";
    CHECK(WriteFileBytes(src, "abc", 3));
    const auto plan = BuildSyncPlan(RunScan(a,b,ScanMode::Size).results,a,b);
    HANDLE writer = CreateFileW(src.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(writer != INVALID_HANDLE_VALUE);
    const auto report = ExecutePlan(plan, nullptr);
    CloseHandle(writer);
    CHECK_EQ(report.failedCount, 1u);
    if (report.items.empty()) return;
    CHECK_EQ(report.items.front().winError, static_cast<uint32_t>(ERROR_SHARING_VIOLATION));
    CHECK(report.items.front().message.find(L"Windows 32") != std::wstring::npos);
    CHECK(fs::is_empty(b));
});

TEST("safety: partial Win32 listings cannot authorize a full or selected sync", [] {
    const auto a = MakeTempDir(), b = MakeTempDir(), work = MakeTempDir();
    for (const auto& root : {a, b}) {
        CHECK(fs::create_directory(root + L"\\private"));
        CHECK(WriteFileBytes(root + L"\\private\\keep", "original", 8));
    }
    // A matched discrepancy survives even when unmatched rows are suppressed.
    CHECK(WriteFileBytes(a + L"\\known", "new", 3));
    CHECK(WriteFileBytes(b + L"\\known", "before", 6));
    CHECK(fs::create_directory(a + L"\\ok"));
    CHECK(fs::create_directory(b + L"\\ok"));
    CHECK(WriteFileBytes(a + L"\\ok\\only_a", "a", 1));
    CHECK(WriteFileBytes(b + L"\\ok\\only_b", "b", 1));
    ScanOptions opts;
    opts.source = a;
    opts.destination = b;
    opts.mode = ScanMode::Size;
    opts.backend = EnumeratorBackend::Win32;
    opts.sessionOut = work + L"\\base";
    ScanController controller(false);
    CHECK(controller.run(opts).sessionSaved);
    opts.resumeFrom = opts.sessionOut;
    opts.sessionOut.clear();
    for (bool denyA : {true, false}) {
        const auto dir = (denyA ? a : b) + L"\\private";
        ScopeGuard restore{[&] { RestoreAccess(dir); }};
        if (!DenyListAccess(dir, L"(RD)")) {
            test::Skip("icacls unavailable");
            return;
        }
        for (bool resume : {false, true}) {
            auto scan = opts;
            if (!resume) {
                scan.resumeFrom.clear();
                scan.sessionOut = work + L"\\gap-session";
            }
            const auto r = controller.run(scan);
            if (!resume) {
                CHECK(r.sourceOk && r.destinationOk);
                CHECK(!r.results.enumerationComplete);
                CHECK(r.listingGaps > 0);
                CHECK_EQ(r.results.stats.missingFiles, 1ull);
                CHECK_EQ(r.results.stats.extraFiles, 1ull);
                CHECK(r.results.stats.suppressedUnderGaps >= 1);
                CHECK(!r.sessionSaved);
                bool sawA = false, sawB = false;
                for (const auto& row : r.results.problems) {
                    if (row.relativePath == L"ok\\only_a") sawA = row.status == Status::Missing;
                    if (row.relativePath == L"ok\\only_b") sawB = row.status == Status::Extra;
                    CHECK((row.status != Status::Missing && row.status != Status::Extra) ||
                          row.relativePath.find(L"private\\") != 0);
                    CHECK(row.incompleteScan);
                }
                CHECK(sawA && sawB);
            } else {
                CHECK(denyA ? !r.sourceOk : !r.destinationOk);
            }
            CHECK(r.results.stats.accessDenied > 0);
            CHECK(BuildSyncPlan(r.results, a, b).actions.empty());
            for (const auto& row : r.results.problems) {
                if (row.relativePath == L"known")
                    CHECK(BuildSingleActionPlan(row, ManualOp::ReplaceToDst, a, b, false)
                              .actions.empty());
            }
            for (bool reverse : {true, false})
                CHECK(BuildSelectionPlan(r.results, {L"known", L"private\\keep"},
                                         a, b, reverse).actions.empty());
        }
        if (denyA) {
            ScanOptions snapshot;
            snapshot.source = a;
            snapshot.backend = EnumeratorBackend::Win32;
            snapshot.snapshotOut = work + L"\\partial.bin";
            CHECK(!controller.run(snapshot).snapshotWritten);
            CHECK(!fs::exists(snapshot.snapshotOut));
        }
    }
});

TEST("sync: zero available bytes block deletes before copies, unknown space permits execution", [] {
    const auto a = MakeTempDir(), b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\new", "new", 3));
    CHECK(WriteFileBytes(b + L"\\old", "old", 3));
    const auto plan = BuildSyncPlan(RunScan(a, b, ScanMode::Size).results, a, b, true);
    CHECK_EQ(plan.actions.size(), 2u);
    const auto full = ExecutePlan(plan, nullptr, {}, {},
        [](const std::wstring&) { return std::optional<uint64_t>{0}; });
    CHECK(full.diskFullAbort);
    CHECK_EQ(full.notExecuted, plan.actions.size());
    CHECK_EQ(full.doneCount, 0u);
    CHECK(ReadFileBytes(b + L"\\old") == "old");
    CHECK(!fs::exists(b + L"\\new"));
    const auto unknown = ExecutePlan(plan, nullptr, {}, {},
        [](const std::wstring&) { return std::optional<uint64_t>{}; });
    CHECK_EQ(unknown.doneCount, 2u);
    CHECK(ReadFileBytes(b + L"\\new") == "new");
});

TEST("sync: both Windows disk-full codes request a plan abort", [] {
    CHECK(IsDiskFullCode(ERROR_DISK_FULL));
    CHECK(IsDiskFullCode(ERROR_HANDLE_DISK_FULL));
    CHECK(!IsDiskFullCode(ERROR_ACCESS_DENIED));
    CHECK(!IsDiskFullCode(ERROR_SUCCESS));
});

TEST("safety: junction root can be scanned but cannot be synchronized", [] {
    const auto work = MakeTempDir(), target = MakeTempDir(), dest = MakeTempDir();
    const auto link = work + L"\\root";
    CHECK(WriteFileBytes(target + L"\\item", "a", 1));
    std::wstring err;
    if (!CreateLink(link, target, ReparseKind::Junction, err)) {
        test::Skip("junction unavailable");
        return;
    }
    ScanController controller(false);
    for (auto backend : {EnumeratorBackend::Win32, EnumeratorBackend::Auto}) {
        ScanOptions opts;
        opts.source = target;
        opts.destination = dest;
        opts.backend = backend;
        opts.mode = ScanMode::Size;
        const auto direct = controller.run(opts);
        opts.source = link;
        const auto linked = controller.run(opts);
        CHECK(linked.sourceOk && linked.destinationOk && linked.results.enumerationComplete);
        CHECK_EQ(direct.results.stats.missingFiles, 1ull);
        CHECK_EQ(linked.results.stats.missingFiles, direct.results.stats.missingFiles);
        CHECK_EQ(linked.results.problems.size(), 1u);
        const auto plan = BuildSyncPlan(linked.results, link, dest);
        CHECK_EQ(plan.actions.size(), 1u);
        const auto synced = ExecutePlan(plan, nullptr);
        CHECK_EQ(synced.doneCount, 0u);
        CHECK_EQ(synced.failedCount, 1u);
        if (!synced.items.empty())
            CHECK(synced.items.front().message.find(L"radice reparse point") != std::wstring::npos);
        CHECK(!fs::exists(dest + L"\\item"));
    }
});

TEST("safety: changed Extra survives explicit deletion and parent cleanup", [] {
    const auto a = MakeTempDir(), b = MakeTempDir();
    CHECK(fs::create_directory(b + L"\\sub"));
    const auto file = b + L"\\sub\\item";
    CHECK(WriteFileBytes(file, "old", 3));
    const auto scan = RunScan(a, b, ScanMode::Size);
    CHECK_EQ(scan.results.stats.extraFiles, 1ull);
    CHECK(WriteFileBytes(file, "NEW", 3));
    BumpMtimeMinutes(file, 10);
    const auto rep = ExecutePlan(BuildSyncPlan(scan.results, a, b), nullptr);
    CHECK(rep.failedCount > 0);
    CHECK(ReadAll(file) == "NEW");
});

TEST("safety: copy refuses a new destination and stale source or destination", [] {
    for (int scenario : {0, 1, 2}) {
        const auto a = MakeTempDir(), b = MakeTempDir();
        const auto src = a + L"\\item", dst = b + L"\\item";
        CHECK(WriteFileBytes(src, "AAA", 3));
        if (scenario) CHECK(WriteFileBytes(dst, "BBB", 3));
        const auto scan = RunScan(a, b, ScanMode::Content);
        const auto plan = BuildSelectionPlan(scan.results, {L"item"}, a, b, false);
        CHECK_EQ(plan.actions.size(), 1ull);
        const auto& changed = scenario == 1 ? src : dst;
        CHECK(WriteFileBytes(changed, "NEW", 3));
        BumpMtimeMinutes(changed, 5);
        CHECK_EQ(ExecutePlan(plan, nullptr).failedCount, 1ull);
        CHECK(ReadAll(dst) == (scenario == 1 ? "BBB" : "NEW"));
    }
});

TEST("safety: a reappeared source blocks reverse manual deletion", [] {
    const auto a = MakeTempDir(), b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\only", "keep", 4));
    const auto scan = RunScan(a, b, ScanMode::Size);
    CHECK_EQ(scan.results.problems.size(), 1ull);
    if (scan.results.problems.empty()) return;
    const auto plan = BuildSingleActionPlan(scan.results.problems.front(),
                                             ManualOp::DeleteAtDst, a, b, true);
    CHECK(WriteFileBytes(b + L"\\only", "new", 3));
    CHECK_EQ(ExecutePlan(plan, nullptr).failedCount, 1ull);
    CHECK(ReadAll(a + L"\\only") == "keep");
});

TEST("safety: replacing a hard-linked file leaves its other name intact", [] {
    const auto a = MakeTempDir(), b = MakeTempDir(), outside = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\item", "replacement", 11));
    const auto dst = b + L"\\item", alias = outside + L"\\alias";
    CHECK(WriteFileBytes(dst, "old", 3));
    if (!CreateHardLinkW(alias.c_str(), dst.c_str(), nullptr)) {
        test::Skip("hard links unavailable");
        return;
    }
    const auto scan = RunScan(a, b, ScanMode::Size);
    CHECK_EQ(ExecutePlan(BuildSyncPlan(scan.results, a, b), nullptr).failedCount, 0ull);
    CHECK(ReadAll(dst) == "replacement");
    CHECK(ReadAll(alias) == "old");
});

TEST("safety: full content verification catches edits with restored mtime", [] {
    for (bool changeSource : {true, false}) {
        const auto a = MakeTempDir(), b = MakeTempDir();
        const auto src = a + L"\\item", dst = b + L"\\item";
        CHECK(WriteFileBytes(src, "AAA", 3));
        CHECK(WriteFileBytes(dst, "BBB", 3));
        const auto scan = RunScan(a, b, ScanMode::Content);
        CHECK_EQ(scan.results.stats.contentMismatch, 1ull);
        const auto& changed = changeSource ? src : dst;
        const auto time = fs::last_write_time(changed);
        CHECK(WriteFileBytes(changed, "NEW", 3));
        fs::last_write_time(changed, time);
        const auto rep = ExecutePlan(BuildSyncPlan(scan.results, a, b), nullptr);
        CHECK_EQ(rep.failedCount, 1ull);
        CHECK(ReadAll(dst) == (changeSource ? "BBB" : "NEW"));
        for (const auto& entry : fs::directory_iterator(b)) CHECK(entry.path() == dst);
    }
});

TEST("safety: sharing violation at publish preserves the old file and cleans staging", [] {
    const auto a = MakeTempDir(), b = MakeTempDir();
    const auto dst = b + L"\\item";
    CHECK(WriteFileBytes(a + L"\\item", "replacement", 11));
    CHECK(WriteFileBytes(dst, "old", 3));
    CHECK(SetFileAttributesW(dst.c_str(), FILE_ATTRIBUTE_READONLY));
    const auto scan = RunScan(a, b, ScanMode::Size);
    HANDLE hold = CreateFileW(dst.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(hold != INVALID_HANDLE_VALUE);
    if (hold == INVALID_HANDLE_VALUE) return;
    const auto rep = ExecutePlan(BuildSyncPlan(scan.results, a, b), nullptr);
    CloseHandle(hold);
    CHECK_EQ(rep.failedCount, 1ull);
    CHECK(ReadAll(dst) == "old");
    CHECK((GetFileAttributesW(dst.c_str()) & FILE_ATTRIBUTE_READONLY) != 0);
    for (const auto& entry : fs::directory_iterator(b)) CHECK(entry.path() == dst);
    // The original implementation supports replacing a read-only file.
    // Retry after unlocking, using the same still-current scan.
    CHECK_EQ(ExecutePlan(BuildSyncPlan(scan.results, a, b), nullptr).failedCount, 0ull);
    CHECK(ReadAll(dst) == "replacement");
});

TEST("safety: deletion never retries a recreated child during ancestor cleanup", [] {
    const auto a = MakeTempDir(), b = MakeTempDir();
    CHECK(fs::create_directory(b + L"\\dir"));
    const auto file = b + L"\\dir\\item";
    CHECK(WriteFileBytes(file, "old", 3));
    const auto scan = RunScan(a, b, ScanMode::Size);
    const auto plan = BuildSyncPlan(scan.results, a, b);
    bool recreated = false;
    const auto rep = ExecutePlan(plan, nullptr, [&](size_t, size_t, const std::wstring& rel) {
        if (rel == L"dir") {
            CHECK(!fs::exists(file));
            recreated = WriteFileBytes(file, "recreated", 9);
        }
    });
    CHECK(recreated);
    CHECK_EQ(rep.skippedCount, 1ull);
    CHECK(ReadAll(file) == "recreated");
});

TEST("safety: a junction replacing a parent or a leaf blocks writes", [] {
    for (bool parent : {false, true}) {
        const auto a = MakeTempDir(), b = MakeTempDir(), outside = MakeTempDir();
        CHECK(fs::create_directory(a + L"\\dir"));
        CHECK(fs::create_directory(b + L"\\dir"));
        CHECK(WriteFileBytes(a + L"\\dir\\item", "copy", 4));
        CHECK(WriteFileBytes(outside + L"\\item", "keep", 4));
        const auto scan = RunScan(a, b, ScanMode::Size);
        const auto link = b + (parent ? L"\\dir" : L"\\dir\\item");
        if (parent) fs::rename(link, b + L"\\original");
        std::wstring err;
        CHECK(CreateLink(link, outside, ReparseKind::Junction, err));
        const auto rep = ExecutePlan(BuildSyncPlan(scan.results, a, b), nullptr);
        CHECK_EQ(rep.failedCount, 1ull);
        CHECK(GetReparseKind(link, true) == ReparseKind::Junction);
        CHECK(ReadAll(outside + L"\\item") == "keep");
    }
});

TEST("safety: a queued directory replaced by a junction is never enumerated", [] {
    const auto root = MakeTempDir(), outside = MakeTempDir();
    CHECK(fs::create_directory(root + L"\\pending"));
    CHECK(WriteFileBytes(outside + L"\\private", "x", 1));
    std::vector<ScanError> errors;
    bool followed = false;
    Win32Enumerator enumerator;
    const bool ok = enumerator.enumerate(root, [&](FileEntry&& e) {
        if (e.relativePath == L"pending") {
            fs::rename(root + L"\\pending", root + L"\\old");
            std::wstring err;
            CHECK(CreateLink(root + L"\\pending", outside, ReparseKind::Junction, err));
        }
        if (e.relativePath == L"pending\\private") followed = true;
        return true;
    }, [&](const ScanError& e) { errors.push_back(e); });
    CHECK(!ok);
    CHECK(!followed);
    CHECK(!errors.empty() && errors.front().path == L"pending");
});

TEST("safety: a missing source root never validates an Extra deletion", [] {
    const auto a = MakeTempDir(), b = MakeTempDir();
    CHECK(fs::create_directory(a + L"\\src"));
    CHECK(WriteFileBytes(b + L"\\item", "keep", 4));
    const auto scan = RunScan(a + L"\\src", b, ScanMode::Size);
    const auto plan = BuildSyncPlan(scan.results, a + L"\\src", b);
    fs::rename(a + L"\\src", a + L"\\moved");
    CHECK_EQ(ExecutePlan(plan, nullptr).failedCount, 1ull);
    CHECK(ReadAll(b + L"\\item") == "keep");
});

TEST("sync-path: canonical rel resolves, attacks rejected", [] {
    CHECK(ResolveWithinRoot(L"C:\\root", L"file:stream").empty());
    CHECK(ResolveWithinRoot(L"C:\\root", std::wstring(L"item\0tail", 9)).empty());
    CHECK(ResolveWithinRoot(L"C:\\A", L"sub\\f.txt") == L"C:\\A\\sub\\f.txt");
    CHECK(ResolveWithinRoot(L"C:\\A", L"a/b") == L"C:\\A\\a\\b");
    CHECK(ResolveWithinRoot(L"C:\\A", L"") == L"");
    CHECK(ResolveWithinRoot(L"C:\\A", L"..\\x") == L"");
    CHECK(ResolveWithinRoot(L"C:\\A", L"sub\\..\\x") == L"");
    CHECK(ResolveWithinRoot(L"C:\\A", L"C:\\other\\f") == L"");
    CHECK(ResolveWithinRoot(L"C:\\A", L"\\abs") == L"");
    CHECK(ResolveWithinRoot(L"C:\\A", L"sub\\\\f") == L"");
    CHECK(ResolveWithinRoot(L"C:\\A", L"sub\\") == L"");
    CHECK(ResolveWithinRoot(L"C:\\A", L".\\f") == L"");
    // Case-insensitive roots still contain.
    CHECK(ResolveWithinRoot(L"c:\\a", L"SUB\\F") == L"c:\\a\\SUB\\F");
    CHECK(FreeBytesOnVolume(MakeTempDir()) > 0);
});

TEST("sync-plan: mixed rows produce ordered actions and skips", [] {
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"new.txt", false, 100));
    rs.problems.push_back(MakeRow(Status::Missing, L"emptydir", true));
    rs.problems.push_back(MakeRow(Status::Extra, L"old.txt", false, 0, 5));
    rs.problems.push_back(MakeRow(Status::Extra, L"exdir", true));
    rs.problems.push_back(MakeRow(Status::SizeMismatch, L"chg.txt", false, 50, 60));
    rs.problems.push_back(MakeMismatchRow(L"j", true, ReparseKind::Junction, true,
                                          ReparseKind::Junction, 0, 0,
                                          Status::ContentMismatch));
    rs.problems.push_back(
        MakeRow(Status::Missing, L"weird", false, 0, 0, ReparseKind::Other));
    rs.problems.push_back(MakeRow(Status::ReadError, L"err.txt"));

    const SyncPlan plan = BuildSyncPlan(rs, L"C:\\A", L"C:\\B");
    CHECK_EQ(plan.actions.size(), 6ull);
    // Order: DirCreate, deletes, DirDelete, file writes, link writes.
    CHECK(plan.actions[0].op == SyncOp::DirCreate);
    CHECK(plan.actions[1].op == SyncOp::FileDelete);
    CHECK(plan.actions[2].op == SyncOp::DirDelete);
    CHECK(plan.actions[3].op == SyncOp::FileCopy);
    CHECK(plan.actions[4].op == SyncOp::FileReplace);
    CHECK(plan.actions[5].op == SyncOp::LinkReplace);
    CHECK_EQ(plan.summary.copyFiles, 1ull);
    CHECK_EQ(plan.summary.bytesToCopy, 150ull);
    CHECK_EQ(plan.skipped.size(), 2ull);
    CHECK(plan.sourceIsA);
});

TEST("sync-plan: extra ancestors are scheduled deepest-first", [] {
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Extra, L"ex\\a.txt"));
    rs.problems.push_back(MakeRow(Status::Extra, L"ex\\sub\\b.txt"));
    const SyncPlan plan = BuildSyncPlan(rs, L"C:\\A", L"C:\\B");
    // 2 file deletes + guarded deletes for ex and ex\sub (sub first).
    CHECK_EQ(plan.actions.size(), 4ull);
    CHECK(plan.actions[0].op == SyncOp::FileDelete);
    CHECK(plan.actions[1].op == SyncOp::FileDelete);
    CHECK(plan.actions[2].op == SyncOp::DirDelete);
    CHECK(plan.actions[2].relativePath == L"ex\\sub");
    CHECK(plan.actions[3].op == SyncOp::DirDelete);
    CHECK(plan.actions[3].relativePath == L"ex");
});

TEST("sync-plan: selection plan emits only selected rows in both directions", [] {
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"keep.txt", false, 7));
    rs.problems.push_back(MakeRow(Status::Missing, L"sel_missing.txt", false, 40));
    rs.problems.push_back(MakeRow(Status::Extra, L"sel_extra.txt"));
    rs.problems.push_back(MakeRow(Status::SizeMismatch, L"sel_chg.txt", false, 50, 60));
    const std::vector<std::wstring> sel = {L"sel_missing.txt", L"sel_extra.txt",
                                           L"sel_chg.txt"};

    const SyncPlan ab = BuildSelectionPlan(rs, sel, L"C:\\A", L"C:\\B", /*toA=*/false);
    CHECK_EQ(ab.actions.size(), 3ull);
    // Order: delete (Extra), then file writes (copy, replace).
    CHECK(ab.actions[0].op == SyncOp::FileDelete);
    CHECK(ab.actions[0].relativePath == L"sel_extra.txt");
    CHECK(ab.actions[1].op == SyncOp::FileCopy);
    CHECK(ab.actions[1].relativePath == L"sel_missing.txt");
    CHECK(ab.actions[2].op == SyncOp::FileReplace);
    CHECK(ab.actions[2].relativePath == L"sel_chg.txt");
    CHECK_EQ(ab.summary.bytesToCopy, 90ull); // 40 + 50
    CHECK(ab.skipped.empty());
    CHECK(ab.sourceRoot == L"C:\\A" && ab.destRoot == L"C:\\B");

    const SyncPlan ba = BuildSelectionPlan(rs, sel, L"C:\\A", L"C:\\B", /*toA=*/true);
    CHECK_EQ(ba.actions.size(), 3ull);
    CHECK(ba.sourceRoot == L"C:\\B" && ba.destRoot == L"C:\\A");
    CHECK(ba.actions[0].op == SyncOp::FileDelete); // Missing -> delete in A
    CHECK(ba.actions[0].relativePath == L"sel_missing.txt");
    CHECK(ba.actions[1].op == SyncOp::FileCopy); // Extra -> copy into A
    CHECK(ba.actions[1].relativePath == L"sel_extra.txt");
    CHECK(ba.actions[2].op == SyncOp::FileReplace);
    CHECK(ba.actions[2].relativePath == L"sel_chg.txt");
    CHECK_EQ(ba.summary.bytesToCopy, 60ull); // sizeDest of sel_chg.txt
});

TEST("sync-plan: selection ancestors respect source claims in both directions", [] {
    // A -> B: the unselected Missing row proves "mix" exists on the source
    // side, so deleting dir/drop.txt must not schedule the parent dir.
    ResultSet ab;
    ab.problems.push_back(MakeRow(Status::Extra, L"mix\\drop.txt", false, 0, 1));
    ab.problems.push_back(MakeRow(Status::Missing, L"mix\\keep.txt", false, 1));
    const SyncPlan pab =
        BuildSelectionPlan(ab, {L"mix\\drop.txt"}, L"C:\\A", L"C:\\B", /*toA=*/false);
    CHECK_EQ(pab.actions.size(), 1ull);
    CHECK(pab.actions[0].op == SyncOp::FileDelete);

    // B -> A: the unselected Extra row proves "mix" exists on the source side.
    ResultSet ba;
    ba.problems.push_back(MakeRow(Status::Missing, L"mix\\only_a.txt"));
    ba.problems.push_back(MakeRow(Status::Extra, L"mix\\keep_b.txt"));
    const SyncPlan pba =
        BuildSelectionPlan(ba, {L"mix\\only_a.txt"}, L"C:\\A", L"C:\\B", /*toA=*/true);
    CHECK_EQ(pba.actions.size(), 1ull);
    CHECK(pba.actions[0].op == SyncOp::FileDelete);
});

TEST("sync-exec: selection plan preserves unselected extras in a shared dir", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directories(b + L"\\dir"));
    CHECK(WriteFileBytes(b + L"\\dir\\drop.txt", "d", 1));
    CHECK(WriteFileBytes(b + L"\\dir\\keep.txt", "k", 1));
    CHECK(WriteFileBytes(a + L"\\only_a.txt", "a", 1));

    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Extra, L"dir\\drop.txt", false, 0, 1));
    rs.problems.push_back(MakeRow(Status::Extra, L"dir\\keep.txt"));
    rs.problems.push_back(MakeRow(Status::Missing, L"only_a.txt", false, 1));
    const SyncPlan plan =
        BuildSelectionPlan(rs, {L"dir\\drop.txt"}, a, b, /*toA=*/false);
    // FileDelete drop.txt + guarded ancestor DirDelete dir.
    CHECK_EQ(plan.actions.size(), 2ull);
    const SyncReport rep = ExecutePlan(plan, nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK_EQ(rep.doneCount, 1ull);
    CHECK_EQ(rep.skippedCount, 1ull); // dir still holds keep.txt
    CHECK(!fs::exists(b + L"\\dir\\drop.txt"));
    CHECK(ReadAll(b + L"\\dir\\keep.txt") == "k");
    CHECK(fs::is_directory(b + L"\\dir"));
    CHECK(!fs::exists(b + L"\\only_a.txt")); // unselected Missing not copied
});

TEST("sync-e2e: selective A->B delete keeps an unselected identical sibling", [] {
    // dir/drop.txt is Extra; dir/identical.txt is Identical on both sides.
    // Identical rows never reach ResultSet::problems, so the ancestor guard
    // must come from the executor's emptiness check, not from claimed rows:
    // the guarded DirDelete is scheduled but refuses to remove dir.
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directories(a + L"\\dir"));
    CHECK(fs::create_directories(b + L"\\dir"));
    CHECK(WriteFileBytes(a + L"\\dir\\identical.txt", "same", 4));
    CHECK(WriteFileBytes(b + L"\\dir\\identical.txt", "same", 4));
    CHECK(WriteFileBytes(b + L"\\dir\\drop.txt", "x", 1));

    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Extra, L"dir\\drop.txt", false, 0, 1));
    // No row for dir\\identical.txt: identical files are counters, not problems.
    const SyncPlan plan =
        BuildSelectionPlan(rs, {L"dir\\drop.txt"}, a, b, /*toA=*/false);
    // FileDelete drop.txt + the guarded ancestor DirDelete for dir.
    CHECK_EQ(plan.actions.size(), 2ull);
    CHECK(plan.actions[0].op == SyncOp::FileDelete);
    CHECK(plan.actions[0].relativePath == L"dir\\drop.txt");
    CHECK(plan.actions[1].op == SyncOp::DirDelete);
    CHECK(plan.actions[1].relativePath == L"dir");
    const SyncReport rep = ExecutePlan(plan, nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK_EQ(rep.doneCount, 1ull);
    CHECK_EQ(rep.skippedCount, 1ull); // dir still holds identical.txt
    CHECK(!fs::exists(b + L"\\dir\\drop.txt"));
    CHECK(fs::is_directory(b + L"\\dir"));
    CHECK(ReadAll(b + L"\\dir\\identical.txt") == "same");
    CHECK(ReadAll(a + L"\\dir\\identical.txt") == "same"); // A untouched
});

TEST("sync-plan: selection mismatch rows follow the source side in both directions", [] {
    // A file / B empty dir: A->B clears the dir then replaces the file;
    // B->A creates the dir (the executor clears the live file inline).
    {
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"foo", false, ReparseKind::None, true,
                                              ReparseKind::None, 10, 0));
        const SyncPlan ab =
            BuildSelectionPlan(rs, {L"foo"}, L"C:\\A", L"C:\\B", /*toA=*/false);
        CHECK_EQ(ab.actions.size(), 2ull);
        CHECK(ab.actions[0].op == SyncOp::DirDelete);
        CHECK(ab.actions[0].relativePath == L"foo");
        CHECK(ab.actions[1].op == SyncOp::FileReplace);
        CHECK_EQ(ab.summary.bytesToCopy, 10ull); // sizeSource of the file side
        CHECK(ab.sourceIsA);

        const SyncPlan ba =
            BuildSelectionPlan(rs, {L"foo"}, L"C:\\A", L"C:\\B", /*toA=*/true);
        CHECK_EQ(ba.actions.size(), 1ull);
        CHECK(ba.actions[0].op == SyncOp::DirCreate);
        CHECK(!ba.sourceIsA);
        CHECK_EQ(ba.summary.deleteFiles, 1ull);
        const auto text = SyncConfirmText(ba, L"Conferma");
        CHECK(text.find(L"C:\\A\\foo") != std::wstring::npos);
        CHECK(text.find(L"C:\\B") != std::wstring::npos);
        CHECK(text.find(L"ATTENZIONE") != std::wstring::npos);
        CHECK_EQ(ba.summary.bytesToCopy, 0ull); // sizeDest of the dir side
    }
    // A file / B file symlink: A->B plain replace (the executor unlinks the
    // conflicting link inline); B->A link replace (the link side is the src).
    {
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"x", false, ReparseKind::None, false,
                                              ReparseKind::SymlinkFile, 5, 1));
        const SyncPlan ab =
            BuildSelectionPlan(rs, {L"x"}, L"C:\\A", L"C:\\B", /*toA=*/false);
        CHECK_EQ(ab.actions.size(), 1ull);
        CHECK(ab.actions[0].op == SyncOp::FileReplace);
        CHECK_EQ(ab.summary.deleteLinks, 1ull);
        const SyncPlan ba =
            BuildSelectionPlan(rs, {L"x"}, L"C:\\A", L"C:\\B", /*toA=*/true);
        CHECK_EQ(ba.actions.size(), 1ull);
        CHECK(ba.actions[0].op == SyncOp::LinkReplace);
        CHECK_EQ(ba.summary.deleteFiles, 1ull);
    }
    // A file symlink / B file: the mirror image, srcReparseKind drives it.
    {
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"x", false, ReparseKind::SymlinkFile,
                                              false, ReparseKind::None, 1, 5));
        const SyncPlan ab =
            BuildSelectionPlan(rs, {L"x"}, L"C:\\A", L"C:\\B", /*toA=*/false);
        CHECK_EQ(ab.actions.size(), 1ull);
        CHECK(ab.actions[0].op == SyncOp::LinkReplace);
        const SyncPlan ba =
            BuildSelectionPlan(rs, {L"x"}, L"C:\\A", L"C:\\B", /*toA=*/true);
        CHECK_EQ(ba.actions.size(), 1ull);
        CHECK(ba.actions[0].op == SyncOp::FileReplace);
    }
    // Dir junctions on both sides with different targets: the link side
    // drives the replace in both directions (dstReparseKind never confuses
    // FileResult::isDirectory, which stays false for mismatch rows).
    {
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"j", true, ReparseKind::Junction, true,
                                              ReparseKind::Junction, 0, 0,
                                              Status::ContentMismatch));
        const SyncPlan ab =
            BuildSelectionPlan(rs, {L"j"}, L"C:\\A", L"C:\\B", /*toA=*/false);
        CHECK_EQ(ab.actions.size(), 1ull);
        CHECK(ab.actions[0].op == SyncOp::LinkReplace);
        const SyncPlan ba =
            BuildSelectionPlan(rs, {L"j"}, L"C:\\A", L"C:\\B", /*toA=*/true);
        CHECK_EQ(ba.actions.size(), 1ull);
        CHECK(ba.actions[0].op == SyncOp::LinkReplace);
    }
});

TEST("sync-plan: selection skips unsupported reparse kinds, never copies", [] {
    // A real unsupported reparse point cannot be created without a filter
    // driver, so the guard is proven at plan level: a selected row carrying
    // an unsupported kind on either side must never become a copy/replace or
    // a delete action, in either direction.
    ResultSet rs;
    rs.problems.push_back(
        MakeRow(Status::Missing, L"u1", false, 7, 0, ReparseKind::Other));
    rs.problems.push_back(
        MakeRow(Status::Extra, L"u2", false, 0, 0, ReparseKind::Unknown));
    rs.problems.push_back(
        MakeMismatchRow(L"u3", false, ReparseKind::Other, false, ReparseKind::None, 7, 0));
    rs.problems.push_back(
        MakeMismatchRow(L"u4", false, ReparseKind::None, false, ReparseKind::Unknown, 1, 7));
    const std::vector<std::wstring> sel = {L"u1", L"u2", L"u3", L"u4"};
    const SyncPlan ab = BuildSelectionPlan(rs, sel, L"C:\\A", L"C:\\B", /*toA=*/false);
    CHECK(ab.actions.empty());
    CHECK_EQ(ab.skipped.size(), 4ull);
    const SyncPlan ba = BuildSelectionPlan(rs, sel, L"C:\\A", L"C:\\B", /*toA=*/true);
    CHECK(ba.actions.empty());
    CHECK_EQ(ba.skipped.size(), 4ull);
});

TEST("sync-plan: selection matching and source claims are case-insensitive", [] {
    // FoldForCompare drives both the selected-row match and the ancestor
    // claims: a selection typed in another case still plans the row, and an
    // unselected row in another case still claims its ancestor.
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Extra, L"dir\\Drop.TXT"));
    const SyncPlan p =
        BuildSelectionPlan(rs, {L"DIR\\drop.txt"}, L"C:\\A", L"C:\\B", /*toA=*/false);
    // The folded selection matches the row despite the case difference; the
    // ancestor DirDelete is scheduled too since no row claims "dir".
    CHECK_EQ(p.actions.size(), 2ull);
    CHECK(p.actions[0].op == SyncOp::FileDelete);
    CHECK(p.actions[0].relativePath == L"dir\\Drop.TXT"); // row's own spelling
    CHECK(p.actions[1].op == SyncOp::DirDelete);
    CHECK(p.actions[1].relativePath == L"dir");

    // The ancestor delete would be scheduled for "mix", but the unselected
    // Missing row (differently cased) claims it on the source side.
    ResultSet rs2;
    rs2.problems.push_back(MakeRow(Status::Extra, L"mix\\drop.txt", false, 0, 1));
    rs2.problems.push_back(MakeRow(Status::Missing, L"MIX\\keep.txt", false, 1));
    const SyncPlan p2 =
        BuildSelectionPlan(rs2, {L"mix\\drop.txt"}, L"C:\\A", L"C:\\B", /*toA=*/false);
    CHECK_EQ(p2.actions.size(), 1ull);
    CHECK(p2.actions[0].op == SyncOp::FileDelete);
});

TEST("sync-plan: explicit group deletion skips incompatible rows without ancestor cleanup", [] {
    const FileResult first = MakeRow(Status::Extra, L"one\\a.txt");
    const FileResult second = MakeRow(Status::Extra, L"two\\b.txt");
    const FileResult missing = MakeRow(Status::Missing, L"missing.txt");
    const SyncPlan plan = BuildManualSelectionPlan({&first, &second, &missing},
                                                   ManualOp::DeleteAtDst, L"C:\\A", L"C:\\B",
                                                   false);
    CHECK_EQ(plan.actions.size(), 2ull);
    CHECK_EQ(plan.summary.deleteFiles, 2ull);
    CHECK_EQ(plan.summary.deleteDirs, 0ull);
    CHECK_EQ(plan.skipped.size(), 1ull);
    CHECK(plan.actions[0].relativePath == first.relativePath);
    CHECK(plan.actions[1].relativePath == second.relativePath);
});

TEST("sync-plan: single manual actions", [] {
    const FileResult missing = MakeRow(Status::Missing, L"n.txt", false, 40);
    SyncPlan p = BuildSingleActionPlan(missing, ManualOp::CopyToDst, L"C:\\A", L"C:\\B",
                                       /*toA=*/false);
    CHECK_EQ(p.actions.size(), 1ull);
    CHECK(p.actions[0].op == SyncOp::FileCopy);
    CHECK(p.sourceRoot == L"C:\\A" && p.destRoot == L"C:\\B");

    const FileResult extra = MakeRow(Status::Extra, L"o.txt");
    p = BuildSingleActionPlan(extra, ManualOp::CopyToDst, L"C:\\A", L"C:\\B",
                              /*toA=*/true);
    CHECK_EQ(p.actions.size(), 1ull);
    CHECK(p.actions[0].op == SyncOp::FileCopy);
    CHECK(p.sourceRoot == L"C:\\B" && p.destRoot == L"C:\\A");

    const FileResult diff = MakeRow(Status::SizeMismatch, L"c.txt", false, 10, 20);
    p = BuildSingleActionPlan(diff, ManualOp::ReplaceToDst, L"C:\\A", L"C:\\B",
                              /*toA=*/false);
    CHECK(p.actions[0].op == SyncOp::FileReplace);

    const FileResult exdir = MakeRow(Status::Extra, L"xd", true);
    p = BuildSingleActionPlan(exdir, ManualOp::DeleteAtDst, L"C:\\A", L"C:\\B",
                              /*toA=*/false);
    CHECK(p.actions[0].op == SyncOp::DirDelete);
});

TEST("sync-exec: full A->B plan converges trees", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\keep.txt", "same", 4));
    CHECK(WriteFileBytes(b + L"\\keep.txt", "same", 4));
    CHECK(WriteFileBytes(a + L"\\new.txt", "hello", 5));
    CHECK(fs::create_directories(a + L"\\sub"));
    CHECK(WriteFileBytes(a + L"\\sub\\deep.txt", "deep", 4));
    CHECK(fs::create_directories(a + L"\\emptydir"));
    CHECK(WriteFileBytes(b + L"\\old.txt", "stale", 5));
    CHECK(fs::create_directories(b + L"\\exdir"));
    CHECK(WriteFileBytes(b + L"\\exdir\\x.txt", "x", 1));
    CHECK(fs::create_directories(b + L"\\shared"));
    CHECK(WriteFileBytes(b + L"\\shared\\extra2.txt", "e2", 2));

    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"new.txt", false, 5));
    rs.problems.push_back(MakeRow(Status::Missing, L"sub\\deep.txt", false, 4));
    rs.problems.push_back(MakeRow(Status::Missing, L"emptydir", true));
    rs.problems.push_back(MakeRow(Status::Extra, L"old.txt", false, 0, 5));
    rs.problems.push_back(MakeRow(Status::Extra, L"exdir\\x.txt", false, 0, 1));
    rs.problems.push_back(MakeRow(Status::Extra, L"shared\\extra2.txt", false, 0, 2));

    const SyncPlan plan = BuildSyncPlan(rs, a, b);
    const SyncReport rep = ExecutePlan(plan, nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(rep.doneCount == plan.actions.size());
    CHECK(ReadAll(b + L"\\new.txt") == "hello");
    CHECK(ReadAll(b + L"\\sub\\deep.txt") == "deep");
    CHECK(fs::is_directory(b + L"\\emptydir"));
    CHECK(!fs::exists(b + L"\\old.txt"));
    CHECK(!fs::exists(b + L"\\exdir"));
    CHECK(!fs::exists(b + L"\\shared\\extra2.txt"));
    // No temp files left behind.
    for (const auto& e : fs::recursive_directory_iterator(b)) {
        CHECK(e.path().filename().wstring().find(L".bvtmp_") == std::wstring::npos);
    }
});

TEST("sync-exec: cancelling during staged digest preserves the original and cancels remaining actions", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    const std::string replacement(2 * 1024 * 1024, 'n');
    const std::string original(replacement.size(), 'o');
    CHECK(WriteFileBytes(a + L"\\replace.txt", replacement.data(), replacement.size()));
    CHECK(WriteFileBytes(b + L"\\replace.txt", original.data(), original.size()));
    CHECK(WriteFileBytes(a + L"\\later.txt", "later", 5));

    auto replace = MakeRow(Status::ContentMismatch, L"replace.txt", false,
                           replacement.size(), original.size());
    replace.hasHashSource = hashing::Sha256Bytes(replacement.data(), replacement.size(),
                                                replace.hashSource);
    replace.hasHashDest = hashing::Sha256Bytes(original.data(), original.size(),
                                              replace.hashDest);
    CHECK(replace.hasHashSource && replace.hasHashDest);
    ResultSet results;
    results.problems = {replace, MakeRow(Status::Missing, L"later.txt", false, 5)};
    const auto plan = BuildSyncPlan(results, a, b);
    CHECK_EQ(plan.actions.size(), 2ull);
    CHECK(plan.actions.front().relativePath == L"replace.txt");

    std::atomic_bool cancel{false};
    int chunks = 0;
    const auto report = ExecutePlan(plan, &cancel, {}, [&] {
        ++chunks;
        cancel.store(true);
    });
    CHECK_EQ(chunks, 1);
    CHECK(report.cancelled);
    CHECK_EQ(report.doneCount, 0ull);
    CHECK_EQ(report.failedCount, 0ull);
    CHECK_EQ(report.items.size(), plan.actions.size());
    for (const auto& item : report.items) CHECK(item.cancelled);
    CHECK(ReadAll(b + L"\\replace.txt") == original);
    CHECK(!fs::exists(b + L"\\later.txt"));
    for (const auto& entry : fs::directory_iterator(b)) {
        CHECK(entry.path().filename().wstring().find(L".bvtmp_") == std::wstring::npos);
    }
});

TEST("sync-exec: replace preserves content and mtime, read-only deleted", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\c.txt", "newcontent", 10));
    CHECK(WriteFileBytes(b + L"\\c.txt", "old", 3));
    CHECK(WriteFileBytes(b + L"\\ro.txt", "gone", 4));
    CHECK(SetFileAttributesW((b + L"\\ro.txt").c_str(), FILE_ATTRIBUTE_READONLY));
    BumpMtimeMinutes(a + L"\\c.txt", 30);

    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::ContentMismatch, L"c.txt", false, 10, 3));
    rs.problems.push_back(MakeRow(Status::Extra, L"ro.txt", false, 0, 4));
    const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(ReadAll(b + L"\\c.txt") == "newcontent");
    CHECK(!fs::exists(b + L"\\ro.txt"));
});

TEST("sync-exec: shared subdir blocks ancestor delete, extras still go", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directories(a + L"\\mix"));
    CHECK(fs::create_directories(b + L"\\mix"));
    CHECK(WriteFileBytes(a + L"\\mix\\keep.txt", "k", 1));
    CHECK(WriteFileBytes(b + L"\\mix\\keep.txt", "k", 1));
    CHECK(WriteFileBytes(b + L"\\mix\\drop.txt", "d", 1));

    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Extra, L"mix\\drop.txt", false, 0, 1));
    const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
    CHECK(!fs::exists(b + L"\\mix\\drop.txt"));
    CHECK(ReadAll(b + L"\\mix\\keep.txt") == "k"); // preserved
    CHECK(fs::is_directory(b + L"\\mix"));         // ancestor survives
    bool sawSkip = false;
    for (const SyncActionResult& it : rep.items) {
        if (it.op == SyncOp::DirDelete && it.skipped) sawSkip = true;
    }
    CHECK(sawSkip);
});

TEST("sync-exec: junction create, replace (rebased) and delete", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directory(a + L"\\real"));
    CHECK(WriteFileBytes(a + L"\\real\\f.txt", "data", 4));
    std::wstring err;
    CHECK(CreateLink(a + L"\\j", a + L"\\real", ReparseKind::Junction, err));

    ResultSet rs;
    rs.problems.push_back(
        MakeRow(Status::Missing, L"j", true, 0, 0, ReparseKind::Junction));
    rs.problems.push_back(MakeRow(Status::Missing, L"real\\f.txt", false, 4));
    SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(GetReparseKind(b + L"\\j", true) == ReparseKind::Junction);
    CHECK(ReadLinkTarget(b + L"\\j") == b + L"\\real"); // rebased, not pointing at A
    CHECK(ReadAll(b + L"\\j\\f.txt") == "data");        // not followed, still readable

    // Retarget in A -> replace updates B (rebased again).
    CHECK(fs::create_directory(a + L"\\other"));
    CHECK(DeleteLink(a + L"\\j", true, err));
    CHECK(CreateLink(a + L"\\j", a + L"\\other", ReparseKind::Junction, err));
    ResultSet rs2;
    rs2.problems.push_back(
        MakeMismatchRow(L"j", true, ReparseKind::Junction, true, ReparseKind::Junction,
                        0, 0, Status::ContentMismatch));
    rep = ExecutePlan(BuildSyncPlan(rs2, a, b), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(ReadLinkTarget(b + L"\\j") == b + L"\\other");

    // Gone in A -> delete removes the B link, target untouched.
    CHECK(DeleteLink(a + L"\\j", true, err));
    ResultSet rs3;
    rs3.problems.push_back(
        MakeRow(Status::Extra, L"j", true, 0, 0, ReparseKind::Junction));
    rep = ExecutePlan(BuildSyncPlan(rs3, a, b), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(!fs::exists(b + L"\\j"));
    CHECK(ReadAll(b + L"\\real\\f.txt") == "data"); // first target untouched
});

TEST("sync-exec: locked file fails but the plan continues", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\new.txt", "hello", 5));
    CHECK(WriteFileBytes(b + L"\\locked.txt", "stay", 4));
    HANDLE hold = CreateFileW((b + L"\\locked.txt").c_str(), GENERIC_READ, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(hold != INVALID_HANDLE_VALUE);
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"new.txt", false, 5));
    rs.problems.push_back(MakeRow(Status::Extra, L"locked.txt", false, 0, 4));
    const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
    CloseHandle(hold);
    CHECK_EQ(rep.failedCount, 1ull);
    CHECK(ReadAll(b + L"\\new.txt") == "hello"); // independent action completed
    CHECK(fs::exists(b + L"\\locked.txt"));      // failed action reported, kept
});

TEST("sync-exec: pre-set cancel runs nothing", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\new.txt", "hello", 5));
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"new.txt", false, 5));
    std::atomic_bool cancel{true};
    const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), &cancel);
    CHECK(rep.cancelled);
    CHECK_EQ(rep.doneCount, 0ull);
    CHECK(!fs::exists(b + L"\\new.txt"));
});

TEST("sync-exec: failed copy is reported, no target created", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\src.txt", "data", 4));
    HANDLE hold = CreateFileW((a + L"\\src.txt").c_str(), GENERIC_READ, 0, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(hold != INVALID_HANDLE_VALUE);
    // Exclusive source lock: CopyFileEx cannot read -> clear error, no target.
    SyncAction action;
    action.source = SyncEntry(false, ReparseKind::None, 4, 0);
    std::wstring err;
    uint32_t winError = 0;
    const bool ok =
        CopyFileStaged(a, a + L"\\src.txt", b, b + L"\\dst.txt", action, nullptr, err,
                       &winError);
    CloseHandle(hold);
    CHECK(!ok);
    CHECK(winError != ERROR_SUCCESS);
    CHECK(!err.empty());
    CHECK(!fs::exists(b + L"\\dst.txt"));
});

TEST("sync-copy: explicit error survives cleanup and distinguishes cancellation", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    SyncAction action;
    std::wstring error;
    uint32_t code = 0;
    std::atomic_bool cancelled{false};
    CHECK(!CopyFileStaged(a, a + L"\\missing", b, b + L"\\dst", action,
                          &cancelled, error, &code));
    CHECK_EQ(code, static_cast<uint32_t>(ERROR_INVALID_DATA));
    cancelled.store(true);
    CHECK(!CopyFileStaged(a, a + L"\\missing", b, b + L"\\dst", action,
                          &cancelled, error, &code));
    CHECK_EQ(code, static_cast<uint32_t>(ERROR_REQUEST_ABORTED));
});

TEST("sync-orchestrator: requestSync runs the plan on a worker", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\w.txt", "work", 4));
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"w.txt", false, 4));
    const SyncPlan plan = BuildSyncPlan(rs, a, b);
    ScanOrchestrator orch;
    CHECK(orch.requestSync(plan));
    // A second plan is refused while the first runs (or already finished:
    // either way the state machine stays coherent).
    sync::SyncReport rep;
    for (int i = 0; i < 500 && !orch.takeSyncReport(rep); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK_EQ(rep.doneCount, plan.actions.size());
    CHECK(ReadAll(b + L"\\w.txt") == "work");
    CHECK(!orch.takeSyncReport(rep)); // slot cleared on take
});

TEST("sync-e2e: scan, plan, execute, rescan converges B to A", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\same.txt", "same", 4));
    CHECK(WriteFileBytes(b + L"\\same.txt", "same", 4));
    CHECK(WriteFileBytes(a + L"\\new.txt", "hello", 5));
    CHECK(fs::create_directories(a + L"\\sub"));
    CHECK(WriteFileBytes(a + L"\\sub\\deep.txt", "deep", 4));
    CHECK(fs::create_directories(a + L"\\emptydir"));
    CHECK(fs::create_directory(a + L"\\real"));
    CHECK(WriteFileBytes(a + L"\\real\\f.txt", "data", 4));
    CHECK(WriteFileBytes(b + L"\\old.txt", "stale", 5));
    CHECK(fs::create_directories(b + L"\\exdir"));
    CHECK(WriteFileBytes(b + L"\\exdir\\x.txt", "x", 1));
    CHECK(fs::create_directory(b + L"\\other"));
    std::wstring err;
    CHECK(CreateLink(a + L"\\j", a + L"\\real", ReparseKind::Junction, err));
    CHECK(CreateLink(b + L"\\j", b + L"\\other", ReparseKind::Junction, err));

    auto r1 = RunScan(a, b, ScanMode::Content);
    CHECK(!r1.results.problems.empty());
    const SyncPlan plan = BuildSyncPlan(r1.results, a, b, true);
    CHECK(!plan.actions.empty());
    const SyncReport rep = ExecutePlan(plan, nullptr);
    CHECK_EQ(rep.failedCount, 0ull);

    // Retire converged rows exactly like the GUI does, then rescan: B == A.
    for (const sync::SyncActionResult& it : rep.items) {
        if (it.ok && !it.cancelled) {
            FileResult fresh;
            fresh.status = Status::Identical;
            fresh.relativePath = it.relativePath;
            ApplySingleResult(r1.results, fresh);
        }
    }
    CHECK(r1.results.problems.empty());
    auto r2 = RunScan(a, b, ScanMode::Content);
    CHECK(r2.results.problems.empty());
    CHECK(r2.results.stats.identicalFiles > 0ull);
    CHECK(ReadAll(b + L"\\new.txt") == "hello");
    CHECK(ReadLinkTarget(b + L"\\j") == b + L"\\real");
    CHECK(!fs::exists(b + L"\\old.txt"));
    CHECK(!fs::exists(b + L"\\exdir"));
    CHECK(!fs::exists(b + L"\\other"));
});

TEST("sync-resultset: successful copy retires the row via ApplySingleResult", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\n.txt", "hello", 5));
    ResultSet rs;
    rs.stats.sourceFiles = 1;
    rs.stats.missingFiles = 1;
    rs.problems.push_back(MakeRow(Status::Missing, L"n.txt", false, 5));
    const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    FileResult fresh;
    fresh.status = Status::Identical;
    fresh.relativePath = L"n.txt";
    CHECK(ApplySingleResult(rs, fresh));
    CHECK(rs.problems.empty());
    CHECK_EQ(rs.stats.missingFiles, 0ull);
    CHECK_EQ(rs.stats.identicalFiles, 1ull);
});

namespace {

// File symlink fixture: true when created; on failure `err` tells why (the
// caller skips when it is the documented privilege error).
bool TryFileSymlink(const std::wstring& link, const std::wstring& target,
                    std::wstring& err) {
    return CreateLink(link, target, ReparseKind::SymlinkFile, err);
}

#define SKIP_WITHOUT_PRIVILEGE(err)                                              \
    do {                                                                         \
        CHECK((err).find(L"privilegi") != std::wstring::npos);                    \
        test::Skip("symlink privilege unavailable");                             \
        return;                                                                  \
    } while (0)

} // namespace

TEST("sync-path: parent chain rejects intermediate files and links", [] {
    const std::wstring b = MakeTempDir();
    const std::wstring ext = MakeTempDir();
    CHECK(WriteFileBytes(ext + L"\\sentinel.txt", "keep", 4));
    CHECK(fs::create_directories(b + L"\\plain"));
    CHECK(WriteFileBytes(b + L"\\afile.txt", "x", 1));
    std::wstring err;
    CHECK(CreateLink(b + L"\\sub", ext, ReparseKind::Junction, err));
    // Normal chains pass, including absent tails.
    CHECK(CheckParentChain(b, b + L"\\plain\\new\\f.txt").empty());
    CHECK(CheckParentChain(b, b + L"\\fresh\\f.txt").empty());
    // A file in the way is rejected.
    CHECK(!CheckParentChain(b, b + L"\\afile.txt\\f.txt").empty());
    // A junction in the way is rejected (never followed).
    CHECK(!CheckParentChain(b, b + L"\\sub\\file.txt").empty());
    // The leaf itself may be anything: only parents are checked.
    CHECK(CheckParentChain(b, b + L"\\sub").empty());
    // CreateDirAll refuses through the junction but works beside it.
    CHECK(!CreateDirAll(b, b + L"\\sub\\newdir", err));
    CHECK(CreateDirAll(b, b + L"\\plain\\newdir", err));
    CHECK(!fs::exists(ext + L"\\newdir"));
    CHECK(ReadAll(ext + L"\\sentinel.txt") == "keep");
});

TEST("sync-plan: file/dir mismatches plan by source side", [] {
    // A file / B empty dir: clear the dir, then write the file.
    {
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"foo", false, ReparseKind::None, true,
                                              ReparseKind::None, 10, 0));
        const SyncPlan plan = BuildSyncPlan(rs, L"C:\\A", L"C:\\B");
        CHECK_EQ(plan.actions.size(), 2ull);
        CHECK(plan.actions[0].op == SyncOp::DirDelete);
        CHECK(plan.actions[1].op == SyncOp::FileReplace);
        CHECK_EQ(plan.summary.bytesToCopy, 10ull);
    }
    // A dir / B file: a single DirCreate (the executor clears the live file
    // inline; a separate delete would race the adaptation).
    {
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"foo", true, ReparseKind::None, false,
                                              ReparseKind::None));
        const SyncPlan plan = BuildSyncPlan(rs, L"C:\\A", L"C:\\B");
        CHECK_EQ(plan.actions.size(), 1ull);
        CHECK(plan.actions[0].op == SyncOp::DirCreate);
    }
    // A file / B supported link: plain replace (executor unlinks).
    {
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"x", false, ReparseKind::None, false,
                                              ReparseKind::SymlinkFile, 10, 0));
        const SyncPlan plan = BuildSyncPlan(rs, L"C:\\A", L"C:\\B");
        CHECK_EQ(plan.actions.size(), 1ull);
        CHECK(plan.actions[0].op == SyncOp::FileReplace);
    }
    // A link / B file: link replace.
    {
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"x", false, ReparseKind::SymlinkFile,
                                              false, ReparseKind::None));
        const SyncPlan plan = BuildSyncPlan(rs, L"C:\\A", L"C:\\B");
        CHECK_EQ(plan.actions.size(), 1ull);
        CHECK(plan.actions[0].op == SyncOp::LinkReplace);
    }
    // Unsupported either side: skipped, never executed.
    {
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"u1", false, ReparseKind::Other, false,
                                              ReparseKind::None));
        rs.problems.push_back(MakeMismatchRow(L"u2", false, ReparseKind::None, false,
                                              ReparseKind::Unknown));
        rs.problems.push_back(
            MakeRow(Status::Missing, L"u3", false, 0, 0, ReparseKind::Unknown));
        const SyncPlan plan = BuildSyncPlan(rs, L"C:\\A", L"C:\\B");
        CHECK(plan.actions.empty());
        CHECK_EQ(plan.skipped.size(), 3ull);
    }
});

TEST("sync-plan: source-claimed ancestors are never scheduled for delete", [] {
    ResultSet rs;
    // B\foo must become a dir (A has a dir): its extra child is deleted
    // individually, but foo itself must survive.
    rs.problems.push_back(MakeMismatchRow(L"foo", true, ReparseKind::None, false,
                                          ReparseKind::None));
    rs.problems.push_back(MakeRow(Status::Extra, L"foo\\bar.txt"));
    const SyncPlan plan = BuildSyncPlan(rs, L"C:\\A", L"C:\\B");
    for (const SyncAction& a : plan.actions) {
        CHECK(!(a.op == SyncOp::DirDelete && a.relativePath == L"foo"));
    }
    bool hasDelete = false, hasCreate = false;
    for (const SyncAction& a : plan.actions) {
        if (a.op == SyncOp::FileDelete && a.relativePath == L"foo\\bar.txt")
            hasDelete = true;
        if (a.op == SyncOp::DirCreate && a.relativePath == L"foo") hasCreate = true;
    }
    CHECK(hasDelete && hasCreate);
});

TEST("sync-exec: A file over B empty and non-empty dir converges", [] {
    for (int variant = 0; variant < 2; ++variant) {
        const std::wstring a = MakeTempDir();
        const std::wstring b = MakeTempDir();
        CHECK(WriteFileBytes(a + L"\\foo", "content", 7));
        CHECK(fs::create_directories(b + L"\\foo"));
        ResultSet rs;
        if (variant == 1) {
            CHECK(WriteFileBytes(b + L"\\foo\\stale.txt", "s", 1));
            rs.problems.push_back(MakeRow(Status::Extra, L"foo\\stale.txt", false, 0, 1));
        }
        rs.problems.push_back(MakeMismatchRow(L"foo", false, ReparseKind::None, true,
                                              ReparseKind::None, 7, 0));
        const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
        CHECK_EQ(rep.failedCount, 0ull);
        CHECK(ReadAll(b + L"\\foo") == "content");
        CHECK(!fs::is_directory(b + L"\\foo"));
    }
});

TEST("sync-exec: A dir over B file converges with children", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directories(a + L"\\foo"));
    CHECK(WriteFileBytes(a + L"\\foo\\child.txt", "child", 5));
    CHECK(WriteFileBytes(b + L"\\foo", "blocker", 7));
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"foo\\child.txt", false, 5));
    rs.problems.push_back(MakeMismatchRow(L"foo", true, ReparseKind::None, false,
                                          ReparseKind::None, 0, 7));
    const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(fs::is_directory(b + L"\\foo"));
    CHECK(ReadAll(b + L"\\foo\\child.txt") == "child");
});

TEST("sync-exec: file/symlink transitions converge (or skip without rights)", [] {
    // A file / B symlink -> plain file.
    {
        const std::wstring a = MakeTempDir();
        const std::wstring b = MakeTempDir();
        CHECK(WriteFileBytes(a + L"\\v.txt", "v", 1));
        CHECK(WriteFileBytes(b + L"\\real.txt", "r", 1));
        std::wstring linkErr;
        if (!TryFileSymlink(b + L"\\alias", b + L"\\real.txt", linkErr)) {
            SKIP_WITHOUT_PRIVILEGE(linkErr);
        }
        CHECK(WriteFileBytes(a + L"\\alias", "plain", 5));
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"alias", false, ReparseKind::None, false,
                                              ReparseKind::SymlinkFile, 5, 1));
        const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
        CHECK_EQ(rep.failedCount, 0ull);
        CHECK(GetReparseKind(b + L"\\alias", false) == ReparseKind::None);
        CHECK(ReadAll(b + L"\\alias") == "plain");
    }
    // A symlink / B file -> link (rebased).
    {
        const std::wstring a = MakeTempDir();
        const std::wstring b = MakeTempDir();
        CHECK(WriteFileBytes(a + L"\\target.txt", "t", 1));
        std::wstring linkErr;
        if (!TryFileSymlink(a + L"\\alias", a + L"\\target.txt", linkErr)) {
            SKIP_WITHOUT_PRIVILEGE(linkErr);
        }
        CHECK(WriteFileBytes(b + L"\\alias", "plain", 5));
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"alias", false, ReparseKind::SymlinkFile,
                                              false, ReparseKind::None, 0, 5));
        const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
        CHECK_EQ(rep.failedCount, 0ull);
        CHECK(GetReparseKind(b + L"\\alias", false) == ReparseKind::SymlinkFile);
        CHECK(ReadLinkTarget(b + L"\\alias") == b + L"\\target.txt");
    }
    // Symlink retarget -> link replace.
    {
        const std::wstring a = MakeTempDir();
        const std::wstring b = MakeTempDir();
        CHECK(WriteFileBytes(a + L"\\one.txt", "1", 1));
        CHECK(WriteFileBytes(a + L"\\two.txt", "2", 1));
        CHECK(WriteFileBytes(b + L"\\one.txt", "1", 1));
        std::wstring linkErr;
        if (!TryFileSymlink(a + L"\\alias", a + L"\\one.txt", linkErr)) {
            SKIP_WITHOUT_PRIVILEGE(linkErr);
        }
        if (!TryFileSymlink(b + L"\\alias", b + L"\\two.txt", linkErr)) {
            SKIP_WITHOUT_PRIVILEGE(linkErr);
        }
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"alias", false, ReparseKind::SymlinkFile,
                                              false, ReparseKind::SymlinkFile, 1, 1,
                                              Status::ContentMismatch));
        const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
        CHECK_EQ(rep.failedCount, 0ull);
        CHECK(ReadLinkTarget(b + L"\\alias") == b + L"\\one.txt");
    }
});

TEST("sync-exec: extra symlink copies B->A as a link", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(b + L"\\real.txt", "r", 1));
    std::wstring linkErr;
    if (!TryFileSymlink(b + L"\\alias", b + L"\\real.txt", linkErr)) {
        SKIP_WITHOUT_PRIVILEGE(linkErr);
    }
    FileResult row;
    row.status = Status::Extra;
    row.relativePath = L"alias";
    row.reparseKind = ReparseKind::SymlinkFile;
    row.dstIsDirectory = false;
    const SyncPlan plan =
        BuildSingleActionPlan(row, ManualOp::CopyToDst, a, b, /*toA=*/true);
    CHECK_EQ(plan.actions.size(), 1ull);
    CHECK(plan.actions[0].op == SyncOp::LinkCreate);
    const SyncReport rep = ExecutePlan(plan, nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(GetReparseKind(a + L"\\alias", false) == ReparseKind::SymlinkFile);
    CHECK(ReadLinkTarget(a + L"\\alias") == a + L"\\real.txt");
});

TEST("sync-exec: selection moves file symlinks (or skips without rights)", [] {
    // Selected Extra symlink on B -> recreated on A as a (rebased) symlink.
    {
        const std::wstring a = MakeTempDir();
        const std::wstring b = MakeTempDir();
        CHECK(WriteFileBytes(b + L"\\real.txt", "r", 1));
        std::wstring linkErr;
        if (!TryFileSymlink(b + L"\\alias", b + L"\\real.txt", linkErr)) {
            SKIP_WITHOUT_PRIVILEGE(linkErr);
        }
        ResultSet rs;
        rs.problems.push_back(
            MakeRow(Status::Extra, L"alias", false, 0, 0, ReparseKind::SymlinkFile));
        const SyncPlan plan =
            BuildSelectionPlan(rs, {L"alias"}, a, b, /*toA=*/true);
        CHECK_EQ(plan.actions.size(), 1ull);
        CHECK(plan.actions[0].op == SyncOp::LinkCreate);
        const SyncReport rep = ExecutePlan(plan, nullptr);
        CHECK_EQ(rep.failedCount, 0ull);
        CHECK(GetReparseKind(a + L"\\alias", false) == ReparseKind::SymlinkFile);
        CHECK(ReadLinkTarget(a + L"\\alias") == a + L"\\real.txt");
    }
    // Selected A file / B symlink mismatch, A->B: plain replace, the link is
    // unlinked inline and never written through.
    {
        const std::wstring a = MakeTempDir();
        const std::wstring b = MakeTempDir();
        CHECK(WriteFileBytes(b + L"\\real.txt", "r", 1));
        std::wstring linkErr;
        if (!TryFileSymlink(b + L"\\alias", b + L"\\real.txt", linkErr)) {
            SKIP_WITHOUT_PRIVILEGE(linkErr);
        }
        CHECK(WriteFileBytes(a + L"\\alias", "plain", 5));
        ResultSet rs;
        rs.problems.push_back(MakeMismatchRow(L"alias", false, ReparseKind::None, false,
                                              ReparseKind::SymlinkFile, 5, 1));
        const SyncPlan plan =
            BuildSelectionPlan(rs, {L"alias"}, a, b, /*toA=*/false);
        CHECK_EQ(plan.actions.size(), 1ull);
        CHECK(plan.actions[0].op == SyncOp::FileReplace);
        const SyncReport rep = ExecutePlan(plan, nullptr);
        CHECK_EQ(rep.failedCount, 0ull);
        CHECK(GetReparseKind(b + L"\\alias", false) == ReparseKind::None);
        CHECK(ReadAll(b + L"\\alias") == "plain");
    }
});

TEST("sync-exec: selected extra junction syncs B->A as a link", [] {
    // Junctions need no privileges, so this runs everywhere: a selected
    // Extra directory link on B is recreated on A as a (rebased) junction.
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directory(a + L"\\real"));
    CHECK(fs::create_directory(b + L"\\real"));
    std::wstring err;
    CHECK(CreateLink(b + L"\\j", b + L"\\real", ReparseKind::Junction, err));
    ResultSet rs;
    rs.problems.push_back(
        MakeRow(Status::Extra, L"j", true, 0, 0, ReparseKind::Junction));
    const SyncPlan plan =
        BuildSelectionPlan(rs, {L"j"}, a, b, /*toA=*/true);
    CHECK_EQ(plan.actions.size(), 1ull);
    CHECK(plan.actions[0].op == SyncOp::LinkCreate);
    const SyncReport rep = ExecutePlan(plan, nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK_EQ(rep.doneCount, 1ull);
    CHECK(GetReparseKind(a + L"\\j", false) == ReparseKind::Junction);
    CHECK(ReadLinkTarget(a + L"\\j") == a + L"\\real");
});

TEST("sync-exec: write through a dest junction is refused, outside untouched", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    const std::wstring ext = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\payload.txt", "payload", 7));
    CHECK(WriteFileBytes(ext + L"\\sentinel.txt", "keep", 4));
    std::wstring err;
    CHECK(CreateLink(b + L"\\sub", ext, ReparseKind::Junction, err));
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"sub\\file.txt", false, 7));
    // NOTE: a real scan would never emit this row (the enumerator does not
    // descend into junctions); it simulates a stale/forged row to prove the
    // executor refuses instead of writing outside B.
    const SyncReport rep = ExecutePlan(BuildSyncPlan(rs, a, b), nullptr);
    CHECK_EQ(rep.failedCount, 1ull);
    CHECK(!fs::exists(ext + L"\\file.txt"));
    CHECK(ReadAll(ext + L"\\sentinel.txt") == "keep");
    CHECK(!fs::exists(ext + L"\\payload.txt"));
});

TEST("sync-mismatch-type: dir-over-file retires to identicalDirs", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directories(a + L"\\foo"));
    CHECK(WriteFileBytes(a + L"\\foo\\child.txt", "child", 5));
    CHECK(WriteFileBytes(b + L"\\foo", "blocker", 7));

    auto r = RunScan(a, b, ScanMode::Content);
    // The mismatch row carries the SOURCE side type (directory).
    const FileResult* mm = nullptr;
    for (const FileResult& p : r.results.problems) {
        if (p.relativePath == L"foo") mm = &p;
    }
    CHECK(mm != nullptr);
    CHECK(mm->status == Status::SizeMismatch);
    CHECK(mm->isDirectory);

    const SyncReport rep =
        ExecutePlan(BuildSyncPlan(r.results, a, b, true), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(fs::is_directory(b + L"\\foo"));
    CHECK(ReadAll(b + L"\\foo\\child.txt") == "child");

    // Retire exactly like the GUI: identicalDirs grows, identicalFiles only
    // for the file child, never for the directory itself.
    for (const sync::SyncActionResult& it : rep.items) {
        if (it.ok && !it.cancelled) {
            FileResult fresh;
            fresh.status = Status::Identical;
            fresh.relativePath = it.relativePath;
            ApplySingleResult(r.results, fresh);
        }
    }
    CHECK(r.results.problems.empty());
    CHECK_EQ(r.results.stats.sizeMismatch, 0ull);
    CHECK_EQ(r.results.stats.missingFiles, 0ull);
    CHECK_EQ(r.results.stats.identicalFiles, 1ull); // the child only
    CHECK_EQ(r.results.stats.identicalDirs, 1ull);  // foo, not identicalFiles
});

TEST("sync-mismatch-type: file-over-dir retires to identicalFiles", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\foo", "content", 7));
    CHECK(fs::create_directories(b + L"\\foo"));
    CHECK(WriteFileBytes(b + L"\\foo\\stale.txt", "s", 1));

    auto r = RunScan(a, b, ScanMode::Content);
    const FileResult* mm = nullptr;
    for (const FileResult& p : r.results.problems) {
        if (p.relativePath == L"foo") mm = &p;
    }
    CHECK(mm != nullptr);
    CHECK(mm->status == Status::SizeMismatch);
    CHECK(!mm->isDirectory); // source side is a file

    const SyncReport rep =
        ExecutePlan(BuildSyncPlan(r.results, a, b, true), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(!fs::is_directory(b + L"\\foo"));
    CHECK(ReadAll(b + L"\\foo") == "content");
    CHECK(!fs::exists(b + L"\\foo\\stale.txt"));

    for (const sync::SyncActionResult& it : rep.items) {
        if (it.ok && !it.cancelled) {
            FileResult fresh;
            fresh.status = Status::Identical;
            fresh.relativePath = it.relativePath;
            ApplySingleResult(r.results, fresh);
        }
    }
    CHECK(r.results.problems.empty());
    CHECK_EQ(r.results.stats.sizeMismatch, 0ull);
    CHECK_EQ(r.results.stats.extraFiles, 0ull);
    CHECK_EQ(r.results.stats.identicalFiles, 1ull); // foo converged to a file
    CHECK_EQ(r.results.stats.identicalDirs, 0ull);
});

TEST("sync-exec: preset cancel leaves a directory tree untouched", [] {
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directories(b + L"\\tree\\sub"));
    CHECK(WriteFileBytes(b + L"\\tree\\a.txt", "a", 1));
    CHECK(WriteFileBytes(b + L"\\tree\\sub\\c.txt", "c", 1));
    // Direct primitive level: nothing is deleted, cancelled is reported.
    {
        std::atomic_bool cancel{true};
        const DeleteDirOutcome o =
            DeleteDirGuarded(b, b + L"\\tree", &cancel);
        CHECK(o.cancelled && !o.ok && !o.skipped);
        CHECK(ReadAll(b + L"\\tree\\a.txt") == "a");
        CHECK(ReadAll(b + L"\\tree\\sub\\c.txt") == "c");
    }
    // Executor level: the action is reported cancelled (not failed) and the
    // remaining plan stops as cancelled.
    {
        ResultSet rs;
        rs.problems.push_back(MakeRow(Status::Extra, L"tree\\a.txt"));
        rs.problems.push_back(MakeRow(Status::Extra, L"tree\\sub\\c.txt"));
        const SyncPlan plan = BuildSyncPlan(rs, MakeTempDir(), b);
        std::atomic_bool cancel{true};
        const SyncReport rep = ExecutePlan(plan, &cancel);
        CHECK(rep.cancelled);
        CHECK_EQ(rep.doneCount, 0ull);
        CHECK_EQ(rep.failedCount, 0ull);
        bool sawCancelled = false;
        for (const sync::SyncActionResult& it : rep.items) {
            if (it.cancelled) sawCancelled = true;
            CHECK(!it.ok);
        }
        CHECK(sawCancelled);
        CHECK(ReadAll(b + L"\\tree\\a.txt") == "a");
        CHECK(fs::is_directory(b + L"\\tree\\sub"));
    }
});

TEST("sync-mismatch-type: dir links with different targets retire to dirs", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directory(a + L"\\real1"));
    CHECK(WriteFileBytes(a + L"\\real1\\f.txt", "data", 4));
    CHECK(fs::create_directory(b + L"\\real2"));
    CHECK(WriteFileBytes(b + L"\\real2\\f.txt", "data", 4));
    std::wstring err;
    CHECK(CreateLink(a + L"\\j", a + L"\\real1", ReparseKind::Junction, err));
    CHECK(CreateLink(b + L"\\j", b + L"\\real2", ReparseKind::Junction, err));

    auto r = RunScan(a, b, ScanMode::Content);
    const FileResult* mm = nullptr;
    for (const FileResult& p : r.results.problems) {
        if (p.relativePath == L"j") mm = &p;
    }
    CHECK(mm != nullptr);
    CHECK(mm->status == Status::ContentMismatch);
    CHECK(mm->reparseKind == ReparseKind::Junction);
    CHECK(mm->isDirectory); // source side is a directory link

    const SyncReport rep =
        ExecutePlan(BuildSyncPlan(r.results, a, b, true), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(ReadLinkTarget(b + L"\\j") == b + L"\\real1"); // rebased onto B

    for (const sync::SyncActionResult& it : rep.items) {
        if (it.ok && !it.cancelled) {
            FileResult fresh;
            fresh.status = Status::Identical;
            fresh.relativePath = it.relativePath;
            ApplySingleResult(r.results, fresh);
        }
    }
    CHECK(r.results.problems.empty());
    // j went to identicalDirs (not Files); the copied f.txt to identicalFiles.
    CHECK_EQ(r.results.stats.identicalDirs, 1ull);
    CHECK_EQ(r.results.stats.identicalFiles, 1ull);
});

TEST("sync-mismatch-type: file symlinks with different targets stay files", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directories(a + L"\\T"));
    CHECK(WriteFileBytes(a + L"\\T\\t.txt", "x", 1));
    CHECK(fs::create_directories(b + L"\\T"));
    CHECK(WriteFileBytes(b + L"\\T\\t.txt", "x", 1));
    std::wstring linkErr;
    if (!TryFileSymlink(a + L"\\al", a + L"\\T", linkErr)) {
        SKIP_WITHOUT_PRIVILEGE(linkErr);
    }
    if (!TryFileSymlink(b + L"\\al", b + L"\\U", linkErr)) {
        SKIP_WITHOUT_PRIVILEGE(linkErr);
    }

    auto r = RunScan(a, b, ScanMode::Content);
    CHECK_EQ(r.results.problems.size(), 1ull);
    CHECK(r.results.problems[0].status == Status::ContentMismatch);
    CHECK(!r.results.problems[0].isDirectory);

    const SyncReport rep =
        ExecutePlan(BuildSyncPlan(r.results, a, b, true), nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK(ReadLinkTarget(b + L"\\al") == b + L"\\T");

    for (const sync::SyncActionResult& it : rep.items) {
        if (it.ok && !it.cancelled) {
            FileResult fresh;
            fresh.status = Status::Identical;
            fresh.relativePath = it.relativePath;
            ApplySingleResult(r.results, fresh);
        }
    }
    CHECK(r.results.problems.empty());
    CHECK_EQ(r.results.stats.identicalFiles, 1ull);
    CHECK_EQ(r.results.stats.identicalDirs, 0ull);
});

TEST("sync-resultset: missing/extra file/dir retire to the right counters", [] {
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"f.txt", false, 5));
    rs.problems.push_back(MakeRow(Status::Missing, L"d", true));
    rs.problems.push_back(MakeRow(Status::Extra, L"e.txt", false));
    rs.problems.push_back(MakeRow(Status::Extra, L"ed", true));
    rs.stats.missingFiles = 1;
    rs.stats.missingDirs = 1;
    rs.stats.extraFiles = 1;
    rs.stats.extraDirs = 1;
    for (const wchar_t* rel : {L"f.txt", L"d", L"e.txt", L"ed"}) {
        FileResult fresh;
        fresh.status = Status::Identical;
        fresh.relativePath = rel;
        CHECK(ApplySingleResult(rs, fresh));
    }
    CHECK(rs.problems.empty());
    CHECK_EQ(rs.stats.missingFiles, 0ull);
    CHECK_EQ(rs.stats.missingDirs, 0ull);
    CHECK_EQ(rs.stats.extraFiles, 0ull);
    CHECK_EQ(rs.stats.extraDirs, 0ull);
    // Only converged pairs count as identical: the two Missing rows. Deleted
    // Extra rows become absent and bump nothing.
    CHECK_EQ(rs.stats.identicalFiles, 1ull);
    CHECK_EQ(rs.stats.identicalDirs, 1ull);
});

TEST("sync-resultset: B to A copies an Extra and deletes a Missing", [] {
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Extra, L"copy", false));
    rs.problems.push_back(MakeRow(Status::Missing, L"delete", false));
    rs.stats.extraFiles = rs.stats.missingFiles = 1;
    FileResult copied, removed;
    copied.relativePath = L"copy";
    removed.relativePath = L"delete";
    copied.status = removed.status = Status::Identical;
    copied.resolution = FileResult::Resolution::Matched;
    removed.resolution = FileResult::Resolution::Removed;
    CHECK_EQ(ApplySingleResults(rs, {copied}), 1u);
    CHECK_EQ(rs.stats.identicalFiles, 1ull);
    CHECK(ApplySingleResult(rs, removed));
    CHECK_EQ(rs.stats.identicalFiles, 1ull);
    CHECK_EQ(rs.stats.extraFiles + rs.stats.missingFiles, 0ull);
    CHECK(rs.problems.empty());
});

TEST("sync-resultset: directory counters retire correctly", [] {
    // Missing dir -> created: missingDirs down, identicalDirs up.
    {
        ResultSet rs;
        FileResult row;
        row.status = Status::Missing;
        row.relativePath = L"d";
        row.isDirectory = true;
        row.srcIsDirectory = true;
        rs.problems.push_back(row);
        rs.stats.missingDirs = 1;
        FileResult fresh;
        fresh.status = Status::Identical;
        fresh.relativePath = L"d";
        CHECK(ApplySingleResult(rs, fresh));
        CHECK(rs.problems.empty());
        CHECK_EQ(rs.stats.missingDirs, 0ull);
        CHECK_EQ(rs.stats.identicalDirs, 1ull);
        CHECK_EQ(rs.stats.identicalFiles, 0ull);
    }
    // Extra dir -> deleted: extraDirs down, NO identical bump (absent now).
    {
        ResultSet rs;
        FileResult row;
        row.status = Status::Extra;
        row.relativePath = L"d";
        row.isDirectory = true;
        row.dstIsDirectory = true;
        rs.problems.push_back(row);
        rs.stats.extraDirs = 1;
        FileResult fresh;
        fresh.status = Status::Identical;
        fresh.relativePath = L"d";
        CHECK(ApplySingleResult(rs, fresh));
        CHECK(rs.problems.empty());
        CHECK_EQ(rs.stats.extraDirs, 0ull);
        CHECK_EQ(rs.stats.identicalDirs, 0ull);
    }
    // Extra file -> deleted: extraFiles down, identicalFiles untouched.
    {
        ResultSet rs;
        FileResult row;
        row.status = Status::Extra;
        row.relativePath = L"f";
        rs.problems.push_back(row);
        rs.stats.extraFiles = 1;
        FileResult fresh;
        fresh.status = Status::Identical;
        fresh.relativePath = L"f";
        CHECK(ApplySingleResult(rs, fresh));
        CHECK(rs.problems.empty());
        CHECK_EQ(rs.stats.extraFiles, 0ull);
        CHECK_EQ(rs.stats.identicalFiles, 0ull);
    }
});

TEST("sync-plan: single action summary is not double-counted", [] {
    // CopyToDst on a 40-byte Missing file.
    {
        const SyncPlan p = BuildSingleActionPlan(
            MakeRow(Status::Missing, L"n.txt", false, 40), ManualOp::CopyToDst,
            L"C:\\A", L"C:\\B", /*toA=*/false);
        CHECK_EQ(p.actions.size(), 1ull);
        CHECK_EQ(p.summary.copyFiles, 1ull);
        CHECK_EQ(p.summary.bytesToCopy, 40ull);
    }
    // ReplaceToDst on a 10-byte different file.
    {
        const SyncPlan p = BuildSingleActionPlan(
            MakeRow(Status::SizeMismatch, L"c.txt", false, 10, 20),
            ManualOp::ReplaceToDst, L"C:\\A", L"C:\\B", /*toA=*/false);
        CHECK_EQ(p.actions.size(), 1ull);
        CHECK_EQ(p.summary.replaceFiles, 1ull);
        CHECK_EQ(p.summary.bytesToCopy, 10ull);
    }
    // DeleteAtDst on an Extra file.
    {
        const SyncPlan p = BuildSingleActionPlan(MakeRow(Status::Extra, L"o.txt"),
                                                 ManualOp::DeleteAtDst, L"C:\\A",
                                                 L"C:\\B", /*toA=*/false);
        CHECK_EQ(p.actions.size(), 1ull);
        CHECK_EQ(p.summary.deleteFiles, 1ull);
    }
    // CreateDirDst on a Missing dir.
    {
        const SyncPlan p = BuildSingleActionPlan(MakeRow(Status::Missing, L"nd", true),
                                                 ManualOp::CreateDirDst, L"C:\\A",
                                                 L"C:\\B", /*toA=*/false);
        CHECK_EQ(p.actions.size(), 1ull);
        CHECK_EQ(p.summary.createDirs, 1ull);
    }
});

TEST("sync-plan: single dir delete counts exactly once", [] {
    const SyncPlan p = BuildSingleActionPlan(MakeRow(Status::Extra, L"xd", true),
                                             ManualOp::DeleteAtDst, L"C:\\A", L"C:\\B",
                                             /*toA=*/false);
    CHECK_EQ(p.actions.size(), 1ull);
    CHECK_EQ(p.summary.deleteDirs, 1ull);
});

TEST("sync-plan: single two-action plan keeps execution order", [] {
    // A file-over-dir replace plans a guarded DirDelete plus the FileReplace;
    // BuildSingleActionPlan emits at most two actions, so group order
    // (deletes before writes) is observable here, mirroring BuildSyncPlan.
    const SyncPlan p = BuildSingleActionPlan(
        MakeMismatchRow(L"foo", false, ReparseKind::None, true, ReparseKind::None, 7,
                        0),
        ManualOp::ReplaceToDst, L"C:\\A", L"C:\\B", /*toA=*/false);
    CHECK_EQ(p.actions.size(), 2ull);
    CHECK(p.actions[0].op == SyncOp::DirDelete);
    CHECK(p.actions[1].op == SyncOp::FileReplace);
    CHECK_EQ(p.summary.deleteDirs, 1ull);
    CHECK_EQ(p.summary.replaceFiles, 1ull);
    CHECK_EQ(p.summary.bytesToCopy, 7ull);
});

// ---------------------------------------------------------------------------
// M2 equivalence: ApplySingleResults (batch) must be indistinguishable from
// applying ApplySingleResult row by row. Randomized inputs with a fixed seed:
// duplicate paths, unknown paths, mixed verdicts, in-place replaces and
// counters that saturate at zero (order-sensitive decrements).
// ---------------------------------------------------------------------------

namespace {

std::string HexBytes(const void* data, size_t bytes) {
    static const char kHex[] = "0123456789abcdef";
    const auto* p = static_cast<const unsigned char*>(data);
    std::string out;
    out.reserve(bytes * 2);
    for (size_t i = 0; i < bytes; ++i) {
        out += kHex[p[i] >> 4];
        out += kHex[p[i] & 15];
    }
    return out;
}

std::string HexW(const std::wstring& s) {
    return HexBytes(s.data(), s.size() * sizeof(wchar_t));
}

std::string DumpRow(const FileResult& r) {
    std::ostringstream os;
    os << "st=" << static_cast<int>(r.status) << ";rel=" << HexW(r.relativePath)
       << ";full=" << HexW(r.fullPath) << ";ss=" << r.sizeSource
       << ";sd=" << r.sizeDest << ";err=" << HexW(r.errorMessage)
       << ";dir=" << static_cast<int>(r.isDirectory)
       << ";rk=" << static_cast<int>(r.reparseKind)
       << ";srcDir=" << static_cast<int>(r.srcIsDirectory)
       << ";srcRk=" << static_cast<int>(r.srcReparseKind)
       << ";dstDir=" << static_cast<int>(r.dstIsDirectory)
       << ";hs=" << static_cast<int>(r.hasHashSource)
       << ";hd=" << static_cast<int>(r.hasHashDest)
       << ";hsrc=" << HexBytes(r.hashSource.data(), r.hashSource.size())
       << ";hdst=" << HexBytes(r.hashDest.data(), r.hashDest.size())
       << ";vp=" << r.verifiedPercent
       << ";vpat=" << static_cast<int>(r.verifiedPattern) << "\n";
    return os.str();
}

std::string DumpStats(const Stats& s) {
    std::ostringstream os;
    os << "srcF=" << s.sourceFiles << ";srcD=" << s.sourceDirs
       << ";dstF=" << s.destFiles << ";dstD=" << s.destDirs
       << ";idF=" << s.identicalFiles << ";idD=" << s.identicalDirs
       << ";msF=" << s.missingFiles << ";msD=" << s.missingDirs
       << ";exF=" << s.extraFiles << ";exD=" << s.extraDirs
       << ";sm=" << s.sizeMismatch << ";cm=" << s.contentMismatch
       << ";ip=" << s.identicalPartialFiles << ";cmp=" << s.contentMismatchPartial
       << ";re=" << s.readErrors << ";ad=" << s.accessDenied
       << ";cds=" << s.changedDuringScan << ";bS=" << s.bytesSource
       << ";bD=" << s.bytesDest << "\n";
    return os.str();
}

std::string DumpResultSet(const ResultSet& rs) {
    std::string out = DumpStats(rs.stats);
    for (const FileResult& r : rs.problems) out += DumpRow(r);
    return out;
}

} // namespace

TEST("sync-resultset: batch applier matches the row-by-row loop (randomized, fixed seed)", [] {
    std::mt19937 rng(20261210u); // fixed seed: reproducible on every run
    const std::wstring kPool[] = {L"a.txt", L"b.txt", L"c", L"d.txt", L"e"};
    const std::wstring kUnknown[] = {L"zz.txt", L"no\\such", L"ghost"};
    const Status kRowStatus[] = {
        Status::Missing, Status::Extra, Status::SizeMismatch, Status::ContentMismatch,
        Status::ContentMismatchPartial, Status::ReadError, Status::AccessDenied,
        Status::ChangedDuringScan};
    const Status kFreshStatus[] = {
        Status::Identical, Status::Identical, Status::Identical, Status::Identical,
        Status::IdenticalPartial, Status::SizeMismatch, Status::ContentMismatch,
        Status::ContentMismatchPartial, Status::ReadError, Status::AccessDenied};
    std::uniform_int_distribution<size_t> nRows(0, 11), nFresh(0, 9), pick(0, 4);
    std::uniform_int_distribution<int> coin(0, 1), rowSt(0, 7), freshSt(0, 9);
    std::uniform_int_distribution<uint64_t> smallCnt(0, 3), bigCnt(0, 1000);

    for (int iter = 0; iter < 500; ++iter) {
        ResultSet base;
        const size_t rows = nRows(rng);
        for (size_t i = 0; i < rows; ++i) {
            base.problems.push_back(MakeRow(kRowStatus[rowSt(rng)], kPool[pick(rng)],
                                            coin(rng) != 0, bigCnt(rng), bigCnt(rng)));
        }
        // Counters: often small/zero (saturating decrements are order
        // sensitive), sometimes large.
        const auto setCnt = [&](uint64_t& c) {
            c = coin(rng) ? bigCnt(rng) : smallCnt(rng);
        };
        setCnt(base.stats.missingFiles); setCnt(base.stats.missingDirs);
        setCnt(base.stats.extraFiles); setCnt(base.stats.extraDirs);
        setCnt(base.stats.identicalFiles); setCnt(base.stats.identicalDirs);
        setCnt(base.stats.identicalPartialFiles); setCnt(base.stats.sizeMismatch);
        setCnt(base.stats.contentMismatch); setCnt(base.stats.contentMismatchPartial);
        setCnt(base.stats.readErrors); setCnt(base.stats.accessDenied);
        setCnt(base.stats.changedDuringScan);

        std::vector<FileResult> fresh;
        const size_t nf = nFresh(rng);
        fresh.reserve(nf);
        for (size_t i = 0; i < nf; ++i) {
            FileResult f;
            f.status = kFreshStatus[freshSt(rng)];
            // Half the paths hit the pool (retire/replace, duplicates too),
            // half are unknown (stale outcomes to ignore).
            f.relativePath = coin(rng) ? kPool[pick(rng)] : kUnknown[pick(rng) % 3];
            f.isDirectory = coin(rng) != 0;
            f.sizeSource = bigCnt(rng);
            f.sizeDest = bigCnt(rng);
            fresh.push_back(f);
        }

        ResultSet rsLoop = base;
        ResultSet rsBatch = base;
        size_t loopMatched = 0;
        for (const FileResult& f : fresh) {
            if (ApplySingleResult(rsLoop, f)) ++loopMatched;
        }
        const size_t batchMatched = ApplySingleResults(rsBatch, fresh);
        if (loopMatched != batchMatched) {
            std::ostringstream m;
            m << "iter " << iter << ": match count " << loopMatched
              << " != " << batchMatched;
            test::ReportFailure(__FILE__, __LINE__, m.str());
        }
        const std::string dLoop = DumpResultSet(rsLoop);
        const std::string dBatch = DumpResultSet(rsBatch);
        if (dLoop != dBatch) {
            std::ostringstream m;
            m << "iter " << iter << ": batch result differs from loop result\n"
              << "  loop : " << dLoop << "  batch: " << dBatch;
            test::ReportFailure(__FILE__, __LINE__, m.str());
        }
    }
});

// ---------------------------------------------------------------------------
// M3: the confirm dialog warns about pending deletes only for B->A plans
// (sourceIsA == false), where deletion happens on the A side. A->B plans and
// "Sincronizza tutto" keep the identical text as before.
// ---------------------------------------------------------------------------

TEST("sync-confirm: B->A delete warning is singular/plural and A->B stays identical", [] {
    // B->A with deletes: the ATTENZIONE line totals files+dirs+links.
    {
        SyncPlan p;
        p.sourceIsA = false; // B -> A
        p.summary.deleteFiles = 2;
        p.summary.deleteDirs = 1;
        p.summary.deleteLinks = 0;
        const std::wstring t = SyncConfirmText(p, L"Sincronizza selezionati");
        CHECK(t.find(L"ATTENZIONE: 3 elementi verranno eliminati in A.\n") !=
              std::wstring::npos);
    }
    // Exactly one element -> singular phrasing.
    {
        SyncPlan p;
        p.sourceIsA = false;
        p.summary.deleteDirs = 1;
        const std::wstring t = SyncConfirmText(p, L"Sincronizza selezionati");
        CHECK(t.find(L"ATTENZIONE: 1 elemento verrà eliminato in A.\n") !=
              std::wstring::npos);
        CHECK(t.find(L"elementi verranno") == std::wstring::npos);
    }
    // B->A with NO deletes -> no warning line at all.
    {
        SyncPlan p;
        p.sourceIsA = false;
        p.summary.copyFiles = 4;
        const std::wstring t = SyncConfirmText(p, L"Sincronizza selezionati");
        CHECK(t.find(L"ATTENZIONE") == std::wstring::npos);
    }
    // A->B with the same deletes -> identical to the pre-M3 text (no warning).
    {
        SyncPlan p;
        p.sourceIsA = true; // A -> B
        p.summary.deleteFiles = 2;
        p.summary.deleteDirs = 1;
        const std::wstring t = SyncConfirmText(p, L"Sincronizza tutto");
        CHECK(t.find(L"ATTENZIONE") == std::wstring::npos);
        // The count lines are still present, unchanged.
        CHECK(t.find(L"File da eliminare: 2\n") != std::wstring::npos);
        CHECK(t.find(L"Cartelle da eliminare: 1\n") != std::wstring::npos);
    }
});

// ---------------------------------------------------------------------------
// M7: selection-sync coverage gaps. T2 (ancestor with Identical sibling) and
// the file-level guarded ancestor skip are already covered by
// "sync-e2e: selective A->B delete keeps an unselected identical sibling" and
// "sync-exec: selection plan preserves unselected extras in a shared dir".
// ---------------------------------------------------------------------------

// T1: end-to-end B->A delete of a Missing row. Missing means "only in A", so
// syncing B over A removes it from A; the unselected Missing row must survive.
TEST("sync-e2e: selective B->A delete removes a Missing file from A only", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\gone.txt", "x", 1));
    CHECK(WriteFileBytes(a + L"\\keep.txt", "k", 1));
    CHECK(WriteFileBytes(b + L"\\keep.txt", "k", 1));

    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"gone.txt", false, 1));
    rs.problems.push_back(MakeRow(Status::Missing, L"keep.txt", false, 1));

    const SyncPlan plan = BuildSelectionPlan(rs, {L"gone.txt"}, a, b, /*toA=*/true);
    CHECK_EQ(plan.actions.size(), 1ull);
    CHECK(plan.actions[0].op == SyncOp::FileDelete);
    CHECK(plan.actions[0].relativePath == L"gone.txt");
    CHECK(!plan.sourceIsA);
    CHECK_EQ(plan.summary.deleteFiles, 1ull);
    CHECK_EQ(plan.summary.copyFiles, 0ull);

    const SyncReport rep = ExecutePlan(plan, nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK_EQ(rep.doneCount, 1ull);
    CHECK_EQ(rep.skippedCount, 0ull);
    CHECK(!fs::exists(a + L"\\gone.txt"));
    CHECK(ReadAll(a + L"\\keep.txt") == "k"); // unselected Missing row kept
    CHECK(ReadAll(b + L"\\keep.txt") == "k"); // B never modified
});

// T2 (M10): the A->B sibling case mirrored in the B->A direction. A holds
// dir\drop.txt (Missing) and dir\identical.txt; B holds only the identical
// sibling, which never appears in ResultSet::problems. The guarded ancestor
// DirDelete must skip because A's dir still contains that sibling, and B must
// stay exactly as it was.
TEST("sync-e2e: selective B->A delete keeps an unselected identical sibling", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directories(a + L"\\dir"));
    CHECK(fs::create_directories(b + L"\\dir"));
    CHECK(WriteFileBytes(a + L"\\dir\\drop.txt", "x", 1));
    CHECK(WriteFileBytes(a + L"\\dir\\identical.txt", "same", 4));
    CHECK(WriteFileBytes(b + L"\\dir\\identical.txt", "same", 4));

    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"dir\\drop.txt", false, 1));
    const SyncPlan plan =
        BuildSelectionPlan(rs, {L"dir\\drop.txt"}, a, b, /*toA=*/true);
    // FileDelete drop.txt from A + the guarded ancestor DirDelete for dir.
    CHECK_EQ(plan.actions.size(), 2ull);
    CHECK(plan.actions[0].op == SyncOp::FileDelete);
    CHECK(plan.actions[0].relativePath == L"dir\\drop.txt");
    CHECK(plan.actions[1].op == SyncOp::DirDelete);
    CHECK(plan.actions[1].relativePath == L"dir");
    CHECK(!plan.sourceIsA); // B -> A

    const SyncReport rep = ExecutePlan(plan, nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK_EQ(rep.doneCount, 1ull);
    CHECK_EQ(rep.skippedCount, 1ull); // dir still holds identical.txt in A
    CHECK(!fs::exists(a + L"\\dir\\drop.txt"));
    CHECK(fs::is_directory(a + L"\\dir"));
    CHECK(ReadAll(a + L"\\dir\\identical.txt") == "same");
    // B is untouched: same sibling, no drop.txt ever appears there.
    CHECK(fs::is_directory(b + L"\\dir"));
    CHECK(ReadAll(b + L"\\dir\\identical.txt") == "same");
    CHECK(!fs::exists(b + L"\\dir\\drop.txt"));
});

// T3: a selected Extra DIRECTORY row (not just an ancestor) goes through the
// guarded delete: its unlisted child aborts the removal and the whole tree is
// preserved and reported as skipped, never as a failure.
TEST("sync-e2e: selected Extra directory delete is guarded against unlisted content", [] {
    const std::wstring a = MakeTempDir();
    const std::wstring b = MakeTempDir();
    CHECK(fs::create_directories(b + L"\\stale_dir"));
    CHECK(WriteFileBytes(b + L"\\stale_dir\\hidden.txt", "h", 1));

    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Extra, L"stale_dir", true));
    const SyncPlan plan = BuildSelectionPlan(rs, {L"stale_dir"}, a, b, /*toA=*/false);
    CHECK_EQ(plan.actions.size(), 1ull);
    CHECK(plan.actions[0].op == SyncOp::DirDelete);
    CHECK(plan.actions[0].relativePath == L"stale_dir");

    const SyncReport rep = ExecutePlan(plan, nullptr);
    CHECK_EQ(rep.failedCount, 0ull);
    CHECK_EQ(rep.doneCount, 0ull);
    CHECK_EQ(rep.skippedCount, 1ull);
    CHECK(fs::is_directory(b + L"\\stale_dir"));
    CHECK(ReadAll(b + L"\\stale_dir\\hidden.txt") == "h");
});

// T4: one row per action kind, mixed into one selection: every summary
// counter must land in the right field in both directions.
TEST("sync-plan: mixed selection fills every summary counter in both directions", [] {
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Missing, L"m.txt", false, 10));
    rs.problems.push_back(MakeRow(Status::Extra, L"e.txt", false, 0, 4));
    rs.problems.push_back(MakeRow(Status::SizeMismatch, L"c.txt", false, 7, 9));
    rs.problems.push_back(MakeRow(Status::Missing, L"md", true));
    rs.problems.push_back(MakeRow(Status::Extra, L"ed", true));
    rs.problems.push_back(
        MakeRow(Status::Missing, L"ml", true, 0, 0, ReparseKind::Junction));
    rs.problems.push_back(
        MakeRow(Status::Extra, L"el", false, 0, 4, ReparseKind::SymlinkFile));
    rs.problems.push_back(MakeMismatchRow(L"jl", true, ReparseKind::Junction, true,
                                          ReparseKind::Junction, 0, 0,
                                          Status::ContentMismatch));
    const std::vector<std::wstring> sel = {L"m.txt", L"e.txt", L"c.txt", L"md",
                                           L"ed",    L"ml",   L"el",    L"jl"};

    // A -> B: copy m.txt, replace c.txt, delete e.txt and el, create md,
    // delete ed, create ml, replace jl.
    const SyncPlan ab = BuildSelectionPlan(rs, sel, L"C:\\A", L"C:\\B", /*toA=*/false);
    CHECK_EQ(ab.actions.size(), 8ull);
    CHECK_EQ(ab.summary.copyFiles, 1ull);
    CHECK_EQ(ab.summary.replaceFiles, 1ull);
    CHECK_EQ(ab.summary.deleteFiles, 1ull);
    CHECK_EQ(ab.summary.createDirs, 1ull);
    CHECK_EQ(ab.summary.deleteDirs, 1ull);
    CHECK_EQ(ab.summary.createLinks, 1ull);
    CHECK_EQ(ab.summary.replaceLinks, 1ull);
    CHECK_EQ(ab.summary.deleteLinks, 1ull);
    CHECK_EQ(ab.summary.bytesToCopy, 17ull); // 10 (copy) + 7 (replace source)

    // B -> A: the mirror image; byte estimates follow the B-side sizes.
    const SyncPlan ba = BuildSelectionPlan(rs, sel, L"C:\\A", L"C:\\B", /*toA=*/true);
    CHECK_EQ(ba.actions.size(), 8ull);
    CHECK_EQ(ba.summary.copyFiles, 1ull);
    CHECK_EQ(ba.summary.replaceFiles, 1ull);
    CHECK_EQ(ba.summary.deleteFiles, 1ull);
    CHECK_EQ(ba.summary.createDirs, 1ull);
    CHECK_EQ(ba.summary.deleteDirs, 1ull);
    CHECK_EQ(ba.summary.createLinks, 1ull);
    CHECK_EQ(ba.summary.replaceLinks, 1ull);
    CHECK_EQ(ba.summary.deleteLinks, 1ull);
    CHECK_EQ(ba.summary.bytesToCopy, 13ull); // 4 (copy) + 9 (replace source)
});

// T5: degenerate selections: empty, unknown path, duplicates in other case,
// and an empty relativePath row (never plannable, only a skip).
TEST("sync-plan: selection edge cases (empty, unknown, duplicate, empty path)", [] {
    ResultSet rs;
    rs.problems.push_back(MakeRow(Status::Extra, L"dup.txt"));
    rs.problems.push_back(MakeRow(Status::Missing, L"", false, 3));

    // Empty selection: nothing planned and nothing skipped; roots still set.
    {
        const SyncPlan p = BuildSelectionPlan(rs, {}, L"C:\\A", L"C:\\B", false);
        CHECK(p.actions.empty());
        CHECK(p.skipped.empty());
        CHECK(p.sourceRoot == L"C:\\A" && p.destRoot == L"C:\\B");
        CHECK(p.sourceIsA);
    }
    // Unknown rel: matches no row, so no action and no skip.
    {
        const SyncPlan p =
            BuildSelectionPlan(rs, {L"nope.txt"}, L"C:\\A", L"C:\\B", false);
        CHECK(p.actions.empty());
        CHECK(p.skipped.empty());
    }
    // Duplicate selection in another case collapses to a single action.
    {
        const SyncPlan p = BuildSelectionPlan(rs, {L"dup.txt", L"DUP.TXT", L"dup.txt"},
                                              L"C:\\A", L"C:\\B", false);
        CHECK_EQ(p.actions.size(), 1ull);
        CHECK(p.actions[0].op == SyncOp::FileDelete);
        CHECK_EQ(p.summary.deleteFiles, 1ull);
    }
    // Empty relativePath: selected but unplannable, skipped out-of-root.
    {
        const SyncPlan p = BuildSelectionPlan(rs, {L""}, L"C:\\A", L"C:\\B", false);
        CHECK(p.actions.empty());
        CHECK_EQ(p.skipped.size(), 1ull);
        CHECK(p.skipped[0].find("percorso fuori radice") != std::string::npos);
    }
});
