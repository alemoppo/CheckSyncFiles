#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

#include <SDL3/SDL.h>

#include "Comparison/ComparisonResult.h"
#include "Profiling/DirTiming.h"
#include "ScanOrchestrator.h"
#include "Sync/SyncPlan.h"
#include "UI/RowSelection.h"
#include "UI/SyncBlockNote.h"

struct TTF_Font;

namespace bv::ui {

// Window geometry computed per frame (definition in AppUI.cpp, kept private
// to the view layer: forward-declared only so TipControlIdAt can name it).
struct Layout;

// SDL3 GUI for BackupVerifier (Phase 2). This class is ONLY the view layer: it
// renders the orchestrator state and forwards input events to it. All scan
// logic (inputs, worker thread, cancellation, results, export) lives in
// bv::ScanOrchestrator; nothing here runs a scan or touches business state.
//
// Threading model: the UI lives on the main thread (SDL event + render loop);
// the comparison runs on a separate worker thread owned by the orchestrator.
// The render loop reads a single lock-guarded snapshot per frame and repaints
// when dirty.
class AppUI {
public:
    AppUI() = default;
    ~AppUI() = default;

    // Blocks until the window is closed. Returns 0 on success, non-zero on
    // failure (e.g. SDL could not initialise).
    int run();

private:
    static constexpr Uint8 kFilterAll = 0;
    static constexpr Uint8 kFilterIdentical = 1;
    static constexpr Uint8 kFilterMissing = 2;
    static constexpr Uint8 kFilterExtra = 3;
    static constexpr Uint8 kFilterSize = 4;
    static constexpr Uint8 kFilterContent = 5;
    static constexpr Uint8 kFilterErrors = 6;
    static constexpr Uint8 kFilterTimings = 7;

    bool init();
    void shutdown();
    void processEvents();
    void updateUi(const bv::ScanOrchestrator::UiSnapshot& st);
    void render(const bv::ScanOrchestrator::UiSnapshot& st);

    void OnMouseDown(int mx, int my);
    void OnRightClick(int mx, int my);
    // Left-click while the context menu is open: activates the hit item or
    // dismisses the menu. Always consumes the click.
    void OnContextMenuClick(int mx, int my);
    void DrawContextMenu();
    // Opens Explorer on the folder containing `path`, with `path` selected.
    static void OpenInExplorer(const std::wstring& path);
    void CloseContextMenu() {
        ctxOpen_ = false;
        ctxItems_.clear();
    }
    void OnKeyDown(unsigned int key, bool repeat);
    void OnTextInput(const char* text);
    bool isPointerOverList(float wx, float wy);
    void startScanFromUi();
    void onLoadSnapshot();
    // Phase 3: arm/disarm session capture (save dialog for the <base>.bvss +
    // <base>.bvj pair, second click disarms) and resume (open dialog for a
    // .bvss file, second click disarms). Toggle semantics mirror onLoadSnapshot.
    void onArmSession();
    void onLoadResumeSession();
    // Puts the PC to sleep (standby, not hibernate); warns on failure.
    void SuspendOnce();
    // Copies the finished results out of the orchestrator once per run, so the
    // render loop never re-copies a large problem list on every repaint.
    void syncResultsCache(const bv::ScanOrchestrator::UiSnapshot& st);

    std::vector<const FileResult*> FilteredRows() const;
    // Rebuilds filteredCache_ from uiResults_ + filter_. Called only when the
    // results arrive or the filter changes, so per-frame rendering and mouse
    // handlers never rescan the whole problem list.
    void rebuildFilteredCache();

    // Multi-row selection (checkboxes in the results list). Selection is
    // stored by folded relative path so rows survive cache rebuilds/filters;
    // shift-click extends from the last plain click to the clicked row.
    bool IsRowSelected(const FileResult& row) const;
    // Cached tri-state of the visible rows (see refreshVisibleSelectionState),
    // so the per-frame bar never rescans the whole filtered list.
    bool AllVisibleRowsSelected() const { return allVisibleSelected_; }
    bool AnyVisibleRowSelected() const { return anyVisibleSelected_; }
    void refreshVisibleSelectionState();
    void ToggleRowSelection(size_t idx, bool shift);
    void SelectAllVisibleRows(bool select);
    void ClearRowSelection();
    // Drops keys whose row no longer exists (sync/verify retired it) and an
    // anchor that is gone.
    void PruneRowSelection();
    // Selected rows that still exist in uiResults_ (original casing).
    std::vector<std::wstring> SelectedRelPaths() const;
    // Group action on the checked rows: each selected row is synced in the
    // requested direction (toA == false is A -> B, true is B -> A), with the
    // usual confirmation and report.
    void onSyncSelection(bool toA);
    // M6: current group-sync blocker (None = usable). Single source of truth
    // shared by render, OnMouseDown and onSyncSelection: same checks in the
    // same order as the notes below, so they can never disagree.
    SyncBlock GroupSyncBlock(const bv::ScanOrchestrator::UiSnapshot& st) const;

    void DrawResultsList(int yList, int listBottom, bool selectionEnabled);
    // "Tempistiche" view: slowest directories of the cached run, read-only
    // from uiDirTiming_ (never recomputed here). Dedicated drawing, separate
    // from DrawResultsList: different dataset, no scrolling model shared.
    void DrawTimings(int yList, int listBottom,
                     const bv::ScanOrchestrator::UiSnapshot& st);
    void DrawSummary(int summaryY, uint64_t hashingErrors);

    // hits ------------------------------------------------------------------
    bool hit(int mx, int my, const SDL_FRect& r) const;
    // M4: tooltip control id at (mx, my): 1..7 for the action-button row
    // controls in tooltip order, 0 when none. Single source of truth for both
    // the tooltip mapping (render) and click suppression (OnMouseDown).
    int TipControlIdAt(const Layout& L, int mx, int my) const;

    // UI state (main thread) ------------------------------------------------
    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    TTF_Font* fontBody_ = nullptr;
    TTF_Font* fontBold_ = nullptr;

    int winW_ = 1000;
    int winH_ = 700;

    // The worker thread sets dirty_ through the orchestrator's progress
    // callback, so it is atomic (benign by nature, but tidy).
    std::atomic<bool> dirty_{true};
    bool quit_ = false;
    // Standby-after-run checkbox: while checked, a successfully completed
    // scan puts the PC to sleep once (edge-triggered per run via
    // standbyDone_; cancelled/failed runs never suspend).
    bool standbyAfterRun_ = false;
    bool standbyDone_ = false;
    // Hover tooltips on the action-button row: id of the hovered control
    // (0 = none), the tick when the current hover started (the tooltip only
    // appears after a 450 ms delay), and whether a repaint is still pending
    // until that delay elapses with a perfectly still mouse. tipPending_ is
    // true only while that delay window is open, so the busy repaint it
    // causes is bounded to ~450 ms per hover, never an endless spin.
    int tipHoverId_ = 0;
    Uint64 tipEnterTicks_ = 0;
    bool tipPending_ = false;
    // M4: control whose tooltip is suppressed after a left click on it
    // (0 = none). Cleared as soon as the hovered control changes, so the
    // tooltip never pops up on a button the user just pressed.
    int tipSuppressedId_ = 0;
    // M4: false while the OS cursor is outside the window (mouse leave /
    // focus lost). render() then forces hoverId = 0: no tooltip is pending
    // or shown for a hover that no longer physically exists.
    bool mouseInside_ = false;
    uint8_t filter_ = kFilterAll;
    int scroll_ = 0;

    // Fractional mouse-wheel delta accumulator: high-resolution wheel/trackpads
    // report deltas smaller than one tick, so the integer scroll steps are only
    // applied once a whole tick accumulates.
    float wheelAccum_ = 0.0f;

    // Live elapsed-time clock for the running operation: the tick is captured
    // on the first frame that observes the run, then counts up while running.
    Uint64 runStartTicks_ = 0;
    bool runStarted_ = false;
    // Last live byte count seen during the run (kept across the Hashing phase,
    // which reports candidates but no bytes), used for the live byte-rate.
    uint64_t lastLiveBytes_ = 0;

    // Draggable scrollbar state
    int scrollbarTrackX = 0;
    int scrollbarTrackY = 0;
    int scrollbarTrackH = 0;
    int scrollbarThumbY = 0;
    int scrollbarThumbH = 0;
    bool scrollbarDragging_ = false;
    bool sliderDragging_ = false; // verify-percent slider thumb drag
    int scrollbarDragStartY_ = 0;
    float scrollbarDragRatio_ = 0.0f;

    // Horizontal scrollbar state (results list): pixel offset over the
    // measured content width. Same interaction model as the vertical bar
    // (thumb drag, track click-to-jump, proportional thumb).
    int scrollX_ = 0;
    int contentW_ = 0; // widest filtered row in px, measured at cache rebuild
    int hTrackY = 0;
    int hTrackW = 0;
    int hThumbX = 0;
    int hThumbW = 0;
    bool hDragging_ = false;
    int hDragStartX_ = 0;
    float hDragRatio_ = 0.0f;

    // Cursor position (in UTF-16 code units) inside the focused path field.
    // Lives here because the field text is stored in the orchestrator; this is
    // the only UI-side bit of the editing state.
    size_t caret_ = 0;
    // Classic text-field selection: the selected range is
    // [min(selAnchor_, caret_), max(selAnchor_, caret_)) in UTF-16 code units.
    // Collapsed (anchor == caret) means "no selection". Collapse it on focus
    // change, blur and Escape; both ends always sit on codepoint boundaries.
    size_t selAnchor_ = 0;
    bool HasSelection() const { return selAnchor_ != caret_; }
    void ClearSelection() { selAnchor_ = caret_; }
    // Erases the selected range from buf (ends clamped); caret collapses to
    // its start. Returns true when something was erased.
    bool EraseSelection(std::wstring& buf);
    // Left button held after a press inside a path field: motion extends.
    bool fieldDrag_ = false;
    // Last left-press inside a field, for double-click word selection.
    Uint64 lastClickTicks_ = 0;
    int lastClickField_ = 0; // 0 = none/outside, 1 = source, 2 = dest

    // Cached copy of the last completed results (updated by syncResultsCache).
    ResultSet uiResults_;
    bool resultsReadySeen_ = false;
    // Slowest-directories tops of the displayed run, cached once with the
    // results above (same hook, so a new run always replaces them and they
    // can never go stale). Plus the run-global hash-cache hit count.
    profiling::DirTimingReport uiDirTiming_;
    uint64_t uiHashCacheHits_ = 0;
    // Tempistiche view state (GUI-only): selected side (0 = A, 1 = B) and the
    // first visible content line of the panels (wheel scroll, own model).
    int timingSide_ = 0;
    int timingScroll_ = 0;
    // A/B roots used by the currently displayed results, captured when the
    // results arrive so the context-menu targets never follow later field
    // edits. A = source field, B = destination field.
    std::wstring resultsSourceRoot_;
    std::wstring resultsDestRoot_;
    // Whether the displayed results come from an offline/snapshot comparison
    // (captured from UiSnapshot::lastUsedSnapshot, which describes the run
    // that produced the results). The A side is then an index, not a live
    // filesystem, so "Apri A" is never offered.
    bool resultsOffline_ = false;
    // GUI-side transient note appended to the status line (sync feedback,
    // preconditions). Cleared on new results / new scan / new sync.
    std::wstring localNote_;
    // True when the in-flight sync came from "Sincronizza tutto" (report
    // dialog always shown) vs a single-row action (dialog only on failure).
    bool syncWasGlobal_ = false;

    // Right-click context menu over a result row ("Apri A/B in Esplora
    // risorse", "Riscansiona", sync actions). Only the items whose side path
    // exists are shown, so the menu stores resolved target paths (or the
    // row's relative path for a rescan/sync item), never row indices.
    struct CtxMenuItem {
        std::string labelUtf8;
        std::wstring targetPath; // explorer target; empty for rescan/sync items
        bool isRescan = false;
        std::wstring relPath; // row identity for rescan/sync items
        bool isSync = false;
        sync::ManualOp syncOp = sync::ManualOp::CopyToDst;
        bool syncToA = false; // manual direction: content flows B -> A
    };
    // Forwards one single-file re-verification to the orchestrator with the
    // settings frozen at click time. Silently ignored when busy/offline.
    void RequestSingleVerify(const std::wstring& relPath);
    // Picks up a finished single-verify outcome (if any) and folds it into
    // uiResults_ (row replace/remove, stats fix, cache rebuild).
    void PollSingleVerify();
    // Forwards one manual sync action from a context-menu item: builds the
    // single-action plan from the live row and runs it on the sync worker.
    // Recursive directory deletes ask for confirmation first.
    void RequestSyncAction(const CtxMenuItem& item);
    // Global "Sincronizza tutto" (A -> B): builds the plan from the displayed
    // results, shows the summary/confirm dialog, runs it on the sync worker.
    void onSyncAll();
    // Picks up a finished sync report (if any): retires successful rows via
    // ApplySingleResult, then shows the summary note (plus a dialog for full
    // syncs and failures).
    void PollSyncReport();
    bool ctxOpen_ = false;
    int ctxX_ = 0, ctxY_ = 0, ctxW_ = 0, ctxH_ = 0;
    std::vector<CtxMenuItem> ctxItems_;
    // Filtered view of uiResults_.problems, rebuilt only by rebuildFilteredCache
    // (new results or filter change). Render + mouse handlers read this instead
    // of rescanning problems every frame/event.
    //
    // INVARIANT (M1): every pointer here must address a row inside the LIVE
    // uiResults_.problems storage. The cache is therefore only valid between a
    // rebuildFilteredCache() and the next mutation of uiResults_. Any code that
    // mutates uiResults_ (syncResultsCache, PollSingleVerify, PollSyncReport)
    // must either clear this cache before the mutation or rebuild it before any
    // reader runs -- never read it while it still points into replaced/freed
    // storage. refreshVisibleSelectionState carries a debug-only assert that
    // enforces this range.
    std::vector<const FileResult*> filteredCache_;
    // M12b: FoldForCompare(relativePath) for each filteredCache_ row, same
    // length and order (empty key = root-error row). Filled/cleared together
    // with filteredCache_; lets the visible tri-state and the shift-anchor
    // search reuse the folded keys instead of refolding every visible path on
    // each click (measured > 30 ms per refresh at 200k rows).
    std::vector<std::wstring> filteredKeys_;
    // M8: multi-select set + shift anchor, extracted to the pure RowSelection
    // class (unit-tested in tests/test_ui_logic); semantics unchanged.
    RowSelection rowSel_;
    // Tri-state of the visible rows, refreshed only when the selection or the
    // filtered cache changes (never per frame).
    bool allVisibleSelected_ = false;
    bool anyVisibleSelected_ = false;

    // All business state lives here; the view reads a per-frame snapshot.
    bv::ScanOrchestrator orch_;
};

} // namespace bv::ui
