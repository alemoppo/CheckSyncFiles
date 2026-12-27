// Tests for the pure UI logic extracted in M8: RowSelection (checkbox set,
// shift anchor, tri-state, prune) and ListGeometry (row hit-testing). No SDL,
// no I/O: deterministic unit tests.

#include <string>
#include <vector>

#include "Comparison/ComparisonResult.h"
#include "Filesystem/PathUtil.h"
#include "TestHarness.h"
#include "UI/ListGeometry.h"
#include "UI/RowSelection.h"
#include "UI/SyncBlockNote.h"
#include "UI/Standby.h"
#include "KeepAwake.h"

using namespace bv;
using namespace bv::ui;
namespace listgeo = bv::ui::listgeo;

TEST("power: worker prevents idle sleep only during its operation", [] {
    const auto original = SetThreadExecutionState(ES_CONTINUOUS);
    EXECUTION_STATE active = 0;
    {
        bv::KeepAwake awake;
        active = SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    }
    const auto restored = SetThreadExecutionState(ES_CONTINUOUS | original);
    CHECK(original != 0);
    CHECK(active & ES_SYSTEM_REQUIRED);
    CHECK(!(active & ES_DISPLAY_REQUIRED));
    CHECK(restored != 0);
    CHECK(!(restored & ES_SYSTEM_REQUIRED));
});

TEST("standby: checking during sync ignores the previous successful scan", [] {
    Standby sleep;
    ScanOrchestrator::UiSnapshot st;
    st.resultsReady = st.sourceOk = st.destinationOk = true;
    ResultSet results;
    sleep.startScan();
    CHECK(!sleep.finishScan(st, results));
    sleep.startSync();
    st.syncRunning = true;
    sleep.toggle(st);
    CHECK(!sleep.finishScan(st, results));
    st.syncRunning = false;
    CHECK(!sleep.finishScan(st, results));
    sync::SyncReport report;
    report.doneCount = 1;
    CHECK(sleep.finishSync(report));
    CHECK(!sleep.finishSync(report));
    CHECK(!sleep.finishScan(st, results));
});

TEST("standby: idle toggle only arms future runs and unchecking disarms the current scan", [] {
    Standby sleep;
    ScanOrchestrator::UiSnapshot st;
    st.resultsReady = st.sourceOk = st.destinationOk = true;
    ResultSet results;
    sleep.toggle(st);
    CHECK(!sleep.finishScan(st, results));
    sleep.startScan();
    CHECK(sleep.finishScan(st, results));
    CHECK(!sleep.finishScan(st, results));
    sleep.startScan();
    st.running = true;
    sleep.toggle(st);
    st.running = false;
    CHECK(!sleep.finishScan(st, results));
    st.running = true;
    sleep.toggle(st);
    CHECK(!sleep.finishScan(st, results));
    st.running = false;
    CHECK(sleep.finishScan(st, results));
});

TEST("standby: completed scans tolerate file errors but not cancellation or incomplete results", [] {
    Standby sleep;
    ScanOrchestrator::UiSnapshot st;
    st.resultsReady = st.sourceOk = st.destinationOk = true;
    sleep.toggle(st);
    ResultSet results;
    sleep.startScan();
    st.cancelled = true;
    CHECK(!sleep.finishScan(st, results));
    st.cancelled = false;
    CHECK(!sleep.finishScan(st, results));
    sleep.startScan();
    results.stats.readErrors = 1;
    results.stats.changedDuringScan = 1;
    results.stats.accessDenied = 1;
    st.hashingErrors = 1;
    CHECK(sleep.finishScan(st, results));
    CHECK(!sleep.finishScan(st, results));
    sleep.startScan();
    results.markIncomplete();
    CHECK(!sleep.finishScan(st, results));
});

TEST("standby: unreadable subfolders allow sleep without making results complete", [] {
    Standby sleep;
    ScanOrchestrator::UiSnapshot st;
    st.resultsReady = st.sourceOk = st.destinationOk = true;
    sleep.toggle(st);
    ResultSet results;
    results.markIncomplete();
    results.listingGaps = 2;
    sleep.startScan();
    CHECK(sleep.finishScan(st, results));
    CHECK(!results.enumerationComplete);
    CHECK(!sleep.finishScan(st, results));
    sleep.startScan();
    st.cancelled = true;
    CHECK(!sleep.finishScan(st, results));
    st.cancelled = false;
    sleep.startScan();
    st.destinationOk = false;
    CHECK(!sleep.finishScan(st, results));
    st.destinationOk = true;
    sleep.startScan();
    st.checkpointAborted = true;
    CHECK(!sleep.finishScan(st, results));
});

TEST("standby: sync errors and disk full allow sleep, cancellation and rejected roots do not", [] {
    Standby sleep;
    sleep.toggle({});
    auto checkReport = [&](sync::SyncReport report, bool expected) {
        sleep.startSync();
        CHECK(sleep.finishSync(report) == expected);
        CHECK(!sleep.finishSync(report));
    };
    sync::SyncReport report;
    checkReport(report, false);
    report.failedCount = 1;
    report.rootsRejected = true;
    checkReport(report, false);
    report.rootsRejected = false;
    checkReport(report, true);
    report.diskFullAbort = true;
    checkReport(report, true);
    report.doneCount = 1;
    checkReport(report, true);
    report.diskFullAbort = false;
    checkReport(report, true);
    report.cancelled = true;
    checkReport(report, false);
});

namespace {

FileResult Row(const std::wstring& rel) {
    FileResult r;
    r.relativePath = rel;
    return r;
}

std::vector<const FileResult*> Ptrs(const std::vector<FileResult>& rows) {
    std::vector<const FileResult*> out;
    out.reserve(rows.size());
    for (const FileResult& r : rows) out.push_back(&r);
    return out;
}

// The stored keys are FoldForCompare(relativePath): normalise expectations.
std::wstring Fold(const std::wstring& s) { return pathutil::FoldForCompare(s); }

} // namespace

TEST("ui-rowsel: plain toggle, folded keys, empty-path rows inert", [] {
    const std::vector<FileResult> rows = {Row(L"a.txt"), Row(L""), Row(L"B.TXT")};
    const std::vector<const FileResult*> ptrs = Ptrs(rows);
    RowSelection sel;

    CHECK(!sel.IsSelected(L"a.txt"));
    // Folded match: the stored key is case-insensitive.
    sel.Toggle(ptrs, 0, /*shift=*/false);
    CHECK(sel.IsSelected(L"A.TXT"));
    CHECK(sel.anchor() == Fold(L"a.txt"));
    CHECK_EQ(sel.selected().size(), 1ull);

    // Plain toggle on the same row clears it; the anchor stays on the key.
    sel.Toggle(ptrs, 0, false);
    CHECK(!sel.IsSelected(L"a.txt"));
    CHECK(sel.anchor() == Fold(L"a.txt"));
    CHECK(sel.selected().empty());

    // Root-level error rows (empty relativePath) are never selectable.
    sel.Toggle(ptrs, 1, false);
    sel.Toggle(ptrs, 1, /*shift=*/true);
    CHECK(sel.selected().empty());

    // Out-of-range indices are inert, never a crash.
    sel.Toggle(ptrs, 99, false);
    CHECK(sel.selected().empty());
});

TEST("ui-rowsel: shift range follows the clicked row's new state", [] {
    const std::vector<FileResult> rows = {Row(L"a"), Row(L""),  Row(L"b"),
                                          Row(L"c"), Row(L"d")};
    const std::vector<const FileResult*> ptrs = Ptrs(rows);
    RowSelection sel;

    // Plain click anchors on "b".
    sel.Toggle(ptrs, 2, false);
    CHECK(sel.IsSelected(L"b"));
    CHECK(sel.anchor() == Fold(L"b"));

    // Shift-click "d": anchor..clicked all selected (clicked row was clear).
    sel.Toggle(ptrs, 4, true);
    CHECK(sel.IsSelected(L"b"));
    CHECK(sel.IsSelected(L"c"));
    CHECK(sel.IsSelected(L"d"));
    CHECK(sel.anchor() == Fold(L"b")); // shift never moves the anchor

    // Shift-click "a" (clear) extends the range upward, skipping the empty
    // root-error row at index 1.
    sel.Toggle(ptrs, 0, true);
    CHECK(sel.IsSelected(L"a"));

    // Shift-click an already selected row clears only the anchor..row range.
    sel.Toggle(ptrs, 2, true); // range b..b
    CHECK(!sel.IsSelected(L"b"));
    CHECK(sel.IsSelected(L"a"));
    CHECK(sel.IsSelected(L"c"));
    CHECK(sel.IsSelected(L"d"));

    // Shift on the empty-path row is inert, even with a live anchor.
    sel.Toggle(ptrs, 1, true);
    CHECK(sel.IsSelected(L"a"));
    CHECK(sel.IsSelected(L"c"));
});

// M14: explicit expectations for the key-based Toggle/SelectAll (the pointer
// forms delegate to these, so comparing the two would be tautological).
TEST("ui-rowsel: Toggle(keys) shift, empty row and dead anchor", [] {
    const std::vector<std::wstring> keys = {Fold(L"a"), L"", Fold(L"b"),
                                            Fold(L"c"), Fold(L"d")};
    RowSelection sel;

    sel.Toggle(keys, 2, /*shift=*/false); // plain on "b"
    CHECK(sel.IsSelected(L"b"));
    CHECK_EQ(sel.selected().size(), 1ull);
    CHECK(sel.anchor() == Fold(L"b"));

    sel.Toggle(keys, 4, /*shift=*/true); // range b..d, clicked d is clear
    CHECK(sel.IsSelected(L"b"));
    CHECK(sel.IsSelected(L"c"));
    CHECK(sel.IsSelected(L"d"));
    CHECK_EQ(sel.selected().size(), 3ull);
    CHECK(sel.anchor() == Fold(L"b")); // shift never moves the anchor

    sel.Toggle(keys, 0, /*shift=*/true); // extend upward; range a..b
    CHECK(sel.IsSelected(L"a"));
    CHECK(sel.IsSelected(L"b"));
    CHECK_EQ(sel.selected().size(), 4ull); // a,b,c,d
    CHECK(!sel.IsSelected(L""));

    sel.Toggle(keys, 1, /*shift=*/true); // empty key in the range: inert
    CHECK_EQ(sel.selected().size(), 4ull);

    sel.Toggle(keys, 2, /*shift=*/true); // clicked b is selected: clear b
    CHECK(!sel.IsSelected(L"b"));
    CHECK(sel.IsSelected(L"a"));
    CHECK(sel.IsSelected(L"c"));
    CHECK(sel.IsSelected(L"d"));
    CHECK_EQ(sel.selected().size(), 3ull);

    sel.Toggle(keys, 99, /*shift=*/false); // out of range: inert
    CHECK_EQ(sel.selected().size(), 3ull);

    // Dead anchor (the old model is gone) degrades to a plain click and
    // re-anchors; the earlier selection survives.
    RowSelection dead;
    const std::vector<std::wstring> oldKeys = {Fold(L"old")};
    dead.Toggle(oldKeys, 0, false);
    CHECK(dead.anchor() == Fold(L"old"));
    const std::vector<std::wstring> newKeys = {Fold(L"x"), Fold(L"y")};
    dead.Toggle(newKeys, 1, /*shift=*/true);
    CHECK(dead.IsSelected(L"y"));
    CHECK(dead.IsSelected(L"old"));
    CHECK(!dead.IsSelected(L"x"));
    CHECK(dead.anchor() == Fold(L"y"));
});

TEST("ui-rowsel: SelectAll(keys) select/deselect and anchor", [] {
    const std::vector<std::wstring> keys = {Fold(L"a"), L"", Fold(L"b")};

    RowSelection sel;
    sel.SelectAll(keys, /*select=*/true);
    CHECK_EQ(sel.selected().size(), 2ull); // empty key skipped
    CHECK(sel.IsSelected(L"a"));
    CHECK(sel.IsSelected(L"b"));
    CHECK(sel.anchor() == Fold(L"a")); // first selectable key

    VisibleSelectionState ts = ComputeVisibleSelectionStateByKeys(sel, keys);
    CHECK(ts.all);
    CHECK(ts.any);

    // Deselecting the anchor's row clears the anchor.
    sel.SelectAll(keys, /*select=*/false);
    CHECK(sel.selected().empty());
    CHECK(sel.anchor().empty());
    ts = ComputeVisibleSelectionStateByKeys(sel, keys);
    CHECK(!ts.all);
    CHECK(!ts.any);

    // Deselect only part: a still-selected anchor survives.
    sel.SelectAll(keys, true); // anchor a
    CHECK(sel.anchor() == Fold(L"a"));
    sel.SelectAll({Fold(L"b")}, /*select=*/false);
    CHECK(sel.IsSelected(L"a"));
    CHECK(!sel.IsSelected(L"b"));
    CHECK(sel.anchor() == Fold(L"a"));

    // Empty model: no-op.
    RowSelection empty;
    const std::vector<std::wstring> noKeys;
    empty.SelectAll(noKeys, true);
    CHECK(empty.selected().empty());
});

TEST("ui-rowsel: a dead anchor degrades to a plain click", [] {
    const std::vector<FileResult> rows1 = {Row(L"a"), Row(L"b")};
    RowSelection sel;
    sel.Toggle(Ptrs(rows1), 0, false);
    CHECK(sel.anchor() == Fold(L"a"));

    // The anchor row is not in the new (filtered) model: shift behaves like a
    // plain toggle on the clicked row and re-anchors there.
    const std::vector<FileResult> rows2 = {Row(L"x"), Row(L"y")};
    const std::vector<const FileResult*> ptrs2 = Ptrs(rows2);
    sel.Toggle(ptrs2, 1, /*shift=*/true);
    CHECK(sel.IsSelected(L"y"));
    CHECK(sel.IsSelected(L"a")); // earlier selection survives
    CHECK(!sel.IsSelected(L"x"));
    CHECK(sel.anchor() == Fold(L"y"));
});

TEST("ui-rowsel: select-all / deselect-all and anchor rules", [] {
    const std::vector<FileResult> rows = {Row(L"a"), Row(L""), Row(L"b")};
    const std::vector<const FileResult*> ptrs = Ptrs(rows);
    RowSelection sel;

    sel.SelectAll(ptrs, /*select=*/true);
    CHECK_EQ(sel.selected().size(), 2ull); // empty-path row excluded
    CHECK(sel.IsSelected(L"a"));
    CHECK(sel.IsSelected(L"b"));
    CHECK(sel.anchor() == Fold(L"a")); // first selectable row
    VisibleSelectionState ts = ComputeVisibleSelectionState(sel, ptrs);
    CHECK(ts.all);
    CHECK(ts.any);

    // Deselect one: not all anymore, still any; it becomes the anchor.
    sel.Toggle(ptrs, 2, false);
    ts = ComputeVisibleSelectionState(sel, ptrs);
    CHECK(!ts.all);
    CHECK(ts.any);
    CHECK(sel.anchor() == Fold(L"b"));

    // Deselect all: everything goes, the dead anchor is cleared.
    sel.SelectAll(ptrs, false);
    CHECK(sel.selected().empty());
    CHECK(sel.anchor().empty());
    ts = ComputeVisibleSelectionState(sel, ptrs);
    CHECK(!ts.all);
    CHECK(!ts.any);

    // Empty model: select-all is a no-op.
    const std::vector<const FileResult*> noRows;
    sel.SelectAll(noRows, true);
    CHECK(sel.selected().empty());
});

TEST("ui-rowsel: prune drops dead keys and a dead anchor", [] {
    const std::vector<FileResult> rows = {Row(L"a"), Row(L"b"), Row(L"c")};
    const std::vector<const FileResult*> ptrs = Ptrs(rows);
    RowSelection sel;
    sel.Toggle(ptrs, 0, false); // anchor "a"
    sel.Toggle(ptrs, 1, true);  // select a..b
    CHECK(sel.IsSelected(L"a"));
    CHECK(sel.IsSelected(L"b"));
    CHECK(sel.anchor() == Fold(L"a"));

    // "a" and its anchor disappear: the key goes, the anchor is cleared.
    sel.Prune({Row(L"b"), Row(L"c")});
    CHECK(!sel.IsSelected(L"a"));
    CHECK(sel.IsSelected(L"b"));
    CHECK(sel.anchor().empty());

    // A live anchor survives a prune.
    sel.SelectAll(Ptrs({Row(L"b"), Row(L"c")}), true); // anchor "b"
    CHECK(sel.anchor() == Fold(L"b"));
    sel.Prune({Row(L"b"), Row(L"c")});
    CHECK(sel.anchor() == Fold(L"b"));
    CHECK(sel.IsSelected(L"c"));
});

TEST("ui-rowsel: SelectedRelPaths keeps live order and original casing", [] {
    const std::vector<FileResult> live = {Row(L"Dir\\A.TXT"), Row(L""), Row(L"b.txt")};
    RowSelection sel;
    sel.Toggle(Ptrs(live), 2, false);        // select "b.txt"
    sel.Toggle(Ptrs(live), 0, true);         // select the range (Folding on A)
    std::vector<std::wstring> out = sel.SelectedRelPaths(live);
    CHECK_EQ(out.size(), 2ull);
    CHECK(out[0] == L"Dir\\A.TXT"); // original casing, live order
    CHECK(out[1] == L"b.txt");

    // A selected key with no live row is not returned.
    const std::vector<FileResult> gone = {Row(L"other.txt")};
    CHECK(sel.SelectedRelPaths(gone).empty());

    // Empty relative paths are never returned (even if "selected").
    RowSelection odd;
    odd.Toggle(Ptrs({Row(L"")}), 0, false); // inert
    CHECK(odd.SelectedRelPaths({Row(L"")}).empty());
});

TEST("ui-rowsel: visible tri-state excludes empty-path rows", [] {
    RowSelection sel;
    // Nothing visible: all/any both false.
    VisibleSelectionState ts = ComputeVisibleSelectionState(sel, {});
    CHECK(!ts.all);
    CHECK(!ts.any);

    // Only a non-selectable row visible: still all/any false.
    const std::vector<FileResult> onlyEmpty = {Row(L"")};
    ts = ComputeVisibleSelectionState(sel, Ptrs(onlyEmpty));
    CHECK(!ts.all);
    CHECK(!ts.any);

    const std::vector<FileResult> rows = {Row(L"a"), Row(L""), Row(L"b")};
    const std::vector<const FileResult*> ptrs = Ptrs(rows);
    sel.Toggle(ptrs, 0, false); // only "a"
    ts = ComputeVisibleSelectionState(sel, ptrs);
    CHECK(!ts.all);
    CHECK(ts.any);

    sel.SelectAll(ptrs, true); // both selectable rows
    ts = ComputeVisibleSelectionState(sel, ptrs);
    CHECK(ts.all);
    CHECK(ts.any);
});

// M9: the blocked-action notes are pure strings, exactly the pre-M6 texts.
TEST("ui-syncblock: notes match the pre-M6 strings, None is silent", [] {
    CHECK(SyncBlockNote(SyncBlock::None).empty());

    CHECK(SyncBlockNote(SyncBlock::Busy) ==
          L"Attendi il termine dell'operazione in corso.");
    CHECK(SyncBlockNote(SyncBlock::Offline) ==
          L"Sincronizzazione non disponibile: i risultati vengono da uno snapshot "
          L"(lato A non live).");
    CHECK(SyncBlockNote(SyncBlock::NoResults) ==
          L"Serve un confronto completato tra cartelle live.");

    // Every blocker has its own note: no two reasons collapse into one.
    CHECK(SyncBlockNote(SyncBlock::Busy) != SyncBlockNote(SyncBlock::Offline));
    CHECK(SyncBlockNote(SyncBlock::Offline) != SyncBlockNote(SyncBlock::NoResults));
    CHECK(SyncBlockNote(SyncBlock::Busy) != SyncBlockNote(SyncBlock::NoResults));
});

// M13: Busy has precedence over everything, so a running operation always
// makes the click inert (the OnMouseDown gate skips Busy).
TEST("ui-syncblock: precedence Busy > Offline > NoResults > None", [] {
    // offline + running: Busy, not Offline.
    CHECK(ClassifyGroupSync(/*offline=*/true, /*running=*/true,
                            /*verifyRunning=*/false, /*syncRunning=*/false,
                            /*resultsReady=*/true, /*sourceOk=*/true,
                            /*destOk=*/true, /*rootsPresent=*/true) ==
          SyncBlock::Busy);
    // Any of verify/sync still means Busy.
    CHECK(ClassifyGroupSync(true, false, true, false, true, true, true, true) ==
          SyncBlock::Busy);
    CHECK(ClassifyGroupSync(true, false, false, true, true, true, true, true) ==
          SyncBlock::Busy);

    // Idle + offline: Offline even with missing results/roots.
    CHECK(ClassifyGroupSync(true, false, false, false, false, false, false,
                            false) == SyncBlock::Offline);

    // Idle, live, but no completed comparison: NoResults.
    CHECK(ClassifyGroupSync(false, false, false, false, /*resultsReady=*/false,
                            true, true, true) == SyncBlock::NoResults);
    CHECK(ClassifyGroupSync(false, false, false, false, true, false, true,
                            true) == SyncBlock::NoResults);
    CHECK(ClassifyGroupSync(false, false, false, false, true, true, false,
                            true) == SyncBlock::NoResults);
    CHECK(ClassifyGroupSync(false, false, false, false, true, true, true,
                            /*rootsPresent=*/false) == SyncBlock::NoResults);

    // Everything present and idle: None.
    CHECK(ClassifyGroupSync(false, false, false, false, true, true, true, true) ==
          SyncBlock::None);
});

TEST("ui-listgeo: RowIndexAt edges (gutter, partial strip, scroll clamp)", [] {
    const int top = 100;
    const int rows5 = 5; // fully visible rows
    const int bottom = top + rows5 * listgeo::kRowH + 7; // partial strip below
    const int gx0 = 12, gx1 = 36; // kMargin .. kMargin + kRowCheckHitW

    // Rows 0..4 inside the list; the 7px strip below is inert.
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx0, top, gx0, gx1), 0);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx0,
                                 top + 4 * listgeo::kRowH, gx0, gx1),
             4);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx0,
                                 top + 5 * listgeo::kRowH, gx0, gx1),
             -1); // partial strip paints no row
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx0, bottom - 1, gx0, gx1),
             -1); // last pixel is inside the strip, not a row

    // Horizontal gutter bounds: x0 inclusive, x1 exclusive.
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx0, top, gx0, gx1), 0);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx1 - 1, top, gx0, gx1), 0);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx0 - 1, top, gx0, gx1), -1);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx1, top, gx0, gx1), -1);

    // Vertically outside the viewport.
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx0, top - 1, gx0, gx1), -1);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx0, bottom, gx0, gx1), -1);

    // Scroll is clamped to [0, rowCount - visible].
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, -5, 100, gx0, top, gx0, gx1), 0);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 1000, 100, gx0, top, gx0, gx1), 95);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 3, 100, gx0, top, gx0, gx1), 3);

    // Fewer rows than visible slots: rows past the end are inert.
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 3, gx0, top, gx0, gx1), 0);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 3, gx0,
                                 top + 3 * listgeo::kRowH, gx0, gx1),
             -1);

    // Degenerate viewports and empty models.
    CHECK_EQ(listgeo::RowIndexAt(top, top, 0, 10, gx0, top, gx0, gx1), -1);
    CHECK_EQ(listgeo::RowIndexAt(top, top - 10, 0, 10, gx0, top, gx0, gx1), -1);
    CHECK_EQ(listgeo::RowIndexAt(top, top + listgeo::kRowH - 1, 0, 10, gx0, top,
                                 gx0, gx1),
             -1); // shorter than one row: no visible row
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 0, gx0, top, gx0, gx1), -1);

    // M11: the same row is hit at the checkbox gutter and inside the list
    // text area (OnRightClick uses the wider [kMargin, listRight) range).
    const int listX0 = 12, listX1 = 800;
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, gx0, top, listX0, listX1), 0);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, 500, top, listX0, listX1), 0);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, listX1 - 1, top, listX0, listX1),
             0);
    CHECK_EQ(listgeo::RowIndexAt(top, bottom, 0, 100, listX1, top, listX0, listX1), -1);
});

// M11: the shared viewport helpers (VisibleRows/MaxScroll/ClampScroll) keep
// every caller on the same formula.
TEST("ui-listgeo: VisibleRows, MaxScroll and ClampScroll", [] {
    CHECK_EQ(listgeo::VisibleRows(0), 0);
    CHECK_EQ(listgeo::VisibleRows(-1), 0);
    CHECK_EQ(listgeo::VisibleRows(listgeo::kRowH - 1), 0);
    CHECK_EQ(listgeo::VisibleRows(listgeo::kRowH), 1);
    CHECK_EQ(listgeo::VisibleRows(5 * listgeo::kRowH + 7), 5);

    CHECK_EQ(listgeo::MaxScroll(0, 5), 0);
    CHECK_EQ(listgeo::MaxScroll(3, 5), 0);
    CHECK_EQ(listgeo::MaxScroll(5, 5), 0);
    CHECK_EQ(listgeo::MaxScroll(100, 5), 95);

    CHECK_EQ(listgeo::ClampScroll(-5, 10), 0);
    CHECK_EQ(listgeo::ClampScroll(0, 10), 0);
    CHECK_EQ(listgeo::ClampScroll(4, 10), 4);
    CHECK_EQ(listgeo::ClampScroll(10, 10), 10);
    CHECK_EQ(listgeo::ClampScroll(11, 10), 10);
});
