# A data grid: design note

Status: phase 1 built (2026-10-10): `datagrid` in `ui/module.ae`, with
`vslider` added for its scrollbars; the scrolling was decided as its own
viewport with native sliders (option B below, Paul's call), not a native
scroll view. Phase 2 built the same day (selection and keys), and phase 6
began: sae pages have `ui.datagrid`; moving sae's spreadsheet onto it is that
demo's own session's work. Phase 3 (column resize and reorder) built
2026-10-11 on a new any-widget `on_drag`. Phase 4 (editing) built the
same day, and phase 5 (accessibility) the day after. All six phases are
built; sae's spreadsheet moving onto the grid is that demo's own work. Asked for by sae's spreadsheet (demo 18), which
built about 120 lines of grid by hand in `vg`; the same widget would make data
grids, log viewers and property sheets cheap. The ask, from a cloud session
building that demo: Swing's `JTable`, QML's `TableView` or Flutter's
`TwoDimensionalScrollView` — virtualised cells, resizable and reorderable
columns, a selection model, cell editors, a sticky header, scrolling both
ways, and something a screen reader can read.

## What exists (survey, 2026-10-10)

- `table(cols, cell)` (`ui/module.ae` ~5415) is composed in Aether on every
  backend: a header `hstack` of flat buttons with fixed widths over a
  `listbox` body. It has sorting (`table_sorter`, a stable insertion sort
  with a view/model split), filtering (`table_filter`), delegate columns
  (`table_col_delegate`), single-row selection and Up/Down keys inherited
  from `listbox`, and roles `table` / `columnheader`.
- `listbox` has single, multi-toggle and standard (click, ctrl/cmd, shift
  range) selection, one roving tab stop, Up/Down/Home/End/Enter, and row
  drag-reorder.
- `vlist` is the only virtualised list, and only one-dimensional: native on
  GTK4 (GtkListView), AppKit (a one-column NSTableView) and Android
  (ListView), composed on Win32 and UIKit.
- Missing for a grid: column or row virtualisation in `table`, column resize
  and reorder, cell (not row) selection and ranges, Left/Right cell
  movement, in-place editing (`docs/design/toolkit-envy.md` §2: "nothing
  equivalent"), a sticky header (today it scrolls away unless the app
  scrolls only the body), and `grid` / `row` / `gridcell` roles with row and
  column indices (rows still say `listitem`).

## The three ways to build it

| | A. Native per backend | B. Composed, virtualised | C. Drawn in vg |
|---|---|---|---|
| What | GtkColumnView, a multi-column NSTableView, Win32 ListView (LVS_REPORT, owner data), UICollectionView, Android RecyclerView | Aether code over real widgets: a 2D window of live cell widgets, recycled as it scrolls | one canvas; cells are vg text and rects |
| Accessibility | the platform's own grid | real widgets with `grid` / `row` / `gridcell` roles and indices | needs the vg semantics bridge (wishlist item 9) first |
| Cost | five controls with five feature sets; editing and resize differ on each; months | one implementation, the existing listbox and selection code extended | cheapest to draw, dearest to make accessible |
| Parity | hard (each control's quirks become ours) | by construction | by construction |
| Scale | best | thousands of rows fine with a window of ~hundreds of live cells | best |

## Recommendation: B, with a contract that would let A or C replace it

Build the grid composed and virtualised (B), because parity and
accessibility come by construction and most of the parts exist. Define it
behind a small model/renderer/editor contract (the "one renderer contract"
that `toolkit-envy.md` puts first), so a backend can later swap in a native
control (A) for the parts where native wins, without changing apps.

The contract:

- **Model:** `row_count`, `col_count`, `cell_text(r, c)`, and optionally
  `cell_kind(r, c)` for a renderer to choose by. A function-backed model, so
  a 1,000,000-row source is never materialised.
- **Columns:** width (resizable, with min and max), a header label, an
  order (reorderable, kept as a view-to-model index map, like the sorter's
  map), frozen leading columns.
- **Renderer:** a closure building or updating a cell widget from
  `(r, c, value, selected, focused)`, reused for the visible window only
  (QML's pooled delegates, Q-round of toolkit-envy).
- **Editor:** begins on Return, F2, double click or typing; a `textfield`
  overlaid on the cell, committed by `on_submit` (now on every backend) or
  Tab, cancelled by Escape; `on_edit(r, c, text)` decides what is stored.
- **Selection:** cell, row or column, single or range, with an anchor and a
  focused cell; extends `listbox_selection_mode`'s vocabulary.
- **Keyboard:** arrows move the focused cell, Shift extends, Home/End,
  PageUp/PageDown, Tab/Shift+Tab along a row, Return begins or commits an
  edit.
- **Scrolling:** a body scrolled in both directions, the header row (and any
  frozen columns) pinned and kept in step with the body's offsets.

## As written

Declaratively, the grid is the receiver of its block (aether-ui's DSL with
scope, `docs/guide/dsl-with-scope.md`), and every verb also exists by handle,
returning the grid so calls chain:

```aether
g = datagrid(100000, 50, 20, 6, 1) {
    column_width(80)
    cells() callback |r: int, c: int| { return model_text(r, c) }
    headers() callback |c: int| { return letters(c) }
    on_cell_edit() callback |r: int, c: int, t: string| { model_store(r, c, t) }
}
```

sae pages write it in TypeScript the same way:
`ui.datagrid(1000000, 40, 15, 5, 1, () => { cells(…); headers(…); on_cell_edit(…) })`.
The cell function and `on_edit` get MODEL columns (what to show, what to
store); everything else speaks view columns.

## Phases, each with its proof

1. **Static grid with a sticky header.** DONE: `datagrid` (148 widgets for
   a 100,000 x 50 model; `spec_datagrid_demo`). A function-backed model, fixed
   columns, a 2D window of live cells, both-ways scrolling, the header and
   frozen columns pinned. Spec: 100,000 x 50 model, at most a few hundred
   live widgets (counted over the driver), and the header still at the top
   after scrolling to row 90,000 and column 40.
2. **Selection and keys.** DONE: one rectangle from an anchor to a cursor;
   a click selects, Shift+click extends; arrows, Shift+arrows, Ctrl+arrows
   (to the edge of the data; Ctrl+Shift extends), Home/End
   (Ctrl: the grid's corners), Page_Up/Page_Down, Ctrl/Cmd+A and Return
   (`datagrid_on_activate`); a double click is the app's with
   `datagrid_on_double_click` (in place of opening the editor, so a
   view-only grid can be heard; 2026-12-07); the cursor scrolls into view; `datagrid_select`,
   `datagrid_select_range`, `datagrid_on_select` and the cursor/anchor
   getters. Tab leaves the grid (the ARIA grid pattern: the grid is one tab
   stop); Tab along a row moves to phase 4, where it is the editor's key.
   Spec: `spec_datagrid_demo`'s second half reads the selection back as text
   and as the cells' painted colours.
3. **Column resize and reorder.** DONE: a drag on the grip at a header
   cell's right edge resizes the column as it goes (clamped,
   24-1000 by default, `datagrid_col_limits`); one that starts elsewhere on
   a scrolling column's header moves it to where it is released; frozen
   columns stay. A view-to-model column map, widths kept per model column
   so they travel with a moved column; `datagrid_col_width`,
   `datagrid_set_col_width`, `datagrid_move_col`, `datagrid_col_model`,
   `datagrid_on_col_resize`, `datagrid_on_col_move`. Built on a new
   `on_drag(widget)` (press point, then offsets) that is real on every
   backend, with the driver verb `POST /widget/{id}/drag`. Spec: widths,
   positions and order read back as geometry; cells follow. Since
   2026-10-11 the resize zone is a real 6px grip widget at each header
   cell's right edge, showing the col-resize pointer (`pointer_cursor`, new
   on every backend), so the pointer says where a drag resizes. Not yet:
   live feedback while a column is being moved (it moves on release).
   `datagrid_fit_col(g, c)` (and a double click on the grip) fits a column
   to its header and the cells on screen, measured in their own fonts
   (`text_measure`, new on every backend).
4. **Editing.** DONE: `datagrid_on_edit(g) |r, c, text|` makes a grid
   editable. F2, a double click, Return (when the grid has no on_activate)
   or typing a character opens a text field laid over the cell (each body
   cell is a zstack holding its text, so the field sits exactly on it),
   holding the cell's text (or the typed character) with the caret at the
   end (`textfield_select`, new on every backend). Return (`on_submit`)
   commits and moves down, Tab commits and moves right (Shift+Tab left),
   Escape cancels; clicking another cell, scrolling or a column change
   commits first. Tab, Shift+Tab and Escape are shortcuts live only while
   an editor has the focus, since GTK's window takes Tab for focus
   traversal before any key handler. `datagrid_edit`,
   `datagrid_edit_commit`, `datagrid_edit_cancel`, `datagrid_editor`. Spec:
   open by double click, F2 and typing; commit by Return, Tab and a click
   elsewhere; cancel by Escape; on_edit's row and column (view) and the
   caret, read back over the driver. Since 2026-10-11 a key named by a word
   ("comma", "exclam", "KP_7") opens an editor holding its character
   (`key_text`; every backend now names punctuation as GDK does), and focus
   leaving the grid (another control, Tab out) commits the open editor
   (`on_focus_change` on the grid, new on every backend); switching to
   another application does not. Also since then, `edit_text(r, c)` gives
   an editor its starting text when that is not what the cell shows (a
   formula behind its value), and `cell_style(r, c)` styles a cell from the
   model in AeCS's vocabulary (background, color, font-weight, text-align);
   the selection range is blended over a styled cell's background and the
   cursor is a 2px border, so a coloured cell still reads as coloured.
5. **Accessibility.** DONE: `a11y_grid`, `a11y_grid_row`, `a11y_grid_cell`
   and `a11y_grid_header` (and `a11y_next_role`, since GTK4 takes a role
   only at construction). The grid is a grid of rows + 1 (the header row is
   row 0) by cols; each shown row and cell is rewritten as it scrolls, so it
   names the row it shows, and each cell names its column's header. GTK4:
   roles at construction, ROW/COL_INDEX and _COUNT relations. AppKit: Table /
   Row / Cell roles, index ranges, counts, column header elements. UIKit:
   UIAccessibilityContainerDataTable on the grid, the DataTableCell ranges on
   its cells. Android: CollectionInfo / CollectionItemInfo in the widget's
   AetherA11y delegate. Win32: a UI Automation provider (Grid, Table,
   GridItem, TableItem) from WM_GETOBJECT on each part's window. Spec: the
   grid's size; a cell's role, row, column and header; a header's place, also
   after its column moved; a cell's row after scrolling. The driver reads
   GTK's test AT context, AppKit's accessors and Android's node info, so a
   value that never reached the platform fails. Windows proven once with a
   real UI Automation client (PowerShell's UIAutomationClient, on the
   interactive desktop): a 100,001 x 50 DataGrid, GetItem(2, 1) is "R1C1" at
   row 2, column 1, header "A". Not automated: VoiceOver, TalkBack and Orca
   themselves.
6. **sae.** `ui.grid` (or `ui.table`) for pages, and sae's spreadsheet moves
   onto it, dropping its hand-built grid.

Each phase runs on every lane (macOS, the iOS simulator, win11, Android,
GTK 4.6 and 4.22, ae-x64) before it lands, as the rest of aether-ui does.

## Open questions

- Whether the first phase should reuse `vlist`'s native backings for the
  rows (GTK4, AppKit, Android) with composed columns inside each row, or
  stay fully composed on every backend for one code path.
- How much of the current `table` API to keep: the grid could become what
  `table` is built on, or `table` stays as the simple form.

## Floating things (2026-10-18)

`datagrid_float(g, row, col, dx, dy, w, h)` returns a container w x h px
that floats over the body at (dx, dy) from the top-left of the cell at model
row, model column: a page fills it (a drawing, a chart). The grid works its
place out from its own column widths and row heights (hidden ones out), so it
follows scrolling, resizing, hidden rows and moved columns; `datagrid_float_move`
and `datagrid_float_remove` change and drop it. Underneath are two new
backend entry points, on all five backends: `zstack_place(h, x, y)` (a
zstack's child at an offset, signed, at its own size, clipped to the zstack:
GtkOverlay's get-child-position, constraints on AppKit and UIKit, the layout
pass on Win32, FrameLayout margins on Android) and `click_through(h, on)` (the
pointer passes through h and what is in it: can-target on GTK, a hitTest
override on AppKit, userInteractionEnabled on UIKit, WM_NCHITTEST on Win32,
non-clickable views and AetherCanvas.setPassThrough on Android; /window/pick
agrees). A float is click-through as made (`datagrid_float_takes_clicks(g, f, 1)`
makes it take the pointer: not `click_through(f, ...)`, as f is in a clip box,
below). It is clipped at the freeze line (2026-10-19): a float whose cell is in
the scrolling columns and rows goes under the frozen ones as the cells do, one
whose cell is in a frozen column or row stays within it, and one with none of
it showing is hidden. f sits in a clip box, a zstack placed at the part of f
that shows and sized to it, f placed in that at the offset that puts it where
its cell is (zstack_place clips to the zstack), so no backend has more to do.
Known limit: a row a platform draws taller than its nominal height (GTK, a
large font) moves what floats below it by the difference.
