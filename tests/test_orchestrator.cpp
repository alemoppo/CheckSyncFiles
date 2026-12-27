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
#include "UI/Standby.h"
#include "Comparison/ConcurrentComparer.h"
#include "Comparison/FileComparator.h"
#include "Comparison/HashPhase.h"
#include "Comparison/MatchTable.h"
#include "Errors.h"
#include "Export/CsvExporter.h"
#include "Export/JsonExporter.h"
#include "Filesystem/FileIndex.h"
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

TEST("ioclass: classify local vs network", [] {
    using namespace bv;
    CHECK(ClassifyIoClass(L"D:\\a", L"D:\\b") == IoClass::LocalLocal);
    CHECK(ClassifyIoClass(L"D:\\a", L"\\\\NAS\\share") == IoClass::LocalNetwork);
    CHECK(ClassifyIoClass(L"\\\\NAS1\\s", L"\\\\NAS2\\t") == IoClass::NetworkNetwork);
    CHECK(IsUncPath(L"\\\\?\\UNC\\NAS\\share"));
});

// ---------------------------------------------------------------------------
// Progress + cancel (Phase 2)

TEST("progress: onProgress reports files and emits a Done phase", [] {
    const auto dir = MakeTempDir();
    testgen::CreateStressTree(dir, 500);

    bv::ScanOptions opts;
    opts.source = dir;
    opts.destination = dir;
    opts.mode = bv::ScanMode::Presence;

    // A live-live comparison enumerates both sides CONCURRENTLY: there is no
    // separate EnumerateSource phase; the combined totals are reported during
    // CompareDestination (source files + destination files).
    bool sawCompare = false, sawDone = false;
    uint64_t maxFiles = 0;
    opts.onProgress = [&](const bv::ScanProgress& p) {
        if (p.phase == bv::ScanPhase::CompareDestination) {
            sawCompare = true;
            maxFiles = std::max(maxFiles, p.files);
        } else if (p.phase == bv::ScanPhase::Done) {
            sawDone = true;
        }
    };

    bv::ScanController controller(false);
    controller.run(opts);
    CHECK(sawCompare);
    CHECK(sawDone);
    CHECK(maxFiles >= 500); // both sides have 500 files; totals exceed this
});

TEST("cancel: pre-set cancel stops the scan before it completes", [] {
    const auto dir = MakeTempDir();
    testgen::CreateStressTree(dir, 200);

    std::atomic_bool cancel{true};
    bv::ScanOptions opts;
    opts.source = dir;
    opts.destination = dir;
    opts.mode = bv::ScanMode::Presence;
    opts.cancel = &cancel;

    bv::ScanController controller(false);
    auto r = controller.run(opts);
    // Cancelled from the start: nothing got compared as identical.
    CHECK_EQ(r.results.stats.identicalFiles, 0ull);
    CHECK_EQ(r.results.stats.missingFiles, 0ull);
    CHECK_EQ(r.results.stats.extraFiles, 0ull);
});

// ---------------------------------------------------------------------------
// ScanOrchestrator: the previous worker must be reaped outside the lock.
// ---------------------------------------------------------------------------

// Bounded poll for a completed scan (running_ false and resultsReady_ true).
bool WaitForRunDone(bv::ScanOrchestrator& orch, int timeoutMs) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        const bv::ScanOrchestrator::UiSnapshot st = orch.snapshot();
        if (!st.running && st.resultsReady) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

// Deterministically exercises the deadlock window that existed while
// startLiveScan()/startSnapshotScan() joined the previous worker with mtx_
// held. The first worker is parked between its final state update (running_ ==
// false, mtx_ released) and notify() -- it is still joinable but still needs
// mtx_ to exit. A second start then reaps it; with the old code that second
// start blocked inside worker_.join() while holding mtx_, so the parked worker
// could never run notify() -> circular wait. The gate is released from inside
// the second start's own lock scope (setStartLockedHook), which orders the
// wake-up so the worker always needs mtx_ exactly while the second start holds
// it -- no timing involved.
void RunReapUnderLockRegressionTest(bool snapshot) {
    using namespace std::chrono_literals;
    const std::wstring src = MakeTempDir();
    const std::wstring dst = MakeTempDir();
    CHECK(WriteFileBytes(src + L"\\a.txt", "aaa", 3));
    CHECK(WriteFileBytes(dst + L"\\b.txt", "bbb", 3));
    const std::wstring snapFile = MakeTempDir() + L"\\idx.bin";

    // Heap-allocated so a regression can leak it instead of hanging the suite:
    // its destructor joins the parked worker, which a deadlock leaves stuck.
    bv::ScanOrchestrator* orch = new bv::ScanOrchestrator();
    orch->setSource(src);
    orch->setDest(dst);

    std::atomic<bool> workerParked{false};
    auto releaseWorker = std::make_shared<std::promise<void>>();
    const std::shared_future<void> releaseFut = releaseWorker->get_future();

    // Park the worker after running_ is observable false but before notify().
    // A later run ending fires the hook again; that is harmless because the
    // atomic is idempotent and wait() on a satisfied shared_future returns.
    orch->setBeforeNotifyHook([&workerParked, releaseFut] {
        workerParked.store(true, std::memory_order_release);
        releaseFut.wait();
    });

    const bool firstOk =
        snapshot ? orch->startSnapshotScan(snapFile) : orch->startLiveScan();
    if (!firstOk) {
        delete orch;
        CHECK_MSG(false, "first scan did not start");
        return;
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!workerParked.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    if (!workerParked.load(std::memory_order_acquire)) {
        delete orch;
        CHECK_MSG(false, "first scan never reached the pre-notify window");
        return;
    }

    // Release the parked worker exactly while the second start holds mtx_, the
    // instant the old code was blocked inside worker_.join() under the lock.
    orch->setStartLockedHook([releaseWorker] { releaseWorker->set_value(); });

    auto secondResult = std::make_shared<std::promise<bool>>();
    std::future<bool> secondFut = secondResult->get_future();
    std::thread t2([orch, snapshot, secondResult, snapFile] {
        const bool ok =
            snapshot ? orch->startSnapshotScan(snapFile) : orch->startLiveScan();
        secondResult->set_value(ok);
    });

    if (secondFut.wait_for(5s) != std::future_status::ready) {
        // Deadlocked: the worker can no longer reach notify() because the
        // second start holds mtx_ while joining it. Detach the blocked start
        // and leak the orchestrator so the harness finishes instead of hanging
        // forever in a destructor join.
        t2.detach();
        (void)orch; // intentional leak; only reachable on the pre-fix code
        CHECK_MSG(false,
                  "second start blocked: previous worker could not exit while it "
                  "was joined under mtx_");
        return;
    }
    try {
        releaseWorker->set_value();
    } catch (const std::future_error&) {
    }
    CHECK(secondFut.get());
    t2.join();
    delete orch;
}

TEST("orchestrator: snapshot rechecks sync after joining the previous scan", [] {
    using namespace std::chrono_literals;
    const auto a = MakeTempDir(), b = MakeTempDir();
    const auto file = MakeTempDir() + L"\\index.bin";
    CHECK(WriteFileBytes(a + L"\\new", "abc", 3));
    const auto plan = sync::BuildSyncPlan(RunScan(a, b, ScanMode::Size).results, a, b);
    CHECK(!plan.actions.empty());
    std::promise<void> parked, joining, release;
    auto ready = parked.get_future();
    auto waitJoin = joining.get_future();
    auto holdSync = release.get_future().share();
    ScanOrchestrator orch;
    orch.setSource(a);
    orch.setDest(b);
    orch.setBeforeNotifyHook([&] {
        parked.set_value();
        if (waitJoin.wait_for(5s) != std::future_status::ready) return;
        // The old worker is being joined; start a sync and hold its worker
        // at the first progress notification until the second start returns.
        orch.setBeforeNotifyHook({});
        orch.setProgressCallback([&, caller = std::this_thread::get_id()] {
            if (std::this_thread::get_id() != caller && orch.snapshot().syncRunning)
                holdSync.wait_for(5s);
        });
        CHECK(orch.requestSync(plan));
    });
    CHECK(orch.startLiveScan());
    CHECK(ready.wait_for(5s) == std::future_status::ready);
    orch.setStartLockedHook([&] { joining.set_value(); });
    const bool started = orch.startSnapshotScan(file);
    release.set_value();
    orch.shutdown();
    CHECK(!started);
    CHECK(!fs::exists(file));
});

TEST("orchestrator: startLiveScan while previous worker is winding down does not deadlock", [] {
    RunReapUnderLockRegressionTest(false);
});

TEST("orchestrator: startSnapshotScan while previous worker is winding down does not deadlock", [] {
    RunReapUnderLockRegressionTest(true);
});

TEST("orchestrator: start, finish, then start again reaps the previous worker (no terminate)", [] {
    const std::wstring src = MakeTempDir();
    const std::wstring dst = MakeTempDir();
    CHECK(WriteFileBytes(src + L"\\a.txt", "aaa", 3));
    CHECK(WriteFileBytes(dst + L"\\b.txt", "bbb", 3));
    const std::wstring snapFile = MakeTempDir() + L"\\idx.bin";

    bv::ScanOrchestrator orch;
    orch.setSource(src);
    orch.setDest(dst);

    CHECK(orch.startLiveScan());
    CHECK_MSG(WaitForRunDone(orch, 5000), "first live scan did not finish");

    CHECK(orch.startLiveScan());
    CHECK_MSG(WaitForRunDone(orch, 5000), "second live scan did not finish");

    CHECK(orch.startSnapshotScan(snapFile));
    CHECK_MSG(WaitForRunDone(orch, 5000), "snapshot scan did not finish");

    CHECK(orch.startLiveScan());
    CHECK_MSG(WaitForRunDone(orch, 5000), "live scan after snapshot did not finish");

    // Reaching the destructor with every worker reaped is the point of the
    // test: assigning a new std::thread over an un-joined worker_ would have
    // called std::terminate() during one of the starts above.
});

TEST("orchestrator: changing roots retains results, but blocks stale sync and rechecks", [] {
    const auto a = MakeTempDir(), b = MakeTempDir(), c = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\one", "abc", 3));
    bv::ScanOrchestrator orch;
    orch.setSource(a);
    orch.setDest(b);
    CHECK(orch.startLiveScan());
    CHECK(WaitForRunDone(orch, 5000));
    CHECK(orch.snapshot().resultsReady);
    const auto shown = orch.takeResults();
    const auto stale = bv::sync::BuildSyncPlan(shown, a, b);
    CHECK_EQ(stale.actions.size(), 1u);
    const ScanOrchestrator::SingleVerifyParams verify{L"one", a, b};
    orch.setDest(c);
    CHECK(orch.snapshot().resultsReady && !orch.snapshot().inputsMatchResults);
    CHECK(!orch.requestSync(stale));
    CHECK(!orch.requestSingleVerify(verify));
    CHECK(!orch.exportCsv(b + L"\\stale.csv", &shown));
    const auto csv = MakeTempDir() + L"\\old.csv";
    CHECK(orch.exportCsv(csv, &shown));
    CHECK(ReadFileBytes(csv).find("one") != std::string::npos);
    orch.setDest(b);
    CHECK(orch.snapshot().inputsMatchResults);
    orch.setSource(c);
    CHECK(orch.snapshot().resultsReady && !orch.snapshot().inputsMatchResults);
    orch.setSource(a);
    CHECK(orch.snapshot().inputsMatchResults);
    orch.loadSnapshot(L"old.bin");
    CHECK(orch.snapshot().resultsReady && !orch.snapshot().inputsMatchResults);
    CHECK(!orch.requestSync(stale));
    orch.clearSnapshot();
    orch.setSource(a);
    CHECK(orch.snapshot().inputsMatchResults);
    CHECK(orch.requestSingleVerify(verify));
});

TEST("orchestrator: edits and loading a snapshot are ignored during scanning", [] {
    const auto a = MakeTempDir(), b = MakeTempDir();
    CHECK(WriteFileBytes(a + L"\\one", "abc", 3));
    std::atomic_bool tried{false};
    ScanOrchestrator orch;
    orch.setSource(a);
    orch.setDest(b);
    orch.setBackend(EnumeratorBackend::Win32);
    orch.setProgressCallback([&] {
        if (!orch.snapshot().running || tried.exchange(true)) return;
        orch.setSource(b);
        orch.setDest(a);
        orch.loadSnapshot(L"other.bin");
    });
    CHECK(orch.startLiveScan());
    CHECK(WaitForRunDone(orch, 5000));
    const auto st = orch.snapshot();
    CHECK(tried && !st.useSnapshot);
    CHECK(st.source == a && st.dest == b && st.inputsMatchResults);
    CHECK_EQ(orch.results().stats.missingFiles, 1ull);
});

TEST("standby: failed snapshot hashing or publication still allows sleep", [] {
    const auto a = MakeTempDir(), work = MakeTempDir();
    const auto file = a + L"\\one", snap = work + L"\\snapshot";
    CHECK(WriteFileBytes(file, "abc", 3));
    CHECK(WriteFileBytes(snap, "old", 3));
    ScanOrchestrator orch;
    orch.setSource(a);
    orch.setBackend(EnumeratorBackend::Win32);
    ui::Standby sleep;
    sleep.toggle({});
    for (bool lockInput : {true, false}) {
        HANDLE h = CreateFileW((lockInput ? file : snap).c_str(), GENERIC_READ,
                               lockInput ? 0 : FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        ScopeGuard close{[&] { CloseHandle(h); }};
        CHECK(orch.startSnapshotScan(snap));
        sleep.startScan();
        CHECK(WaitForRunDone(orch, 5000));
        auto st = orch.snapshot();
        const auto results = orch.results();
        CHECK(st.snapshotCapture && !st.snapshotWritten && !results.problems.empty());
        CHECK(sleep.finishScan(st, results));
        CHECK(!sleep.finishScan(st, results));
        sleep.startScan();
        st.cancelled = true;
        CHECK(!sleep.finishScan(st, results));
    }
    CHECK(ReadFileBytes(snap) == "old");
});

TEST("orchestrator: successful live scan exposes both sides as ok", [] {
    const std::wstring src = MakeTempDir();
    const std::wstring dst = MakeTempDir();
    CHECK(WriteFileBytes(src + L"\\a.txt", "aaa", 3));
    CHECK(WriteFileBytes(dst + L"\\b.txt", "bbb", 3));

    bv::ScanOrchestrator orch;
    orch.setSource(src);
    orch.setDest(dst);
    CHECK(orch.startLiveScan());
    CHECK_MSG(WaitForRunDone(orch, 5000), "live scan did not finish");

    const auto st = orch.snapshot();
    CHECK(st.resultsReady);
    CHECK(!st.cancelled);
    CHECK(st.sourceOk);
    CHECK(st.destinationOk);
});

TEST("orchestrator: session-out run saves a loadable session", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    bv::testgen::CreateFixture(src);
    std::error_code ec;
    fs::copy(fs::path(src), fs::path(dst), fs::copy_options::recursive, ec);
    CHECK(!ec);
    const std::wstring base = dir + L"\\sess";

    bv::ScanOrchestrator orch;
    orch.setSource(src);
    orch.setDest(dst);
    orch.setSessionOut(base);
    CHECK(orch.snapshot().sessionOut == base);
    CHECK(orch.snapshot().checkpointRows == 1000u);
    CHECK(orch.snapshot().checkpointSecs == 120u);
    orch.setCheckpointRows(100);
    orch.setCheckpointSecs(0);
    CHECK(orch.snapshot().checkpointRows == 100u);
    CHECK(orch.snapshot().checkpointSecs == 0u);
    CHECK(orch.startLiveScan());
    CHECK_MSG(WaitForRunDone(orch, 30000), "session run did not finish");

    const auto st = orch.snapshot();
    CHECK(st.resultsReady);
    CHECK(st.sourceOk);
    CHECK(st.destinationOk);
    CHECK(st.lastSessionSaved);
    bv::session::ScanSession loaded;
    const bv::session::LoadOutcome o = bv::session::LoadSession(base, loaded);
    CHECK(o.ok);
    CHECK(!loaded.journal.empty());
});

TEST("orchestrator: pause saves and arms a session with automatic checkpoints off", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    const std::wstring base = dir + L"\\paused";
    const std::wstring working = dir + L"\\working";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\a.txt", "a", 1));
    CHECK(WriteFileBytes(dst + L"\\a.txt", "a", 1));
    CHECK(WriteFileBytes(dir + L"\\occupied.bvj", "keep", 4));

    std::atomic_bool requested{false}, accepted{false}, rejectedExisting{false};
    bv::ScanOrchestrator orch;
    orch.setSource(src);
    orch.setDest(dst);
    orch.setBackend(bv::EnumeratorBackend::Win32);
    orch.setProgressCallback([&] {
        const auto st = orch.snapshot();
        if (st.canPause && st.progress.phase == bv::ScanPhase::Hashing &&
            st.progress.files > 0 && !requested.exchange(true)) {
            rejectedExisting = !orch.requestPause(dir + L"\\occupied.bvss");
            accepted = orch.requestPause(base + L".BVSS");
        }
    });
    const bv::ScanOrchestrator::Recovery recovery{dir + L"\\auto", working, false};
    CHECK(orch.startLiveScan(recovery));
    CHECK_MSG(WaitForRunDone(orch, 10000), "pause did not finish");
    const auto paused = orch.snapshot();
    CHECK(rejectedExisting);
    CHECK(accepted);
    CHECK(paused.paused);
    CHECK(paused.useResume);
    CHECK(paused.resumeFile == base);
    CHECK(paused.lastSessionSaved);
    CHECK(std::filesystem::is_empty(working));
    orch.clearResume();
    const auto cleared = orch.snapshot();
    CHECK(!cleared.useResume);
    CHECK(cleared.source == src);
    CHECK(cleared.dest == dst);

    bv::session::ScanSession session;
    const auto loaded = bv::session::LoadSession(base, session);
    CHECK(loaded.ok);
    CHECK(!loaded.journalTruncated);
    CHECK(session.state == bv::session::SessionState::Interrupted);
    CHECK_EQ(session.journal.size(), 1ull);

    const std::wstring secondBase = dir + L"\\paused-again";
    bv::ScanOrchestrator reopened;
    reopened.loadResumeSession(base);
    CHECK(reopened.snapshot().backend == bv::EnumeratorBackend::Win32);
    reopened.setProgressCallback([&] {
        const auto st = reopened.snapshot();
        if (st.canPause && st.progress.phase == bv::ScanPhase::EnumerateSource &&
            st.progress.files > 0) {
            reopened.requestPause(secondBase);
        }
    });
    CHECK(reopened.startLiveScan(recovery));
    CHECK_MSG(WaitForRunDone(reopened, 10000), "second pause did not finish");
    CHECK(reopened.snapshot().resumeFile == secondBase);
    bv::session::ScanSession secondSession;
    CHECK(bv::session::LoadSession(secondBase, secondSession).ok);
    CHECK(secondSession.journal == session.journal);

    orch.loadResumeSession(secondBase);
    orch.setCheckpointRows(0);
    orch.setCheckpointSecs(0);
    CHECK(orch.startLiveScan({recovery.folder, working, true}));
    CHECK_MSG(WaitForRunDone(orch, 10000), "resume did not finish");
    const auto resumed = orch.snapshot();
    CHECK(resumed.lastUsedSession);
    CHECK(resumed.lastSessionSaved);
    CHECK(!std::filesystem::is_empty(recovery.folder));
    CHECK(std::filesystem::is_empty(working));
    CHECK_EQ(resumed.lastSessionReused, 1ull);
    CHECK_EQ(orch.results().stats.identicalFiles, 1ull);

    const auto oldAutomatic = fs::directory_iterator(recovery.folder)->path();
    CHECK(orch.startLiveScan({recovery.folder, working, true, false}));
    CHECK_MSG(WaitForRunDone(orch, 10000), "fresh scan did not finish");
    CHECK(!fs::exists(oldAutomatic));
    CHECK(fs::exists(bv::session::ContextPath(secondBase)));
});

static void CheckPeriodicCheckpointFailure(bool preservePrevious) {
    const std::wstring dir = MakeTempDir();
    const std::wstring a = dir + L"\\a";
    const std::wstring b = dir + L"\\b";
    // The private journal keeps its own 1000-row threshold even when the
    // automatic controls are off.
    const int filesPerDir = preservePrevious ? 1000 : 1;
    for (const auto& root : {a, b}) {
        fs::create_directories(root + L"\\child");
        for (int i = 0; i < filesPerDir; ++i) {
            const auto leaf = std::to_wstring(i) + L".txt";
            CHECK(WriteFileBytes(root + L"\\" + leaf, "a", 1));
            CHECK(WriteFileBytes(root + L"\\child\\" + leaf, "b", 1));
        }
    }

    std::atomic_bool heldRoot{false}, heldChild{false}, faultCreated{false};
    bv::ScanOrchestrator orch;
    orch.setSource(a);
    orch.setDest(b);
    orch.setVerifyPercent(0);
    orch.setBackend(bv::EnumeratorBackend::Win32);
    orch.setCheckpointRows(1);
    orch.setBeforePeriodicCheckpointHook([&](const std::wstring& base, bool hasCheckpoint) {
        if (hasCheckpoint != preservePrevious) return;
        std::error_code ec;
        faultCreated = fs::create_directory(hasCheckpoint ? bv::session::PrevPath(base)
                                                         : bv::session::ContextPath(base), ec);
    });
    orch.setProgressCallback([&] {
        const auto st = orch.snapshot();
        if (!st.canPause || st.progress.phase != bv::ScanPhase::CompareDestination) return;
        const bool atRoot = st.progress.currentPath.empty();
        if (atRoot ? heldRoot.exchange(true) : !preservePrevious || heldChild.exchange(true))
            return;

        // Park one enumerator at each directory boundary. The other side
        // can finish matching its entries while the checkpoint pump runs.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        const auto context = bv::session::ContextPath(st.activeRecoveryBase);
        while (std::chrono::steady_clock::now() < deadline) {
            std::error_code ec;
            if (orch.snapshot().cancelled ||
                (atRoot && preservePrevious && fs::exists(context, ec))) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
    const bv::ScanOrchestrator::Recovery recovery{
        dir + L"\\auto", dir + L"\\working", !preservePrevious};
    CHECK(orch.startLiveScan(recovery));
    CHECK_MSG(WaitForRunDone(orch, 15000), "checkpoint abort did not finish");
    const auto stopped = orch.snapshot();
    CHECK(faultCreated);
    CHECK(stopped.checkpointAborted);
    CHECK(stopped.cancelled);
    CHECK(!orch.results().enumerationComplete);
    CHECK(stopped.useResume == preservePrevious);
    CHECK(!stopped.checkpointWarning.empty());
    if (!preservePrevious) {
        CHECK(stopped.resumeFile.empty());
        CHECK(stopped.statusNote.find(L"Nessun checkpoint valido") != std::wstring::npos);
        return;
    }

    bv::session::ScanSession saved;
    CHECK(bv::session::LoadSession(stopped.resumeFile, saved).ok);
    CHECK(!saved.journal.empty());
    orch.setProgressCallback({});
    orch.setBeforePeriodicCheckpointHook({});
    CHECK(orch.startLiveScan(recovery));
    CHECK_MSG(WaitForRunDone(orch, 10000), "resume after checkpoint abort did not finish");
    CHECK(!orch.snapshot().cancelled);
    CHECK(orch.snapshot().lastSessionReused > 0);
    CHECK_EQ(orch.results().stats.identicalFiles, 2ull * filesPerDir);
}

TEST("scan: periodic failure after a checkpoint aborts and arms recovery", [] {
    CheckPeriodicCheckpointFailure(true);
});

TEST("scan: first periodic checkpoint failure aborts without arming recovery", [] {
    CheckPeriodicCheckpointFailure(false);
});

TEST("scan: final save failure leaves the completed comparison usable", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\a.txt", "a", 1));
    CHECK(WriteFileBytes(dst + L"\\a.txt", "a", 1));
    std::atomic_uint warnings{0};
    bv::ScanOptions options;
    options.source = src;
    options.destination = dst;
    options.mode = bv::ScanMode::Size;
    options.backend = bv::EnumeratorBackend::Win32;
    options.sessionOut = dir + L"\\missing-folder\\checkpoint";
    options.onCheckpointError = [&](const std::wstring& error, bool duringScan) {
        if (!error.empty() && !duringScan) ++warnings;
    };
    bv::ScanController controller(false);
    const auto report = controller.run(options);
    CHECK_EQ(warnings.load(), 1u);
    CHECK(report.sourceOk && report.destinationOk);
    CHECK(report.results.enumerationComplete);
    CHECK(!report.checkpointAborted);
    CHECK_EQ(report.results.stats.identicalFiles, 1ull);
    CHECK(!report.sessionSaved);
});

TEST("orchestrator: explicit stop does not publish an interrupted session", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    const std::wstring automatic = dir + L"\\auto";
    fs::create_directories(src);
    fs::create_directories(dst);
    CHECK(WriteFileBytes(src + L"\\a.txt", "a", 1));
    CHECK(WriteFileBytes(dst + L"\\a.txt", "a", 1));

    bv::ScanOrchestrator orch;
    orch.setSource(src);
    orch.setDest(dst);
    orch.setBackend(bv::EnumeratorBackend::Win32);
    orch.setCheckpointRows(0);
    orch.setProgressCallback([&] {
        const auto st = orch.snapshot();
        if (st.canPause) orch.stopWithoutSaving();
    });
    CHECK(orch.startLiveScan({automatic, dir + L"\\working", true}));
    CHECK_MSG(WaitForRunDone(orch, 10000), "stop did not finish");
    CHECK(orch.snapshot().cancelled);
    CHECK(!orch.snapshot().lastSessionSaved);
    CHECK(!orch.snapshot().useResume);
    CHECK(std::filesystem::is_empty(automatic));
});

TEST("orchestrator: resume run reuses rows and matches the first run", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = dir + L"\\src";
    const std::wstring dst = dir + L"\\dst";
    bv::testgen::CreateFixture(src);
    std::error_code ec;
    fs::copy(fs::path(src), fs::path(dst), fs::copy_options::recursive, ec);
    CHECK(!ec);
    const std::wstring base = dir + L"\\sess";

    bv::ScanOrchestrator first;
    first.setSource(src);
    first.setDest(dst);
    first.setSessionOut(base);
    CHECK(first.startLiveScan());
    CHECK_MSG(WaitForRunDone(first, 30000), "first session run did not finish");
    CHECK(first.snapshot().lastSessionSaved);
    const bv::ResultSet firstResults = first.results();

    bv::ScanOrchestrator second;
    second.setSource(src);
    second.setDest(dst);
    second.loadResumeSession(base + L".bvss");
    CHECK(second.snapshot().useResume);
    CHECK(second.startLiveScan());
    CHECK_MSG(WaitForRunDone(second, 30000), "resume run did not finish");

    const auto st = second.snapshot();
    CHECK(st.resultsReady);
    CHECK(st.lastUsedSession);
    CHECK(st.lastSessionReused > 0u);
    const bv::ResultSet secondResults = second.results();
    CHECK(secondResults.stats.identicalFiles == firstResults.stats.identicalFiles);
    CHECK(secondResults.problems.size() == firstResults.problems.size());
});

TEST("orchestrator: snapshot and resume arming are mutually exclusive", [] {
    // Arming a resume validates the file immediately, so this needs a real one.
    const std::wstring dir = MakeTempDir();
    const std::wstring base = dir + L"\\sess";
    bv::session::ScanSession seed;
    seed.sessionId = "arming-test";
    seed.sourceA = L"C:\\a";
    seed.sourceB = L"C:\\b";
    std::wstring serr;
    CHECK(bv::session::SaveSession(base, seed, serr));

    bv::ScanOrchestrator orch;
    orch.loadSnapshot(L"C:\\x.bin");
    CHECK(orch.snapshot().useSnapshot);
    orch.loadResumeSession(base + L".bvss");
    CHECK(!orch.snapshot().useSnapshot);
    CHECK(orch.snapshot().useResume);
    // The store suffix is stripped: dialogs return the picked file, the store
    // wants the base.
    CHECK(orch.snapshot().resumeFile == base);
    // Empty roots are pre-filled from the session.
    CHECK(orch.snapshot().source == L"C:\\a");
    CHECK(orch.snapshot().dest == L"C:\\b");
    orch.loadSnapshot(L"C:\\z.bin");
    CHECK(orch.snapshot().useSnapshot);
    CHECK(!orch.snapshot().useResume);
    orch.setSessionOut(L"C:\\s");
    CHECK(orch.snapshot().sessionOut == L"C:\\s");
    orch.clearSessionOut();
    CHECK(orch.snapshot().sessionOut.empty());
    // Explicitly typed roots win over the session ones.
    orch.setSource(L"D:\\other");
    orch.loadResumeSession(base);
    CHECK(orch.snapshot().useResume);
    CHECK(orch.snapshot().source == L"D:\\other");
    CHECK(orch.snapshot().dest == L"C:\\b");
    orch.clearResume();
    CHECK(!orch.snapshot().useResume);
});

TEST("orchestrator: resume arming refuses an unloadable session", [] {
    bv::ScanOrchestrator orch;
    orch.loadResumeSession(L"C:\\does\\not\\exist");
    CHECK(!orch.snapshot().useResume);
    CHECK(orch.snapshot().resumeFile.empty());
});

TEST("orchestrator: resume prefill tracks provenance across sessions", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring baseA = dir + L"\\sessA";
    const std::wstring baseB = dir + L"\\sessB";
    bv::session::ScanSession seedA, seedB;
    seedA.sessionId = "prefill-A";
    seedA.sourceA = L"A:\\one";
    seedA.sourceB = L"A:\\two";
    seedB.sessionId = "prefill-B";
    seedB.sourceA = L"B:\\one";
    seedB.sourceB = L"B:\\two";
    std::wstring serr;
    CHECK(bv::session::SaveSession(baseA, seedA, serr));
    CHECK(bv::session::SaveSession(baseB, seedB, serr));

    // Loading B over A applies B's roots (prefilled values never stick).
    bv::ScanOrchestrator orch;
    orch.loadResumeSession(baseA);
    CHECK(orch.snapshot().source == L"A:\\one");
    orch.loadResumeSession(baseB);
    CHECK(orch.snapshot().useResume);
    CHECK(orch.snapshot().source == L"B:\\one");
    CHECK(orch.snapshot().dest == L"B:\\two");

    // clearResume wipes still-prefilled fields; the next session refills them.
    bv::ScanOrchestrator orch2;
    orch2.loadResumeSession(baseA);
    CHECK(orch2.snapshot().source == L"A:\\one");
    orch2.clearResume();
    CHECK(orch2.snapshot().source.empty());
    CHECK(orch2.snapshot().dest.empty());
    orch2.loadResumeSession(baseB);
    CHECK(orch2.snapshot().source == L"B:\\one");
    CHECK(orch2.snapshot().dest == L"B:\\two");

    // A typed root wins and produces an explicit warning.
    bv::ScanOrchestrator orch3;
    orch3.setSource(L"X:\\typed");
    orch3.loadResumeSession(baseA); // session says A:\one
    CHECK(orch3.snapshot().useResume);
    CHECK(orch3.snapshot().source == L"X:\\typed");
    CHECK(orch3.snapshot().dest == L"A:\\two");
    CHECK(orch3.snapshot().statusNote.find(L"Avviso") != std::wstring::npos);
});

TEST("orchestrator: failed source is exposed as incomplete, not successful", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring dst = MakeTempDir();
    CHECK(WriteFileBytes(dst + L"\\b.txt", "bbb", 3));
    const std::wstring missing = dir + L"\\does_not_exist_source";

    bv::ScanOrchestrator orch;
    orch.setSource(missing);
    orch.setDest(dst);
    CHECK(orch.startLiveScan());
    CHECK_MSG(WaitForRunDone(orch, 5000), "failed-source scan did not finish");

    const auto st = orch.snapshot();
    CHECK(st.resultsReady);
    CHECK(!st.cancelled);
    CHECK(!st.sourceOk);
    CHECK(st.destinationOk);
});

TEST("orchestrator: failed destination is exposed as incomplete, not successful", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring src = MakeTempDir();
    CHECK(WriteFileBytes(src + L"\\a.txt", "aaa", 3));
    const std::wstring missing = dir + L"\\does_not_exist_dest";

    bv::ScanOrchestrator orch;
    orch.setSource(src);
    orch.setDest(missing);
    CHECK(orch.startLiveScan());
    CHECK_MSG(WaitForRunDone(orch, 5000), "failed-destination scan did not finish");

    const auto st = orch.snapshot();
    CHECK(st.resultsReady);
    CHECK(!st.cancelled);
    CHECK(st.sourceOk);
    CHECK(!st.destinationOk);
});

TEST("orchestrator: both sides failed is exposed as incomplete, not successful", [] {
    const std::wstring dir = MakeTempDir();
    const std::wstring missingA = dir + L"\\does_not_exist_src";
    const std::wstring missingB = dir + L"\\does_not_exist_dst";

    bv::ScanOrchestrator orch;
    orch.setSource(missingA);
    orch.setDest(missingB);
    CHECK(orch.startLiveScan());
    CHECK_MSG(WaitForRunDone(orch, 5000), "both-failed scan did not finish");

    const auto st = orch.snapshot();
    CHECK(st.resultsReady);
    CHECK(!st.cancelled);
    CHECK(!st.sourceOk);
    CHECK(!st.destinationOk);
});

TEST("orchestrator: cancelled scan stays distinct from failure", [] {
    const std::wstring src = MakeTempDir();
    const std::wstring dst = MakeTempDir();
    CHECK(WriteFileBytes(src + L"\\a.txt", "aaa", 3));
    CHECK(WriteFileBytes(dst + L"\\b.txt", "bbb", 3));

    bv::ScanOrchestrator orch;
    orch.setSource(src);
    orch.setDest(dst);

    // Park the worker in the existing test seam (between its final state update
    // and notify()), then cancel. The snapshot must then report cancelled
    // (checked by the UI before the failure/success branches) regardless of the
    // per-side ok flags. Cancellation itself is exercised deterministically;
    // the comparer-level cancelled/partial-result behaviour is covered by the
    // comparer tests (e.g. "cancel mid-content-hash...").
    std::atomic<bool> workerParked{false};
    std::promise<void> releaseWorker;
    std::future<void> releaseFut = releaseWorker.get_future();
    orch.setBeforeNotifyHook([&] {
        workerParked.store(true, std::memory_order_release);
        releaseFut.wait();
    });

    CHECK(orch.startLiveScan());
    while (!workerParked.load(std::memory_order_acquire)) std::this_thread::yield();
    orch.stop();
    releaseWorker.set_value();
    CHECK_MSG(WaitForRunDone(orch, 5000), "cancelled scan did not finish");

    const auto st = orch.snapshot();
    CHECK(st.resultsReady);
    CHECK_MSG(st.cancelled, "a run stopped by the user must be reported as cancelled");
});
