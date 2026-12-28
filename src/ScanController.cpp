#include "ScanController.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <random>
#include <thread>
#include <unordered_set>

#include "Comparison/ConcurrentComparer.h"
#include "Comparison/ResumeEnumerators.h"
#include "Export/CsvExporter.h"
#include "Export/JsonExporter.h"
#include "Filesystem/FileIndex.h"
#include "Filesystem/FileIndexSerializer.h"
#include "Filesystem/MftEnumerator.h"
#include "Filesystem/PathUtil.h"
#include "Filesystem/Win32Enumerator.h"
#include "Hashing/HashCache.h"
#include "Hashing/HashUtil.h"
#include "Hashing/Sha256.h"
#include "Session/ResumePlan.h"
#include "Session/SessionLogic.h"
#include "Session/SessionStore.h"
#include "Threading/IoClass.h"
#include "Threading/ThreadPool.h"

namespace bv {

namespace {

double NowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// One digest slot of a hash batch. `skipped` records that no digest was produced
// for this slot (the job bailed on cancellation, or the file could not be read
// or hashed): the slot must then NOT be written into the index. Writing the
// default all-zero digest would be persisted to the snapshot and later misread
// as a content mismatch, so a missing digest is represented by "no hash entry"
// instead of a bogus digest.
struct HashSlot {
    std::array<uint8_t, 32> digest{};
    bool skipped = true;
    bool changed = false;
    bool denied = false;
};

// Configuration error report (mirrors the mutual-exclusion return in run()).
ScanReport ConfigError(ScanMode mode, const std::wstring& message) {
    ScanReport r;
    r.backendUsed = EnumeratorBackend::Win32;
    r.modeUsed = mode;
    r.sourceOk = false;
    r.results.enumerationComplete = false;
    FileResult fr;
    fr.status = Status::ReadError;
    fr.isDirectory = true;
    fr.errorMessage = message;
    r.results.problems.push_back(std::move(fr));
    ++r.results.stats.readErrors;
    return r;
}

// Deterministic problem order for merged result sets (mirrors
// ConcurrentComparer::sortProblems, which is private to the comparer).
void SortResultProblems(ResultSet& out, bool caseSensitive) {
    if (out.problems.size() < 2) return;
    // A resumed child may have been reused while its parent came from the
    // remainder. Suppress ancestors only after merging both sets of rows.
    const auto key = [caseSensitive](const std::wstring& rel) {
        return caseSensitive ? rel : pathutil::FoldForCompare(rel);
    };
    std::unordered_set<std::wstring> missingParents, extraParents;
    for (const auto& p : out.problems) {
        if (p.status != Status::Missing && p.status != Status::Extra) continue;
        auto& parents = p.status == Status::Missing ? missingParents : extraParents;
        for (size_t i = p.relativePath.find(L'\\'); i != std::wstring::npos;
             i = p.relativePath.find(L'\\', i + 1))
            parents.insert(key(p.relativePath.substr(0, i)));
    }
    auto& rows = out.problems;
    rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const FileResult& p) {
        return p.isDirectory && ((p.status == Status::Missing && missingParents.count(key(p.relativePath))) ||
                                 (p.status == Status::Extra && extraParents.count(key(p.relativePath))));
    }), rows.end());
    std::vector<std::pair<std::wstring, FileResult>> items;
    items.reserve(out.problems.size());
    for (FileResult& r : out.problems) {
        items.emplace_back(caseSensitive ? r.relativePath
                                         : pathutil::FoldForCompare(r.relativePath),
                           std::move(r));
    }
    std::sort(items.begin(), items.end(),
              [](const std::pair<std::wstring, FileResult>& a,
                 const std::pair<std::wstring, FileResult>& b) { return a.first < b.first; });
    out.problems.clear();
    out.problems.reserve(items.size());
    for (auto& it : items) out.problems.push_back(std::move(it.second));
}

const char* BackendName(EnumeratorBackend b) {
    switch (b) {
        case EnumeratorBackend::Auto: return "auto";
        case EnumeratorBackend::Win32: return "win32";
        case EnumeratorBackend::Mft: return "mft";
    }
    return "auto";
}

// The source root a persisted session refers to. Live runs record the live
// root; offline runs (source device absent) record the snapshot's recorded
// root instead of the empty options.source, so a saved offline session stays
// resumable and its provenance intact. Single definition for the final save,
// checkpoints and any future session writer.
const std::wstring& SessionSourceA(bool haveCompare, const std::wstring& loadedRoot,
                                   const std::wstring& liveSource) {
    return haveCompare ? loadedRoot : liveSource;
}

// Whether two session base paths address the same session files, after
// absolutizing and normalizing (covers "./x" vs "x" spellings; comparison is
// exact otherwise, so unrelated spellings of the same file via symlinks or
// 8.3 names fork instead of merging -- safe direction).
bool SameSessionBase(const std::wstring& a, const std::wstring& b) {
    if (a == b) return true;
    std::error_code ec;
    const auto na = std::filesystem::absolute(std::filesystem::path(a), ec).lexically_normal();
    if (ec) return false;
    const auto nb = std::filesystem::absolute(std::filesystem::path(b), ec).lexically_normal();
    if (ec) return false;
    return na == nb;
}

// Full single-side enumeration with MFT -> Win32 fallback (resume path).
struct SideBuild {
    FileIndex::BuildResult build;
    bool ok = false;
    bool usedMft = false;
};

SideBuild BuildSideIndex(FileIndex& idx, const std::wstring& root, bool acceptMft,
                         profiling::DirListSink* dirSink,
                         const IFileEnumerator::ProgressCallback& progress,
                         const std::atomic_bool* cancel) {
    SideBuild out;
    if (acceptMft) {
        MftEnumerator mft;
        Win32Enumerator win32;
        mft.setDirListSink(dirSink);
        win32.setDirListSink(dirSink);
        if (MftEnumerator::IsSupported(root)) {
            out.build = idx.build(root, mft, progress, cancel);
            out.usedMft = out.build.ok;
            out.ok = out.build.ok;
            if (!out.ok) out.build = idx.build(root, win32, progress, cancel);
            out.ok = out.build.ok;
        } else {
            out.build = idx.build(root, win32, progress, cancel);
            out.ok = out.build.ok;
        }
    } else {
        Win32Enumerator win32;
        win32.setDirListSink(dirSink);
        out.build = idx.build(root, win32, progress, cancel);
        out.ok = out.build.ok;
    }
    return out;
}

} // namespace

// Computes the digest of every file in `index` (all under `root`), storing them
// back in the index. Used by the snapshot-capture path in Content mode so the
// snapshot embeds source digests and the offline comparison can reuse them (the
// source is then never read twice). Optionally feeds/reads the hash cache.
//
// A slot whose job never produced a digest (cancellation landed while the batch
// was in flight, or the file could not be hashed) is marked `skipped` and is
// left WITHOUT an entry in the index: it is simply as if that file was never
// hashed this run. The caller decides whether an interrupted capture is still
// written as a snapshot.
//
// `onBatchSubmitted` is a test seam: it fires right after a batch's jobs are
// submitted and before they are drained, so a test can flip the cancel flag at
// a well-defined point and deterministically exercise the mid-batch bailout.
// Production callers leave it empty.
void HashSourceIndex(FileIndex& index, const std::wstring& root, ThreadPool& pool,
                     const std::atomic_bool* cancel, hashing::HashCache* cache,
                     std::atomic<size_t>& cacheHits,
                     const std::function<void(uint64_t done, uint64_t total)>& onProgress,
                     std::function<void()> onBatchSubmitted,
                     profiling::HashProfiler* prof, profiling::DirHashTop* dirHash,
                     ResultSet* errors) {
    // The entry map is immutable during capture. setHash updates a separate map.
    std::vector<const FileEntry*> files;
    files.reserve(index.size());
    for (const auto& kv : index.entries()) {
        if (!kv.second.isDirectory && kv.second.reparseKind == ReparseKind::None)
            files.push_back(&kv.second);
    }

    const size_t total = files.size();
    size_t done = 0;
    while (done < total && !(cancel && cancel->load(std::memory_order_relaxed))) {
        const size_t n = std::min<size_t>(256, total - done);
        std::vector<HashSlot> slots(n);
        struct DrainSlots {
            ThreadPool& pool;
            ~DrainSlots() { pool.waitAll(); }
        } drain{pool};
        for (size_t i = 0; i < n; ++i) {
            // Capture the stable vector index, not a reference to the element:
            // `files` is fully built before the loop and never modified, and the
            // batch-local `slots` below is drained by pool.waitAll() before the
            // batch scope ends, so both stay valid for the whole task lifetime.
            // `root` is a const reference parameter alive through this call.
            const size_t relIndex = done + i;
            pool.submit([&files, &slots, relIndex, i, &root, cache, &cacheHits, cancel, prof,
                         dirHash] {
                profiling::HashSession session(prof);
                HashSlot& slot = slots[i];
                if (cancel && cancel->load(std::memory_order_relaxed)) {
                    slot.skipped = true;
                    return;
                }
                const FileEntry& entry = *files[relIndex];
                const auto abs = pathutil::MakeAbsolute(root, entry.relativePath);
                bool changed = false;
                hashing::HashStatus status = hashing::HashStatus::ReadError;
                hashing::HashOneSide(abs, entry.size, entry.lastWriteTime, changed, status,
                                     slot.digest, true, cache, cacheHits, &session,
                                     profiling::Side::Source, cancel, dirHash);
                slot.skipped = changed || status != hashing::HashStatus::Ok;
                slot.changed = changed;
                slot.denied = status == hashing::HashStatus::NoAccess;
            });
        }
        if (onBatchSubmitted) onBatchSubmitted();
        pool.waitAll();
        for (size_t i = 0; i < n; ++i) {
            const auto& file = *files[done + i];
            const auto& slot = slots[i];
            if (!slot.skipped) index.setHash(file.relativePath, slot.digest);
            else if (errors && !(cancel && cancel->load())) {
                FileResult row;
                row.relativePath = file.relativePath;
                row.fullPath = pathutil::MakeAbsolute(root, file.relativePath);
                row.sizeSource = file.size;
                row.status = slot.changed ? Status::ChangedDuringScan :
                    slot.denied ? Status::AccessDenied : Status::ReadError;
                if (slot.changed) ++errors->stats.changedDuringScan;
                else if (slot.denied) ++errors->stats.accessDenied;
                else ++errors->stats.readErrors;
                row.errorMessage = L"Snapshot non salvato: impronta non disponibile.";
                errors->problems.push_back(std::move(row));
            }
        }
        done += n;
        if (onProgress) onProgress(done, total);
    }
}

std::wstring ScanOutputError(const ScanOptions& options) {
    std::unordered_set<std::wstring> used;
    const auto key = [](const std::wstring& p) {
        return pathutil::FoldForCompare(pathutil::CanonicalForCompare(p));
    };
    const auto files = [](const std::wstring& base) {
        return std::vector<std::wstring>{session::ContextPath(base), session::JournalPath(base),
                                         session::PrevPath(base)};
    };
    if (!options.compareFrom.empty()) used.insert(key(options.compareFrom));
    if (!options.resumeFrom.empty() && !SameSessionBase(options.resumeFrom, options.sessionOut))
        for (const auto& p : files(options.resumeFrom)) used.insert(key(p));
    std::vector<std::wstring> outputs{options.snapshotOut, options.exportPath, options.hashCacheFile};
    if (!options.sessionOut.empty())
        for (const auto& p : files(options.sessionOut)) outputs.push_back(p);
    for (const auto& p : outputs) {
        if (p.empty()) continue;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(std::filesystem::path(p), ec);
        if (std::filesystem::is_symlink(status))
            return L"Il percorso di uscita è un collegamento: " + p;
        const auto canonical = key(p);
        if (canonical.empty() || !used.insert(canonical).second)
            return L"Percorso di uscita ambiguo, non accessibile o già utilizzato: " + p;
        if ((options.compareFrom.empty() && pathutil::IsAtOrBelow(p, options.source)) ||
            pathutil::IsAtOrBelow(p, options.destination))
            return L"Salvare i file di lavoro fuori dalle cartelle confrontate: " + p;
    }
    return {};
}

ScanReport ScanController::run(const ScanOptions& options) {
    if (auto why = ScanOutputError(options); !why.empty()) {
        auto invalid = ConfigError(options.mode, why);
        invalid.invalidOutput = true;
        invalid.notes.push_back(why);
        return invalid;
    }
    ScanReport report;
    report.backendUsed = EnumeratorBackend::Win32;
    report.modeUsed = options.mode;

    // When the caller provided a profiler it is always enabled (the caller
    // decides whether to collect by handing it over or not).
    profiling::HashProfiler* hashProf = options.hashProfiler;
    if (hashProf) hashProf->setEnabled(true);

    // Slowest-directories tops for this run (always collected, bounded top-N
    // per column). Side A = source tree, side B = destination tree.
    profiling::RunDirTiming dirTiming;

    const double t0 = NowSeconds();
    const bool haveCompare = !options.compareFrom.empty();
    const bool haveSnapshot = !options.snapshotOut.empty();
    const bool haveDest = !options.destination.empty();
    const bool haveResume = !options.resumeFrom.empty();
    const bool haveSessionOut = !options.sessionOut.empty();

    if (haveCompare && haveSnapshot) {
        report.results.enumerationComplete = false;
        report.sourceOk = false;
        FileResult r;
        r.status = Status::ReadError;
        r.isDirectory = true;
        r.errorMessage = L"--compare e --snapshot-out sono mutuamente esclusivi";
        report.results.problems.push_back(std::move(r));
        ++report.results.stats.readErrors;
        return report;
    }
    // Phase 4: resume combines with snapshot capture (refresh the snapshot
    // from the current source while verifying) and with offline compare
    // (source from a snapshot, destination live). A resume always needs the
    // destination; the live source is needed unless the source comes from a
    // snapshot.
    if (haveResume && options.destination.empty())
        return ConfigError(options.mode, L"--resume richiede --dest");
    if (haveResume && !haveCompare && options.source.empty())
        return ConfigError(options.mode, L"--resume richiede --source");

    ScanMode mode = options.mode;

    // Partial-verification setup: Random is resolved ONCE per run here, before
    // any enumeration, from a single system-random draw (never a fixed seed,
    // never file-derived). Only the resolved value travels downstream.
    const bool verifyWasRandom =
        (options.verifyLevel.pattern == PartialPattern::Random);
    PartialPattern verifyResolved = options.verifyLevel.pattern;
    session::ScanSession savedHeader;
    if (verifyWasRandom && haveResume &&
        session::PeekSessionHeader(options.resumeFrom, savedHeader).ok &&
        savedHeader.settings.verify.percentEffective < 100) {
        verifyResolved = savedHeader.settings.verify.pattern;
    } else if (verifyWasRandom && mode == ScanMode::Content) {
        try {
            std::random_device rd;
            verifyResolved =
                (rd() & 1u) ? PartialPattern::Center : PartialPattern::Edges;
        } catch (...) {
            verifyResolved = PartialPattern::Edges; // RNG failure: stay concrete
        }
    }
    // A partial read can only ever match digests produced with the SAME plan
    // in THIS run. Snapshot-capture digests and index digests are always full,
    // so partial compare is allowed solely for a live-live Content compare
    // without capture; every other combination reads fully (correct by
    // construction, never a false mismatch).
    const bool partialCompare = (mode == ScanMode::Content) &&
                                (options.verifyLevel.percent < 100) && !haveSnapshot &&
                                !haveCompare;
    // Non-const: the offline no-digest degrade below forces it back to full.
    ContentVerifyLevel runLevel{partialCompare ? options.verifyLevel.percent : 100,
                                partialCompare ? verifyResolved : PartialPattern::Edges};
    report.verify.percentRequested = options.verifyLevel.percent;
    report.verify.pattern = runLevel.pattern;
    report.verify.patternRandom = verifyWasRandom;
    report.verify.percentEffective = runLevel.percent;

    // Optional persistent SHA-256 cache, validated against live file versions.
    std::unique_ptr<hashing::HashCache> cache;
    if (!options.hashCacheFile.empty()) {
        std::wstring cacheErr;
        cache.reset(new hashing::HashCache(options.hashCacheFile, cacheErr));
        if (!cacheErr.empty()) {
            report.notes.push_back(cacheErr);
            report.cacheWriteFailed = true;
            cache.reset(); // never overwrite an unrecognized existing file
        }
    }

    // Live count of hash workers, reported in ScanProgress during the Hashing
    // phase so a UI can show the actual pool size while it runs (0 elsewhere).
    std::atomic<unsigned int> hashThreadsActive{0};

    const auto emitProgress = [&](ScanPhase phase, uint64_t files, uint64_t dirs,
                                  uint64_t bytes, const std::wstring& path,
                                  const MatchTable* table = nullptr) {
        if (options.onProgress) {
            ScanProgress p;
            p.phase = phase;
            p.files = files;
            p.dirs = dirs;
            p.bytes = bytes;
            p.currentPath = path;
            p.threads = hashThreadsActive.load(std::memory_order_relaxed);
            // Live MatchTable gauges (observation only): every tick carries
            // the current readings, so overlapping phases can never clobber
            // them with zeros. Null when no table exists (index build,
            // snapshot capture): fields stay zero.
            if (table != nullptr) {
                p.matchPendingA = table->pendingSideA();
                p.matchPendingB = table->pendingSideB();
                p.matchPeakA = table->peakSideA();
                p.matchPeakB = table->peakSideB();
                p.matchPeakTotal = table->peakTotal();
                p.matchHighWater = table->highWater();
                p.throttleParked = table->throttleWaiters();
                p.throttleEngagements = table->throttleEngagements();
                p.throttleWaitTicks = table->throttleWaitTicks();
                p.throttleMaxWaitTicks = table->throttleMaxWaitTicks();
            }
            options.onProgress(p);
        }
    };

    // MFT backend decision. Auto picks MFT only when BOTH roots are on a local
    // NTFS volume; in offline mode the source root is never touched, so only the
    // destination is checked (matches the old "compareFrom means no source pass").
    const bool acceptMft = [&]() -> bool {
        switch (options.backend) {
            case EnumeratorBackend::Mft:
                return true;
            case EnumeratorBackend::Win32:
                return false;
            case EnumeratorBackend::Auto: {
                const bool destMft = MftEnumerator::IsSupported(options.destination);
                if (haveCompare) return destMft; // source device not consulted
                return destMft && MftEnumerator::IsSupported(options.source);
            }
        }
        return false;
    }();
    report.backendUsed = acceptMft ? EnumeratorBackend::Mft : EnumeratorBackend::Win32;

    const auto resolveHashThreads = [&]() -> unsigned int {
        return options.hashThreads == 0
                   ? DefaultThreadCount(ClassifyIoClass(options.source, options.destination))
                   : options.hashThreads;
    };

    // The source side is pre-built (snapshot loaded, or index captured for
    // --snapshot-out); a pure live-live scan has no source pass at all.
    const bool sourceFromIndex = haveCompare || haveSnapshot;
    FileIndex sourceIndex(caseSensitive_);
    // Phase 1 resume state: the loaded session, the fresh full destination
    // index, rows reused by the plan (re-saved on --session-out), and
    // the captured-row sink.
    session::ScanSession resumeSession;
    uint64_t resumePrevMillis = 0; // wall time accumulated by previous runs
    // Identity preservation (Section 4): when the run re-saves onto the same
    // base it resumed from, the session keeps its id/createdAt; an explicitly
    // different base forks a new identity.
    bool keepSessionIdentity = false;
    std::string keepSessionId;
    uint64_t keepCreatedAt = 0;
    // Source root recorded in the snapshot (offline mode only): declared here,
    // before the checkpoint lambdas that refer to it; assigned in section 1
    // and read only from section 2 on. Empty unless a snapshot was loaded.
    std::wstring loadedRoot;
    FileIndex destIndex(caseSensitive_);
    std::vector<session::JournalEntry> sessionReusedEntries;
    BufferedRowSink rowSink;
    // Phase 2 checkpoint state (only when checkpointOn below). The pump thread
    // periodically moves captured rows into checkpointPending and appends them
    // to the session files; the final save appends the tail the same way, so
    // memory stays bounded by the checkpoint interval instead of the tree.
    const bool checkpointOn =
        haveSessionOut && (options.checkpointRows > 0 || options.checkpointSecs > 0);
    Stats checkpointStats;
    std::vector<session::JournalEntry> checkpointPending;
    uint64_t checkpointSeq = 0;
    bool checkpointBootstrapped = false; // session files exist yet
    bool checkpointUsed = false;         // pump ran (incremental final applies)
    std::string checkpointSessionId;
    uint64_t checkpointCreatedAt = 0;
    std::atomic<size_t> checkpointTakenTotal{0};
    std::atomic<size_t> checkpointTakenAtMark{0};
    std::atomic<uint64_t> checkpointLastSecs{session::NowUnixSeconds()};
    std::atomic_bool checkpointRequest{false};
    std::atomic_bool checkpointStop{false};
    std::mutex checkpointMutex;
    std::wstring checkpointError; // first checkpoint failure (reported as note)
    std::atomic_bool checkpointFailed{false};
    std::thread checkpointThread;
    const auto notifyCheckpointError = [&](const std::wstring& error, bool duringScan) {
        if (!options.onCheckpointError) return;
        if (duringScan) {
            checkpointFailed.store(true);
            if (options.cancel) options.cancel->store(true);
            rowSink.stop();
            std::vector<session::JournalEntry>().swap(checkpointPending);
        }
        options.onCheckpointError(error, duringScan);
    };

    // Moves captured rows into the session files (serialized by
    // checkpointMutex; called from the pump thread and once from the main
    // thread after join). The first call bootstraps via SaveSession, later
    // ones append. Unmanaged callers keep failed rows queued for retry.
    // `force` persists even with no new rows (context-only rewrite when
    // bootstrapped, empty bootstrap save otherwise): used by the final and
    // cancel paths so a reported save always matches files on disk.
    auto doCheckpoint = [&](session::SessionState state, bool force = false) -> bool {
        std::lock_guard<std::mutex> lock(checkpointMutex);
        if (checkpointFailed.load()) return false;
        if (checkpointSessionId.empty()) {
            if (keepSessionIdentity) {
                checkpointSessionId = keepSessionId;
                checkpointCreatedAt = keepCreatedAt;
            } else {
                checkpointSessionId = session::GenerateSessionId();
                checkpointCreatedAt = session::NowUnixSeconds();
            }
        }
        for (ClassifiedRow& row : rowSink.take()) {
            checkpointTakenTotal.fetch_add(1, std::memory_order_relaxed);
            session::JournalEntry e = session::ToJournalEntry(row);
            session::AccumulateJournalStats(checkpointStats, e, row.hasA,
                                            row.entryA.isDirectory, row.entryA.size, row.hasB,
                                            row.entryB.isDirectory, row.entryB.size);
            checkpointPending.push_back(std::move(e));
        }
        checkpointTakenAtMark.store(checkpointTakenTotal.load(std::memory_order_relaxed),
                                    std::memory_order_relaxed);
        checkpointLastSecs.store(session::NowUnixSeconds(), std::memory_order_relaxed);
        if (checkpointPending.empty() && !force) return true; // nothing new: no I/O
        session::ScanSession ctx;
        ctx.sessionId = checkpointSessionId;
        ctx.createdAtUnix = checkpointCreatedAt;
        ctx.sourceA = SessionSourceA(haveCompare, loadedRoot, options.source);
        ctx.sourceB = options.destination;
        ctx.sourceSnapshot = options.compareFrom;
        // Persist the EFFECTIVE mode: Content may have degraded to Size
        // (digest-less snapshot), and journaled rows were produced under it.
        ctx.settings.mode = report.modeUsed;
        ctx.settings.caseSensitive = caseSensitive_;
        ctx.settings.backend = BackendName(options.backend);
        ctx.settings.verify = report.verify;
        ctx.settings.hashThreads = options.hashThreads;
        ctx.state = state;
        ctx.progressA = {checkpointStats.sourceFiles, checkpointStats.sourceDirs,
                         checkpointStats.bytesSource};
        ctx.progressB = {checkpointStats.destFiles, checkpointStats.destDirs,
                         checkpointStats.bytesDest};
        ctx.stats = checkpointStats;
        ctx.checkpoint = {checkpointSeq, session::NowUnixSeconds()};
        ctx.runMillis = resumePrevMillis +
                        static_cast<uint64_t>((NowSeconds() - t0) * 1000.0);
        std::wstring werr;
        bool ok = false;
        const bool periodic = state == session::SessionState::Checkpointed;
        if (periodic && options.beforePeriodicCheckpoint)
            options.beforePeriodicCheckpoint(options.sessionOut, checkpointBootstrapped);
        if (!checkpointBootstrapped) {
            ctx.journal.swap(checkpointPending);
            ok = session::SaveSession(options.sessionOut, ctx, werr);
            if (!ok) ctx.journal.swap(checkpointPending);
        } else {
            ok = session::AppendJournal(options.sessionOut, ctx, checkpointPending, werr);
        }
        if (!ok) {
            if (checkpointError.empty()) checkpointError = werr;
            notifyCheckpointError(werr, periodic);
            return false;
        }
        checkpointPending.clear();
        checkpointBootstrapped = true;
        ++checkpointSeq;
        return true;
    };

    // Background pump: every 100 ms, flush when requested (row-count trigger
    // from the progress callbacks) or when the time interval elapsed. Stops on
    // request or cancellation; the final save is the main thread's job.
    auto pumpLoop = [&]() {
        while (!checkpointStop.load(std::memory_order_relaxed) && !checkpointFailed.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (checkpointStop.load(std::memory_order_relaxed)) break;
            if (options.cancel && options.cancel->load(std::memory_order_relaxed)) break;
            const size_t total = checkpointTakenTotal.load(std::memory_order_relaxed) +
                                 rowSink.size();
            const size_t sinceMark =
                total - checkpointTakenAtMark.load(std::memory_order_relaxed);
            if (checkpointRequest.exchange(false, std::memory_order_relaxed) ||
                session::ShouldCheckpoint(sinceMark, options.checkpointRows,
                                          session::NowUnixSeconds(),
                                          checkpointLastSecs.load(std::memory_order_relaxed),
                                          options.checkpointSecs)) {
                doCheckpoint(session::SessionState::Checkpointed);
            }
        }
    };
    auto pumpMain = [&]() {
        try {
            pumpLoop();
        } catch (...) {
            checkpointFailed.store(true);
            checkpointError = L"Errore interno durante il checkpoint.";
            notifyCheckpointError(checkpointError, true);
        }
    };
    struct StopPump {
        std::atomic_bool& stop;
        std::thread& worker;
        ~StopPump() {
            stop.store(true);
            if (worker.joinable()) worker.join();
        }
    } stopOnException{checkpointStop, checkpointThread};

    // Row-count trigger for the progress callbacks (cheap: one atomic load and
    // a flag store; the pump thread does the file I/O).
    auto maybeRequestCheckpoint = [&]() {
        if (!checkpointOn || checkpointFailed.load()) return;
        const size_t total =
            checkpointTakenTotal.load(std::memory_order_relaxed) + rowSink.size();
        if (session::ShouldCheckpoint(
                total - checkpointTakenAtMark.load(std::memory_order_relaxed),
                options.checkpointRows, session::NowUnixSeconds(),
                checkpointLastSecs.load(std::memory_order_relaxed), options.checkpointSecs))
            checkpointRequest.store(true, std::memory_order_relaxed);
    };

    // ---------------------------------------------------------------------
    // 1. Source side: load it from a snapshot, or capture it for the snapshot
    //    output. A plain live-live comparison skips this phase entirely: the
    //    source is enumerated concurrently with the destination below.
    // ---------------------------------------------------------------------
    std::unordered_set<std::wstring> listingGapKeys;
    const auto recordGap = [&](const std::wstring& path) {
        listingGapKeys.insert(pathutil::FoldForCompare(path));
        report.listingGaps = listingGapKeys.size();
    };
    const auto recordListingErrors = [&](const std::wstring& root,
                                         const std::vector<ScanError>& errors) {
        for (const ScanError& err : errors) {
            if (err.subtreeOnly) recordGap(err.path);
            FileResult r;
            r.status = (err.winError == 5) ? Status::AccessDenied : Status::ReadError;
            r.fullPath = pathutil::MakeAbsolute(root, err.path);
            r.relativePath = err.path;
            r.errorMessage = err.message;
            r.isDirectory = true;
            if (err.lostDevice) {
                r.errorMessage = L"dispositivo scollegato durante l'operazione (riverificare)";
            }
            if (r.status == Status::AccessDenied) {
                ++report.results.stats.accessDenied;
            } else {
                ++report.results.stats.readErrors;
            }
            report.results.problems.push_back(std::move(r));
        }
    };
    std::wstring snapshotWriteError;
    const double t1 = NowSeconds();
    if (haveCompare) {
        std::wstring err;
        if (indexio::ReadSnapshot(options.compareFrom, sourceIndex, loadedRoot, err)) {
            report.backendA = L"Snapshot";
            report.usedSnapshot = true;
            report.results.stats.sourceFiles = sourceIndex.stats().files;
            report.results.stats.sourceDirs = sourceIndex.stats().dirs;
            report.results.stats.bytesSource = sourceIndex.stats().bytes;
            report.sourceOk = true;
            report.secondsEnumerateSource = NowSeconds() - t1;
            if (mode == ScanMode::Content && sourceIndex.hashCount() == 0 &&
                sourceIndex.size() > 0) {
                mode = ScanMode::Size; // snapshot has no digests: cannot verify content
                report.contentDegradedToSize = true;
                report.modeUsed = mode;
                // No hashing happens at all: the effective read is full.
                runLevel = ContentVerifyLevel{100, PartialPattern::Edges};
                report.verify.pattern = PartialPattern::Edges;
                report.verify.percentEffective = 100;
            }
        } else {
            report.sourceOk = false;
            FileResult r;
            r.status = Status::ReadError;
            r.isDirectory = true;
            r.errorMessage = std::move(err);
            report.results.problems.push_back(std::move(r));
            ++report.results.stats.readErrors;
        }
    } else if (haveSnapshot) {
        const IFileEnumerator::ProgressCallback sourceProgress =
            [&](uint64_t files, uint64_t dirs, uint64_t bytes, const std::wstring& path) {
                emitProgress(ScanPhase::EnumerateSource, files, dirs, bytes, path);
            };
        FileIndex::BuildResult build;
        bool sourceOk = false;
        if (acceptMft) {
            // MFT first, Win32 as a full rebuild on any failure (the index is
            // only populated through this single pass, so a fallback is safe).
            MftEnumerator mft;
            Win32Enumerator win32;
            // Snapshot-capture enumerates the source tree: side A.
            mft.setDirListSink(&dirTiming.a);
            win32.setDirListSink(&dirTiming.a);
            if (MftEnumerator::IsSupported(options.source)) {
                build = sourceIndex.build(options.source, mft, sourceProgress, options.cancel);
                sourceOk = build.ok;
                if (!sourceOk) {
                    build = sourceIndex.build(options.source, win32, sourceProgress,
                                              options.cancel);
                    sourceOk = build.ok;
                    report.backendUsed = EnumeratorBackend::Win32;
                } else {
                    report.backendUsed = EnumeratorBackend::Mft;
                }
            } else {
                build = sourceIndex.build(options.source, win32, sourceProgress, options.cancel);
                sourceOk = build.ok;
                report.backendUsed = EnumeratorBackend::Win32;
            }
        } else {
            Win32Enumerator win32;
            win32.setDirListSink(&dirTiming.a);
            build = sourceIndex.build(options.source, win32, sourceProgress, options.cancel);
            sourceOk = build.ok;
        }
        report.sourceOk = sourceOk;
        report.backendA = report.backendUsed == EnumeratorBackend::Mft ? L"MFT" : L"Win32";
        report.results.stats.sourceFiles = build.stats.files;
        report.results.stats.sourceDirs = build.stats.dirs;
        report.results.stats.bytesSource = build.stats.bytes;
        report.secondsEnumerateSource = NowSeconds() - t1;

        recordListingErrors(options.source, build.errors);
        if (haveSnapshot && report.listingGaps)
            report.notes.push_back(L"snapshot non salvato: " +
                std::to_wstring(report.listingGaps) + L" cartelle non leggibili");

        if (options.cancel && options.cancel->load()) {
            report.sourceOk = false;
        }

        // Capture the source index as a snapshot (optional). In Content mode the
        // source files are hashed first so the snapshot embeds their digests;
        // the comparison below then reuses them instead of reading the source a
        // second time.
        if (haveSnapshot && report.sourceOk) {
            if (mode == ScanMode::Content) {
                const unsigned int srcThreads = resolveHashThreads();
                hashThreadsActive.store(srcThreads, std::memory_order_relaxed);
                ThreadPool sourcePool(srcThreads);
                std::atomic<size_t> hits{0};
                const auto hashProgress = [&](uint64_t done, uint64_t total) {
                    emitProgress(ScanPhase::Hashing, done, total, 0, L"");
                };
                const double th0 = NowSeconds();
                HashSourceIndex(sourceIndex, options.source, sourcePool, options.cancel,
                                cache.get(), hits, hashProgress, {}, hashProf,
                                &dirTiming.hash, &report.results);
                if (!report.results.problems.empty() || sourcePool.taskErrors()) {
                    report.sourceOk = false;
                    report.notes.push_back(L"Snapshot non salvato: verifica dei contenuti incompleta.");
                }
                hashThreadsActive.store(0, std::memory_order_relaxed);
                report.secondsHashing += NowSeconds() - th0;
                report.hashCacheHits += hits.load();
                report.hashThreadsUsed = srcThreads;
                report.hashingErrors += sourcePool.taskErrors();
                if (hashProf) {
                    const ThreadPool::ThreadPoolMetrics m = sourcePool.metrics();
                    hashProf->MergePool(m.maxOutstanding, m.maxQueueDepth, m.backpressureWaits,
                                        m.backpressureWaitTicks, m.waitAllCount, m.waitAllTicks,
                                        m.busyTicks, m.maxActiveWorkers, m.poolWallTicks,
                                        m.submittedTasks, m.completedTasks);
                }
            }

            // If hashing was interrupted (cancellation landed while a batch was
            // in flight), some digests were never computed. An incomplete capture
            // must never be presented as a complete snapshot, so the source side
            // is marked not-ok and the write below (and the destination pass, both
            // guarded on report.sourceOk) are skipped -- mirroring the
            // enumeration-cancellation check above.
            if (options.cancel && options.cancel->load()) {
                report.sourceOk = false;
            }

            if (report.sourceOk) {
                report.snapshotWritten =
                    indexio::WriteSnapshot(options.snapshotOut, sourceIndex, options.source,
                                           snapshotWriteError);
                if (!report.snapshotWritten) report.notes.push_back(snapshotWriteError);
            }
        }
    }

    if (haveResume) {
        // Phase 4 resume: load the session, check compatibility, then provide
        // both sides as full indexes. The live source is enumerated here,
        // unless it already came from a snapshot (offline resume) or was
        // captured above (resume + snapshot-out). The destination is always
        // enumerated live. PlanResume (destination pass) splits the journal
        // into reusable rows and remainder sets from these indexes.
        const auto resumeFail = [&](const std::wstring& message) {
            report.sourceOk = false;
            FileResult r;
            r.status = Status::ReadError;
            r.isDirectory = true;
            r.errorMessage = message;
            report.results.problems.push_back(std::move(r));
            ++report.results.stats.readErrors;
        };
        session::LoadOutcome loaded = session::LoadSession(options.resumeFrom, resumeSession);
        if (!loaded.ok) {
            resumeFail(L"impossibile caricare la sessione: " +
                       pathutil::FromUtf8(loaded.detail));
        } else {
            // Surface journal health for warnings (a damaged tail or a .prev
            // fallback never stops the resume: unseen paths are re-verified).
            report.sessionJournalTruncated = loaded.journalTruncated;
            report.sessionRecovered = loaded.journalRecovered;
            report.sessionFellBackToPrev = loaded.fellBackToPrev;
            resumePrevMillis = resumeSession.runMillis;
            if (!options.sessionOut.empty() &&
                SameSessionBase(options.sessionOut, options.resumeFrom)) {
                keepSessionIdentity = true;
                keepSessionId = resumeSession.sessionId;
                keepCreatedAt = resumeSession.createdAtUnix;
            }
            session::ScanSettings current;
            current.mode = report.modeUsed;
            current.caseSensitive = caseSensitive_;
            current.backend = BackendName(options.backend);
            current.verify = report.verify;
            current.hashThreads = options.hashThreads;
            session::CompatResult compat =
                session::CheckResumeCompatible(resumeSession.settings, current);
            if (!compat.compatible) {
                resumeFail(L"sessione incompatibile con le impostazioni attuali: " +
                           pathutil::FromUtf8(compat.reason));
            } else {
                const IFileEnumerator::ProgressCallback sourceProgress =
                    [&](uint64_t files, uint64_t dirs, uint64_t bytes,
                        const std::wstring& path) {
                        emitProgress(ScanPhase::EnumerateSource, files, dirs, bytes, path);
                    };
                const IFileEnumerator::ProgressCallback destProgress =
                    [&](uint64_t files, uint64_t dirs, uint64_t bytes,
                        const std::wstring& path) {
                        emitProgress(ScanPhase::CompareDestination, files, dirs, bytes, path);
                    };
                // The destination is always enumerated live: resume needs the
                // current fingerprints on side B.
                const auto buildDest = [&]() {
                    const double t2 = NowSeconds();
                    SideBuild buildB =
                        BuildSideIndex(destIndex, options.destination, acceptMft, &dirTiming.b,
                                       destProgress, options.cancel);
                    report.destinationOk = buildB.ok;
                    report.backendB = buildB.usedMft ? L"MFT" : L"Win32";
                    report.results.stats.destFiles = buildB.build.stats.files;
                    report.results.stats.destDirs = buildB.build.stats.dirs;
                    report.results.stats.bytesDest = buildB.build.stats.bytes;
                    report.secondsDestinationPass = NowSeconds() - t2;
                    recordListingErrors(options.destination, buildB.build.errors);
                    if (options.cancel && options.cancel->load()) {
                        report.sourceOk = false;
                        report.destinationOk = false;
                    }
                };
                if (haveCompare || haveSnapshot) {
                    // sourceIndex is already ready: loaded from the snapshot
                    // (offline) or captured above (which also hashed it when
                    // requested). Only the destination still needs a pass.
                    if (report.sourceOk) buildDest();
                } else {
                    SideBuild buildA =
                        BuildSideIndex(sourceIndex, options.source, acceptMft, &dirTiming.a,
                                       sourceProgress, options.cancel);
                    report.sourceOk = buildA.ok;
                    report.backendA = buildA.usedMft ? L"MFT" : L"Win32";
                    report.results.stats.sourceFiles = buildA.build.stats.files;
                    report.results.stats.sourceDirs = buildA.build.stats.dirs;
                    report.results.stats.bytesSource = buildA.build.stats.bytes;
                    report.secondsEnumerateSource = NowSeconds() - t1;
                    recordListingErrors(options.source, buildA.build.errors);
                    if (options.cancel && options.cancel->load()) report.sourceOk = false;
                    if (report.sourceOk) buildDest();
                }
            }
        }
    }

    // Distinct paths that folded to the same case-insensitive key were resolved
    // last-wins while building the source index; surface it so the caller can
    // warn the user that a name was dropped.
    report.pathCollisions = sourceIndex.collisionCount();

    // ---------------------------------------------------------------------
    // 2. Destination pass: enumerate + compare against the source, CONCURRENTLY.
    //    When the source was pre-built (offline / snapshot capture) it is fed
    //    from the index; otherwise the two drives are enumerated in parallel.
    //    A resume instead re-verifies only the remainder sets through filtered
    //    enumerations and merges the reused journal rows afterwards.
    // ---------------------------------------------------------------------
    if (haveResume && report.listingGaps)
        report.notes.push_back(L"resume non disponibile: cartelle non leggibili");
    if (haveResume && report.sourceOk && report.destinationOk &&
        !(options.cancel && options.cancel->load())) {
        // Offline resume (--compare): the source device is absent; display
        // roots come from the snapshot, like the offline pass above.
        const std::wstring& resumeSourceRoot = haveCompare ? loadedRoot : options.source;
        session::ResumeInput input;
        input.session = &resumeSession;
        input.currentA = &sourceIndex;
        input.currentB = &destIndex;
        input.rootA = resumeSourceRoot;
        input.rootB = options.destination;
        input.cancel = options.cancel;
        input.validateContent = [&](const session::JournalEntry& saved,
                                    const FileEntry& a, const FileEntry& b) {
            if (!saved.hasHashA || !saved.hasHashB) return false;
            if (sourceFromIndex) {
                // In offline mode the original A path must never be opened.
                hashing::Digest digest{};
                if (!sourceIndex.getHash(a.relativePath, digest) || digest != saved.hashA)
                    return false;
            } else if (!hashing::SameFileVersion(
                           pathutil::MakeAbsolute(options.source, a.relativePath),
                           a.size, a.lastWriteTime, saved.versionA)) {
                return false;
            }
            return hashing::SameFileVersion(
                pathutil::MakeAbsolute(options.destination, b.relativePath),
                b.size, b.lastWriteTime, saved.versionB);
        };
        session::ResumePlan plan(caseSensitive_);
        std::string planDetail;
        if (!session::PlanResume(input, plan, planDetail)) {
            report.sourceOk = false;
            FileResult r;
            r.status = Status::ReadError;
            r.isDirectory = true;
            r.errorMessage = L"ripresa impossibile: " + pathutil::FromUtf8(planDetail);
            report.results.problems.push_back(std::move(r));
            ++report.results.stats.readErrors;
        } else {
            std::vector<session::JournalEntry>().swap(resumeSession.journal);
            report.usedSession = true;
            report.sessionReused = plan.reused;
            report.sessionStale = plan.stale;
            sessionReusedEntries = std::move(plan.reusedEntries);
            if (plan.remainderA.empty() && plan.remainderB.empty()) {
                // Nothing changed: the journal IS the result.
                report.results.stats = plan.reusedStats;
                report.results.problems = std::move(plan.reusedProblems);
                SortResultProblems(report.results, caseSensitive_);
                report.destinationOk = true;
            } else {
                ThreadPool hashPool(mode == ScanMode::Content ? resolveHashThreads() : 0);
                if (mode == ScanMode::Content)
                    report.hashThreadsUsed = hashPool.threadCount();
                if (haveCompare) {
                    // Offline resume: the source device is absent, so remainder
                    // digests come from the snapshot index (full-read
                    // semantics, like the offline pass).
                    for (const auto& kv : plan.remainderA.entries()) {
                        hashing::Digest d{};
                        if (sourceIndex.getHash(kv.second.relativePath, d))
                            plan.remainderA.setHash(kv.second.relativePath, d);
                    }
                }
                ConcurrentComparer comparer(
                    caseSensitive_, mode, acceptMft, resumeSourceRoot, options.destination,
                    haveCompare ? ConcurrentComparer::SourceKind::FromIndex
                                : ConcurrentComparer::SourceKind::Live,
                    haveCompare ? &plan.remainderA : nullptr, options.cancel, hashProf,
                    &dirTiming, runLevel);
                if (haveSessionOut) comparer.setRowSink(&rowSink);
                if (checkpointOn) {
                    // Reused rows enter the pending queue so the incremental
                    // final save contains the whole journal.
                    checkpointPending = sessionReusedEntries; // retained for gap filtering below
                    checkpointStats = plan.reusedStats;
                    checkpointUsed = true;
                    checkpointStop.store(false, std::memory_order_relaxed);
                    checkpointThread = std::thread(pumpMain);
                }
                // Remainder allow-set for the destination filter (folded keys,
                // same function the comparer matches on).
                std::unordered_set<std::wstring> allowedB;
                for (const auto& kv : plan.remainderB.entries()) {
                    allowedB.insert(caseSensitive_
                                        ? kv.second.relativePath
                                        : pathutil::FoldForCompare(kv.second.relativePath));
                }
                auto destFactoryFor = [&](bool useMft) {
                    return [&, useMft]() -> std::unique_ptr<IFileEnumerator> {
                        std::unique_ptr<IFileEnumerator> inner =
                            useMft ? std::unique_ptr<IFileEnumerator>(new MftEnumerator())
                                   : std::unique_ptr<IFileEnumerator>(new Win32Enumerator());
                        return std::unique_ptr<IFileEnumerator>(
                            new FilteredEnumerator(std::move(inner), allowedB,
                                                   caseSensitive_));
                    };
                };
                std::vector<ConcurrentComparer::NamedFactory> srcFs;
                if (!haveCompare) {
                    ConcurrentComparer::EnumeratorFactory srcFactory = [&plan]() {
                        return std::unique_ptr<IFileEnumerator>(
                            new IndexEnumerator(&plan.remainderA));
                    };
                    srcFs.push_back({L"indice sessione", std::move(srcFactory)});
                }
                // Offline resume: the source side is fed from the remainder
                // index by runIndexWorker (sourceKind FromIndex); srcFs stays
                // empty and unused.
                std::vector<ConcurrentComparer::NamedFactory> dstFs;
                if (acceptMft) {
                    dstFs.push_back({L"MFT", destFactoryFor(true)});
                    dstFs.push_back({L"Win32", destFactoryFor(false)});
                } else {
                    dstFs.push_back({L"Win32", destFactoryFor(false)});
                }

                const IFileEnumerator::ProgressCallback enumProgress =
                    [&](uint64_t files, uint64_t dirs, uint64_t bytes,
                        const std::wstring& path) {
                        maybeRequestCheckpoint();
                        emitProgress(ScanPhase::CompareDestination, files, dirs, bytes, path,
                                     comparer.matchTable());
                    };
                double hashStart = 0.0;
                double compareHashSeconds = 0.0;
                bool hashing = false;
                const auto hashProgress = [&](uint64_t done, uint64_t total) {
                    maybeRequestCheckpoint();
                    if (!hashing) {
                        hashing = true;
                        hashStart = NowSeconds();
                        hashThreadsActive.store(hashPool.threadCount(),
                                                std::memory_order_relaxed);
                    }
                    emitProgress(ScanPhase::Hashing, done, total, 0, L"",
                                 comparer.matchTable());
                    if (done >= total) {
                        hashing = false;
                        hashThreadsActive.store(0, std::memory_order_relaxed);
                        compareHashSeconds += NowSeconds() - hashStart;
                    }
                };

                ConcurrentComparer::Result cr = comparer.runWithNamedFactories(
                    std::move(srcFs), std::move(dstFs), hashPool, enumProgress, hashProgress,
                    cache.get());
                hashThreadsActive.store(0, std::memory_order_relaxed);
                if (checkpointOn) {
                    checkpointStop.store(true, std::memory_order_relaxed);
                    if (checkpointThread.joinable()) checkpointThread.join();
                }

                report.sourceOk =
                    cr.sourceStatus == ConcurrentComparer::WorkerStatus::Success;
                report.destinationOk =
                    cr.destinationStatus == ConcurrentComparer::WorkerStatus::Success;
                if (!cr.backendB.empty()) report.backendB = cr.backendB;
                report.results = std::move(cr.results);
                for (const auto& gap : cr.gapDirs) recordGap(gap);
                if (cr.gapDirs.empty()) {
                    for (FileResult& p : plan.reusedProblems)
                        report.results.problems.push_back(std::move(p));
                    report.results.stats += plan.reusedStats;
                } else {
                    const pathutil::ListingGaps gaps(cr.gapDirs);
                    Stats retained;
                    report.sessionReused = 0;
                    for (const auto& entry : sessionReusedEntries) {
                        if (gaps.contains(entry.relativePath)) continue;
                        FileEntry a, b;
                        const bool hasA = sourceIndex.find(entry.relativePath, a);
                        const bool hasB = destIndex.find(entry.relativePath, b);
                        session::AccumulateJournalStats(retained, entry, hasA, a.isDirectory,
                                                        a.size, hasB, b.isDirectory, b.size);
                        ++report.sessionReused;
                    }
                    report.results.stats += retained;
                    for (auto& p : plan.reusedProblems)
                        if (!gaps.contains(p.relativePath)) report.results.problems.push_back(std::move(p));
                    report.notes.push_back(L"resume non disponibile: cartelle non leggibili");
                    report.results.markIncomplete();
                }
                SortResultProblems(report.results, caseSensitive_);
                report.secondsHashing += compareHashSeconds;
                report.hashCacheHits += comparer.cacheHits();
                report.hashingErrors += hashPool.taskErrors();
                for (std::wstring& n : cr.notes) report.notes.push_back(std::move(n));
                if (hashProf) {
                    const ThreadPool::ThreadPoolMetrics m = hashPool.metrics();
                    hashProf->MergePool(m.maxOutstanding, m.maxQueueDepth,
                                        m.backpressureWaits, m.backpressureWaitTicks,
                                        m.waitAllCount, m.waitAllTicks, m.busyTicks,
                                        m.maxActiveWorkers, m.poolWallTicks, m.submittedTasks,
                                        m.completedTasks);
                }

            }
        }
    } else if (!haveResume && haveDest && report.sourceOk &&
               !(options.cancel && options.cancel->load())) {
        ThreadPool hashPool(mode == ScanMode::Content ? resolveHashThreads() : 0);
        if (mode == ScanMode::Content) report.hashThreadsUsed = hashPool.threadCount();

        // Built before the progress lambdas so they can read the live table
        // through matchTable() on every tick (observation only; the comparer
        // owns the table and outlives every callback).
        // Offline (`--compare`): the source device is absent, so `options.source`
        // is empty and `sourceRoot_` would be unusable for display. The snapshot
        // records the original source root (`loadedRoot`): use it as the
        // comparer-side source root. It is display-only there — in FromIndex
        // mode the source side is never read from the filesystem (digests come
        // from the index), so no I/O can ever target the absent device.
        const std::wstring& comparerSourceRoot = haveCompare ? loadedRoot : options.source;
        ConcurrentComparer comparer(caseSensitive_, mode, acceptMft, comparerSourceRoot,
                                    options.destination,
                                    sourceFromIndex ? ConcurrentComparer::SourceKind::FromIndex
                                                    : ConcurrentComparer::SourceKind::Live,
                                    sourceFromIndex ? &sourceIndex : nullptr, options.cancel,
                                    hashProf, &dirTiming, runLevel);
        // Session capture: every finalized row (identicals included) is
        // observed for the journal. Null otherwise (zero overhead).
        if (haveSessionOut) comparer.setRowSink(&rowSink);
        if (checkpointOn) {
            checkpointUsed = true;
            checkpointStop.store(false, std::memory_order_relaxed);
            checkpointThread = std::thread(pumpMain);
        }

        const IFileEnumerator::ProgressCallback enumProgress =
            [&](uint64_t files, uint64_t dirs, uint64_t bytes, const std::wstring& path) {
                maybeRequestCheckpoint();
                emitProgress(ScanPhase::CompareDestination, files, dirs, bytes, path,
                             comparer.matchTable());
            };
        double hashStart = 0.0;
        double compareHashSeconds = 0.0;
        bool hashing = false;
        const auto hashProgress = [&](uint64_t done, uint64_t total) {
            maybeRequestCheckpoint();
            if (!hashing) {
                hashing = true;
                hashStart = NowSeconds();
                hashThreadsActive.store(hashPool.threadCount(), std::memory_order_relaxed);
            }
            emitProgress(ScanPhase::Hashing, done, total, 0, L"", comparer.matchTable());
            if (done >= total) {
                hashing = false;
                hashThreadsActive.store(0, std::memory_order_relaxed);
                compareHashSeconds += NowSeconds() - hashStart;
            }
        };

        ConcurrentComparer::Result cr = comparer.run(hashPool, enumProgress, hashProgress,
                                                     cache.get());
        hashThreadsActive.store(0, std::memory_order_relaxed);
        if (checkpointOn) {
            checkpointStop.store(true, std::memory_order_relaxed);
            if (checkpointThread.joinable()) checkpointThread.join();
        }

        if (!sourceFromIndex) {
            report.sourceOk = cr.sourceStatus == ConcurrentComparer::WorkerStatus::Success;
            report.backendA = cr.backendA;
        }
        report.backendB = cr.backendB;
        report.destinationOk = cr.destinationStatus == ConcurrentComparer::WorkerStatus::Success;
        report.results = std::move(cr.results);
        for (const auto& gap : cr.gapDirs) recordGap(gap);
        report.secondsHashing += compareHashSeconds;
        report.hashCacheHits += comparer.cacheHits();
        report.hashingErrors += hashPool.taskErrors();
        for (std::wstring& n : cr.notes) report.notes.push_back(std::move(n));
        if (hashProf) {
            const ThreadPool::ThreadPoolMetrics m = hashPool.metrics();
            hashProf->MergePool(m.maxOutstanding, m.maxQueueDepth, m.backpressureWaits,
                                m.backpressureWaitTicks, m.waitAllCount, m.waitAllTicks,
                                m.busyTicks, m.maxActiveWorkers, m.poolWallTicks,
                                m.submittedTasks, m.completedTasks);
        }

    }
    report.backendUsed = report.backendA == L"MFT" || report.backendB == L"MFT"
        ? EnumeratorBackend::Mft : EnumeratorBackend::Win32;
    if (cache && cache->dirty()) {
        std::wstring error;
        if (!cache->Save(error)) {
            report.cacheWriteFailed = true;
            report.notes.push_back(error);
        }
    }
    if (!snapshotWriteError.empty()) {
        FileResult error;
        error.status = Status::ReadError;
        error.isDirectory = true;
        error.fullPath = options.snapshotOut;
        error.errorMessage = std::move(snapshotWriteError);
        ++report.results.stats.readErrors;
        report.results.problems.push_back(std::move(error));
    }
    if (report.hashingErrors) report.results.markIncomplete();

    // ---------------------------------------------------------------------
    // 2.5 Session capture (Phase 1): persist every finalized row of a fully
    // successful run so a later --resume can skip unchanged files. The journal
    // is the reused prefix (resume runs) plus the rows captured live; error
    // rows from enumeration carry no fingerprints and are rediscovered on
    // resume instead of being journaled.
    // ---------------------------------------------------------------------
    // Full-session context for the one-shot save path (stats/progress from the
    // final report; the journal is filled by the caller).
    auto buildFinalSession = [&](session::SessionState state) {
        session::ScanSession sess;
        if (keepSessionIdentity) {
            sess.sessionId = keepSessionId;
            sess.createdAtUnix = keepCreatedAt;
        } else {
            sess.sessionId = session::GenerateSessionId();
            sess.createdAtUnix = session::NowUnixSeconds();
        }
        sess.sourceA = SessionSourceA(haveCompare, loadedRoot, options.source);
        sess.sourceB = options.destination;
        sess.sourceSnapshot = options.compareFrom;
        // See doCheckpoint: the journaled rows were produced under the
        // effective mode, which may differ from the requested one.
        sess.settings.mode = report.modeUsed;
        sess.settings.caseSensitive = caseSensitive_;
        sess.settings.backend = BackendName(options.backend);
        sess.settings.verify = report.verify;
        sess.settings.hashThreads = options.hashThreads;
        sess.state = state;
        sess.progressA = {report.results.stats.sourceFiles, report.results.stats.sourceDirs,
                          report.results.stats.bytesSource};
        sess.progressB = {report.results.stats.destFiles, report.results.stats.destDirs,
                          report.results.stats.bytesDest};
        sess.stats = report.results.stats;
        sess.checkpoint = {checkpointSeq, sess.createdAtUnix};
        sess.runMillis =
            resumePrevMillis + static_cast<uint64_t>((NowSeconds() - t0) * 1000.0);
        return sess;
    };

    if (haveSessionOut && report.sourceOk && report.destinationOk &&
        report.results.enumerationComplete &&
        !(options.cancel && options.cancel->load())) {
        if (checkpointUsed) {
            // Incremental final: the pump already flushed the prefix; append
            // the tail and mark the session completed (bounded memory: flushed
            // rows were freed after each append). Forced so an empty tail
            // still persists (or re-marks) the session files.
            if (doCheckpoint(session::SessionState::Completed, true)) {
                report.sessionSaved = true;
                report.sessionPath = options.sessionOut;
            } else {
                FileResult r;
                r.status = Status::ReadError;
                r.isDirectory = true;
                r.errorMessage = L"salvataggio sessione fallito: " + checkpointError;
                report.results.problems.push_back(std::move(r));
                ++report.results.stats.readErrors;
            }
        } else {
            session::ScanSession sess = buildFinalSession(session::SessionState::Completed);
            sess.journal = std::move(sessionReusedEntries);
            for (ClassifiedRow& row : rowSink.take())
                sess.journal.push_back(session::ToJournalEntry(row));
            std::wstring serr;
            report.sessionSaved = session::SaveSession(options.sessionOut, sess, serr);
            if (report.sessionSaved) {
                report.sessionPath = options.sessionOut;
            } else {
                FileResult r;
                r.status = Status::ReadError;
                r.isDirectory = true;
                r.errorMessage = L"salvataggio sessione fallito: " + serr;
                report.results.problems.push_back(std::move(r));
                ++report.results.stats.readErrors;
                notifyCheckpointError(serr, false);
            }
        }
    } else if (haveSessionOut) {
        // Best-effort interrupted save (Phase 2): finalized rows survive
        // cancellation and can be resumed later. Cancelled hash tasks produce
        // no rows by construction, so everything journaled is complete.
        const bool cancelled = options.cancel && options.cancel->load(std::memory_order_relaxed);
        bool interruptedSaved = false;
        if (cancelled && !checkpointFailed.load() &&
            !(options.skipInterruptedSave && options.skipInterruptedSave->load())) {
            if (checkpointUsed) {
                // A bootstrapped session is always left marked Interrupted,
                // even with no new rows (context-only rewrite, journal
                // untouched: an orphaned tail with nothing pending is foreign
                // data and still refuses, leaving prior checkpoints intact).
                // Without any persisted checkpoint yet, only actual rows
                // justify creating session files.
                if (!checkpointPending.empty() || rowSink.size() > 0 || checkpointBootstrapped ||
                    options.saveEmptyInterruptedSession)
                    interruptedSaved =
                        doCheckpoint(session::SessionState::Interrupted, true);
            } else {
                std::vector<ClassifiedRow> rows = rowSink.take();
                if (!sessionReusedEntries.empty() || !rows.empty() ||
                    options.saveEmptyInterruptedSession) {
                    session::ScanSession sess =
                        buildFinalSession(session::SessionState::Interrupted);
                    sess.journal = std::move(sessionReusedEntries);
                    for (ClassifiedRow& row : rows)
                        sess.journal.push_back(session::ToJournalEntry(row));
                    std::wstring serr;
                    interruptedSaved = session::SaveSession(options.sessionOut, sess, serr);
                    if (!interruptedSaved) {
                        report.notes.push_back(L"salvataggio interrotto fallito: " + serr);
                        notifyCheckpointError(serr, false);
                    }
                }
            }
        }
        if (interruptedSaved) {
            report.sessionSaved = true;
            report.sessionPath = options.sessionOut;
            report.notes.push_back(L"sessione interrotta salvata: riprendere con --resume");
        } else {
            report.notes.push_back(L"sessione non salvata: scansione incompleta o interrotta");
        }
    }
    if (checkpointUsed && !checkpointError.empty())
        report.notes.push_back(L"avvisi checkpoint: " + checkpointError);
    report.checkpointAborted = checkpointFailed.load();

    // Publish the slowest-directories tops as plain data (the live profilers
    // hold a mutex and never cross the report boundary). Done before the
    // export so the JSON section below can include them.
    profiling::SnapshotRunTiming(dirTiming, report.dirTiming);

    // ---------------------------------------------------------------------
    // 3. Export the problems (non-identical entries) as CSV/JSON (optional).
    // ---------------------------------------------------------------------
    if (report.checkpointAborted || !report.sourceOk || !report.destinationOk ||
        (options.cancel && options.cancel->load()))
        report.results.markIncomplete();
    report.results.listingGaps = report.listingGaps;
    if (!options.exportPath.empty()) {
        exporting::ExportFormat fmt = options.exportFormat == exporting::ExportFormat::Auto
                                          ? exporting::InferFormat(options.exportPath)
                                          : options.exportFormat;
        std::wstring werr;
        const bool ok = fmt == exporting::ExportFormat::Json
                            ? exporting::WriteJson(options.exportPath, report.results,
                                                   report.dirTiming, report.hashCacheHits,
                                                   report.verify, werr, options.mode, report.modeUsed)
                            : exporting::WriteCsv(options.exportPath, report.results, werr);
        report.exportWritten = ok;
        report.exportError = std::move(werr);
    }

    if (options.onProgress) {
        ScanProgress p;
        p.phase = ScanPhase::Done;
        p.files = report.results.stats.sourceFiles;
        p.dirs = report.results.stats.sourceDirs;
        options.onProgress(p);
    }

    const double t3 = NowSeconds();
    report.secondsDestinationPass = t3 - t0 - report.secondsEnumerateSource -
                                    report.secondsHashing;
    report.secondsTotal = t3 - t0;
    if (report.usedSession)
        report.sessionTotalMillis =
            resumePrevMillis + static_cast<uint64_t>(report.secondsTotal * 1000.0);

    if (hashProf) hashProf->Finalize(report.hashProfile);

    return report;
}

} // namespace bv
