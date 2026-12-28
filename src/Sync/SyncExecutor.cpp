#include "Sync/SyncExecutor.h"

#include "Filesystem/PathUtil.h"
#include "Sync/SyncFs.h"
#include "Sync/SyncPath.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace bv {
namespace sync {

bool IsDiskFullCode(uint32_t code) {
    return code == ERROR_DISK_FULL || code == ERROR_HANDLE_DISK_FULL;
}

namespace {

bool WasCancelled(const std::atomic_bool* cancel) {
    return cancel && cancel->load(std::memory_order_relaxed);
}

bool IsCancelCode(DWORD code, const std::atomic_bool* cancel) {
    return code == ERROR_REQUEST_ABORTED && WasCancelled(cancel);
}

SyncActionResult Fail(SyncOp op, const std::wstring& rel, const std::wstring& msg) {
    SyncActionResult r;
    r.op = op;
    r.relativePath = rel;
    r.message = msg;
    return r;
}

SyncActionResult Done(SyncOp op, const std::wstring& rel, const std::wstring& msg = {}) {
    SyncActionResult r;
    r.op = op;
    r.relativePath = rel;
    r.ok = true;
    r.message = msg;
    return r;
}

SyncActionResult Skip(SyncOp op, const std::wstring& rel, const std::wstring& msg) {
    SyncActionResult r;
    r.op = op;
    r.relativePath = rel;
    r.skipped = true;
    r.message = msg;
    return r;
}

bool EnsureParentDirs(const SyncPlan& plan, const std::wstring& dstAbs,
                      std::wstring& error, uint32_t* winError = nullptr) {
    const size_t slash = dstAbs.find_last_of(L'\\');
    if (slash == std::wstring::npos) {
        error = L"percorso senza cartella: " + dstAbs;
        return false;
    }
    return CreateDirAll(plan.destRoot, dstAbs.substr(0, slash == 2 ? 3 : slash), error, winError);
}

SyncActionResult RunCopy(const SyncPlan& plan, const SyncAction& a,
                         const std::wstring& srcAbs, const std::wstring& dstAbs,
                          const std::atomic_bool* cancel,
                          const std::function<void()>& onStagedChunkHashed) {
    std::wstring err;
    uint32_t winError = 0;
    if (!EnsureParentDirs(plan, dstAbs, err, &winError)) {
        SyncActionResult r = Fail(a.op, a.relativePath, err);
        r.winError = winError;
        return r;
    }
    if (!CopyFileStaged(plan.sourceRoot, srcAbs, plan.destRoot, dstAbs, a, cancel, err,
                        &winError, onStagedChunkHashed, plan.forceFlush)) {
        SyncActionResult r = Fail(a.op, a.relativePath, err);
        r.winError = winError;
        if (IsCancelCode(winError, cancel)) {
            r.cancelled = true;
            return r;
        }
        return r;
    }
    return Done(a.op, a.relativePath);
}

SyncActionResult RunLink(const SyncPlan& plan, const SyncAction& a,
                         const std::wstring& srcAbs, const std::wstring& dstAbs,
                         const std::atomic_bool* cancel) {
    // ReadLinkTarget alone cannot distinguish file and directory symlinks.
    std::wstring target = ReadLinkTarget(srcAbs);
    if (target.empty() || !MatchesEntry(srcAbs, a.source)) {
        return Fail(a.op, a.relativePath, L"target del link sorgente illeggibile: " + srcAbs);
    }
    // Junctions need absolute targets; a relative one cannot be materialized.
    if (a.source.kind == ReparseKind::Junction && !(target.size() >= 2 && target[1] == L':')) {
        return Fail(a.op, a.relativePath,
                    L"junction con target relativo non creabile: " + srcAbs);
    }
    std::wstring chainWhy = CheckParentChain(plan.sourceRoot, srcAbs);
    if (!chainWhy.empty()) {
        return Fail(a.op, a.relativePath, L"sorgente non raggiungibile in sicurezza: " +
                                              chainWhy);
    }
    std::wstring err;
    uint32_t code = 0;
    const auto failure = [&](const std::wstring& message) {
        auto result = Fail(a.op, a.relativePath, message);
        result.winError = code;
        result.cancelled = WasCancelled(cancel);
        return result;
    };
    if (!EnsureParentDirs(plan, dstAbs, err, &code)) return failure(err);
    // Delete-first replace (documented limit): the old object is removed and
    // the new link is created from the fresh live target. If creation fails,
    // the destination stays absent with a clear error: re-running the sync
    // recreates it (the row becomes Missing). No temp-link dance: Windows
    // offers no reliable atomic link swap across symlink/junction/dir kinds.
    if (!MatchesEntry(dstAbs, a.destination) || WasCancelled(cancel))
        return failure(L"destinazione cambiata o operazione annullata");
    if (a.destination.present && !DeletePlannedLeaf(plan.destRoot, dstAbs, a.destination, err))
        return Fail(a.op, a.relativePath, err);
    target = RebaseLinkTargetForWrite(target, plan.sourceRoot, plan.destRoot);
    if (!CreateLink(dstAbs, target, a.source.kind, err, &code)) {
        return failure(L"creazione link fallita (ripetere il confronto): " + err);
    }
    return Done(a.op, a.relativePath);
}

} // namespace

SyncReport ExecutePlan(const SyncPlan& plan, const std::atomic_bool* cancel,
                        const SyncProgressFn& onProgress,
                        const std::function<void()>& onStagedChunkHashed,
                        decltype(&FreeBytesOnVolume) querySpace) {
    SyncReport report;
    const size_t total = plan.actions.size();
    if (total) {
        const auto why = pathutil::LiveRootError(plan.sourceRoot, plan.destRoot);
        if (!why.empty()) {
            report.rootsRejected = true;
            report.notExecuted = total;
            report.items.push_back(Fail(plan.actions.front().op, L"", why));
            report.failedCount = 1;
            return report;
        }
    }
    size_t done = 0;
    const auto progress = [&](const std::wstring& rel) {
        if (onProgress) onProgress(done, total, rel);
    };
    const auto finishItem = [&](SyncActionResult r) {
        r.finalDirectory = plan.actions[done].source.isDir;
        if (r.ok) ++report.doneCount;
        else if (r.skipped) ++report.skippedCount;
        else ++report.failedCount;
        report.items.push_back(std::move(r));
        ++done;
    };
    const auto abortRemaining = [&](size_t from, bool diskFull,
                                    const std::wstring& why) {
        report.notExecuted = total - from;
        for (size_t i = from; i < plan.actions.size(); ++i) {
            SyncActionResult r;
            r.op = plan.actions[i].op;
            r.relativePath = plan.actions[i].relativePath;
            r.cancelled = true;
            r.message = why;
            report.items.push_back(std::move(r));
        }
        report.cancelled = !diskFull;
        report.diskFullAbort = diskFull;
        done = total;
    };

    // Free-space precheck: inbound bytes clearly beyond the free space block
    // the whole plan before anything runs.
    if (plan.summary.bytesToCopy > 0) {
        const auto free = querySpace(plan.destRoot);
        if (free && plan.summary.bytesToCopy > *free) {
            SyncActionResult r;
            r.message = L"spazio insufficiente: servono circa " +
                        std::to_wstring(plan.summary.bytesToCopy) + L" byte, liberi " +
                        std::to_wstring(*free) + L". Sincronizzazione non avviata.";
            report.items.push_back(std::move(r));
            ++report.failedCount;
            report.diskFullAbort = true;
            report.notExecuted = total;
            if (onProgress) onProgress(0, total, L"");
            return report;
        }
    }

    for (size_t i = 0; i < plan.actions.size(); ++i) {
        const SyncAction& a = plan.actions[i];
        if (WasCancelled(cancel)) {
            abortRemaining(i, /*diskFull=*/false,
                           L"interrotta dall'utente");
            return report;
        }
        progress(a.relativePath);
        const std::wstring srcAbs = ResolveWithinRoot(plan.sourceRoot, a.relativePath);
        const std::wstring dstAbs = ResolveWithinRoot(plan.destRoot, a.relativePath);
        if (srcAbs.empty() || dstAbs.empty()) {
            finishItem(Fail(a.op, a.relativePath, L"percorso fuori radice"));
            continue;
        }
        const auto srcWhy = CheckParentChain(plan.sourceRoot, srcAbs, !a.source.present);
        const auto dstWhy = CheckParentChain(plan.destRoot, dstAbs);
        if (!srcWhy.empty() || !dstWhy.empty()) {
            finishItem(Fail(a.op, a.relativePath, srcWhy.empty() ? dstWhy : srcWhy));
            continue;
        }
        // Identical directories have no row. An implicit ancestor cleanup
        // must never remove such a directory, even when it is now empty.
        if (a.op == SyncOp::DirDelete && !a.source.present &&
            StatLiveKind(srcAbs) == LiveKind::Dir) {
            finishItem(Skip(a.op, a.relativePath, L"cartella presente nella sorgente"));
            continue;
        }
        if (!MatchesEntry(srcAbs, a.source) || !MatchesEntry(dstAbs, a.destination)) {
            finishItem(Fail(a.op, a.relativePath,
                            L"percorso modificato o illeggibile, ripetere il confronto"));
            continue;
        }
        if (WasCancelled(cancel)) {
            abortRemaining(i, false, L"interrotta dall'utente");
            return report;
        }
        switch (a.op) {
            case SyncOp::FileCopy:
            case SyncOp::FileReplace: {
                SyncActionResult r = RunCopy(plan, a, srcAbs, dstAbs, cancel, onStagedChunkHashed);
                if (r.cancelled) {
                    abortRemaining(i, false, L"interrotta dall'utente");
                    return report;
                }
                if (!r.ok && IsDiskFullCode(r.winError)) {
                    finishItem(std::move(r));
                    abortRemaining(i + 1, /*diskFull=*/true,
                                   L"interrotta: disco pieno");
                    return report;
                }
                finishItem(std::move(r));
                break;
            }
            case SyncOp::LinkDelete:
            case SyncOp::FileDelete: {
                std::wstring err;
                if (DeletePlannedLeaf(plan.destRoot, dstAbs, a.destination, err)) {
                    finishItem(Done(a.op, a.relativePath));
                } else {
                    finishItem(Fail(a.op, a.relativePath, err));
                }
                break;
            }
            case SyncOp::DirCreate: {
                std::wstring err;
                uint32_t winError = 0;
                const bool clearOk = !a.destination.present ||
                    DeletePlannedLeaf(plan.destRoot, dstAbs, a.destination, err);
                if (clearOk && CreateDirAll(plan.destRoot, dstAbs, err, &winError)) {
                    finishItem(Done(a.op, a.relativePath));
                } else {
                    SyncActionResult r = Fail(a.op, a.relativePath, err);
                    r.winError = winError;
                    finishItem(std::move(r));
                    if (IsDiskFullCode(winError)) {
                        abortRemaining(i + 1, true, L"interrotta: disco pieno");
                        return report;
                    }
                }
                break;
            }
            case SyncOp::DirDelete: {
                DeleteDirOutcome o = DeleteDirGuarded(plan.destRoot, dstAbs, cancel);
                if (o.cancelled) {
                    abortRemaining(i, /*diskFull=*/false,
                                   L"interrotta dall'utente");
                    return report;
                }
                if (o.ok) {
                    finishItem(Done(a.op, a.relativePath));
                } else if (o.skipped) {
                    finishItem(Skip(a.op, a.relativePath, o.message));
                } else {
                    finishItem(Fail(a.op, a.relativePath, o.message));
                }
                break;
            }
            case SyncOp::LinkCreate:
            case SyncOp::LinkReplace: {
                SyncActionResult r =
                    RunLink(plan, a, srcAbs, dstAbs, cancel);
                if (!r.ok && (r.cancelled || WasCancelled(cancel))) {
                    abortRemaining(i, false, L"interrotta dall'utente");
                    return report;
                }
                const bool diskFull = !r.ok && IsDiskFullCode(r.winError);
                finishItem(std::move(r));
                if (diskFull) {
                    abortRemaining(i + 1, true, L"interrotta: disco pieno");
                    return report;
                }
                break;
            }
        }
    }
    report.cancelled = WasCancelled(cancel);
    if (onProgress) onProgress(total, total, L"");
    return report;
}

} // namespace sync
} // namespace bv
