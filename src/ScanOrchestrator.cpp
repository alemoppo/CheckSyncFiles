#include "ScanOrchestrator.h"
#include "KeepAwake.h"

#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <system_error>
#include <utility>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "Export/CsvExporter.h"
#include "Filesystem/PathUtil.h"
#include "Session/SessionLogic.h"
#include "Session/SessionStore.h"

namespace bv {

namespace {

namespace fs = std::filesystem;

bool AtOrBelow(const fs::path& path, const fs::path& root) {
    return pathutil::IsAtOrBelow(path.wstring(), root.wstring());
}

void RemoveSessionFiles(const fs::path& directory) {
    for (const auto* name : {L"checkpoint", L"working"}) {
        const auto base = (directory / name).wstring();
        for (const auto& path : {session::ContextPath(base), session::JournalPath(base),
                                 session::PrevPath(base)}) {
            DeleteFileW(path.c_str());
        }
    }
}

void RemoveEmptyRecoveryDir(const fs::path& dir) {
    const auto lock = dir / L"owner.lock";
    std::error_code ec;
    fs::directory_iterator first(dir, ec), end;
    if (!ec && first != end && first->path() == lock && ++first == end) {
        DeleteFileW(lock.c_str());
        RemoveDirectoryW(dir.c_str());
    }
}

void CleanRecoveryFolder(const fs::path& folder, const std::wstring& resumeFile) {
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const auto dir = it->path();
        if (dir.filename().wstring().rfind(L"CheckSyncFiles-scan-", 0) != 0 ||
            AtOrBelow(resumeFile, dir)) continue;
        const DWORD attributes = GetFileAttributesW(dir.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        const auto lock = dir / L"owner.lock";
        const HANDLE lease = CreateFileW(lock.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                         FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (lease == INVALID_HANDLE_VALUE) continue; // active scan or user-owned directory
        RemoveSessionFiles(dir);
        CloseHandle(lease);
        RemoveEmptyRecoveryDir(dir);
    }
}

// Whether the profiling .bat is in use: the GUI enables its content-hash
// profiler (and writes the hash/emit report) only when BV_MFT_PROFILE is set --
// i.e. when launched through profilo_mft_on.bat. A normal GUI launch keeps the
// profiler off, adding no overhead.
bool ProfileEnvEnabled() {
    WCHAR buf[1024];
    return GetEnvironmentVariableW(L"BV_MFT_PROFILE", buf, 1024) > 0;
}

// Where the GUI hash/emit report is appended: same base as the per-drive MFT
// report, suffixed with ".hash.txt" (e.g. bin\mft_profile.hash.txt). Empty when
// the env var is not set.
std::wstring ProfileHashReportPath() {
    WCHAR buf[1024];
    const DWORD n = GetEnvironmentVariableW(L"BV_MFT_PROFILE", buf, 1024);
    if (n == 0 || n >= 1024) return std::wstring();
    return std::wstring(buf) + L".hash.txt";
}

// Compact hash/emit report with the metrics needed to test the hypothesis: pool
// backpressure/waitAll (already aggregated) and, per side, emit_consumer broken
// into backpressure-wait and non-wait. Appended after each GUI run.
void WriteHashProfileReport(FILE* f, const profiling::HashProfileReport& p) {
    std::fprintf(f, "=== HASH / EMIT PROFILING ===\n");
    std::fprintf(f, "backpressure waits = %llu\n", (unsigned long long)p.backpressureWaits);
    std::fprintf(f, "backpressure wait time = %.3f s\n", p.backpressureWaitSeconds);
    std::fprintf(f, "waitAll count = %llu\n", (unsigned long long)p.waitAllCount);
    std::fprintf(f, "waitAll time = %.3f s\n", p.waitAllSeconds);
    std::fprintf(f, "max outstanding tasks = %llu\n",
                 (unsigned long long)p.maxOutstandingTasks);
    std::fprintf(f, "max queue depth = %llu\n", (unsigned long long)p.maxQueueDepth);
    std::fprintf(f, "pool wall = %.3f s\n", profiling::QpcToSeconds(p.poolWallTicks));
    std::fprintf(f, "worker busy (tot) = %.3f s\n", profiling::QpcToSeconds(p.poolBusyTicks));
    std::fprintf(f, "max active workers = %llu\n", (unsigned long long)p.poolMaxActive);
    std::fprintf(f, "avg active workers = %.3f (derived: busy / wall)\n",
                 p.poolWallTicks > 0 ? static_cast<double>(p.poolBusyTicks) /
                                           static_cast<double>(p.poolWallTicks)
                                     : 0.0);
    std::fprintf(f, "tasks submitted = %llu, completed = %llu\n",
                 (unsigned long long)p.poolSubmitted, (unsigned long long)p.poolCompleted);
    const char* sideName[2] = {"A (source)", "B (dest)"};
    for (int side = 0; side < 2; ++side) {
        const double total = profiling::QpcToSeconds(p.emitTicks[side]);
        const double bpw = profiling::QpcToSeconds(p.emitBackpressureTicks[side]);
        const double non = total > bpw ? total - bpw : 0.0;
        std::fprintf(f, "side %s: emit_consumer = %.3f s | emit_backpressure_wait = %.3f s | "
                        "emit_non_wait = %.3f s\n",
                     sideName[side], total, bpw, non);
    }
    for (int side = 0; side < 2; ++side) {
        const profiling::JobAggregate& j = p.jobs[side];
        std::fprintf(f,
                     "side %s jobs: n=%llu bytes=%llu qw_tot=%.3f qw_max=%.3f exec_tot=%.3f "
                     "exec_max=%.3f read=%.3f sha=%.3f stat=%.3f cache=%.3f "
                     "verdicts(ok=%llu err=%llu canc=%llu)\n",
                     sideName[side], (unsigned long long)j.jobs, (unsigned long long)j.bytes,
                     profiling::QpcToSeconds(j.queueWaitTicks),
                     profiling::QpcToSeconds(j.queueWaitMax),
                     profiling::QpcToSeconds(j.execTicks), profiling::QpcToSeconds(j.execMax),
                     profiling::QpcToSeconds(j.readTicks), profiling::QpcToSeconds(j.hashTicks),
                     profiling::QpcToSeconds(j.statTicks), profiling::QpcToSeconds(j.cacheTicks),
                     (unsigned long long)(j.verdictIdentical + j.verdictMismatch),
                     (unsigned long long)(j.verdictReadError + j.verdictAccessDenied +
                                          j.verdictChanged),
                     (unsigned long long)j.verdictCancelled);
    }
    const char* verdictName[] = {"identical", "mismatch", "changed", "readErr", "denied", "canc"};
    for (int side = 0; side < 2; ++side) {
        const auto& top = p.topJobs[side].top;
        std::fprintf(f, "top jobs side %s (%zu entries):\n", sideName[side], top.size());
        for (const auto& t : top) {
            std::fprintf(f,
                         "  # exec=%.3f qw=%.3f read=%.3f sha=%.3f stat=%.3f cache=%.3f "
                         "size=%llu/%llu %s %ls\n",
                         profiling::QpcToSeconds(t.execTicks),
                         profiling::QpcToSeconds(t.queueWaitTicks),
                         profiling::QpcToSeconds(t.readTicks),
                         profiling::QpcToSeconds(t.hashTicks),
                         profiling::QpcToSeconds(t.statTicks),
                         profiling::QpcToSeconds(t.cacheTicks),
                         (unsigned long long)t.sizeSource, (unsigned long long)t.sizeDest,
                         verdictName[static_cast<int>(t.verdict)], t.path.c_str());
        }
    }
    std::fprintf(f, "---\n");
}

} // namespace

ScanOrchestrator::~ScanOrchestrator() {
    shutdown();
}

void ScanOrchestrator::setProgressCallback(std::function<void()> cb) {
    std::lock_guard<std::mutex> lk(mtx_);
    progressCb_ = std::move(cb);
}

void ScanOrchestrator::setBeforeNotifyHook(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(mtx_);
    beforeNotifyHook_ = std::move(hook);
}

void ScanOrchestrator::setStartLockedHook(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(mtx_);
    startLockedHook_ = std::move(hook);
}

bool ScanOrchestrator::inputsMatchResultsLocked() const {
    if (!resultsReady_ || source_ != resultsSource_) return false;
    if (!lastSnapshotPath_.empty()) return true; // capture uses only A
    return dest_ == resultsDest_ && snapshotFile_ == resultsSnapshot_ &&
           (!useResume_ || resumeFile_ == resultsResume_);
}

void ScanOrchestrator::setSource(std::wstring s) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (busyLocked()) return;
    source_ = std::move(s);
    sourcePrefilled_ = false; // user-typed input owns the field from now on
}

void ScanOrchestrator::setDest(std::wstring s) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (busyLocked()) return;
    dest_ = std::move(s);
    destPrefilled_ = false; // user-typed input owns the field from now on
}

void ScanOrchestrator::setSourceFocus(bool f) {
    std::lock_guard<std::mutex> lk(mtx_);
    sourceFocus_ = f;
}

void ScanOrchestrator::setDestFocus(bool f) {
    std::lock_guard<std::mutex> lk(mtx_);
    destFocus_ = f;
}

void ScanOrchestrator::setBackend(EnumeratorBackend b) {
    std::lock_guard<std::mutex> lk(mtx_);
    backend_ = b;
}

void ScanOrchestrator::setVerifyPercent(int percent) {
    std::lock_guard<std::mutex> lk(mtx_);
    verifyPercent_ = std::max(0, std::min(100, percent));
}

void ScanOrchestrator::setVerifyPattern(PartialPattern p) {
    std::lock_guard<std::mutex> lk(mtx_);
    verifyPattern_ = p;
}

void ScanOrchestrator::useLiveSource() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (busyLocked()) return;
    if (useSnapshot_) {
        useResume_ = false;
        resumeFile_.clear();
        paused_ = false;
    }
    useSnapshot_ = false;
    snapshotFile_.clear();
    statusNote_.clear();
}

void ScanOrchestrator::loadSnapshot(std::wstring file) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (busyLocked()) return;
    snapshotFile_ = std::move(file);
    useSnapshot_ = true;
    useResume_ = false; // mutually exclusive modes
    paused_ = false;
    resumeFile_.clear();
    source_.clear(); // the device is no longer needed
    sourcePrefilled_ = false;
    statusNote_ = L"Sorgente da snapshot. Impostare la destinazione e premere AVVIA.";
}

void ScanOrchestrator::clearSnapshot() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (busyLocked()) return;
    if (useSnapshot_) {
        useResume_ = false;
        resumeFile_.clear();
        paused_ = false;
    }
    useSnapshot_ = false;
    snapshotFile_.clear();
    statusNote_ = L"Modalita online: sorgente da enumerare.";
}

void ScanOrchestrator::setSessionOut(std::wstring base) {
    std::lock_guard<std::mutex> lk(mtx_);
    sessionOut_ = session::StripSessionSuffix(std::move(base));
    statusNote_ = L"Sessione attivata: salvataggio a fine scansione.";
}

void ScanOrchestrator::clearSessionOut() {
    std::lock_guard<std::mutex> lk(mtx_);
    sessionOut_.clear();
    statusNote_.clear();
}

void ScanOrchestrator::loadResumeSession(std::wstring file) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (busyLocked()) return;
    }
    // Header-only peek OUTSIDE the lock: validating a session must never block
    // the UI thread on a full journal replay, and the dialog already gave us a
    // file (not the store base).
    const std::wstring base = session::StripSessionSuffix(std::move(file));
    session::ScanSession sess;
    const session::LoadOutcome outcome = session::PeekSessionHeader(base, sess);
    std::lock_guard<std::mutex> lk(mtx_);
    if (busyLocked()) return;
    if (!outcome.ok) {
        statusNote_ = L"Sessione non valida: " + pathutil::FromUtf8(outcome.detail);
        return;
    }
    // Validate immediately (instead of failing at AVVIA) and pre-fill empty
    // roots from the session: the user no longer retypes what is saved.
    // Explicitly typed roots always win (e.g. resuming onto a moved tree).
    resumeFile_ = base;
    // Provenance-aware prefill: an empty field, or one still holding a
    // previous prefill, follows the newest session; a session without that
    // root clears a prefilled field (the flag stays: the value is still not
    // user-typed, so future sessions refill it and clearResume wipes it).
    // A typed value always wins but gets an explicit warning on mismatch.
    std::wstring warnings;
    if (source_.empty() || sourcePrefilled_) {
        if (!sess.sourceA.empty()) {
            source_ = sess.sourceA;
            sourcePrefilled_ = true;
        } else {
            source_.clear();
        }
    } else if (!sess.sourceA.empty() && source_ != sess.sourceA) {
        warnings += L" Avviso: la sorgente digitata (" + source_ +
                    L") differisce da quella della sessione (" + sess.sourceA +
                    L"); verra usata quella digitata.";
    }
    if (dest_.empty() || destPrefilled_) {
        if (!sess.sourceB.empty()) {
            dest_ = sess.sourceB;
            destPrefilled_ = true;
        } else {
            dest_.clear();
        }
    } else if (!sess.sourceB.empty() && dest_ != sess.sourceB) {
        warnings += L" Avviso: la destinazione digitata (" + dest_ +
                    L") differisce da quella della sessione (" + sess.sourceB +
                    L"); verra usata quella digitata.";
    }
    useResume_ = true;
    paused_ = false;
    useSnapshot_ = !sess.sourceSnapshot.empty();
    snapshotFile_ = sess.sourceSnapshot;
    verifyPercent_ = sess.settings.mode == ScanMode::Size ? 0
                                                         : sess.settings.verify.percentRequested;
    verifyPattern_ = sess.settings.verify.pattern;
    if (sess.settings.backend == "win32") backend_ = EnumeratorBackend::Win32;
    else if (sess.settings.backend == "mft") backend_ = EnumeratorBackend::Mft;
    else if (sess.settings.backend == "auto") backend_ = EnumeratorBackend::Auto;
    statusNote_ = L"Ripresa attivata: le righe invariate saranno riusate." + warnings;
}

void ScanOrchestrator::clearResume() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (busyLocked()) return;
    useResume_ = false;
    paused_ = false;
    resumeFile_.clear();
    // Wipe fields that were never typed by the user, so no stale prefill
    // survives disarming.
    if (sourcePrefilled_) {
        source_.clear();
        sourcePrefilled_ = false;
    }
    if (destPrefilled_) {
        dest_.clear();
        destPrefilled_ = false;
    }
    statusNote_.clear();
}

void ScanOrchestrator::setCheckpointRows(uint64_t n) {
    std::lock_guard<std::mutex> lk(mtx_);
    checkpointRows_ = n;
}

void ScanOrchestrator::setCheckpointSecs(uint64_t n) {
    std::lock_guard<std::mutex> lk(mtx_);
    checkpointSecs_ = n;
}

bool ScanOrchestrator::requestSingleVerify(const SingleVerifyParams& params) {
    return requestVerifySelection(params, {params.relativePath});
}

void ScanOrchestrator::setBeforePeriodicCheckpointHook(
    std::function<void(const std::wstring&, bool)> hook) {
    std::lock_guard<std::mutex> lk(mtx_);
    beforePeriodicCheckpointHook_ = std::move(hook);
}

bool ScanOrchestrator::requestVerifySelection(const SingleVerifyParams& params,
                                              std::vector<std::wstring> relativePaths) {
    if (relativePaths.empty()) return false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (running_ || verifyRunning_ || syncRunning_) return false;
    }
    // Never join while holding mtx_ (same deadlock rationale as the scan
    // starts below): the verify worker's final update takes the lock.
    if (verifyThread_.joinable()) verifyThread_.join();

    // Freeze everything here, on the calling (GUI) thread: Random resolved
    // once, percent mapped exactly like startLiveScan (0 = Size). The worker
    // below is then fully deterministic given this request.
    SingleVerifyRequest req;
    req.sourceRoot = params.sourceRoot;
    req.destRoot = params.destRoot;
    const int percent = std::max(0, std::min(100, params.percent));
    if (percent <= 0) {
        req.mode = ScanMode::Size;
        req.verify = ContentVerifyLevel{};
    } else {
        req.mode = ScanMode::Content;
        req.verify.percent = percent;
        req.verify.pattern = params.pattern == PartialPattern::Random
                                 ? ResolveRandomOnce()
                                 : params.pattern;
    }
    req.cache = nullptr; // GUI scans never configure a cache file
    req.cancel = &verifyCancel_;

    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (running_ || verifyRunning_ || syncRunning_) return false; // defensive re-check
        if (resultsReady_ && (!inputsMatchResultsLocked() || lastUsedSnapshot_ ||
            !lastSnapshotPath_.empty() || params.sourceRoot != resultsSource_ ||
            params.destRoot != resultsDest_)) return false;
        verifyCancel_.store(false);
        verifyPath_ = relativePaths.front();
        const size_t total = relativePaths.size();
        try {
            verifyThread_ = std::thread(&ScanOrchestrator::verifyThread, this,
                                        std::move(req), std::move(relativePaths));
        } catch (const std::system_error&) {
            return false;
        }
        verifyRunning_ = true;
        verifyReady_ = false;
        pendingVerify_ = {};
        verifyDone_ = 0;
        verifyTotal_ = total;
    }
    notify();
    return true;
}

bool ScanOrchestrator::takeSingleVerifyResult(SingleVerifyOutcome& out) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!verifyReady_ || pendingVerify_.total != 1) return false;
    out = {};
    out.relativePath = verifyPath_;
    out.cancelled = pendingVerify_.cancelled || pendingVerify_.failed;
    if (!pendingVerify_.rows.empty()) out.result = std::move(pendingVerify_.rows.front());
    pendingVerify_ = {};
    verifyReady_ = false;
    return true;
}

bool ScanOrchestrator::takeVerifyReport(VerifyReport& out) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!verifyReady_) return false;
    out = std::move(pendingVerify_);
    pendingVerify_ = {};
    verifyReady_ = false;
    return true;
}

void ScanOrchestrator::verifyThread(SingleVerifyRequest req,
                                    std::vector<std::wstring> paths) {
    KeepAwake awake;
    VerifyReport report;
    report.total = paths.size();
    try {
        report.rows.reserve(paths.size());
        for (std::wstring& path : paths) {
            if (verifyCancel_.load()) break;
            req.relativePath = std::move(path);
            {
                std::lock_guard<std::mutex> lk(mtx_);
                verifyDone_ = report.rows.size();
                verifyPath_ = req.relativePath;
            }
            notify();
            SingleVerifyOutcome outcome;
            try {
                outcome = VerifySingleFile(req);
            } catch (const std::exception& e) {
                outcome.result = MakeInternalVerifyError(req, e.what());
            } catch (...) {
                outcome.result = MakeInternalVerifyError(req, nullptr);
            }
            if (outcome.cancelled) break;
            report.rows.push_back(std::move(outcome.result));
        }
    } catch (...) {
        report.failed = true;
    }
    report.cancelled = report.rows.size() < report.total && verifyCancel_.load();
    {
        std::lock_guard<std::mutex> lk(mtx_);
        verifyDone_ = report.rows.size();
        pendingVerify_ = std::move(report);
        verifyReady_ = true;
        verifyRunning_ = false;
    }
    notify();
}

bool ScanOrchestrator::requestSync(const sync::SyncPlan& plan) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (running_ || verifyRunning_ || syncRunning_) return false;
    }
    // Never join while holding mtx_: the sync worker's final update takes
    // the lock (same rationale as the verify worker above).
    if (syncThread_.joinable()) syncThread_.join();
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (running_ || verifyRunning_ || syncRunning_) return false; // defensive
        if (!resultsSource_.empty() || !resultsDest_.empty()) {
            if (!inputsMatchResultsLocked() || !sourceOk_ || !destinationOk_ || lastUsedSnapshot_ ||
                !lastSnapshotPath_.empty() ||
                !results_.enumerationComplete || cancel_.load() ||
                plan.sourceRoot != (plan.sourceIsA ? resultsSource_ : resultsDest_) ||
                plan.destRoot != (plan.sourceIsA ? resultsDest_ : resultsSource_))
                return false;
        }
        syncCancel_.store(false);
        syncRunning_ = true;
        syncReady_ = false;
        pendingSync_ = sync::SyncReport{};
        syncDone_ = 0;
        syncTotal_ = plan.actions.size();
        syncCurrent_.clear();
        try {
            syncThread_ = std::thread(&ScanOrchestrator::syncThread, this, plan);
        } catch (const std::exception&) {
            syncRunning_ = false;
            statusNote_ = L"Impossibile avviare il thread di sincronizzazione.";
            return false;
        }
    }
    notify();
    return true;
}

bool ScanOrchestrator::takeSyncReport(sync::SyncReport& out) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!syncReady_) return false;
    out = std::move(pendingSync_);
    pendingSync_ = sync::SyncReport{};
    syncReady_ = false;
    return true;
}

void ScanOrchestrator::syncThread(sync::SyncPlan plan) {
    KeepAwake awake;
    // Same no-terminate discipline as verifyThread: on throw, publish a
    // coherent report instead of crossing the thread boundary.
    sync::SyncReport report;
    try {
        report = sync::ExecutePlan(
            plan, &syncCancel_,
            [this](size_t done, size_t total, const std::wstring& current) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    syncDone_ = done;
                    syncTotal_ = total;
                    syncCurrent_ = current;
                }
                // Lock released before notify(): notify() takes mtx_ briefly
                // to copy the GUI callback, so calling it under the lock
                // would deadlock. The callback only requests a repaint.
                notify();
            });
    } catch (const std::exception& e) {
        sync::SyncActionResult r;
        r.message = L"errore interno della sincronizzazione: " +
                    pathutil::FromUtf8(e.what());
        report.items.push_back(std::move(r));
        ++report.failedCount;
    } catch (...) {
        sync::SyncActionResult r;
        r.message = L"errore interno della sincronizzazione.";
        report.items.push_back(std::move(r));
        ++report.failedCount;
    }
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (syncCancel_.load()) report.cancelled = true;
        pendingSync_ = std::move(report);
        syncReady_ = true;
        syncRunning_ = false;
    }
    notify();
}

bool ScanOrchestrator::startLiveScan() {
    return startLiveScan(Recovery{});
}

bool ScanOrchestrator::startLiveScan(const Recovery& recovery, std::wstring* rootError) {
    if (rootError) rootError->clear();
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (running_ || verifyRunning_ || syncRunning_) return false;
        if (useSnapshot_) {
            if (snapshotFile_.empty() || dest_.empty()) return false;
        } else if (source_.empty() || dest_.empty()) {
            return false;
        }
        if (startLockedHook_) startLockedHook_();
    }

    // Never join while holding mtx_, exactly like shutdown(): the worker's
    // final update sets running_ = false and then notify() re-takes mtx_ to
    // publish, so joining under the lock would deadlock against that notify().
    // The start entry points are UI-thread-only (see the class comment), so a
    // concurrent start cannot slip in and make running_ true while we join; the
    // running_ re-check below is a defensive net only.
    if (worker_.joinable()) worker_.join();

    std::lock_guard<std::mutex> lk(mtx_);
    if (running_ || verifyRunning_ || syncRunning_) return false;

    // Freeze absolute paths before a file dialog can change the working
    // directory. Do not resolve junctions: sync must still reject those roots.
    const auto absDest = pathutil::AbsolutePath(dest_);
    const auto absSource = pathutil::AbsolutePath(source_);
    if (absDest.empty() || (!useSnapshot_ && absSource.empty())) {
        statusNote_ = L"Percorso di scansione non valido.";
        return false;
    }
    dest_ = absDest;
    if (!useSnapshot_) {
        source_ = absSource;
        const auto why = pathutil::LiveRootError(source_, dest_);
        if (!why.empty()) {
            statusNote_ = why;
            if (rootError) *rootError = why;
            return false;
        }
    }
    const bool managed = !recovery.workingFolder.empty();
    const bool temporary = managed &&
        (!recovery.automatic || (checkpointRows_ == 0 && checkpointSecs_ == 0));
    std::wstring journalBase, finalAutomaticBase;
    std::shared_ptr<void> recoveryLease, resumeLease;
    if (managed) {
        const auto& rootA = useSnapshot_ ? std::wstring{} : source_;
        const auto overlaps = [&](const std::wstring& folder) {
            return AtOrBelow(folder, rootA) || AtOrBelow(folder, dest_);
        };
        const std::wstring resume = recovery.resumeLoaded && useResume_ ? resumeFile_ : L"";
        if (!resume.empty() && overlaps(resume)) {
            statusNote_ = L"Spostare la sessione (.bvss e .bvj) fuori dalle cartelle confrontate.";
            return false;
        }
        if (!resume.empty()) {
            const auto directory = fs::path(resume).parent_path();
            const auto lock = directory / L"owner.lock";
            std::error_code markerError;
            if (directory.filename().wstring().rfind(L"CheckSyncFiles-scan-", 0) == 0 &&
                fs::exists(lock, markerError)) {
                const HANDLE handle = CreateFileW(lock.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                                  nullptr, OPEN_EXISTING, 0, nullptr);
                if (handle == INVALID_HANDLE_VALUE) {
                    statusNote_ = L"Il checkpoint automatico è in uso da un'altra scansione.";
                    return false;
                }
                resumeLease = std::shared_ptr<void>(handle, [](void* h) { CloseHandle(h); });
            }
        }
        const auto& folder = recovery.automatic || overlaps(recovery.workingFolder)
            ? recovery.folder : recovery.workingFolder;
        if (overlaps(folder)) {
            statusNote_ = L"Scegliere una cartella per i checkpoint esterna alla sorgente "
                          L"e alla destinazione.";
            return false;
        }
        std::error_code ec;
        fs::create_directories(fs::path(folder), ec);
        if (ec) {
            statusNote_ = L"Cartella dei checkpoint non disponibile: " + folder;
            return false;
        }
        const auto dir = fs::path(folder) / (L"CheckSyncFiles-scan-" +
            pathutil::MakeSessionBaseNameNow(source_) + L"_" +
            pathutil::FromUtf8(session::GenerateSessionId()));
        if (!fs::create_directory(dir, ec)) {
            statusNote_ = L"Impossibile scrivere nella cartella dei checkpoint: " + folder;
            return false;
        }
        const HANDLE lease = CreateFileW((dir / L"owner.lock").c_str(), GENERIC_WRITE, 0,
                                         nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (lease == INVALID_HANDLE_VALUE) {
            RemoveDirectoryW(dir.c_str());
            statusNote_ = L"Impossibile inizializzare la cartella dei checkpoint: " + folder;
            return false;
        }
        recoveryLease = std::shared_ptr<void>(lease, [](void* handle) { CloseHandle(handle); });
        CleanRecoveryFolder(folder, resume);
        if (folder != recovery.workingFolder)
            CleanRecoveryFolder(recovery.workingFolder, resume);
        if (folder != recovery.folder)
            CleanRecoveryFolder(recovery.folder, resume);
        journalBase = (dir / (temporary ? L"working" : L"checkpoint")).wstring();
        if (temporary && recovery.automatic)
            finalAutomaticBase = (dir / L"checkpoint").wstring();
    }

    cancel_.store(false);
    resetForRunLocked();
    activeRecoveryBase_ = journalBase;
    activeScanSource_ = useSnapshot_ ? L"" : source_;
    activeScanDest_ = dest_;
    if (!recovery.resumeLoaded) {
        useResume_ = false;
        resumeFile_.clear();
    }

    ScanOptions options;
    options.source = source_;
    options.destination = dest_;
    // Percent 0 in Content mode means "size comparison": 0% of the content
    // is exactly what Size mode checks, so map it there (the row label says
    // "Solo dimensione"). The verify level itself stays 1..100 downstream.
    if (mode_ == ScanMode::Content && verifyPercent_ <= 0) {
        options.mode = ScanMode::Size;
    } else {
        options.mode = mode_;
    }
    options.caseSensitive = caseSensitive_;
    options.hashThreads = threadToCount();
    options.backend = backend_;
    options.verifyLevel.percent = std::max(1, verifyPercent_);
    options.verifyLevel.pattern = verifyPattern_;
    // Phase 3: session capture (periodic checkpoints while armed) and resume.
    options.sessionOut = managed ? std::move(journalBase) : sessionOut_;
    if (useResume_) options.resumeFrom = resumeFile_;
    if (!options.sessionOut.empty()) {
        options.checkpointRows = temporary ? 1000 : checkpointRows_;
        options.checkpointSecs = temporary ? 120 : checkpointSecs_;
        options.saveEmptyInterruptedSession = managed;
        if (managed) {
            options.skipInterruptedSave = &skipInterruptedSave_;
            options.beforePeriodicCheckpoint = beforePeriodicCheckpointHook_;
            const auto context = session::ContextPath(options.sessionOut);
            options.onCheckpointError = [this, context](const std::wstring& error,
                                                         bool duringScan) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    checkpointWarning_ = (duringScan ? L"Scansione interrotta: checkpoint non scritto. "
                                                     : L"Salvataggio finale non riuscito. ") +
                                         context + L": " + error;
                    statusNote_ = checkpointWarning_;
                }
                notify();
            };
        }
    }
    options.cancel = &cancel_;
    options.onProgress = [this](const ScanProgress& p) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            storeProgressLocked(p);
        }
        notify();
    };
    if (useSnapshot_) {
        // Offline comparison: the source index is loaded from the snapshot, the
        // source device is not touched (options.source stays empty).
        options.compareFrom = snapshotFile_;
        progress_.phase = ScanPhase::CompareDestination; // no source pass
    }
    // Content-hash profiler (GUI): on only when launched through the profiling
    // .bat (BV_MFT_PROFILE set); recreated per run so counters start from zero.
    profileEnabled_ = ProfileEnvEnabled();
    if (profileEnabled_) {
        hashProfiler_ = std::make_unique<profiling::HashProfiler>();
        hashProfiler_->setEnabled(true);
        options.hashProfiler = hashProfiler_.get();
    } else {
        options.hashProfiler = nullptr;
    }
    try {
        worker_ = std::thread(&ScanOrchestrator::workerThread, this, std::move(options),
                              temporary, std::move(finalAutomaticBase), std::move(recoveryLease),
                              std::move(resumeLease));
    } catch (const std::exception&) {
        running_ = false;
        activeRecoveryBase_.clear();
        statusNote_ = L"Impossibile avviare il thread di scansione.";
        return false;
    }
    return true;
}

bool ScanOrchestrator::startSnapshotScan(const std::wstring& outFile) {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (running_ || verifyRunning_ || syncRunning_) return false;
        if (source_.empty() || outFile.empty()) {
            statusNote_ = L"Specificare la sorgente prima di creare uno snapshot.";
            return false;
        }
        if (startLockedHook_) startLockedHook_();
    }

    // Join OUTSIDE the lock for the same reason as startLiveScan(): the worker
    // still needs mtx_ in its final notify() before it can exit.
    if (worker_.joinable()) worker_.join();

    std::lock_guard<std::mutex> lk(mtx_);
    if (running_ || verifyRunning_ || syncRunning_) return false; // defensive re-check

    ScanOptions options;
    options.source = pathutil::AbsolutePath(source_);
    options.destination.clear();
    options.mode = mode_;
    options.caseSensitive = caseSensitive_;
    options.hashThreads = threadToCount();
    options.backend = backend_;
    options.snapshotOut = outFile;
    if (options.source.empty()) {
        statusNote_ = L"Percorso sorgente non valido.";
        return false;
    }
    if (auto why = ScanOutputError(options); !why.empty()) {
        statusNote_ = std::move(why);
        return false;
    }
    source_ = options.source;
    cancel_.store(false);
    resetForRunLocked();
    lastSnapshotPath_ = outFile;
    options.cancel = &cancel_;
    options.onProgress = [this](const ScanProgress& p) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            storeProgressLocked(p);
        }
        notify();
    };
    profileEnabled_ = ProfileEnvEnabled();
    if (profileEnabled_) {
        hashProfiler_ = std::make_unique<profiling::HashProfiler>();
        hashProfiler_->setEnabled(true);
        options.hashProfiler = hashProfiler_.get();
    } else {
        options.hashProfiler = nullptr;
    }
    try {
        worker_ = std::thread(&ScanOrchestrator::workerThread, this, std::move(options),
                              false, std::wstring{}, std::shared_ptr<void>{}, std::shared_ptr<void>{});
    } catch (const std::exception&) {
        running_ = false;
        statusNote_ = L"Impossibile avviare il thread dello snapshot.";
        return false;
    }
    return true;
}

bool ScanOrchestrator::requestPause(std::wstring file) {
    const auto base = session::StripSessionSuffix(std::move(file));
    if (base.empty()) return false;
    const auto parent = fs::path(base).parent_path();
    if (parent.filename().wstring().rfind(L"CheckSyncFiles-scan-", 0) == 0) {
        std::lock_guard<std::mutex> lk(mtx_);
        statusNote_ = L"Scegliere una destinazione fuori dalla cartella temporanea della scansione.";
        return false;
    }
    std::error_code ec;
    for (const auto& path : {session::ContextPath(base), session::JournalPath(base),
                             session::PrevPath(base)}) {
        if (fs::exists(fs::path(path), ec) || ec) {
            std::lock_guard<std::mutex> lk(mtx_);
            statusNote_ = L"Scegliere un nome nuovo: il file di sessione esiste già o non è accessibile.";
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!running_ || activeRecoveryBase_.empty() || cancel_.load()) return false;
        if (AtOrBelow(base, activeScanSource_) || AtOrBelow(base, activeScanDest_)) {
            statusNote_ = L"Scegliere un file di sessione fuori dalle cartelle confrontate.";
            return false;
        }
        pauseDestination_ = base;
        cancel_.store(true);
    }
    notify();
    return true;
}

void ScanOrchestrator::stopWithoutSaving() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!running_ || activeRecoveryBase_.empty() || cancel_.load()) return;
    skipInterruptedSave_.store(true);
    cancel_.store(true);
}

void ScanOrchestrator::stop() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (!running_ && (verifyRunning_ || verifyReady_)) {
        verifyCancel_.store(true);
    } else if (!running_ && (syncRunning_ || syncReady_)) {
        syncCancel_.store(true);
    } else {
        if (!pauseDestination_.empty()) return;
        cancel_.store(true);
    }
}

bool ScanOrchestrator::exportCsv(const std::wstring& path, const ResultSet* displayed) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (running_ || verifyRunning_ || syncRunning_ || !resultsReady_) {
        statusNote_ = L"Eseguire prima una scansione.";
        return false;
    }
    ScanOptions output;
    output.source = resultsSource_;
    output.destination = resultsDest_;
    output.compareFrom = resultsSnapshot_;
    output.snapshotOut = lastSnapshotWritten_ ? lastSnapshotPath_ : L"";
    output.resumeFrom = resultsResume_;
    output.sessionOut = lastSessionPath_;
    output.exportPath = path;
    std::wstring err = ScanOutputError(output);
    if (err.empty() && exporting::WriteCsv(path, displayed ? *displayed : results_, err)) {
        statusNote_ = L"Esportazione salvata: " + path;
        return true;
    }
    statusNote_ = L"Esportazione fallita: " + err;
    return false;
}

void ScanOrchestrator::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        cancel_.store(true);
        verifyCancel_.store(true);
        syncCancel_.store(true);
    }
    // Never join while holding mtx_: the workers' final updates take the lock.
    if (worker_.joinable()) worker_.join();
    if (verifyThread_.joinable()) verifyThread_.join();
    if (syncThread_.joinable()) syncThread_.join();
}

ScanOrchestrator::UiSnapshot ScanOrchestrator::snapshot() const {
    std::lock_guard<std::mutex> lk(mtx_);
    UiSnapshot s;
    s.source = source_;
    s.dest = dest_;
    s.sourceFocus = sourceFocus_;
    s.destFocus = destFocus_;
    s.backend = backend_;
    s.verifyPercent = verifyPercent_;
    s.verifyPattern = verifyPattern_;
    s.verify = verify_;
    s.useSnapshot = useSnapshot_;
    s.snapshotFile = snapshotFile_;
    s.sessionOut = sessionOut_;
    s.useResume = useResume_;
    s.resumeFile = resumeFile_;
    s.lastUsedSession = lastUsedSession_;
    s.lastSessionSaved = lastSessionSaved_;
    s.lastSessionReused = lastSessionReused_;
    s.lastSessionStale = lastSessionStale_;
    s.lastSessionTotalMillis = lastSessionTotalMillis_;
    s.checkpointRows = checkpointRows_;
    s.checkpointSecs = checkpointSecs_;
    s.canPause = running_ && !activeRecoveryBase_.empty() && !cancel_.load();
    s.pauseSaving = running_ && !pauseDestination_.empty();
    s.paused = paused_;
    s.activeRecoveryBase = activeRecoveryBase_;
    s.checkpointWarning = checkpointWarning_;
    s.checkpointAborted = checkpointAborted_;
    s.running = running_;
    s.resultsReady = resultsReady_;
    s.inputsMatchResults = inputsMatchResultsLocked();
    s.snapshotCapture = !lastSnapshotPath_.empty();
    s.snapshotWritten = lastSnapshotWritten_;
    s.resultsSource = resultsSource_;
    s.resultsDest = resultsDest_;
    s.cancelled = cancel_.load();
    s.verifyRunning = verifyRunning_;
    s.verifyPath = verifyPath_;
    s.verifyDone = verifyDone_;
    s.verifyTotal = verifyTotal_;
    s.syncRunning = syncRunning_;
    s.syncDone = syncDone_;
    s.syncTotal = syncTotal_;
    s.syncCurrent = syncCurrent_;
    s.sourceOk = sourceOk_;
    s.destinationOk = destinationOk_;
    s.progress = progress_;
    s.threadCountUsed = threadCountUsed_;
    s.lastSecondsTotal = lastSecondsTotal_;
    s.hashingErrors = hashingErrors_;
    s.hashCacheHits = hashCacheHits_;
    s.lastUsedSnapshot = lastUsedSnapshot_;
    s.statusNote = statusNote_;
    return s;
}

ResultSet ScanOrchestrator::takeResults() {
    std::lock_guard<std::mutex> lk(mtx_);
    return std::move(results_);
}

ResultSet ScanOrchestrator::results() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return results_;
}

void ScanOrchestrator::storeProgressLocked(const ScanProgress& p) {
    if (p.matchHighWater == 0) {
        ScanProgress q = p;
        q.matchPendingA = progress_.matchPendingA;
        q.matchPendingB = progress_.matchPendingB;
        q.matchPeakA = progress_.matchPeakA;
        q.matchPeakB = progress_.matchPeakB;
        q.matchPeakTotal = progress_.matchPeakTotal;
        q.matchHighWater = progress_.matchHighWater;
        q.throttleParked = progress_.throttleParked;
        q.throttleEngagements = progress_.throttleEngagements;
        q.throttleWaitTicks = progress_.throttleWaitTicks;
        q.throttleMaxWaitTicks = progress_.throttleMaxWaitTicks;
        progress_ = q;
    } else {
        progress_ = p;
    }
}

profiling::DirTimingReport ScanOrchestrator::dirTiming() const {
    std::lock_guard<std::mutex> lk(mtx_);
    return dirTiming_;
}

unsigned int ScanOrchestrator::threadToCount() const {
    static constexpr unsigned int kChoices[] = {0u, 1u, 2u, 4u, 8u, 16u};
    return (threadSel_ >= 0 && threadSel_ < 6) ? kChoices[threadSel_] : 0u;
}

void ScanOrchestrator::resetForRunLocked() {
    resultsReady_ = false;
    results_ = {};
    progress_ = {};
    running_ = true;
    threadCountUsed_ = 0;
    lastSecondsTotal_ = 0.0;
    lastSnapshotWritten_ = false;
    lastUsedSnapshot_ = false;
    lastDegraded_ = false;
    sourceOk_ = true;
    destinationOk_ = true;
    notes_.clear();
    hashingErrors_ = 0;
    hashCacheHits_ = 0;
    dirTiming_ = {};
    verify_ = {};
    // Outcomes from the previous comparison must not update the new results.
    verifyReady_ = false;
    pendingVerify_ = {};
    syncReady_ = false;
    pendingSync_ = {};
    verifyPath_.clear();
    resultsSource_.clear();
    resultsDest_.clear();
    statusNote_.clear();
    lastSnapshotPath_.clear();
    activeRecoveryBase_.clear();
    pauseDestination_.clear();
    paused_ = false;
    skipInterruptedSave_.store(false);
    checkpointWarning_.clear();
    checkpointAborted_ = false;
}

void ScanOrchestrator::workerThread(ScanOptions options, bool temporaryJournal,
                                    std::wstring finalAutomaticBase,
                                    std::shared_ptr<void> recoveryLease,
                                    std::shared_ptr<void> resumeLease) {
    KeepAwake awake;
    ScanController controller(options.caseSensitive);
    ScanReport report;
    try {
        report = controller.run(options);
    } catch (...) {
        report.sourceOk = false;
        report.results.markIncomplete();
        report.notes.push_back(L"Scansione interrotta per un errore interno.");
    }
    std::wstring pauseDestination;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        activeRecoveryBase_.clear(); // too late for a new pause request
        pauseDestination = pauseDestination_;
    }
    if (options.saveEmptyInterruptedSession && cancel_.load()) {
        report.results.markIncomplete();
    }
    std::wstring saveNote;
    std::wstring resumeBase;
    const auto& target = !pauseDestination.empty() ? pauseDestination : finalAutomaticBase;
    const bool publish = !target.empty() && (!pauseDestination.empty() || !cancel_.load());
    bool keepWorkingFiles = false;
    if (report.checkpointAborted) {
        for (const auto& candidate : {options.sessionOut, options.resumeFrom}) {
            if (candidate.empty()) continue;
            session::ScanSession header;
            std::error_code ec;
            if (session::PeekSessionHeader(candidate, header).ok &&
                fs::is_regular_file(session::JournalPath(candidate), ec)) {
                resumeBase = candidate;
                keepWorkingFiles = candidate == options.sessionOut;
                break;
            }
        }
        saveNote = resumeBase.empty()
            ? L"Nessun checkpoint valido disponibile per la ripresa."
            : L"Premi RIPRENDI per usare l'ultimo checkpoint valido: " +
              session::ContextPath(resumeBase);
    } else if (publish) {
        std::wstring error;
        // Before the resume plan is ready, no new verdict has been produced.
        // The original journal is the complete usable checkpoint in that case.
        const bool earlyResumePause = !pauseDestination.empty() &&
                                      !options.resumeFrom.empty() && !report.usedSession;
        const auto& from = earlyResumePause ? options.resumeFrom : options.sessionOut;
        if ((earlyResumePause || report.sessionSaved) && session::CopySession(from, target, error)) {
            report.sessionSaved = true;
            report.sessionPath = target;
            if (!pauseDestination.empty()) {
                resumeBase = target;
                saveNote = L"Progressi salvati: puoi spegnere. " + session::ContextPath(target);
            }
        } else {
            saveNote = L"Salvataggio nella destinazione richiesta non riuscito.";
            if (!error.empty()) saveNote += L" " + error;
            session::ScanSession fallback;
            if (session::PeekSessionHeader(from, fallback).ok) {
                keepWorkingFiles = from == options.sessionOut;
                resumeBase = from;
            } else if (!options.resumeFrom.empty() &&
                       session::PeekSessionHeader(options.resumeFrom, fallback).ok) {
                resumeBase = options.resumeFrom;
            }
            if (!resumeBase.empty()) {
                saveNote += L" Checkpoint disponibile in: " + session::ContextPath(resumeBase);
            }
        }
    }
    if (temporaryJournal && !keepWorkingFiles && checkpointWarning_.empty()) {
        for (const auto& path : {session::ContextPath(options.sessionOut),
                                 session::JournalPath(options.sessionOut),
                                 session::PrevPath(options.sessionOut)}) {
            DeleteFileW(path.c_str());
        }
        if (report.sessionPath == options.sessionOut) {
            report.sessionSaved = false;
            report.sessionPath.clear();
        }
    }
    if (recoveryLease) {
        recoveryLease.reset();
        RemoveEmptyRecoveryDir(fs::path(options.sessionOut).parent_path());
    }
    resumeLease.reset();

    // GUI profiling report (only when the profiling .bat launched us): append
    // the hash/emit breakdown to <BV_MFT_PROFILE>.hash.txt alongside the
    // per-drive MFT report written by the enumerator.
    if (profileEnabled_) {
        if (const std::wstring path = ProfileHashReportPath(); !path.empty()) {
            if (FILE* f = _wfopen(path.c_str(), L"a")) {
                WriteHashProfileReport(f, report.hashProfile);
                std::fclose(f);
            }
        }
    }

    {
        std::lock_guard<std::mutex> lk(mtx_);
        results_ = std::move(report.results);
        resultsSource_ = options.source;
        resultsDest_ = options.destination;
        resultsResume_ = options.resumeFrom;
        resultsSnapshot_ = options.compareFrom;
        resultsReady_ = true;
        running_ = false;
        checkpointAborted_ = report.checkpointAborted;
        pauseDestination_.clear();
        threadCountUsed_ = report.hashThreadsUsed;
        lastSecondsTotal_ = report.secondsTotal;
        hashingErrors_ = report.hashingErrors;
        hashCacheHits_ = report.hashCacheHits;
        dirTiming_ = report.dirTiming;
        verify_ = report.verify;
        progress_.phase = ScanPhase::Done;
        progress_.files = results_.stats.sourceFiles;
        progress_.dirs = results_.stats.sourceDirs;
        lastSnapshotWritten_ = report.snapshotWritten;
        lastUsedSnapshot_ = report.usedSnapshot;
        lastUsedSession_ = report.usedSession;
        lastSessionSaved_ = report.sessionSaved;
        lastSessionPath_ = report.sessionPath;
        lastSessionReused_ = report.sessionReused;
        lastSessionStale_ = report.sessionStale;
        lastSessionTotalMillis_ = report.sessionTotalMillis;
        lastSessionJournalTruncated_ = report.sessionJournalTruncated;
        lastSessionRecovered_ = report.sessionRecovered;
        lastSessionFellBackToPrev_ = report.sessionFellBackToPrev;
        lastDegraded_ = report.contentDegradedToSize;
        sourceOk_ = report.sourceOk;
        destinationOk_ = report.destinationOk;
        notes_ = report.notes;
        if (lastSnapshotWritten_ && !lastSnapshotPath_.empty()) {
            statusNote_ = L"Snapshot salvato: " + lastSnapshotPath_;
        } else if (!lastSnapshotPath_.empty() && !cancel_.load()) {
            statusNote_ = notes_.empty() ? L"Snapshot non salvato: " + lastSnapshotPath_
                                         : notes_.front();
        } else if (lastDegraded_) {
            statusNote_ = L"Snapshot senza contenuti: confronto degradato alla dimensione.";
        } else if (lastUsedSnapshot_) {
            statusNote_ = L"Sorgente caricata da snapshot (" +
                          std::to_wstring(results_.stats.sourceFiles) + L" voci).";
        } else if (lastSessionSaved_ && lastUsedSession_) {
            statusNote_ = L"Sessione ripresa (" + std::to_wstring(lastSessionReused_) +
                          L" riusate, " + std::to_wstring(lastSessionStale_) +
                          L" riverificate) e salvata: " + lastSessionPath_;
        } else if (lastSessionSaved_) {
            statusNote_ = L"Sessione salvata: " + lastSessionPath_;
        } else if (lastUsedSession_) {
            statusNote_ = L"Sessione ripresa (" + std::to_wstring(lastSessionReused_) +
                          L" riusate, " + std::to_wstring(lastSessionStale_) + L" riverificate).";
        } else if (!cancel_.load() && (!report.sourceOk || !report.destinationOk)) {
            // A side could not be scanned completely: surface the reason (the
            // comparer's notes, e.g. "albero incompleto") instead of an empty
            // status, so the user is never left believing the run completed.
            std::wstring reason;
            for (const std::wstring& n : notes_) {
                if (!reason.empty()) reason += L"  ";
                reason += n;
            }
            statusNote_ = reason.empty()
                              ? L"Una o entrambe le radici non sono state scandite completamente."
                              : reason;
        } else {
            statusNote_.clear();
        }
        if (report.listingGaps) {
            if (!statusNote_.empty()) statusNote_ += L" ";
            statusNote_ += std::to_wstring(report.listingGaps) + L" cartelle non leggibili: " +
                           std::to_wstring(results_.stats.suppressedUnderGaps) +
                           L" voci Missing/Extra escluse, sincronizzazione bloccata.";
        }
        // Journal health warnings ride along any resumed run (a damaged tail
        // or a .prev fallback never stops the resume: unseen paths are
        // re-verified, but the user must know about it).
        if (lastUsedSession_) {
            if (lastSessionJournalTruncated_)
                statusNote_ += L" ATTENZIONE: journal di sessione danneggiato in coda: " +
                               std::to_wstring(lastSessionRecovered_) +
                               L" righe recuperate, il resto riverificato.";
            if (lastSessionFellBackToPrev_)
                statusNote_ += L" ATTENZIONE: contesto sessione principale inutilizzabile:"
                               L" usato il backup precedente.";
        }
        if (!resumeBase.empty()) {
            resumeFile_ = std::move(resumeBase);
            useResume_ = true;
            paused_ = !report.checkpointAborted && cancel_.load();
            useSnapshot_ = !options.compareFrom.empty();
            snapshotFile_ = options.compareFrom;
            // Paths restored from the run are session-owned only if they
            // replace the current input. Preserve the provenance of paths
            // that the user had already supplied for this run.
            if (source_ != options.source) {
                source_ = options.source;
                sourcePrefilled_ = true;
            }
            if (dest_ != options.destination) {
                dest_ = options.destination;
                destPrefilled_ = true;
            }
            backend_ = options.backend;
            verifyPercent_ = report.modeUsed == ScanMode::Size ? 0 : report.verify.percentRequested;
            verifyPattern_ = report.verify.pattern;
        } else if (report.checkpointAborted ||
                   (options.saveEmptyInterruptedSession && !options.resumeFrom.empty() &&
                    report.sourceOk && report.destinationOk && !cancel_.load())) {
            useResume_ = false;
            resumeFile_.clear();
        }
        if (report.checkpointAborted) {
            statusNote_ = checkpointWarning_ + L" " + saveNote;
        } else if (!saveNote.empty()) {
            statusNote_ = std::move(saveNote);
        }
        if (!report.checkpointAborted && !checkpointWarning_.empty()) {
            if (!statusNote_.empty()) statusNote_ += L" ";
            statusNote_ += checkpointWarning_;
        }
    }
    std::function<void()> hook;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        hook = beforeNotifyHook_;
    }
    if (hook) hook();
    notify(); // wake the UI outside the lock
}

void ScanOrchestrator::notify() {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        cb = progressCb_;
    }
    if (cb) cb();
}

} // namespace bv
