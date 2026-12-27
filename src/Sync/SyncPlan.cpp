#include "Sync/SyncPlan.h"

#include <algorithm>
#include <iterator>
#include <unordered_set>

#include "Filesystem/PathUtil.h"
#include "Sync/SyncPath.h"

namespace bv {
namespace sync {
namespace {

// A plan holds groups emitted in execution order:
//   DirCreate (absent targets) -> FileDelete/LinkDelete -> DirDelete
//   (deep-first) -> FileCopy/FileReplace -> LinkCreate/LinkReplace.
// Deletes run before writes so a destination cleared for a type change is
// gone when the replacement is written; the guarded DirDelete never removes
// a path the source side claims (see claimedRels in FinishPlan).
struct Groups {
    std::vector<SyncAction> createDirs;
    std::vector<SyncAction> deletes; // FileDelete + LinkDelete
    std::vector<SyncAction> deleteDirs;
    std::vector<SyncAction> fileWrites; // FileCopy + FileReplace
    std::vector<SyncAction> linkWrites; // LinkCreate + LinkReplace
};

bool IsSupportedLink(ReparseKind k) {
    return k == ReparseKind::SymlinkFile || k == ReparseKind::SymlinkDir ||
           k == ReparseKind::Junction;
}

void Tally(SyncPlan& plan, const SyncAction& a) {
    // Type changes may remove an existing leaf inside a single operation.
    if (a.destination.present &&
        (a.op == SyncOp::DirCreate ||
         (a.op == SyncOp::FileReplace && a.destination.kind != ReparseKind::None) ||
         (a.op == SyncOp::LinkReplace && a.destination.kind == ReparseKind::None))) {
        if (a.destination.kind == ReparseKind::None) ++plan.summary.deleteFiles;
        else ++plan.summary.deleteLinks;
        plan.removedLeaves.push_back(a.relativePath);
    }
    switch (a.op) {
        case SyncOp::FileCopy:
            ++plan.summary.copyFiles;
            plan.summary.bytesToCopy += a.source.bytes;
            break;
        case SyncOp::FileReplace:
            ++plan.summary.replaceFiles;
            plan.summary.bytesToCopy += a.source.bytes;
            break;
        case SyncOp::FileDelete: ++plan.summary.deleteFiles; break;
        case SyncOp::DirCreate: ++plan.summary.createDirs; break;
        case SyncOp::DirDelete: ++plan.summary.deleteDirs; break;
        case SyncOp::LinkCreate: ++plan.summary.createLinks; break;
        case SyncOp::LinkReplace:
            ++plan.summary.replaceLinks;
            break;
        case SyncOp::LinkDelete: ++plan.summary.deleteLinks; break;
    }
}

void PushSkip(SyncPlan& plan, const FileResult& r, const std::string& reason) {
    plan.skipped.push_back(pathutil::ToUtf8(r.relativePath) + ": " + reason);
}

void PushSkipRel(SyncPlan& plan, const std::wstring& rel, const std::string& reason) {
    plan.skipped.push_back(pathutil::ToUtf8(rel) + ": " + reason);
}

SyncEntry ExpectedSide(const FileResult& row, bool sideA) {
    SyncEntry entry = sideA
        ? SyncEntry(row.srcIsDirectory, row.srcReparseKind, row.sizeSource, row.mtimeSource)
        : SyncEntry(row.dstIsDirectory, row.reparseKind, row.sizeDest, row.mtimeDest);
    if (row.status == Status::ContentMismatch && entry.kind == ReparseKind::None &&
        (sideA ? row.hasHashSource : row.hasHashDest)) {
        entry.digest = std::make_shared<SyncEntry::Digest>(sideA ? row.hashSource : row.hashDest);
    }
    return entry;
}

SyncAction MakeAction(SyncOp op, const std::wstring& rel, const SyncEntry& src,
                      const SyncEntry& dst = {}) {
    return {op, rel, src, dst};
}

// Missing-like: the source side exists, the destination side is absent.
void AppendMissingLike(SyncPlan& plan, Groups& g, const std::wstring& rel,
                       const SyncEntry& src, bool allowDir) {
    if (!IsSupportedLink(src.kind) && src.kind != ReparseKind::None) {
        PushSkipRel(plan, rel, "sorgente link non supportato");
        return;
    }
    const bool srcLink = src.kind != ReparseKind::None;
    if (srcLink) {
        SyncAction a = MakeAction(SyncOp::LinkCreate, rel, src);
        Tally(plan, a);
        g.linkWrites.push_back(std::move(a));
    } else if (src.isDir) {
        if (!allowDir) {
            PushSkipRel(plan, rel, "cartelle: solo eliminazione in questa direzione");
            return;
        }
        SyncAction a = MakeAction(SyncOp::DirCreate, rel, src);
        Tally(plan, a);
        g.createDirs.push_back(std::move(a));
    } else {
        SyncAction a = MakeAction(SyncOp::FileCopy, rel, src);
        Tally(plan, a);
        g.fileWrites.push_back(std::move(a));
    }
}

// Extra-like: the destination side exists, the source side is absent.
void AppendExtraLike(SyncPlan& plan, Groups& g, const std::wstring& rel,
                     const SyncEntry& dst, std::vector<std::wstring>& dirAncestors,
                     bool scheduleAncestors) {
    if (!IsSupportedLink(dst.kind) && dst.kind != ReparseKind::None) {
        PushSkipRel(plan, rel, "destinazione link non supportato");
        return;
    }
    const bool dstLink = dst.kind != ReparseKind::None;
    SyncAction a;
    if (dstLink) {
        a = MakeAction(SyncOp::LinkDelete, rel, {}, dst);
        Tally(plan, a);
        g.deletes.push_back(std::move(a));
    } else if (dst.isDir) {
        a = MakeAction(SyncOp::DirDelete, rel, {}, dst);
        Tally(plan, a);
        g.deleteDirs.push_back(std::move(a));
    } else {
        a = MakeAction(SyncOp::FileDelete, rel, {}, dst);
        Tally(plan, a);
        g.deletes.push_back(std::move(a));
    }
    if (scheduleAncestors) {
        size_t pos = 0;
        while ((pos = rel.find(L'\\', pos)) != std::wstring::npos) {
            dirAncestors.push_back(rel.substr(0, pos));
            ++pos;
        }
    }
}

// Mismatch replace driven by the SOURCE side (copies reproduce the source):
// a source file is copied, a source dir is created, a source link is
// recreated. Clearing deletes for a conflicting destination are emitted into
// the delete groups so they run before the write. Returns false (skip
// pushed) when either side is unplannable.
bool AppendMismatchReplace(SyncPlan& plan, Groups& g, const std::wstring& rel,
                           const SyncEntry& src, const SyncEntry& dst) {
    if (!IsSupportedLink(src.kind) && src.kind != ReparseKind::None) {
        PushSkipRel(plan, rel, "sorgente link non supportato");
        return false;
    }
    if (!IsSupportedLink(dst.kind) && dst.kind != ReparseKind::None) {
        PushSkipRel(plan, rel, "destinazione reparse non supportato");
        return false;
    }
    const bool srcLink = src.kind != ReparseKind::None;
    const bool dstLink = dst.kind != ReparseKind::None;
    if (srcLink) {
        // A conflicting real directory must be cleared first (the executor
        // only gives way to links for empty dirs).
        if (!dstLink && dst.isDir) {
            SyncAction d = MakeAction(SyncOp::DirDelete, rel, src, dst);
            Tally(plan, d);
            g.deleteDirs.push_back(std::move(d));
        }
        SyncAction a = MakeAction(SyncOp::LinkReplace, rel, src,
                                  !dstLink && dst.isDir ? SyncEntry{} : dst);
        Tally(plan, a);
        g.linkWrites.push_back(std::move(a));
        return true;
    }
    if (src.isDir) {
        // DirCreate can clear only the specific file/link observed at scan time.
        SyncAction a = MakeAction(SyncOp::DirCreate, rel, src, dst);
        Tally(plan, a);
        g.createDirs.push_back(std::move(a));
        return true;
    }
    // Source plain file.
    if (!dstLink && dst.isDir) {
        // Possibly non-empty: guarded delete first, then the copy.
        SyncAction d = MakeAction(SyncOp::DirDelete, rel, src, dst);
        Tally(plan, d);
        g.deleteDirs.push_back(std::move(d));
    }
    // A conflicting destination link is unlinked inline by the executor.
    SyncAction a = MakeAction(SyncOp::FileReplace, rel, src,
                              !dstLink && dst.isDir ? SyncEntry{} : dst);
    Tally(plan, a);
    g.fileWrites.push_back(std::move(a));
    return true;
}

// An ancestor scheduled for guarded deletion must not be a path the source
// side claims (it must survive): skip it when it equals, or is a parent of,
// any claimed row.
bool IsClaimedBySource(const std::vector<std::wstring>& sortedClaimed,
                       const std::wstring& dir) {
    auto it = std::lower_bound(sortedClaimed.begin(), sortedClaimed.end(), dir);
    if (it != sortedClaimed.end() && *it == dir) return true;
    const std::wstring prefix = dir + L"\\";
    it = std::lower_bound(sortedClaimed.begin(), sortedClaimed.end(), prefix);
    return it != sortedClaimed.end() && it->compare(0, prefix.size(), prefix) == 0;
}

// Shared tail of every multi-row plan: guarded ancestor deletes (deepest
// first, minus source-claimed paths), then the fixed group order.
// `claimedRels` lists the folded paths that exist on the SOURCE side, so an
// ancestor that holds unselected source content is never scheduled.
void FinishPlan(SyncPlan& plan, Groups& g, std::vector<std::wstring>& dirAncestors,
                std::vector<std::wstring>& claimedRels) {
    std::sort(claimedRels.begin(), claimedRels.end());
    claimedRels.erase(std::unique(claimedRels.begin(), claimedRels.end()),
                      claimedRels.end());

    // Ancestor dirs of extra rows: guarded DirDelete, deepest first,
    // deduplicated, minus source-claimed paths. Ancestors join the deletable
    // set only after child actions. Nonempty directories always survive.
    std::sort(dirAncestors.begin(), dirAncestors.end());
    dirAncestors.erase(std::unique(dirAncestors.begin(), dirAncestors.end()),
                       dirAncestors.end());
    std::sort(dirAncestors.begin(), dirAncestors.end(),
              [](const std::wstring& a, const std::wstring& b) {
                  return a.size() > b.size();
              });
    std::unordered_set<std::wstring> knownDirs;
    for (const auto& action : g.deleteDirs)
        knownDirs.insert(pathutil::FoldForCompare(action.relativePath));
    for (const std::wstring& dir : dirAncestors) {
        // claimedRels is folded: fold the candidate too (case-insensitive).
        auto key = pathutil::FoldForCompare(dir);
        if (IsClaimedBySource(claimedRels, key) || !knownDirs.insert(std::move(key)).second)
            continue;
        SyncAction a;
        a.op = SyncOp::DirDelete;
        a.relativePath = dir;
        a.destination = SyncEntry(true, ReparseKind::None, 0, 0);
        g.deleteDirs.push_back(a);
        Tally(plan, a);
    }

    std::sort(g.createDirs.begin(), g.createDirs.end(),
              [](const SyncAction& a, const SyncAction& b) {
                  return a.relativePath.size() < b.relativePath.size();
              });
    std::sort(g.deleteDirs.begin(), g.deleteDirs.end(),
              [](const SyncAction& a, const SyncAction& b) {
                  return a.relativePath.size() > b.relativePath.size();
              });

    plan.actions.reserve(g.createDirs.size() + g.deletes.size() + g.deleteDirs.size() +
                         g.fileWrites.size() + g.linkWrites.size());
    for (auto* group : {&g.createDirs, &g.deletes, &g.deleteDirs, &g.fileWrites, &g.linkWrites})
        std::move(group->begin(), group->end(), std::back_inserter(plan.actions));
}

} // namespace

SyncPlan BuildSyncPlan(const ResultSet& results, const std::wstring& sourceRoot,
                       const std::wstring& destRoot, bool sourceIsA) {
    SyncPlan plan;
    plan.sourceRoot = sourceRoot;
    plan.destRoot = destRoot;
    plan.sourceIsA = sourceIsA;
    if (!results.enumerationComplete) {
        plan.skipped.push_back("scansione incompleta: ripetere il confronto");
        return plan;
    }
    Groups g;
    std::vector<std::wstring> dirAncestors;
    std::vector<std::wstring> claimedRels; // folded, sorted by FinishPlan

    for (const FileResult& r : results.problems) {
        // Containment first: a forged/stale row must never reach the executor.
        if (ResolveWithinRoot(destRoot, r.relativePath).empty()) {
            PushSkip(plan, r, "percorso fuori dalla radice di destinazione");
            continue;
        }
        if (r.status != Status::Extra) {
            claimedRels.push_back(pathutil::FoldForCompare(r.relativePath));
        }
        switch (r.status) {
            case Status::Missing: {
                const SyncEntry src = ExpectedSide(r, true);
                AppendMissingLike(plan, g, r.relativePath, src, /*allowDir=*/true);
                break;
            }
            case Status::Extra: {
                const SyncEntry dst = ExpectedSide(r, false);
                AppendExtraLike(plan, g, r.relativePath, dst, dirAncestors,
                                /*scheduleAncestors=*/true);
                break;
            }
            case Status::SizeMismatch:
            case Status::ContentMismatch:
            case Status::ContentMismatchPartial: {
                const SyncEntry src = ExpectedSide(r, true);
                const SyncEntry dst = ExpectedSide(r, false);
                AppendMismatchReplace(plan, g, r.relativePath, src, dst);
                break;
            }
            default:
                // Identical* never stored; ReadError/AccessDenied/
                // ChangedDuringScan are not plannable.
                PushSkip(plan, r, "stato non sincronizzabile");
                break;
        }
    }

    FinishPlan(plan, g, dirAncestors, claimedRels);
    return plan;
}

SyncPlan BuildSelectionPlan(const ResultSet& results,
                            const std::vector<std::wstring>& selectedRels,
                            const std::wstring& rootA, const std::wstring& rootB,
                            bool toA) {
    SyncPlan plan;
    plan.sourceRoot = toA ? rootB : rootA;
    plan.destRoot = toA ? rootA : rootB;
    plan.sourceIsA = !toA;

    if (!results.enumerationComplete) {
        plan.skipped.push_back("scansione incompleta: ripetere il confronto");
        return plan;
    }

    std::unordered_set<std::wstring> selected;
    selected.reserve(selectedRels.size());
    for (const std::wstring& rel : selectedRels) {
        selected.insert(pathutil::FoldForCompare(rel));
    }
    if (selected.empty()) return plan;

    Groups g;
    std::vector<std::wstring> dirAncestors;
    std::vector<std::wstring> claimedRels; // folded, sorted by FinishPlan

    for (const FileResult& r : results.problems) {
        const std::wstring folded = pathutil::FoldForCompare(r.relativePath);
        // Source-side claims come from ALL rows, not just the selected ones:
        // an ancestor shared with an unselected row must never be scheduled.
        // In A -> B the source is A (everything but Extra exists there); in
        // B -> A the source is B (everything but Missing exists there).
        if (toA ? (r.status != Status::Missing) : (r.status != Status::Extra)) {
            claimedRels.push_back(folded);
        }
        if (selected.find(folded) == selected.end()) continue;

        if (ResolveWithinRoot(rootA, r.relativePath).empty() ||
            ResolveWithinRoot(rootB, r.relativePath).empty()) {
            PushSkip(plan, r, "percorso fuori radice");
            continue;
        }
        const SyncEntry sideA = ExpectedSide(r, true);
        const SyncEntry sideB = ExpectedSide(r, false);
        const SyncEntry& src = toA ? sideB : sideA;
        const SyncEntry& dst = toA ? sideA : sideB;
        switch (r.status) {
            case Status::Missing:
                // Only in A: copy to B (A -> B) or delete from A (B -> A).
                if (toA) {
                    AppendExtraLike(plan, g, r.relativePath, dst, dirAncestors,
                                    /*scheduleAncestors=*/true);
                } else {
                    AppendMissingLike(plan, g, r.relativePath, src,
                                      /*allowDir=*/true);
                }
                break;
            case Status::Extra:
                // Only in B: delete from B (A -> B) or copy to A (B -> A).
                if (toA) {
                    AppendMissingLike(plan, g, r.relativePath, src,
                                      /*allowDir=*/true);
                } else {
                    AppendExtraLike(plan, g, r.relativePath, dst, dirAncestors,
                                    /*scheduleAncestors=*/true);
                }
                break;
            case Status::SizeMismatch:
            case Status::ContentMismatch:
            case Status::ContentMismatchPartial:
                AppendMismatchReplace(plan, g, r.relativePath, src, dst);
                break;
            default:
                PushSkip(plan, r, "stato non sincronizzabile");
                break;
        }
    }

    FinishPlan(plan, g, dirAncestors, claimedRels);
    return plan;
}

namespace {

void AppendManualAction(SyncPlan& plan, Groups& g, const FileResult& row, ManualOp op) {
    const bool toA = !plan.sourceIsA;
    const bool replace = row.status == Status::SizeMismatch ||
                         row.status == Status::ContentMismatch ||
                         row.status == Status::ContentMismatchPartial;
    const bool compatible = op == ManualOp::ReplaceToDst ? replace
        : op == ManualOp::DeleteAtDst ? row.status == (toA ? Status::Missing : Status::Extra)
                                      : row.status == (toA ? Status::Extra : Status::Missing);
    if (row.incompleteScan || !compatible) {
        PushSkip(plan, row, "scansione incompleta o azione incompatibile");
        return;
    }
    if (ResolveWithinRoot(plan.destRoot, row.relativePath).empty() ||
        ResolveWithinRoot(plan.sourceRoot, row.relativePath).empty()) {
        PushSkip(plan, row, "percorso fuori radice");
        return;
    }
    std::vector<std::wstring> noAncestors;
    // Source/destination sides from the row, oriented by the manual direction.
    const SyncEntry sideA = ExpectedSide(row, true);
    const SyncEntry sideB = ExpectedSide(row, false);
    const SyncEntry& src = toA ? sideB : sideA;
    const SyncEntry& dst = toA ? sideA : sideB;
    switch (op) {
        case ManualOp::CopyToDst:
            // Offered on Missing (src present) and Extra (B->A) rows: the
            // source side must exist. Directory copies are not offered.
            AppendMissingLike(plan, g, row.relativePath, src, /*allowDir=*/false);
            break;
        case ManualOp::ReplaceToDst:
            AppendMismatchReplace(plan, g, row.relativePath, src, dst);
            break;
        case ManualOp::DeleteAtDst:
            AppendExtraLike(plan, g, row.relativePath, dst, noAncestors,
                            /*scheduleAncestors=*/false);
            break;
        case ManualOp::CreateDirDst:
            AppendMissingLike(plan, g, row.relativePath, src, /*allowDir=*/true);
            break;
    }
}

} // namespace

SyncPlan BuildManualSelectionPlan(const std::vector<const FileResult*>& rows,
                                  ManualOp op, const std::wstring& rootA,
                                  const std::wstring& rootB, bool toA) {
    SyncPlan plan;
    plan.sourceRoot = toA ? rootB : rootA;
    plan.destRoot = toA ? rootA : rootB;
    plan.sourceIsA = !toA;
    Groups groups;
    for (const FileResult* row : rows) AppendManualAction(plan, groups, *row, op);
    std::vector<std::wstring> noAncestors, noClaims;
    FinishPlan(plan, groups, noAncestors, noClaims);
    return plan;
}

SyncPlan BuildSingleActionPlan(const FileResult& row, ManualOp op,
                               const std::wstring& rootA, const std::wstring& rootB,
                               bool toA) {
    return BuildManualSelectionPlan({&row}, op, rootA, rootB, toA);
}

} // namespace sync
} // namespace bv
