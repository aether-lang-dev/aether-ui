# A textarea as an editor's text view

A `textarea` can be more than a box of text: the view of a code editor, a log
viewer, a notes app. What it is set up as goes in its own block, as a DSL with
scope (see [dsl-with-scope.md](dsl-with-scope.md)): `text_editor` makes a
textarea whose block says what it is and what it hears.

```aether
ta = text_editor("untitled") {
    onchange() callback |text: string| { dirty(text) }
    monospace(13.0)
    nowrap()
    line_numbers()
    own_undo()
    onkey() callback |key: string, mods: int| {
        if handled(key, mods) { return 1 }   // the program's: the textarea never sees it
        return 0                              // goes on to the textarea
    }
    onselect() callback |from: int, to: int| { status(from, to) }
    onscroll() callback |first: int| { gutter_of_my_own(first) }
}
```

Each line of the block is one piece, and each can be left out or put in its
own function, so an editor's set-up composes like any other block:

```aether
// called in a textarea's block, its _ctx is that textarea; passed on as is
code_view(_ctx: ptr) {
    monospace(_ctx, 12.0)
    nowrap(_ctx)
    line_numbers(_ctx)
}

ta = text_editor("") {
    code_view()
    onchange() callback |text: string| { reparse(text) }
}
```

The ambient forms (`monospace`, `nowrap`, `read_only`, `line_numbers`,
`own_undo`, `onkey`, `onchange`, `onselect`, `onscroll`, `onpress`) work on the textarea
whose block they are in. Outside a block, the same is had on a handle, and the
handle forms return it so they chain:

```aether
ta.textarea_wrap(false).textarea_line_numbers(true).textarea_font("monospace", 12.0)
```

## Positions are bytes

Every position is a byte offset into the UTF-8 text `textarea_get_text`
gives, on every backend: the same numbers `string.index_of` and
`string.substring` count in, so a program finds a word and selects it with
them as they are. Lines are 0-based, split at `'\n'`.

| Call | What it does |
|---|---|
| `textarea_selection(ta) -> (int, int)` | the selection; start == end is the caret |
| `textarea_caret(ta)` | the selection's end |
| `textarea_select(ta, start, end)`, `textarea_set_caret(ta, pos)` | select, or put the caret |
| `textarea_replace(ta, start, end, text)` | an edit: the caret after it, `onchange` told, the host's undo recording it while that is on |
| `textarea_insert(ta, text)` | in place of the selection |
| `textarea_line_count`, `textarea_line_of(ta, pos)`, `textarea_line_start(ta, line)` | lines, from the text |
| `textarea_first_line`, `textarea_lines_in_view`, `textarea_scroll_to(ta, line)` | the view |
| `textarea_color(ta, start, end, r, g, b)`, `textarea_mark(ta, start, end, r, g, b, a)`, `textarea_clear_colors(ta)` | colour runs of the text, and marks behind it |
| `textarea_color_at(ta, pos)`, `textarea_mark_at(ta, pos)` | the run there as `0xAARRGGBB`, `-1` for none |

Colour runs are the program's: an edit moves them with the text, and typing
next to one does not extend it. A syntax colourer clears and lays its runs
again from its own parse; a find marks its matches.

## What is in effect

`textarea_wraps`, `textarea_is_read_only`, `textarea_has_line_numbers`,
`textarea_has_host_undo`, `textarea_font_family` and `textarea_font_size` say
what the backend applied, not what was asked, and the driver's `/widgets`
reports the same for every textarea (`sel_start`, `sel_end`, `first_line`,
`lines_shown`, `wrap`, `read_only`, `line_numbers`, `host_undo`,
`font_family`, `font_size`). A textarea starts wrapping, with the host's undo
on, typed into, with no gutter, in the platform's face.

## Keys

`onkey` sees each key before the textarea does, as `window_on_key` names it
(`"k"`, `"Return"`, `"Left"`) with the modifiers held as bits (1 shift, 2
control, 4 option or alt, 8 command). Returning 1 keeps the key from the
textarea: an editor's own bindings, and its own undo with `own_undo()` so the
host's keys for undo do not fight it.

## Presses

`onpress` hears a press of the pointer (or a touch) before the textarea
does: the byte offset under it, which click of a run it is (2 a double
click, 3 a triple), and the button (1 primary, 2 secondary, 3 middle).
Returning 1 takes the press: no caret moved, no word selected, no menu. An
editor with its own idea of a word, a line or a paragraph takes the runs of
clicks and leaves single ones to the textarea, whose selection `onselect`
then reports:

```aether
onpress() callback |at: int, clicks: int, button: int| {
    if button == 1 && clicks < 2 { return 0 }
    select_unit(at, clicks)
    return 1
}
```

`textarea_on_click(ta, cb)` is the handle form. The driver presses as a
person does with `POST /widget/{id}/text_click?at=N&count=K&button=B`.

## Where a place is shown

`textarea_point(ta, at)` says where the place before byte offset `at` is on
the screen: its x, the top of its line and the line's height, the view's
scroll taken into account, in the coordinates `overlay()` places in (from
the top left of the window's content, as `"top-start"`'s margins are). A
list of completions goes under the caret:

```aether
x, y, h = textarea_point(ta, textarea_caret(ta))
ov = overlay(0, list, "top-start", x, y + h)
```

Overlaying the same content again moves it, so one list can follow the
caret, hidden with `set_hidden` while it is not wanted.

`examples/textarea_demo` and `tests/textarea_demo/spec_textarea_demo.ae` work
each of these on every backend.
