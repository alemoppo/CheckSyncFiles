#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "Comparison/ComparisonResult.h"
#include "Sync/SyncAction.h"

namespace bv {
namespace sync {

// An ordered, executable A->B (or B->A for manual single actions) plan built
// from comparison rows. Pure data: no filesystem access at build time.
// Order: DirCreate (shallow first) -> file/link deletes -> DeleteDir (deep
// first) -> file copies/replaces -> link creates/replaces.
struct SyncPlan {
    std::wstring sourceRoot; // live side the content comes from
    std::wstring destRoot;   // live side being modified
    bool sourceIsA = true;   // false for manual B->A actions
    std::vector<SyncAction> actions;

    struct Summary {
        size_t copyFiles = 0;
        size_t replaceFiles = 0;
        size_t deleteFiles = 0;
        size_t createDirs = 0;
        size_t deleteDirs = 0;
        size_t createLinks = 0;
        size_t replaceLinks = 0;
        size_t deleteLinks = 0;
        uint64_t bytesToCopy = 0; // estimated inbound bytes
    };
    Summary summary;
    // Human-readable "skipped: reason" lines for the confirm dialog.
    std::vector<std::string> skipped;
    std::vector<std::wstring> removedLeaves; // implicit deletions during type changes
    bool forceFlush = true; // frozen when the GUI submits a sync
};

// "Sincronizza tutto": render destRoot equal to sourceRoot.
SyncPlan BuildSyncPlan(const ResultSet& results, const std::wstring& sourceRoot,
                       const std::wstring& destRoot, bool sourceIsA = true);

// "Sincronizza selezionati": the same per-row sync semantics as a full plan,
// but only rows whose folded path is in `selectedRels` emit actions. Ancestor
// cleanup still considers ALL rows in `results`, so a directory shared with an
// unselected row is never scheduled for deletion. `toA == false` means A -> B
// (source A, destination B); `toA == true` means B -> A.
SyncPlan BuildSelectionPlan(const ResultSet& results,
                            const std::vector<std::wstring>& selectedRels,
                            const std::wstring& rootA, const std::wstring& rootB,
                            bool toA);

// Manual operations shared by a result row and the selection menu.
// DeleteOp removes whatever the row describes at the DEST side; CreateDirOp
// is for Missing-dir rows (dir must exist at the SOURCE side).
enum class ManualOp {
    CopyToDst,    // Missing file/link row -> copy/create at dst
    ReplaceToDst, // different file/link row -> replace at dst
    DeleteAtDst,  // Extra file/dir/link row -> delete at dst
    CreateDirDst, // Missing dir row -> create empty dir at dst
};

SyncPlan BuildSingleActionPlan(const FileResult& row, ManualOp op,
                               const std::wstring& rootA, const std::wstring& rootB,
                               bool toA);

// Applies one explicit operation, without scheduling ancestor cleanup.
SyncPlan BuildManualSelectionPlan(const std::vector<const FileResult*>& rows,
                                  ManualOp op, const std::wstring& rootA,
                                  const std::wstring& rootB, bool toA);

} // namespace sync
} // namespace bv
