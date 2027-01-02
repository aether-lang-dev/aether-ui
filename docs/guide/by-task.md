# Examples by task

Before writing a piece of UI, open the example that already does it and
copy its shape. Each line names the example, under `examples/` or `apps/`,
and what to look at in it. Every example has a driver spec under
`tests/<name>/` showing how to test the same thing.

## Laying out a window

| To | Look at |
|---|---|
| Build a window as nested blocks, styled where written | `examples/calculator`: `window { vstack { grid { … } } }`, `bg_color` and `margin` inside the blocks, closures that write the variables around them |
| Size inside the block: a row that takes the leftover, a fixed-width column | `examples/fillacross_demo`: `weight(1)`, `width(140)` |
| A bar of fixed height over a filling body | `examples/barfill_demo`: `height(56)` in the bar's block |
| A weighted area beside a fixed-height box, in a split view's pane | `examples/splitfill_demo` |
| A weighted row of columns in a pane | `examples/fillnest_demo` |
| A pane that is a row: a weighted column beside a fixed-width one | `examples/splitcol_demo` |
| A split view whose divider opens at a position and holds it | `examples/splithold_demo`, `examples/split_demo` |
| Tabs | `examples/tabs_demo` |
| A toolbar button whose face is a picture (a canvas of vector symbols) and is still a button: clicks, takes the keyboard, is named by its label | `examples/button_content_demo`: `button("Raise") { canvas_create(24, 24) … }`, or `button_set_content(button, face)` by handle |

The in-block words and their handle forms are tabled in
[dsl-with-scope.md](dsl-with-scope.md).

## State that widgets follow

| To | Look at |
|---|---|
| A status line, a greyed button, a spinner, bound to state | [state-and-binding.md](state-and-binding.md), then `examples/bindings_demo`: `ui_state_s`, `bind_text`, `bind_enabled`, `bind_hidden` |
| A text field two-way bound to a string | `examples/bindings_demo`, `examples/submit_demo`: `textfield_bound` |
| A number typed or stepped, saved once on commit (Return, focus out, an arrow), not per keystroke | `examples/numberfield_demo`: `numberfield(min, max, step, value) callback \|v: float\| { … }` |
| A value derived from two others, a list rebuilt from list state | `examples/rbind_demo`: `computed_s`, `each_bind` |

## Lists, grids and text

| To | Look at |
|---|---|
| A list whose rows are built by a callback, and its selection | `examples/listbox_demo`; `apps/font_picker` for `listbox` with `on_select` |
| A large virtualised grid configured in its own block | `examples/datagrid_demo`: `datagrid(…) { cells() callback …; headers() callback … }` |
| A file list's icon beside each name, in a grid | `examples/datagrid_demo`, "Icons": `cell_icon(16) callback \|r: int, c: int\| { return png_base64 }`, "" for a cell with none |
| The system's own icon for each file, or a small picture of it, in a grid or on a canvas | `examples/fileicon_demo`: `file_icon_rgba(path, 32)`, `image_thumbnail(path, 128)`; `png_base64(pix, w, h)` for `cell_icon` |
| A label with some words bold, coloured or a link | `examples/richtext_demo`: `richtext(300) { span("Copied ", ""); span("12 files", "bold"); span_link("the log", url) }`, `richtext_on_link` |
| An app-wide Primary+C or Primary+A that leaves selected words, or a text area, its own | `shortcut_when("Primary+C", \|\| { return 1 - focus_within(page) }, \|\| { … })`. Ask `focus_within(w)`, not `focused_widget() == w`: on macOS the focus in a textarea is named by its inner part. `examples/richtext_demo` |
| Files dragged out of a grid, several at once; zooming with two fingers | `examples/dragout_demo`: `drag_files(paths)` inside `on_drag(datagrid_widget(g))`; `on_pinch(canvas_widget(cv)) callback \|scale: float, x: float, y: float\| { … }` |
| A results grid that fills its region and takes a new result of any size | `examples/gridfill_demo`: `datagrid(0, 0, 0, 0, 0) { … }` (0 shown rows and columns: as many as fit), `datagrid_set_rows`, `datagrid_set_cols` |
| A grid's row double-click | `examples/dblclick_demo` |
| A multi-line editor with key handling | `examples/textarea_demo`: `text_editor(…) { onkey() callback … }`; `apps/maerkdown` for a whole editor |
| A Markdown document to read: a preview, help, release notes | `import ui.markdown`: `m = markdown(src, folder)`, `markdown_on_link(m) callback \|to: string\| { … }`; `examples/markdown_demo`. To edit one, `apps/maerkdown`. `ui.mdtext` is the reader by itself |
| A pager under a long list: which page numbers and gaps to show | `import ui.pagination`: `pagination_len(page, total, 1, 1)` and `pagination_at(…, i)` (0 is a gap, "…"); `ui/pagination.ae` has the loop |
| Two letters and a stable colour for a person with no picture | `import ui.avatar`: `initials("Ada Lovelace")` is "AL", `avatar_color(email)` a packed 0xRRGGBB that is the same on every launch |
| Calendar arithmetic: a month grid, the same day next month, ISO weeks | `import ui.civildate`: a date is an int (days since 1970-01-01), so `d + 1`, `b - a` and `<` work; `date_add_months` clamps 31 Jan to the end of February |
| A value that moves to a goal and can be sent elsewhere on its way: a drawn thing that springs, slides or is flung | `import ui.motion`: `t = track_retarget(t, goal, spring(3.0, 0.75))` when the goal changes, `t = track_advance(t, dt)` each frame, draw `t.x`; `ui/motion.ae` has the loop |
| Which fields of a form are wrong, in order, with one message each | `import ui.formrules`: `f = form_check()`, `check_required(f, "name", v, "Enter a name")`, then `form_error(f, "name")` ("" when right) and `form_valid(f)` |
| Whether a theme's text and edges can be read, light and dark | `scheme_contrast_issues(sc)` is 0 when they can, and `scheme_contrast_issue(sc, i)` names each pair that cannot; `import ui.contrast` for `contrast_ratio(a, b)` of any two colours |
| A light theme that is the dark one with some colours changed | `day = scheme_derive(night)`, then `role(day, "surface", …)`; `tests/scheme_contrast` does it |

## Doing work, and talking to the user

| To | Look at |
|---|---|
| Work off the UI thread, the result back on it | `apps/LisMusic`, `lis_net.ae`: `worker.run(|| { … }, |r| { … })`; the done closure runs on the UI thread |
| A lookup at each keystroke, where only the latest answer may be shown | `background_keyed("search", results, work, done, dropped)`: starting work under a key cancels the work in flight under it; `tests/background_keyed` |
| Tabs the user opens, closes, renames and moves | `examples/tabs_demo`: `tab(tv as int, "Notes") { … }`, `tab_remove`, `tab_set_title`, `tab_move` |
| Three panes side by side | a `splitview` as the second pane of a `splitview` |
| Which bookmark or folder dropped files were let go over | `examples/filedrop_demo`: `on_file_drop(…)`, then `drop_position()` against `widget_shown_rect(h)` |
| A sidebar row: a button with its words at the left | `examples/button_content_demo`: `text_anchor(row, "start")` |
| Keep the display on, look at the battery, tap the hand, know a copy was made | `examples/device_demo`: `keep_screen_on(1)`, `battery_level()`, `plugged_in()`, `haptic("tap")`, `clipboard_write(text)` |
| Show what is playing in Control Centre, hear the media keys | `examples/nowplaying_demo`: `now_playing(title, artist, album, cover, seconds)`, `now_playing_state(playing, position)`, `on_media_key()`, `now_playing_clear()` |
| One of the toolkit's icons: search, play, folder, trash … | `examples/icons_demo`: `icon(ICON_PLAY, 24, "#333")`, `icon_button` |
| Say what the controls drawn on a canvas are, so that a test, and a screen reader on macOS, finds them by name and presses them with no coordinates | `examples/semantics_demo`: `canvas_semantics(cv) callback \|all\| { semantics(all, "save", "button", "Save") { semantics_bounds(…); semantics_takes("press") } }`, `canvas_on_semantics`; then the driver's `/find?role=button&name=Save`, and VoiceOver on macOS, with `semantics_live("polite")` for a message to read out ([accessibility](../design/accessibility.md)) |
| Show a board: columns of cards that are dragged from one to another | `examples/board_demo`: `board() callback \|id, card, wide\| { … }`, `board_column`, `board_cards`, `on_drop`; `ui.lanes` is its arithmetic, for a board drawn otherwise |
| Show a long list whose rows are of different heights (messages, notes) | `examples/rowlist_demo`: `row_list(60, count) callback \|i, row\| { … }`, `row_list_set`, `row_list_added`, `row_list_to` |
| Draw a line of text with emoji, Japanese or Arabic in it | `examples/text_line_demo`: `text_line(x, y, 24, "Hi 👋 there") { fill(…) }`, `text_line_width` |
| Know where a word of a drawn line lies, or find a face for another script | `text_paths_spans(line, from, to, size)`, `face_with(0x5D0, 0, 0)` with `text_path_in`; [ae2d's README](../../deps/ae2d/README.md) |
| Draw an SVG icon in any colour inside a scene; turn or mirror a picture | `examples/vgicon_demo`: `icon_open(svg)`, `icon(doc, x, y, w, h) { fill(…) }`, `image(…) { transform("rotate(…)") }` |
| Save a drawing as an SVG, and open one to change it | ae2d's `vg/test/test_scene_svg.ae`: `svg, left_out = scene_svg(scene)`, `g() { e = load_svg_into(svg) }`, `css_id` and `css_style` |
| A drawing made again each frame, most of it as it was | ae2d's `vg/test/test_kept.ae`: `kept("hills", version) callback \|at\| { … }` |
| Ask for a date, or draw a calendar of your own | `examples/datefield_demo`: `date_field("Due", day) callback \|day: int\| { … }`; `ui.month` has the days, the keys and the words |
| Draw the window's title bar: tabs, a search field or a name where the system's was, its buttons kept or not | `examples/titlebar_demo`: `window_titlebar(0, 44) { … }`, `window_titlebar_buttons(0, 0)` for an app with buttons of its own; `window_drag_area()` for anything else that should move the window |
| Know when a window closes or changes size; a least size, maximised, full screen, minimised, kept on top | `examples/windowstate_demo`: `window_on_close(win, cb)`, `window_on_resize`, `window_min_size`, `window_maximize`, `window_state` |
| Open and save dialogs, for some kinds of file or for several at once, answerable from a test | `examples/prompt_demo`: `open_file`, `open_files`, `save_file_types`, and the driver's queued answers |
| Keyboard shortcuts, chords, shortcuts in a scope | `examples/shortcut_demo` |
| A context menu | `examples/context_menu` |
| A drawn menu that opens at a press and is chosen from by letting go | `examples/pressmenu_demo`: `canvas_pass_press(from, to)` |
| An engine's picture (Vulkan, D3D, Metal) in a panel, with your own drawing over it; panels that overlap, move and are raised | `examples/enginepanel_demo`: `native_view`, or `frame_view` on GTK4, under a `canvas_create` in a `zstack` |
| Paste a screenshot, copy a picture | `examples/clipboard`: `clipboard_read_png`, `clipboard_write_png` |
| Copy and paste files, show one in Finder or Explorer | `examples/clipboard`: `clipboard_write_files`, `clipboard_read_files`, `reveal` |
| A middle click, a mouse's back and forward buttons | `examples/secondary_demo`: `on_middle_click`, `window_on_nav` |
| A question before a window closes | `examples/windowstate_demo`: `window_may_close` |
| Save when the app is put aside, refresh when it is taken up; be opened by a link of the app's own | `examples/applink_demo`: `on_app_pause`, `on_app_resume`, `on_open_link("folio")`; [app-links.md](app-links.md) |
| Mix what a canvas draws with what is under it (multiply, screen, difference…), or invert part of it | `examples/blend_demo`: `canvas_group_begin` … `canvas_group_end_blend(c, 1.0, "multiply")`, `canvas_invert_rect`; in vg `blend("multiply")` in a shape's or a `g()`'s block |
| A menu inside a menu, a check mark on an item, a menu at a place in a widget | `examples/submenu_demo`: `submenu(label) { … }`, `menu_add_menu`, `menu_item_set_checked`, `command_bind_checked`, `menu_popup_at` |
| A command palette over every command | `examples/palette_demo`: `command_palette("Primary+Shift+P")` |
| A popover beside its button: below it, above it near the bottom, kept in the window | `examples/popover_demo`: `overlay_beside(0, card, anchor, "bottom", "center")`; `overlay_beside_rect` beside a caret or a point |
| A scroll bar of your own, or a log that stays at its end | `examples/drawnbar_demo`: `scrollview_on_scroll(h) callback \|pos, range\|`, `scrollview_scroll_to(h, y)`, `scrollview_bar(h, 0)` |
| Text up the side of a drawing | `examples/drawnbar_demo`: `canvas_fill_text_turned(cv, -90.0, …)` |
| An app that is light or dark by its own choice, whatever the system's | `examples/appearance_demo`: `set_appearance("light" \| "dark" \| "system")`, for every window and sheet; `is_dark_mode()` and `use_styles_pair` go by it |
| Motion that stops when the person asked their OS for less | `reduced_motion()`; `transition` and overlay tweens already do |
| Plainer drawing, or larger type, for a person who asked their OS for it | `examples/settings_demo`: `high_contrast()`, `reduced_transparency()`, `text_scale()`; `on_accessibility_change() callback { … }` when one changes |
| A field that stays above a phone's keyboard; the room its bars take | `examples/settings_demo`: `keyboard_inset()`, `safe_insets()`, `on_insets_change() callback { … }` |
| The app saving a picture of its own window | `examples/settings_demo`: `save_window_png(path)`, or `window_png_base64()` |
| A row of actions the keyboard reaches as one Tab stop, arrows across it | `examples/toolbar_demo`: `toolbar("Format") { btn(…); btn(…) }` (`toolbar_vertical` for a column); `toolbar_active(tb)` is the Tab stop |
| A shortcut shown as keycaps ("press Ctrl+K") | `examples/toolbar_demo`: `kbd("Primary+K")`, spelt as `shortcut` takes it and shown as the platform's menus show it |
| An action refused without an alert ("Can't move a folder inside itself.") | `examples/toolbar_demo`, the recipe below: an inline notice |

## In a frame something else owns

| To | Look at |
|---|---|
| Frosted glass over a drawing, or a picture cut to the shape of another picture | `examples/glass_demo`: `rrect(…) { backdrop_blur(12); fill("rgba(255,255,255,0.25)") }`, `image(…) { image_pixels(…); image_mask(…) }` |
| A game's HUD and menus drawn by aether-ui into the game's own frame (a texture, or a list of ops for its renderer), with the game's input passed in | `examples/offscreen_hud`: `offscreen(w, h)`, `frame(off) { …vg DSL… }`, `pixels(off)` or `draw_list(off)`, `input_pointer` / `input_key` / `on_key`, `offscreen_free(off)` when done with it; [design/offscreen-host-frame.md](../design/offscreen-host-frame.md) |

## Testing it

| To | Look at |
|---|---|
| Arm the driver and drive an app from a spec | `examples/testable` and `tests/testable/`; `tests/lib/uidriver.ae` for the verbs. Build with `AETHER_UI_WITH_DRIVER=1`, or the app never opens its port ([porting.md](porting.md), "Testing") |
| Read layout back as numbers, not screenshots | any `tests/*demo/spec_*.ae` reading `widget_int_field_by_id(id, "h")`, e.g. `tests/splitfill_demo`; `tests/gridfill_demo` checks a region is filled, at several window sizes |
| Port a whole app, test-first | [porting.md](porting.md) |

## Recipe: an inline notice for a refused action

When an action is refused and there is nothing for the person to decide
("Can't move a folder inside itself."), an alert is too loud: it takes the
focus and wants a click. Say it in one quiet line where the action was, with
a way to dismiss it, and tell a screen reader. It needs no API of its own
(after TokitoUI's `feedback/notice.rs`, toolkit-envy T9):

```aether
refused = ui_state_b(0)
notice = NO_WIDGET
btn("Move") callback {
    if inside_itself() == 1 {
        ui_set_b(refused, 1)
        a11y_announce(notice, "Can't move a folder inside itself.")
        return
    }
    …
}
notice = hstack(8) {
    margin(2, 2, 2, 10)
    text("ⓘ")
    text("Can't move a folder inside itself.")
    spacer()
    btn("Dismiss") callback { ui_set_b(refused, 0) }
}
_n = style_bg_color(notice, 0.5, 0.5, 0.5, 0.12)   // a tint, never red
_c = style_corner_radius(notice, 6.0)
bind_hidden(notice, refused, 1)                      // shown while refused
```

`examples/toolbar_demo` has it working, and its spec shows it and
dismisses it.

