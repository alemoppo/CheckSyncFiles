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
    if (!shift) {
        // Plain click: only the clicked row matters, so fold just that path
        // instead of normalising the whole vector (O(1) instead of O(N)).
        const std::wstring key =
            pathutil::FoldForCompare(rows[idx]->relativePath);
        if (key.empty()) return; // root-level error rows are not selectable
        if (selected_.erase(key) == 0) selected_.insert(key);
        anchor_ = key;
        return;
    }
    // Shift-click needs every row in the range: fold the model once and run
    // the key-based operation (same range/anchor semantics as before).
    std::vector<std::wstring> keys;
    keys.reserve(rows.size());
    for (const FileResult* r : rows) {
        keys.push_back(pathutil::FoldForCompare(r->relativePath));
    }
    Toggle(keys, idx, shift);
}

void RowSelection::Toggle(const std::vector<std::wstring>& keys, size_t idx,
                          bool shift) {
    if (idx >= keys.size()) return;
    // Root-level error rows have no relative path (empty folded key): there is
    // nothing to plan for them, so they are never selectable (click is inert).
    if (keys[idx].empty()) return;
    const std::wstring& key = keys[idx];
    if (shift && !anchor_.empty()) {
        size_t anchor = keys.size();
        for (size_t i = 0; i < keys.size(); ++i) {
            if (keys[i] == anchor_) {
                anchor = i;
                break;
            }
        }
        if (anchor < keys.size()) {
            // Shift-extend from the anchor row to the clicked row. The range
            // follows the clicked row's new state, so shift-clicking a checked
            // row clears the whole range (and vice versa).
            const bool select = selected_.find(key) == selected_.end();
            const size_t lo = std::min(anchor, idx);
            const size_t hi = std::max(anchor, idx);
            for (size_t i = lo; i <= hi; ++i) {
                // Skip non-selectable root error rows inside the range.
                if (keys[i].empty()) continue;
                if (select) {
                    selected_.insert(keys[i]);
                } else {
                    selected_.erase(keys[i]);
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
    // Compatibility form: fold once, then run the key-based operation.
    std::vector<std::wstring> keys;
    keys.reserve(rows.size());
    for (const FileResult* r : rows) {
        keys.push_back(pathutil::FoldForCompare(r->relativePath));
    }
    SelectAll(keys, select);
}

void RowSelection::SelectAll(const std::vector<std::wstring>& keys, bool select) {
    if (keys.empty()) return;
    for (const std::wstring& key : keys) {
        // Root-level error rows (empty folded key) are not selectable.
        if (key.empty()) continue;
        if (select) {
            selected_.insert(key);
        } else {
            selected_.erase(key);
        }
    }
    if (select) {
        // Anchor at the first selectable row for a subsequent shift-click.
        for (const std::wstring& key : keys) {
            if (!key.empty()) {
                anchor_ = key;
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
    std::vector<std::wstring> keys;
    keys.reserve(visible.size());
    for (const FileResult* r : visible) {
        keys.push_back(pathutil::FoldForCompare(r->relativePath));
    }
    return ComputeVisibleSelectionStateByKeys(sel, keys);
}

VisibleSelectionState ComputeVisibleSelectionStateByKeys(
    const RowSelection& sel, const std::vector<std::wstring>& foldedKeys) {
    // Root-level error rows (empty folded key) are never selectable, so the
    // tri-state reflects only the selectable visible rows.
    size_t selected = 0;
    size_t selectable = 0;
    for (const std::wstring& k : foldedKeys) {
        if (k.empty()) continue;
        ++selectable;
        if (sel.selected().find(k) != sel.selected().end()) ++selected;
    }
    VisibleSelectionState s;
    s.all = selectable > 0 && selected == selectable;
    s.any = selected > 0;
    return s;
}

} // namespace bv::ui
