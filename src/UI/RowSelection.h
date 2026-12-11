#pragma once

#include <cstddef>
#include <string>
#include <unordered_set>
#include <vector>

#include "Comparison/ComparisonResult.h"

namespace bv::ui {

// Pure multi-row selection state for the results list (no SDL, no I/O):
// unit-tested in tests/test_ui_logic. Semantics are IDENTICAL to the
// pre-M8 AppUI code:
//  - rows are stored by FoldForCompare(relativePath), so checks survive
//    cache rebuilds, filters and casing differences;
//  - empty relativePath rows (root-level error rows) are never selectable;
//  - shift-click extends from the anchor (last plain click, or the first
//    selectable row after "select all") and the whole range follows the
//    clicked row's new state; a dead anchor degrades to a plain click.
class RowSelection {
public:
    bool IsSelected(const std::wstring& relativePath) const;

    // Row checkbox click. Empty-path rows are inert. With shift and a live
    // anchor the range anchor..idx is set or cleared to match idx's new
    // state; otherwise it toggles idx and makes it the anchor.
    void Toggle(const std::vector<const FileResult*>& rows, size_t idx, bool shift);

    // M12b: same operation on pre-folded keys, parallel to the visible rows
    // (an empty key is a non-selectable root-error row). AppUI passes its
    // cached filteredKeys_ so a shift-click never refolds the whole list.
    void Toggle(const std::vector<std::wstring>& keys, size_t idx, bool shift);

    // "Seleziona visibili" / "Deseleziona": applies to every selectable row
    // of `rows` (the filtered model). Selecting anchors at the first
    // selectable row; deselecting keeps a still-selected anchor or clears it.
    void SelectAll(const std::vector<const FileResult*>& rows, bool select);

    // M14: same operation on pre-folded keys (empty key = non-selectable
    // row). AppUI passes filteredKeys_, so select-all never refolds the list.
    void SelectAll(const std::vector<std::wstring>& keys, bool select);

    void Clear();

    // Drops keys without a live row (sync/verify retired them) and an anchor
    // that no longer exists.
    void Prune(const std::vector<FileResult>& liveRows);

    // Selected rows that still exist in liveRows, in liveRows order and with
    // their original casing; empty relative paths are never returned.
    std::vector<std::wstring> SelectedRelPaths(
        const std::vector<FileResult>& liveRows) const;

    const std::unordered_set<std::wstring>& selected() const { return selected_; }
    const std::wstring& anchor() const { return anchor_; }

private:
    std::unordered_set<std::wstring> selected_;
    std::wstring anchor_;
};

// Tri-state of the selectable visible rows (empty-path rows excluded). The
// caller caches the result and recomputes it only when the selection or the
// visible set changes, never per frame.
struct VisibleSelectionState {
    bool all = false;
    bool any = false;
};
VisibleSelectionState ComputeVisibleSelectionState(
    const RowSelection& sel, const std::vector<const FileResult*>& visible);
// M12b: key form, parallel to the visible rows (empty key = excluded row).
VisibleSelectionState ComputeVisibleSelectionStateByKeys(
    const RowSelection& sel, const std::vector<std::wstring>& foldedKeys);

} // namespace bv::ui
