#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "Comparison/ClassifyUtil.h"
#include "Comparison/ComparisonResult.h"
#include "Comparison/ConcurrentSink.h"
#include "Comparison/HashPhase.h"
#include "Comparison/MatchTable.h"
#include "Comparison/RowCapture.h"
#include "Comparison/ScanMode.h"
#include "Filesystem/FileEnumerator.h"
#include "Filesystem/FileIndex.h"
#include "Hashing/HashCache.h"
#include "Profiling/HashProfile.h"
#include "Threading/ThreadPool.h"

namespace bv {

// Compares two trees concurrently: worker A enumerates the source, worker B the
// destination; the two streams are paired through a sharded MatchTable and each
// matched pair is classified immediately (atomic stats, thread-safe problems).
// There is no global lock: only the per-shard locks (match-and-remove) and a
// small lock on the problems vector are ever taken.
//
// Source policies:
//   - Live: A enumerates the source device; in Content mode the source files
//     are hashed after enumeration.
//   - FromIndex: A feeds an already-loaded FileIndex (snapshot / --compare),
//     and source digests come from the index, so the source device is never
//     touched (offline verification).
//
// Memory bound: the match table throttles a side that runs ahead of the other; a
// device can never push its entries arbitrarily far past what the other device
// has produced. Content verification overlaps with enumeration: pending same-size
// pairs are submitted to the caller's pool as they accumulate, and the number of
// in-flight SHA-256 tasks is bounded so a fast scanner cannot flood the queue.
//
// Outcome gating: Missing/Extra are reported only when both sides succeeded and
// no cancellation happened. If a side fails (e.g. an MFT scan goes incomplete
// after emitting entries), matched pairs already classified are retained but
// nothing is reported as missing/extra -- a partial enumeration must never
// fabricate missing/extra verdicts.
class ConcurrentComparer {
public:
    enum class SourceKind : uint8_t { Live, FromIndex };
    enum class WorkerStatus : uint8_t { Success, Failed, Cancelled };

    struct Result {
        std::wstring backendA, backendB;
        ResultSet results;
        WorkerStatus sourceStatus = WorkerStatus::Failed;
        WorkerStatus destinationStatus = WorkerStatus::Failed;
        // Human-readable notices for the user: e.g. "MFT non utilizzabile su 'C:';
        // ripiego su Win32". Empty when nothing noteworthy happened.
        std::vector<std::wstring> notes;
        std::vector<std::wstring> gapDirs;
    };

    using ProgressCallback =
        std::function<void(uint64_t files, uint64_t dirs, uint64_t bytes,
                           const std::wstring& currentPath)>;
    using HashProgressCallback = std::function<void(uint64_t done, uint64_t total)>;
    using EnumeratorFactory = std::function<std::unique_ptr<IFileEnumerator>()>;

    // One entry in a side's enumeration plan: a named back-end (e.g. "MFT",
    // "Win32") plus the factory that builds it. The name is used only for the
    // user-facing fallback notice.
    struct EnumeratorStep {
        std::wstring name;
        EnumeratorFactory factory;
    };

    // `acceptMft` allows the MFT scanner on each local NTFS root (with automatic
    // Win32 fallback only when the MFT fails before emitting any entry).
    // `fromIndex` is required when sourceKind == FromIndex and ignored otherwise.
    // `profiler` (optional) collects content-hash timing/concurrency metrics.
    // `dirTiming` (optional) collects slowest-directories tops: per-side
    // listing sinks for the enumerators plus the shared hash-time sink.
    // Owned by the caller (ScanController); must outlive run().
    // `verify` is the run-resolved content level (never Random): partial
    // reads apply only when the controller allowed them for this run.
    ConcurrentComparer(bool caseSensitive, ScanMode mode, bool acceptMft,
                       std::wstring sourceRoot, std::wstring destRoot, SourceKind sourceKind,
                       FileIndex* fromIndex, const std::atomic_bool* cancel = nullptr,
                       profiling::HashProfiler* profiler = nullptr,
                       profiling::RunDirTiming* dirTiming = nullptr,
                       ContentVerifyLevel verify = ContentVerifyLevel{})
        : caseSensitive_(caseSensitive), mode_(mode), acceptMft_(acceptMft),
          sourceRoot_(std::move(sourceRoot)), destRoot_(std::move(destRoot)),
          sourceKind_(sourceKind), fromIndex_(fromIndex), cancel_(cancel),
          profile_(profiler), dirTiming_(dirTiming), verify_(verify) {}

    // Real-world entry: builds the per-side enumerator plan from `acceptMft`.
    Result run(ThreadPool& hashPool, const ProgressCallback& onProgress = {},
               const HashProgressCallback& onHashProgress = {},
               hashing::HashCache* cache = nullptr);

    // Test entry: enumerators come from the supplied factories (in order of
    // preference). A side moves to the next factory only when the current one
    // failed before emitting any entry -- this models the MFT -> Win32 fallback
    // and lets tests drive both discovery orders deterministically.
    Result runWithFactories(EnumeratorFactory sourceFactory, EnumeratorFactory destFactory,
                            ThreadPool& hashPool, const ProgressCallback& onProgress = {},
                            const HashProgressCallback& onHashProgress = {},
                            hashing::HashCache* cache = nullptr);

    // Same, with a whole fallback chain per side (a vector of factories tried in
    // order). Used by tests to model the MFT -> Win32 fallback explicitly.
    Result runWithFactories(std::vector<EnumeratorFactory> sourceFactories,
                            std::vector<EnumeratorFactory> destFactories,
                            ThreadPool& hashPool, const ProgressCallback& onProgress = {},
                            const HashProgressCallback& onHashProgress = {},
                            hashing::HashCache* cache = nullptr);

    // Named back-end step for runWithNamedFactories (user-facing fallback notes
    // use `name`, e.g. "MFT"/"Win32").
    struct NamedFactory {
        std::wstring name;
        EnumeratorFactory factory;
    };
    // Same as above, with explicit step names (used by the resume path, which
    // wraps live back-ends in filters but must keep production-quality notes).
    Result runWithNamedFactories(std::vector<NamedFactory> sourceFactories,
                                 std::vector<NamedFactory> destFactories,
                                 ThreadPool& hashPool,
                                 const ProgressCallback& onProgress = {},
                                 const HashProgressCallback& onHashProgress = {},
                                 hashing::HashCache* cache = nullptr);

    size_t cacheHits() const { return cacheHits_.load(std::memory_order_relaxed); }
    // Live table for progress observation (gauges only, never mutated here):
    // set while the workers run, cleared after join. Valid only between those
    // points; progress callbacks fire solely inside that window, so every read
    // through this pointer observes a live table.
    const MatchTable* matchTable() const {
        return activeTable_.load(std::memory_order_acquire);
    }

    // Finalized-row observer for session capture (see RowCapture.h). Null by
    // default (zero overhead); when set, every finalized row -- matched pairs
    // (identicals included), hashed outcomes and Missing/Extra rows -- is
    // reported with the entries it was computed from. Must outlive run().
    void setRowSink(IRowSink* sink) { rowSink_ = sink; }

private:
    struct WorkerState {
        std::wstring backend;
        uint64_t lastFiles = 0; // per-worker cumulative progress baselines
        uint64_t lastDirs = 0;
        uint64_t lastBytes = 0;
    };

    // Outcome of a single enumerator run, used to decide the fallback
    // explicitly instead of inferring it from an entry count.
    enum class EnumAttemptResult : uint8_t {
        Finished,          // enumerator returned success
        Cancelled,         // cancellation requested before/during the walk
        FailedWithEntries, // failed AFTER emitting entries: too late to fall back
        FailedEmpty,       // failed BEFORE emitting any entry: safe to fall back
    };

    // Result of one enumerator attempt: why it stopped plus every error it
    // reported along the way. Errors are STAGED here instead of being written
    // straight into the result sink so a discarded attempt (FailedEmpty followed
    // by a fallback) cannot leave stale permanent results behind.
    struct EnumAttempt {
        EnumAttemptResult result = EnumAttemptResult::FailedEmpty;
        std::vector<ScanError> errors;
        std::vector<std::wstring> gapDirs;
    };

    Result runImpl(std::vector<EnumeratorStep> sourceSteps, std::vector<EnumeratorStep> destSteps,
                   ThreadPool& hashPool, const ProgressCallback& onProgress,
                   const HashProgressCallback& onHashProgress, hashing::HashCache* cache);
    WorkerStatus runEnumWorker(int side, const std::vector<EnumeratorStep>& steps,
                               MatchTable& table, ConcurrentSink& sink,
                               std::vector<ContentCandidate>& candidates, WorkerState& state,
                               std::vector<std::wstring>& notes,
                               std::vector<std::wstring>& gapDirs);
    WorkerStatus runIndexWorker(MatchTable& table, ConcurrentSink& sink,
                                std::vector<ContentCandidate>& candidates);
    // Runs one enumerator to completion and reports WHY it stopped; emits
    // progress and classifies entries through the table. Errors reported by the
    // enumerator are collected in the returned EnumAttempt (not written to the
    // sink): the caller decides whether the attempt's outcome is retained.
    EnumAttempt runOneStep(int side, const std::wstring& root, IFileEnumerator& enumerator,
                           MatchTable& table, ConcurrentSink& sink,
                           std::vector<ContentCandidate>& candidates, WorkerState& state);
    void onEntry(int side, FileEntry e, MatchTable& table, ConcurrentSink& sink,
                 std::vector<ContentCandidate>& candidates);
    void onError(const ScanError& err, ConcurrentSink& sink, const std::wstring& root);
    // Writes a retained attempt's staged errors into the sink (a real outcome:
    // success, incomplete scan, cancellation, or terminal failure). `root` is
    // the side's root the errors were reported on (source or destination).
    void flushErrors(const std::vector<ScanError>& errors, ConcurrentSink& sink,
                     const std::wstring& root);
    // Turns an ABANDONED attempt's errors into user-facing notes: the attempt
    // was fully discarded in favour of a later back-end, so its errors must not
    // survive as permanent results, but the reason is still worth reporting.
    void noteAbandonedErrors(const std::vector<ScanError>& errors,
                             std::vector<std::wstring>& notes);
    void finalizeMissingExtra(MatchTable& table, ResultSet& out,
                              const std::vector<std::wstring>& gapDirs);
    void sortProblems(ResultSet& out);
    // Content mode: hashes pending same-size pairs through the shared pool as
    // soon as a full batch accumulates (overlapping hashing with enumeration),
    // and drains whatever remains at finalization. Before each batch the pool is
    // asked to wait until the number of outstanding tasks drops below
    // kHashMaxOutstanding; the workers only block when the queue is genuinely
    // backed up, so overlap is kept without ever stalling enumeration for a whole
    // batch. The submitted tasks update hashDone_ as they finish.
    void FlushHashCandidates(std::vector<ContentCandidate>& pending, int side,
                             ConcurrentSink& sink);

    bool caseSensitive_;
    ScanMode mode_;
    bool acceptMft_;
    std::wstring sourceRoot_;
    std::wstring destRoot_;
    SourceKind sourceKind_;
    FileIndex* fromIndex_;
    const std::atomic_bool* cancel_;

    std::atomic<size_t> cacheHits_{0};
    std::atomic<const MatchTable*> activeTable_{nullptr};
    std::atomic<uint64_t> totalFiles_{0};
    std::atomic<uint64_t> totalDirs_{0};
    std::atomic<uint64_t> totalBytes_{0};
    ProgressCallback onProgress_;
    HashProgressCallback onHashProgress_;

    // Content-hash overlap context, set once in runImpl before any worker starts
    // and only read afterwards (the atomics below are written by the workers and
    // the final drain). kHashBatchSize bounds how many candidates a worker
    // carries between flushes; kHashMaxOutstanding bounds the in-flight tasks in
    // the pool across both workers.
    static constexpr size_t kHashBatchSize = 256;
    static constexpr size_t kHashMaxOutstanding = 1024;
    ThreadPool* hashPool_ = nullptr;
    bool offlineSource_ = false; // source digests come from fromIndex_
    hashing::HashCache* cache_ = nullptr;
    std::atomic<uint64_t> hashDone_{0};       // candidates hashed so far (tasks)
    std::atomic<uint64_t> totalCandidates_{0}; // candidates discovered so far
    // Serializes onHashProgress_ invocations: both workers and the final drain
    // can emit hash progress from different threads.
    std::mutex hashProgressMutex_;
    IRowSink* rowSink_ = nullptr; // optional finalized-row observer (session capture)
    profiling::HashProfiler* profile_ = nullptr; // optional content-hash profiler
    profiling::RunDirTiming* dirTiming_ = nullptr; // optional slowest-dirs sinks
    ContentVerifyLevel verify_; // resolved run level (default: full Content)
    // Cached copy of (profile_ != null && profile_->enabled()) taken once in
    // runImpl, so the per-entry emit timing adds a single branch when profiling
    // is off and never calls QpcNow in a normal scan.
    bool profileEnabled_ = false;
};

} // namespace bv
