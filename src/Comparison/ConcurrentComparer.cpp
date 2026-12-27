#include "Comparison/ConcurrentComparer.h"

#include <algorithm>
#include <system_error>
#include <thread>
#include <utility>

#include "Filesystem/MftEnumerator.h"
#include "Filesystem/PathUtil.h"
#include "Filesystem/Win32Enumerator.h"

namespace bv {

namespace {

constexpr uint32_t kWinErrorAccessDenied = 5; // ERROR_ACCESS_DENIED

std::wstring CanonicalKey(const std::wstring& relativePath, bool caseSensitive) {
    return caseSensitive ? relativePath : pathutil::FoldForCompare(relativePath);
}

std::unique_ptr<IFileEnumerator> MakeWin32() {
    return std::unique_ptr<IFileEnumerator>(new Win32Enumerator());
}
std::unique_ptr<IFileEnumerator> MakeMft() {
    return std::unique_ptr<IFileEnumerator>(new MftEnumerator());
}

} // namespace

ConcurrentComparer::Result ConcurrentComparer::run(
    ThreadPool& hashPool, const ProgressCallback& onProgress,
    const HashProgressCallback& onHashProgress, hashing::HashCache* cache) {
    std::vector<EnumeratorStep> srcSteps;
    std::vector<EnumeratorStep> dstSteps;
    if (acceptMft_) {
        srcSteps = {{L"MFT", MakeMft}, {L"Win32", MakeWin32}};
        dstSteps = {{L"MFT", MakeMft}, {L"Win32", MakeWin32}};
    } else {
        srcSteps = {{L"Win32", MakeWin32}};
        dstSteps = {{L"Win32", MakeWin32}};
    }
    return runImpl(std::move(srcSteps), std::move(dstSteps), hashPool, onProgress, onHashProgress,
                   cache);
}

ConcurrentComparer::Result ConcurrentComparer::runWithFactories(
    EnumeratorFactory sourceFactory, EnumeratorFactory destFactory, ThreadPool& hashPool,
    const ProgressCallback& onProgress, const HashProgressCallback& onHashProgress,
    hashing::HashCache* cache) {
    std::vector<EnumeratorStep> src;
    src.push_back({L"factory", std::move(sourceFactory)});
    std::vector<EnumeratorStep> dst;
    dst.push_back({L"factory", std::move(destFactory)});
    return runImpl(std::move(src), std::move(dst), hashPool, onProgress, onHashProgress, cache);
}

ConcurrentComparer::Result ConcurrentComparer::runWithFactories(
    std::vector<EnumeratorFactory> sourceFactories,
    std::vector<EnumeratorFactory> destFactories, ThreadPool& hashPool,
    const ProgressCallback& onProgress, const HashProgressCallback& onHashProgress,
    hashing::HashCache* cache) {
    std::vector<NamedFactory> src;
    std::vector<NamedFactory> dst;
    for (size_t i = 0; i < sourceFactories.size(); ++i) {
        src.push_back({L"factory-" + std::to_wstring(i), std::move(sourceFactories[i])});
    }
    for (size_t i = 0; i < destFactories.size(); ++i) {
        dst.push_back({L"factory-" + std::to_wstring(i), std::move(destFactories[i])});
    }
    return runWithNamedFactories(std::move(src), std::move(dst), hashPool, onProgress,
                                 onHashProgress, cache);
}

ConcurrentComparer::Result ConcurrentComparer::runWithNamedFactories(
    std::vector<NamedFactory> sourceFactories, std::vector<NamedFactory> destFactories,
    ThreadPool& hashPool, const ProgressCallback& onProgress,
    const HashProgressCallback& onHashProgress, hashing::HashCache* cache) {
    std::vector<EnumeratorStep> src;
    std::vector<EnumeratorStep> dst;
    for (auto& f : sourceFactories) src.push_back({std::move(f.name), std::move(f.factory)});
    for (auto& f : destFactories) dst.push_back({std::move(f.name), std::move(f.factory)});
    return runImpl(std::move(src), std::move(dst), hashPool, onProgress, onHashProgress, cache);
}

ConcurrentComparer::Result ConcurrentComparer::runImpl(
    std::vector<EnumeratorStep> sourceSteps, std::vector<EnumeratorStep> destSteps,
    ThreadPool& hashPool, const ProgressCallback& onProgress,
    const HashProgressCallback& onHashProgress, hashing::HashCache* cache) {
    onProgress_ = onProgress;
    onHashProgress_ = onHashProgress;
    cacheHits_.store(0, std::memory_order_relaxed);
    totalFiles_.store(0, std::memory_order_relaxed);
    totalDirs_.store(0, std::memory_order_relaxed);
    totalBytes_.store(0, std::memory_order_relaxed);

    // Profiling-only: remember whether the hash profiler is active so the emit
    // timing below costs a single branch (never a QPC read) when it is off.
    profileEnabled_ = (profile_ != nullptr) && profile_->enabled();

    // Content-hash overlap context for the workers (set before they start, then
    // only read, except for the two atomic counters).
    hashPool_ = &hashPool;
    offlineSource_ = (sourceKind_ == SourceKind::FromIndex);
    cache_ = cache;
    hashDone_.store(0, std::memory_order_relaxed);
    totalCandidates_.store(0, std::memory_order_relaxed);

    MatchTable table(6);
    table.setCancel(cancel_); // set once here, before any worker starts (see setCancel)
    // Publish the table for live progress gauges; cleared at the end so no
    // reader can ever observe a destroyed table.
    ConcurrentSink sink;
    std::vector<ContentCandidate> candidatesA;
    std::vector<ContentCandidate> candidatesB;
    WorkerState stateA;
    WorkerState stateB;
    WorkerStatus sourceStatus = WorkerStatus::Failed;
    WorkerStatus destStatus = WorkerStatus::Failed;
    // Each worker appends to its own vector; they are merged after join, so the
    // notes need no locking.
    std::vector<std::wstring> notesA;
    std::vector<std::wstring> notesB;
    std::vector<std::wstring> gapsA, gapsB;

    // On any exceptional exit, outstanding jobs still need the sink and table.
    struct Drain {
        ThreadPool& pool;
        std::atomic<const MatchTable*>& active;
        ~Drain() { pool.waitAll(); active.store(nullptr, std::memory_order_release); }
    } drain{hashPool, activeTable_};
    activeTable_.store(&table, std::memory_order_release);
    auto readA = [&] {
        try {
            if (sourceKind_ == SourceKind::FromIndex)
                sourceStatus = runIndexWorker(table, sink, candidatesA);
            else
                sourceStatus = runEnumWorker(0, sourceSteps, table, sink, candidatesA, stateA,
                                             notesA, gapsA);
        } catch (...) {
            table.setSideDone(0);
            notesA.push_back(L"Enumerazione A interrotta per un errore interno.");
        }
    };
    auto readB = [&] {
        try {
            destStatus = runEnumWorker(1, destSteps, table, sink, candidatesB, stateB, notesB, gapsB);
        } catch (...) {
            table.setSideDone(1);
            notesB.push_back(L"Enumerazione B interrotta per un errore interno.");
        }
    };
    std::thread workerA(readA);
    std::thread workerB;
    try {
        workerB = std::thread(readB);
    } catch (const std::system_error&) {
        // Run B on this thread so a throttled A can always make progress.
        readB();
    }
    if (workerB.joinable()) workerB.join();
    workerA.join();

    Result r;
    r.backendA = stateA.backend;
    r.backendB = stateB.backend;
    r.sourceStatus = sourceStatus;
    r.destinationStatus = destStatus;
    r.notes.reserve(notesA.size() + notesB.size());
    for (auto& n : notesA) r.notes.push_back(std::move(n));
    for (auto& n : notesB) r.notes.push_back(std::move(n));
    r.gapDirs = std::move(gapsA);
    r.gapDirs.insert(r.gapDirs.end(), gapsB.begin(), gapsB.end());

    const bool clean = sourceStatus == WorkerStatus::Success && destStatus == WorkerStatus::Success;
    ResultSet post; // results produced after both workers have stopped (missing/extra)

    if (clean) {
        if (mode_ == ScanMode::Content) {
            // Full batches were hashed while the workers were still enumerating;
            // flush whatever is left. The submitted tasks run asynchronously; the
            // final waitAll below guarantees that none can still touch the sink
            // when it is taken.
            FlushHashCandidates(candidatesA, 0, sink);
            FlushHashCandidates(candidatesB, 1, sink);
        }
        finalizeMissingExtra(table, post, r.gapDirs);
    }

    // No submitted hash task may still be running when the sink is taken.
    hashPool.waitAll();

    // Final progress: after waitAll every discovered candidate has been hashed,
    // so done == total. Only emitted for a clean Content run; otherwise the
    // count would legitimately be partial because leftovers were never hashed.
    if (clean && mode_ == ScanMode::Content && onHashProgress_) {
        std::lock_guard<std::mutex> lk(hashProgressMutex_);
        onHashProgress_(hashDone_.load(std::memory_order_relaxed),
                        totalCandidates_.load(std::memory_order_relaxed));
    }

    r.results = sink.take();
    r.results.stats += post.stats;
    for (FileResult& p : post.problems) r.results.problems.push_back(std::move(p));
    if (!clean || !r.gapDirs.empty()) r.results.markIncomplete();
    sortProblems(r.results);
    return r;
}

void ConcurrentComparer::onEntry(int side, FileEntry e, MatchTable& table, ConcurrentSink& sink,
                                 std::vector<ContentCandidate>& candidates) {
    // Profiling-only window over this callback (goes to HashProfiler::NoteEmit).
    // Active only when profileEnabled_; otherwise a single always-false branch.
    const bool prof = profileEnabled_;
    uint64_t emitT0 = 0, bpTicks = 0;
    if (prof) emitT0 = profiling::QpcNow();
    auto& stats = sink.stats();
    const auto inc = [&stats](std::atomic<uint64_t>& c) {
        c.fetch_add(1, std::memory_order_relaxed);
    };
    if (e.isDirectory) {
        inc(side == 0 ? stats.sourceDirs : stats.destDirs);
    } else {
        inc(side == 0 ? stats.sourceFiles : stats.destFiles);
        (side == 0 ? stats.bytesSource : stats.bytesDest)
            .fetch_add(e.size, std::memory_order_relaxed);
    }

    const std::wstring key = CanonicalKey(e.relativePath, caseSensitive_);
    FileEntry peer;
    const MatchTable::Outcome outcome = table.insert(key, side, std::move(e), peer);
    if (outcome != MatchTable::Outcome::Matched) {
        if (prof) {
            profile_->NoteEmit(static_cast<profiling::Side>(side),
                               profiling::QpcNow() - emitT0, 0);
        }
        return;
    }

    // The shard lock is released: classify outside any table lock.
    FileEntry src;
    FileEntry dst;
    if (side == 0) {
        src = std::move(e);
        dst = std::move(peer);
    } else {
        src = std::move(peer);
        dst = std::move(e);
    }
    const bool addedCandidate = ClassifyMatched(src, dst, mode_, sink, candidates,
                                                  destRoot_, sourceRoot_, rowSink_);
    if (addedCandidate) {
        totalCandidates_.fetch_add(1, std::memory_order_relaxed);
        // Once a full batch of same-size pairs has accumulated, push it to the
        // hash pool so SHA-256 work overlaps with the enumeration that is still
        // running (the other side, in a live-live scan). FlushHashCandidates
        // bounds the outstanding tasks instead of stopping the worker per batch,
        // and the submitted tasks count themselves done. Called from the worker
        // thread, never under a table shard lock.
        if (candidates.size() >= kHashBatchSize) {
            // The time this worker spends blocked in waitOutstandingBelow() (via
            // FlushHashCandidates) is hash-pool backpressure -- measured here so
            // it can be separated from the rest of the emit callback. Profiling-only.
            const uint64_t bpT0 = prof ? profiling::QpcNow() : 0;
            FlushHashCandidates(candidates, side, sink);
            if (prof) bpTicks = profiling::QpcNow() - bpT0;
        }
    }
    if (prof) {
        profile_->NoteEmit(static_cast<profiling::Side>(side),
                           profiling::QpcNow() - emitT0, bpTicks);
    }
}

void ConcurrentComparer::FlushHashCandidates(std::vector<ContentCandidate>& pending, int side,
                                             ConcurrentSink& sink) {
    while (!pending.empty()) {
        // Backpressure without stalling enumeration for a whole batch: block
        // only while the pool is genuinely backed up (kHashMaxOutstanding is the
        // pool-wide bound shared by both workers, so a fast scanner can never
        // flood the queue). Safe from any worker thread; never blocks forever
        // because hash tasks always terminate on their own.
        hashPool_->waitOutstandingBelow(kHashMaxOutstanding);
        const size_t n = std::min(kHashBatchSize, pending.size());
        const size_t start = pending.size() - n;
        std::vector<ContentCandidate> batch(pending.begin() + start, pending.end());
        pending.resize(start);
        SubmitHashCandidates(batch, *hashPool_, offlineSource_,
                             offlineSource_ ? fromIndex_ : nullptr, sourceRoot_, destRoot_, sink,
                             cancel_, cache_, cacheHits_, &hashDone_, profile_,
                             static_cast<profiling::Side>(side),
                             dirTiming_ ? &dirTiming_->hash : nullptr, verify_, rowSink_);
        // The submitted tasks count themselves done as they finish; report
        // completion so far so progress keeps moving while the workers are still
        // enumerating.
        if (onHashProgress_) {
            std::lock_guard<std::mutex> lk(hashProgressMutex_);
            onHashProgress_(hashDone_.load(std::memory_order_relaxed),
                            totalCandidates_.load(std::memory_order_relaxed));
        }
    }
}

void ConcurrentComparer::onError(const ScanError& err, ConcurrentSink& sink,
                                   const std::wstring& root) {
    FileResult r;
    r.isDirectory = true; // errors occur on directories we cannot read
    r.fullPath = pathutil::MakeAbsolute(root, err.path);
    r.relativePath = err.path;
    r.errorMessage = err.lostDevice
                         ? std::wstring(L"dispositivo scollegato durante l'operazione (riverificare)")
                         : err.message;
    auto& stats = sink.stats();
    if (err.winError == kWinErrorAccessDenied) {
        r.status = Status::AccessDenied;
        stats.accessDenied.fetch_add(1, std::memory_order_relaxed);
    } else {
        r.status = Status::ReadError;
        stats.readErrors.fetch_add(1, std::memory_order_relaxed);
    }
    sink.addProblem(std::move(r));
}

ConcurrentComparer::WorkerStatus ConcurrentComparer::runEnumWorker(
    int side, const std::vector<EnumeratorStep>& steps, MatchTable& table,
    ConcurrentSink& sink, std::vector<ContentCandidate>& candidates, WorkerState& state,
    std::vector<std::wstring>& notes, std::vector<std::wstring>& gapDirs) {
    const std::wstring& root = (side == 0) ? sourceRoot_ : destRoot_;
    const std::wstring sideName = (side == 0) ? L"sorgente" : L"destinazione";

    for (size_t idx = 0; idx < steps.size(); ++idx) {
        const EnumeratorStep& step = steps[idx];
        if (cancel_ && cancel_->load(std::memory_order_relaxed)) {
            table.setSideDone(side);
            return WorkerStatus::Cancelled;
        }

        std::unique_ptr<IFileEnumerator> enumerator = step.factory();
        if (!enumerator) {
            if (idx + 1 < steps.size()) {
                notes.push_back(L"backend '" + step.name + L"' non disponibile su '" + root +
                                L"' (" + sideName + L"); uso '" + steps[idx + 1].name + L"'");
                continue;
            }
            break; // no step left to build: falls through to Failed below
        }

        state.backend = step.name;
        const EnumAttempt attempt =
            runOneStep(side, root, *enumerator, table, sink, candidates, state);
        switch (attempt.result) {
            case EnumAttemptResult::Finished:
                flushErrors(attempt.errors, sink, root);
                gapDirs.insert(gapDirs.end(), attempt.gapDirs.begin(), attempt.gapDirs.end());
                table.setSideDone(side);
                return WorkerStatus::Success;
            case EnumAttemptResult::Cancelled:
                flushErrors(attempt.errors, sink, root);
                table.setSideDone(side);
                return WorkerStatus::Cancelled;
            case EnumAttemptResult::FailedWithEntries:
                // Entries already streamed into the table may have matched the
                // other side: falling back would double-count them or fabricate
                // verdicts, so the side is marked failed and nothing is reported
                // as missing/extra. The attempt is retained (it is the final
                // outcome), so its errors describe a real, incomplete scan.
                flushErrors(attempt.errors, sink, root);
                notes.push_back(L"backend '" + step.name + L"' su '" + root + L"' (" +
                                sideName +
                                L") ha prodotto un albero incompleto; il confronto e "
                                L"incompleto (le voci gia emesse restano valide)");
                table.setSideDone(side);
                return WorkerStatus::Failed;
            case EnumAttemptResult::FailedEmpty:
                // Clean pre-stream failure (root inaccessible, volume not NTFS,
                // no privileges): safe to try the next back-end. The whole attempt
                // is discarded, so its staged errors must NOT survive as
                // permanent results; keep them only as diagnostic notes.
                if (idx + 1 < steps.size()) {
                    noteAbandonedErrors(attempt.errors, notes);
                    notes.push_back(L"backend '" + step.name + L"' non utilizzabile su '" + root +
                                    L"' (" + sideName + L"); ripiego su '" +
                                    steps[idx + 1].name + L"'");
                    continue;
                }
                // No fallback left: the attempt IS the final outcome, and its
                // errors are the only explanation for the failure: keep them.
                flushErrors(attempt.errors, sink, root);
                break; // falls through to Failed below
        }
    }

    table.setSideDone(side);
    return cancel_ && cancel_->load(std::memory_order_relaxed) ? WorkerStatus::Cancelled
                                                               : WorkerStatus::Failed;
}

ConcurrentComparer::EnumAttempt ConcurrentComparer::runOneStep(
    int side, const std::wstring& root, IFileEnumerator& enumerator, MatchTable& table,
    ConcurrentSink& sink, std::vector<ContentCandidate>& candidates, WorkerState& state) {
    bool emitted = false;
    // Errors are staged here, NOT pushed into the sink: whether they are kept
    // (success/incomplete/terminal failure) or discarded (fallback) is decided
    // by the caller once the attempt's outcome is known.
    std::vector<ScanError> stagedErrors;
    // Per-side listing sink for the slowest-directories feature (no-op when
    // no timing state was provided; test doubles ignore it via the default).
    if (dirTiming_) {
        enumerator.setDirListSink(side == 0 ? &dirTiming_->a : &dirTiming_->b);
    }
    const bool ok = enumerator.enumerate(
        root,
        [&](FileEntry&& e) -> bool {
            if (cancel_ && cancel_->load(std::memory_order_relaxed)) {
                return false; // stop this side early (same as the serial path)
            }
            emitted = true;
            onEntry(side, std::move(e), table, sink, candidates);
            return true;
        },
        [&](const ScanError& err) { stagedErrors.push_back(err); },
        [&](uint64_t files, uint64_t dirs, uint64_t bytes, const std::wstring& path) {
            totalFiles_.fetch_add(files - state.lastFiles, std::memory_order_relaxed);
            state.lastFiles = files;
            totalDirs_.fetch_add(dirs - state.lastDirs, std::memory_order_relaxed);
            state.lastDirs = dirs;
            totalBytes_.fetch_add(bytes - state.lastBytes, std::memory_order_relaxed);
            state.lastBytes = bytes;
            if (onProgress_) {
                onProgress_(totalFiles_.load(std::memory_order_relaxed),
                            totalDirs_.load(std::memory_order_relaxed),
                            totalBytes_.load(std::memory_order_relaxed), path);
            }
        },
        cancel_);

    EnumAttempt out;
    // An enumerator that polls `cancel` itself may abort before the entry
    // callback ever fires and still return true; such a side was not scanned
    // and must be reported Cancelled, never as a clean Success.
    if (cancel_ && cancel_->load(std::memory_order_relaxed)) {
        out.result = EnumAttemptResult::Cancelled;
    } else if (ok && stagedErrors.empty()) {
        out.result = EnumAttemptResult::Finished;
    } else if (!stagedErrors.empty() &&
               std::all_of(stagedErrors.begin(), stagedErrors.end(),
                           [](const ScanError& e) { return e.subtreeOnly && !e.lostDevice; })) {
        out.result = EnumAttemptResult::Finished;
        for (const auto& e : stagedErrors) out.gapDirs.push_back(e.path);
    } else {
        out.result = emitted ? EnumAttemptResult::FailedWithEntries
                             : EnumAttemptResult::FailedEmpty;
    }
    out.errors = std::move(stagedErrors);
    return out;
}

void ConcurrentComparer::flushErrors(const std::vector<ScanError>& errors, ConcurrentSink& sink,
                                      const std::wstring& root) {
    for (const ScanError& e : errors) onError(e, sink, root);
}

void ConcurrentComparer::noteAbandonedErrors(const std::vector<ScanError>& errors,
                                             std::vector<std::wstring>& notes) {
    for (const ScanError& e : errors) {
        notes.push_back(L"  " + e.message);
    }
}

ConcurrentComparer::WorkerStatus ConcurrentComparer::runIndexWorker(
    MatchTable& table, ConcurrentSink& sink, std::vector<ContentCandidate>& candidates) {
    if (!fromIndex_->complete()) {
        table.setSideDone(0);
        return WorkerStatus::Failed;
    }
    const bool canceled = cancel_ && cancel_->load(std::memory_order_relaxed);
    if (!canceled) {
        for (const auto& kv : fromIndex_->entries()) {
            if (cancel_ && cancel_->load(std::memory_order_relaxed)) break;
            // Copy the entry; the index stays untouched (matches are side-removed
            // only from the table).
            onEntry(0, kv.second, table, sink, candidates);
        }
    }
    table.setSideDone(0);
    return cancel_ && cancel_->load(std::memory_order_relaxed) ? WorkerStatus::Cancelled
                                                              : WorkerStatus::Success;
}

void ConcurrentComparer::finalizeMissingExtra(MatchTable& table, ResultSet& out,
                                               const std::vector<std::wstring>& gapDirs) {
    const pathutil::ListingGaps gaps(gapDirs);

    std::vector<std::pair<std::wstring, FileEntry>> sourceItems;
    std::vector<std::pair<std::wstring, FileEntry>> destItems;
    sourceItems.reserve(table.pendingSideA());
    destItems.reserve(table.pendingSideB());
    table.drain([&](int side, FileEntry&& entry) {
        if (gaps.contains(entry.relativePath)) {
            ++out.stats.suppressedUnderGaps;
            return;
        }
        std::wstring key = CanonicalKey(entry.relativePath, caseSensitive_);
        (side == 0 ? sourceItems : destItems).emplace_back(std::move(key), std::move(entry));
    });
    auto byKey = [](const std::pair<std::wstring, FileEntry>& a,
                    const std::pair<std::wstring, FileEntry>& b) { return a.first < b.first; };
    std::sort(sourceItems.begin(), sourceItems.end(), byKey);
    std::sort(destItems.begin(), destItems.end(), byKey);

    std::vector<std::wstring> sourceKeys;
    sourceKeys.reserve(sourceItems.size());
    for (const auto& it : sourceItems) sourceKeys.push_back(it.first);

    const auto emitSingle = [&](Status verdict, const FileEntry& present, bool isDir) {
        if (!rowSink_) return;
        ClassifiedRow row;
        row.relativePath = present.relativePath;
        row.verdict = verdict;
        row.isDirectory = isDir;
        if (verdict == Status::Missing) {
            row.hasA = true;
            row.entryA = present;
        } else {
            row.hasB = true;
            row.entryB = present;
        }
        rowSink_->onRow(std::move(row));
    };

    // Missing: present only in source.
    for (const auto& it : sourceItems) {
        const FileEntry& e = it.second;
        if (e.isDirectory) {
            ++out.stats.missingDirs;
        } else {
            ++out.stats.missingFiles;
            FileResult r;
            r.status = Status::Missing;
            r.fullPath = pathutil::MakeAbsolute(sourceRoot_, e.relativePath);
            r.relativePath = e.relativePath;
            r.sizeSource = e.size;
            r.mtimeSource = e.lastWriteTime;
            r.isDirectory = false;
            r.reparseKind = e.reparseKind;
            r.srcIsDirectory = e.isDirectory;
            r.srcReparseKind = e.reparseKind; // destination absent
            out.problems.push_back(std::move(r));
            emitSingle(Status::Missing, e, false);
        }
    }
    // Report only empty missing directories (children are reported separately).
    for (const auto& it : sourceItems) {
        const FileEntry& e = it.second;
        if (!e.isDirectory) continue;
        if (pathutil::HasDescendant(sourceKeys, it.first)) continue;
        FileResult r;
        r.status = Status::Missing;
        r.fullPath = pathutil::MakeAbsolute(sourceRoot_, e.relativePath);
        r.relativePath = e.relativePath;
        r.isDirectory = true;
        r.reparseKind = e.reparseKind;
        r.mtimeSource = e.lastWriteTime;
        r.srcIsDirectory = true;
        r.srcReparseKind = e.reparseKind; // destination absent
        out.problems.push_back(std::move(r));
        emitSingle(Status::Missing, e, true);
    }

    // Extra: present only in destination. Extra directories whose whole subtree
    // is already reported are suppressed (same rule as before, applied before
    // pushing so the row observer only ever sees rows that survive).
    std::vector<std::wstring> extraFolded;
    extraFolded.reserve(destItems.size());
    for (const auto& it : destItems)
        extraFolded.push_back(pathutil::FoldForCompare(it.second.relativePath));
    std::sort(extraFolded.begin(), extraFolded.end());
    extraFolded.erase(std::unique(extraFolded.begin(), extraFolded.end()), extraFolded.end());
    for (const auto& it : destItems) {
        const FileEntry& e = it.second;
        if (e.isDirectory) {
            ++out.stats.extraDirs;
        } else {
            ++out.stats.extraFiles;
        }
        if (e.isDirectory &&
            pathutil::HasDescendant(extraFolded, pathutil::FoldForCompare(e.relativePath)))
            continue;
        FileResult r;
        r.status = Status::Extra;
        r.fullPath = pathutil::MakeAbsolute(destRoot_, e.relativePath);
        r.relativePath = e.relativePath;
        r.sizeDest = e.size;
        r.mtimeDest = e.lastWriteTime;
        r.isDirectory = e.isDirectory;
        r.reparseKind = e.reparseKind;
        r.dstIsDirectory = e.isDirectory; // source absent
        out.problems.push_back(std::move(r));
        emitSingle(Status::Extra, e, e.isDirectory);
    }
}

void ConcurrentComparer::sortProblems(ResultSet& out) {
    if (out.problems.size() < 2) return;
    std::vector<std::pair<std::wstring, FileResult>> items;
    items.reserve(out.problems.size());
    for (FileResult& r : out.problems) {
        items.emplace_back(CanonicalKey(r.relativePath, caseSensitive_), std::move(r));
    }
    std::sort(items.begin(), items.end(),
              [](const std::pair<std::wstring, FileResult>& a,
                 const std::pair<std::wstring, FileResult>& b) { return a.first < b.first; });
    out.problems.clear();
    out.problems.reserve(items.size());
    for (auto& it : items) out.problems.push_back(std::move(it.second));
}

} // namespace bv
