#include "UI/RowSelection.h"

#include <algorithm>

#include "Filesystem/PathUtil.h"

namespace bv::ui {

bool RowSelection::IsSelected(const std::wstring& relativePath) const {
    return selected_.find(pathutil::FoldForCompare(relativePath)) != selected_.end();
}

void RowSelection::Toggle(const std::vector<const FileResult*>& rows, size_t idx,
                          bool shift) {
    if (idx >= rows.size()) return;
    // Root-level error rows have no relative path: there is nothing to plan
    // for them, so they are never selectable (the click is inert).
    if (rows[idx]->relativePath.empty()) return;
    const std::wstring key = pathutil::FoldForCompare(rows[idx]->relativePath);
    if (shift && !anchor_.empty()) {
        size_t anchor = rows.size();
        for (size_t i = 0; i < rows.size(); ++i) {
            if (pathutil::FoldForCompare(rows[i]->relativePath) == anchor_) {
                anchor = i;
                break;
            }
        }
        if (anchor < rows.size()) {
            // Shift-extend from the anchor row to the clicked row. The range
            // follows the clicked row's new state, so shift-clicking a checked
            // row clears the whole range (and vice versa).
            const bool select = !IsSelected(rows[idx]->relativePath);
            const size_t lo = std::min(anchor, idx);
            const size_t hi = std::max(anchor, idx);
            for (size_t i = lo; i <= hi; ++i) {
                // Skip non-selectable root error rows inside the range.
                if (rows[i]->relativePath.empty()) continue;
                const std::wstring k = pathutil::FoldForCompare(rows[i]->relativePath);
                if (select) {
                    selected_.insert(k);
                } else {
                    selected_.erase(k);
                }
            }
            return;
        }
        // Anchor filtered away: fall through to a plain toggle below.
    }
    if (selected_.erase(key) == 0) selected_.insert(key);
    anchor_ = key;
}

void RowSelection::SelectAll(const std::vector<const FileResult*>& rows, bool select) {
    if (rows.empty()) return;
    for (const FileResult* r : rows) {
        // Root-level error rows are not selectable (nothing to plan for).
        if (r->relativePath.empty()) continue;
        const std::wstring key = pathutil::FoldForCompare(r->relativePath);
        if (select) {
            selected_.insert(key);
        } else {
            selected_.erase(key);
        }
    }
    if (select) {
        // Anchor at the first selectable row for a subsequent shift-click.
        for (const FileResult* r : rows) {
            if (!r->relativePath.empty()) {
                anchor_ = pathutil::FoldForCompare(r->relativePath);
                break;
            }
        }
    } else if (!anchor_.empty() && selected_.find(anchor_) == selected_.end()) {
        anchor_.clear();
    }
}

void RowSelection::Clear() {
    selected_.clear();
    anchor_.clear();
}

void RowSelection::Prune(const std::vector<FileResult>& liveRows) {
    std::unordered_set<std::wstring> live;
    live.reserve(liveRows.size());
    for (const FileResult& r : liveRows) {
        live.insert(pathutil::FoldForCompare(r.relativePath));
    }
    for (auto it = selected_.begin(); it != selected_.end();) {
        if (live.find(*it) == live.end()) {
            it = selected_.erase(it);
        } else {
            ++it;
        }
    }
    if (!anchor_.empty() && live.find(anchor_) == live.end()) {
        anchor_.clear();
    }
}

std::vector<std::wstring> RowSelection::SelectedRelPaths(
    const std::vector<FileResult>& liveRows) const {
    std::vector<std::wstring> out;
    out.reserve(selected_.size());
    for (const FileResult& r : liveRows) {
        // Empty relative paths are root-level error rows: never plannable.
        if (!r.relativePath.empty() && IsSelected(r.relativePath)) {
            out.push_back(r.relativePath);
        }
    }
    return out;
}

VisibleSelectionState ComputeVisibleSelectionState(
    const RowSelection& sel, const std::vector<const FileResult*>& visible) {
    // Root-level error rows (empty relativePath) are never selectable, so the
    // tri-state reflects only the selectable visible rows.
    size_t selected = 0;
    size_t selectable = 0;
    for (const FileResult* r : visible) {
        if (r->relativePath.empty()) continue;
        ++selectable;
        if (sel.IsSelected(r->relativePath)) ++selected;
    }
    VisibleSelectionState s;
    s.all = selectable > 0 && selected == selectable;
    s.any = selected > 0;
    return s;
}

} // namespace bv::ui
