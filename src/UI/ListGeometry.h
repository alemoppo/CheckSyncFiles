#pragma once

namespace bv::ui::listgeo {

// Fixed row height of the results list: shared by the drawing code, the
// scrollbar math and the hit-testing helpers below, so they can never drift.
inline constexpr int kRowH = 20;

// Number of fully drawn rows in a viewport of `areaH` pixels (may be 0).
inline int VisibleRows(int areaH) { return areaH > 0 ? areaH / kRowH : 0; }

// Largest valid first-visible row index (0 when everything fits).
inline int MaxScroll(int rowCount, int visible) {
    return rowCount > visible ? rowCount - visible : 0;
}

// Clamps a scroll offset to [0, maxScroll].
inline int ClampScroll(int scroll, int maxScroll) {
    return scroll < 0 ? 0 : (scroll > maxScroll ? maxScroll : scroll);
}

// Row index under a click inside a results-list region, or -1. Pure geometry:
// no state, no SDL, no I/O (unit-tested in tests/test_ui_logic).
//
//   listTop/listBottom : list viewport in pixels (bottom exclusive)
//   scroll             : first visible row (clamped to [0, rowCount-visible])
//   rowCount           : number of rows in the filtered model
//   mx/my              : cursor position
//   x0/x1              : clickable columns (x0 inclusive, x1 exclusive)
//
// A click in the partial bottom strip that paints no complete row, outside
// the x range, above/below the viewport, or past the last row returns -1: the
// caller then treats it as inert (it must never activate a row nobody sees).
inline int RowIndexAt(int listTop, int listBottom, int scroll, int rowCount,
                      int mx, int my, int x0, int x1) {
    if (rowCount <= 0) return -1;
    if (listBottom <= listTop) return -1;
    const int visible = VisibleRows(listBottom - listTop);
    if (visible <= 0) return -1;
    if (mx < x0 || mx >= x1) return -1;
    if (my < listTop || my >= listBottom) return -1;
    const int row = (my - listTop) / kRowH;
    if (row < 0 || row >= visible) return -1;
    const int idx = ClampScroll(scroll, MaxScroll(rowCount, visible)) + row;
    return idx < rowCount ? idx : -1;
}

} // namespace bv::ui::listgeo
