#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Comparison/ComparisonResult.h"
#include "Comparison/ScanMode.h"
#include "Comparison/SingleVerify.h"
#include "ScanController.h"
#include "Sync/SyncExecutor.h"
#include "Sync/SyncPlan.h"

namespace bv {

// Owns the non-UI business state of the GUI: the scan inputs, the cancel flag,
// the worker thread, progress and the final results. AppUI renders this state
// and forwards events to it; nothing in here touches SDL (or any presentation
// layer), so the class can be exercised without a window.
//
// Threading model: the UI thread calls the command/input methods; a worker
// thread runs ScanController and publishes the results. All shared state is
// guarded by an internal mutex. The optional progress callback is invoked from
// the worker thread so a view can request a repaint.
class ScanOrchestrator {
public:
    // Everything the UI needs to draw one frame, read under a single lock.
    struct UiSnapshot {
        std::wstring source;
        std::wstring dest;
        bool sourceFocus = false;
        bool destFocus = false;
        EnumeratorBackend backend = EnumeratorBackend::Auto;
        int verifyPercent = 100; // 0..100 (0 = size comparison, see startLiveScan)
        PartialPattern verifyPattern = PartialPattern::Edges;
        // Last run's verification record (resolved pattern, effective percent).
        VerifyInfo verify;
        bool useSnapshot = false;
        std::wstring snapshotFile;
        // Phase 3: resumable sessions (see Session/ScanSession.h). `sessionOut`
        // (empty = off) arms session capture for the next runs; `useResume` +
        // `resumeFile` resume a previous session instead of verifying everything.
        std::wstring sessionOut;
        bool useResume = false;
        std::wstring resumeFile;
        bool lastUsedSession = false;  // last run resumed a session
        bool lastSessionSaved = false; // last run wrote a session file
        uint64_t lastSessionReused = 0;
        uint64_t lastSessionStale = 0;
        // Cumulative wall time (previous runs + last one, milliseconds): lets
        // the UI show time since the very first run of a resumed session.
        uint64_t lastSessionTotalMillis = 0;
        // Checkpoint knobs applied to armed session runs (0 = that trigger
        // off; both 0 = save at the end only). Defaults: 1000 rows / 30 s.
        uint64_t checkpointRows = 1000;
        uint64_t checkpointSecs = 120;
        bool canPause = false;
        bool pauseSaving = false;
        bool paused = false;
        std::wstring activeRecoveryBase;
        std::wstring checkpointWarning;
        bool checkpointAborted = false;

        bool running = false;
        bool resultsReady = false;
        bool inputsMatchResults = false;
        bool snapshotCapture = false;
        bool snapshotWritten = false;
        std::wstring resultsSource;
        std::wstring resultsDest;
        bool cancelled = false; // last run was interrupted by the user
        // Re-verification progress, for one row or a selection.
        bool verifyRunning = false;
        std::wstring verifyPath;
        size_t verifyDone = 0;
        size_t verifyTotal = 0;
        // A filesystem sync is in flight (see requestSync): done/total/current
        // for the determinate progress bar and status line.
        bool syncRunning = false;
        bool busy() const { return running || verifyRunning || syncRunning; }
        size_t syncDone = 0;
        size_t syncTotal = 0;
        std::wstring syncCurrent;
        // Last run outcome: whether each side was enumerated cleanly (mirrors
        // ScanReport::sourceOk / destinationOk). False when the side failed or
        // was cancelled; the UI must then never present the run as completed.
        bool sourceOk = true;
        bool destinationOk = true;
        ScanProgress progress;
        unsigned int threadCountUsed = 0; // hash workers actually launched
        double lastSecondsTotal = 0.0;    // duration of the last completed scan
        uint64_t hashingErrors = 0;  // worker exceptions during hashing
        uint64_t hashCacheHits = 0;  // persistent-cache hits of the last run
        bool lastUsedSnapshot = false;
        std::wstring statusNote;
    };

    ScanOrchestrator() = default;
    ~ScanOrchestrator();

    ScanOrchestrator(const ScanOrchestrator&) = delete;
    ScanOrchestrator& operator=(const ScanOrchestrator&) = delete;

    // Called from the worker thread whenever progress advances or a run ends;
    // the UI uses it to mark itself dirty. Optional.
    void setProgressCallback(std::function<void()> cb);

    // -- Inputs (UI edits) ---------------------------------------------------
    // `setSource` updates the text only; `useLiveSource` switches the source
    // side back to a live enumeration (used when the user browses a folder).
    void setSource(std::wstring s);
    void setDest(std::wstring s);
    void setSourceFocus(bool f);
    void setDestFocus(bool f);
    // NOTE: no setMode/setCaseSensitive/setThreadSel — the GUI no longer
    // exposes those toggles; engine defaults (Content/insensitive/Auto) flow
    // to ScanOptions, and the CLI sets them directly.
    void setBackend(EnumeratorBackend b);
    // Partial content verification (Content mode): percent 0..100 (0 = size
    // comparison, mapped to Size at scan start) and sampling pattern.
    void setVerifyPercent(int percent);
    void setVerifyPattern(PartialPattern p);
    void useLiveSource();

    // Offline mode: the source index is loaded from `file` (the source device
    // is not touched). `clearSnapshot` switches back to a live source.
    // Arming a snapshot clears a previously armed resume (mutually exclusive).
    void loadSnapshot(std::wstring file);
    void clearSnapshot();
    // Session capture: `setSessionOut` arms saving a resumable session
    // (<base>.bvss + <base>.bvj) at the end of the next runs (periodic
    // checkpoints every 1000 rows / 30 s while armed); `clearSessionOut`
    // disarms it.
    void setSessionOut(std::wstring base);
    void clearSessionOut();
    // Resume mode: the next runs reuse the rows of the session at `file`
    // whose files are unchanged (live roots still required). Arming a resume
    // clears a previously armed snapshot (mutually exclusive).
    void loadResumeSession(std::wstring file);
    void clearResume();
    // Checkpoint intervals for armed session runs (0 disables that trigger).
    void setCheckpointRows(uint64_t n);
    void setCheckpointSecs(uint64_t n);

    // -- Single-file re-verification ("Riscansiona") -------------------------
    // Raw GUI-side settings for one single-file check. Everything the worker
    // needs is frozen here at click time; the worker never reads GUI state.
    struct SingleVerifyParams {
        std::wstring relativePath; // canonical `a\b`, from the clicked row
        std::wstring sourceRoot;   // A root frozen with the displayed results
        std::wstring destRoot;     // B root frozen with the displayed results
        int percent = 100;         // 0..100, 0 = size comparison
        PartialPattern pattern = PartialPattern::Edges; // may be Random
    };
    // Starts a single-file verification on a dedicated worker (the full-scan
    // pool may be long gone). Returns false when a full scan or another
    // single verification is already running. Random is resolved once here,
    // percent 0 maps to Size here -- the worker is fully deterministic.
    // The outcome lands in takeSingleVerifyResult().
    bool requestSingleVerify(const SingleVerifyParams& params);
    // Takes a finished single-verify outcome (main thread). Returns false
    // when none is pending; the slot is cleared on take.
    bool takeSingleVerifyResult(SingleVerifyOutcome& out);

    struct VerifyReport {
        std::vector<FileResult> rows;
        size_t total = 0;
        bool cancelled = false;
        bool failed = false;
    };
    // Shares the single-file worker and settings across the entire selection.
    bool requestVerifySelection(const SingleVerifyParams& settings,
                                std::vector<std::wstring> relativePaths);
    bool takeVerifyReport(VerifyReport& out);

    // -- Filesystem sync ("Sincronizza tutto" + single-row actions) ---------
    // Runs a frozen SyncPlan on a dedicated worker (same pattern as the
    // single verify: by-value plan, own cancel flag, outcome published for
    // the GUI to consume). Returns false when a scan, a verification or
    // another sync is already running. The outcome lands in takeSyncReport().
    bool requestSync(const sync::SyncPlan& plan);
    // Takes a finished sync report (main thread). Returns false when none is
    // pending; the slot is cleared on take.
    bool takeSyncReport(sync::SyncReport& out);

    // -- Commands -------------------------------------------------------------
    // startLiveScan handles both the live case (source + destination) and the
    // offline case (snapshot + destination), mirroring the previous UI logic.
    bool startLiveScan();
    struct Recovery {
        std::wstring folder;
        std::wstring workingFolder;
        bool automatic = true;
        bool resumeLoaded = true;
    };
    bool startLiveScan(const Recovery& recovery, std::wstring* rootError = nullptr);
    // Stops a managed comparison and publishes its final checkpoint at `file`.
    bool requestPause(std::wstring file);
    void stopWithoutSaving();
    // Captures the source index to `outFile` (the caller already picked it with
    // a save dialog). Returns false when no source is set.
    bool startSnapshotScan(const std::wstring& outFile);
    // Requests cancellation; the worker winds down on its own.
    void stop();
    // Exports the last results as CSV. Fails when no completed scan is present;
    // the status note carries the outcome in either case.
    bool exportCsv(const std::wstring& path, const ResultSet* displayed = nullptr);
    // Cancels and joins the worker thread. Safe to call at any time.
    void shutdown();

    // -- Test seams (null by default; never used by production code) ----------
    // Invoked by workerThread after the final state update (mtx_ released) and
    // immediately before notify(); lets a test park the worker inside the window
    // between "running_ is observable false" and "the thread physically exits".
    void setBeforeNotifyHook(std::function<void()> hook);
    // Invoked by startLiveScan()/startSnapshotScan() while mtx_ is held, after
    // input validation, just before the previous worker is reaped; lets a test
    // observe that a start acquired the lock. The hook must not acquire mtx_
    // (it is already held) and must not block indefinitely.
    void setStartLockedHook(std::function<void()> hook);
    void setBeforePeriodicCheckpointHook(
        std::function<void(const std::wstring&, bool)> hook);

    // -- Read-only state ------------------------------------------------------
    UiSnapshot snapshot() const;
    // The completed results (moved into the snapshot's caller once, when a run
    // finishes; cheap to copy, kept out of UiSnapshot to bound per-frame cost).
    ResultSet results() const;
    ResultSet takeResults(); // GUI takes ownership; export then uses its displayed rows
    // The slowest-directories tops of the last run (same one-shot pattern as
    // results(): plain data vectors, copied once, never per-frame).
    profiling::DirTimingReport dirTiming() const;

private:
    void workerThread(ScanOptions options, bool temporaryJournal,
                      std::wstring finalAutomaticBase, std::shared_ptr<void> recoveryLease,
                      std::shared_ptr<void> resumeLease);
    void verifyThread(SingleVerifyRequest req, std::vector<std::wstring> paths);
    // Dedicated sync worker: runs ExecutePlan, then publishes the report and
    // clears syncRunning_ under mtx_. Touches only its by-value plan plus
    // sync* state; never GUI objects.
    void syncThread(sync::SyncPlan plan);
    // Stores a progress tick; ticks emitted without a live MatchTable (index
    // build, capture hashing, final Done) carry matchHighWater == 0 and must
    // not wipe the gauges: the previous readings are preserved. Caller holds
    // mtx_.
    void storeProgressLocked(const ScanProgress& p);
    unsigned int threadToCount() const;
    // Copies the callback out of the lock and invokes it (the callback may run
    // on the worker thread; it must be cheap and never take this mutex).
    void notify();
    void resetForRunLocked();

    mutable std::mutex mtx_;
    std::function<void()> progressCb_;

    // Inputs.
    std::wstring source_;
    std::wstring dest_;
    bool sourceFocus_ = false;
    bool destFocus_ = false;
    ScanMode mode_ = ScanMode::Content; // GUI default: slider picks Size/Content
    bool caseSensitive_ = false;
    EnumeratorBackend backend_ = EnumeratorBackend::Auto;
    int threadSel_ = 0;
    int verifyPercent_ = 100;
    PartialPattern verifyPattern_ = PartialPattern::Edges;
    VerifyInfo verify_;
    bool useSnapshot_ = false;
    std::wstring snapshotFile_;
    std::wstring sessionOut_;
    bool useResume_ = false;
    std::wstring resumeFile_;
    // Provenance of the source/dest fields: true while the value came from a
    // session prefill rather than the user. A prefilled field follows the
    // newest armed session; user input (setSource/setDest) clears the flag and
    // then always wins, with an explicit warning on mismatch.
    bool sourcePrefilled_ = false;
    bool destPrefilled_ = false;
    uint64_t checkpointRows_ = 1000;
    uint64_t checkpointSecs_ = 120;
    bool lastUsedSession_ = false;
    bool lastSessionSaved_ = false;
    uint64_t lastSessionReused_ = 0;
    uint64_t lastSessionStale_ = 0;
    uint64_t lastSessionTotalMillis_ = 0;
    bool lastSessionJournalTruncated_ = false;
    size_t lastSessionRecovered_ = 0;
    bool lastSessionFellBackToPrev_ = false;
    std::wstring lastSessionPath_;
    std::wstring activeRecoveryBase_;
    std::wstring pauseDestination_;
    std::wstring activeScanSource_, activeScanDest_;
    std::wstring checkpointWarning_;
    bool checkpointAborted_ = false;
    bool paused_ = false;
    std::atomic_bool skipInterruptedSave_{false};

    // Run state.
    bool running_ = false;
    std::atomic_bool cancel_{false};
    std::thread worker_;
    // Single-verify state. verifyCancel_ is deliberately separate from
    // cancel_: the two never run concurrently, and a full-scan stop must not
    // be confused with a single-verify stop (nor vice versa).
    std::atomic_bool verifyCancel_{false};
    std::thread verifyThread_;
    bool verifyRunning_ = false;
    bool verifyReady_ = false;
    VerifyReport pendingVerify_;
    std::wstring verifyPath_;
    size_t verifyDone_ = 0;
    size_t verifyTotal_ = 0;
    std::wstring resultsSource_;
    std::wstring resultsDest_;
    std::wstring resultsResume_;
    std::wstring resultsSnapshot_;
    bool busyLocked() const { return running_ || verifyRunning_ || syncRunning_; }
    bool inputsMatchResultsLocked() const;
    // Sync state. syncCancel_ is deliberately separate (same rationale as
    // verifyCancel_): the three operations never run concurrently.
    std::atomic_bool syncCancel_{false};
    std::thread syncThread_;
    bool syncRunning_ = false;
    bool syncReady_ = false;
    sync::SyncReport pendingSync_;
    size_t syncDone_ = 0;
    size_t syncTotal_ = 0;
    std::wstring syncCurrent_;
    ScanProgress progress_;
    bool resultsReady_ = false;
    ResultSet results_;
    unsigned int threadCountUsed_ = 0;
    double lastSecondsTotal_ = 0.0;
    bool lastSnapshotWritten_ = false;
    bool lastUsedSnapshot_ = false;
    bool lastDegraded_ = false;
    bool sourceOk_ = true;
    bool destinationOk_ = true;
    std::vector<std::wstring> notes_;
    uint64_t hashingErrors_ = 0;
    uint64_t hashCacheHits_ = 0;
    profiling::DirTimingReport dirTiming_;
    std::wstring lastSnapshotPath_;
    std::wstring statusNote_;

    std::function<void()> beforeNotifyHook_;
    std::function<void()> startLockedHook_;
    std::function<void(const std::wstring&, bool)> beforePeriodicCheckpointHook_;

    // Content-hash profiler for the GUI. Owned here (recreated per run in the
    // start entry points so each run starts from zero) and handed to
    // ScanOptions::hashProfiler so ScanController feeds it; the worker writes
    // the aggregated report (backpressure + per-side emit) to a file at the end.
    // Only active when BV_MFT_PROFILE is set (i.e. when launched through the
    // profiling .bat), so a normal GUI scan adds no overhead.
    std::unique_ptr<profiling::HashProfiler> hashProfiler_;
    bool profileEnabled_ = false;
};

} // namespace bv
