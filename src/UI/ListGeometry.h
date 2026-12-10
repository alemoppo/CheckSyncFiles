#pragma once

namespace bv::ui::listgeo {

// Fixed row height of the results list: shared by the drawing code, the
// scrollbar math and the hit-testing helpers below, so they can never drift.
inline constexpr int kRowH = 20;

// Row index under a click inside the results-list checkbox gutter, or -1.
// Pure geometry: no state, no SDL, no I/O (unit-tested in tests/test_ui_logic).
//
//   listTop/listBottom : list viewport in pixels (bottom exclusive)
//   scroll             : first visible row (clamped to [0, rowCount-visible])
//   rowCount           : number of rows in the filtered model
//   mx/my              : cursor position
//   gutterX0/gutterX1  : checkbox gutter (x0 inclusive, x1 exclusive)
//
// A click in the partial bottom strip that paints no complete row, outside
// the gutter, above/below the viewport, or past the last row returns -1: the
// caller then treats it as inert (it must never toggle a row nobody sees).
inline int RowIndexAt(int listTop, int listBottom, int scroll, int rowCount,
                      int mx, int my, int gutterX0, int gutterX1) {
    if (rowCount <= 0) return -1;
    if (listBottom <= listTop) return -1;
    const int visible = (listBottom - listTop) / kRowH;
    if (visible <= 0) return -1;
    if (mx < gutterX0 || mx >= gutterX1) return -1;
    if (my < listTop || my >= listBottom) return -1;
    const int row = (my - listTop) / kRowH;
    if (row < 0 || row >= visible) return -1;
    const int maxScroll = rowCount > visible ? rowCount - visible : 0;
    const int clampedScroll = scroll < 0 ? 0 : (scroll > maxScroll ? maxScroll : scroll);
    const int idx = clampedScroll + row;
    return idx < rowCount ? idx : -1;
}

} // namespace bv::ui::listgeo
