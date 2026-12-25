# State and binding

A label that shows "status: 3 rows", a button greyed while a query runs, a
spinner shown only while work is in flight: each of these is a piece of
**state** that one or more widgets follow. Declare the state once, bind the
widgets to it once, and from then on the program only sets the state. No
`set_text` or `style_enabled` at every place the state changes.

This is the shape to reach for whenever you are about to write the same
`set_text(status_label, ...)` in a second place.

## A worked example

```aether
import ui (window, vstack, hstack, text, btn, spacer, textfield_bound,
    ui_state_s, ui_get_s, ui_set_s, ui_state_b, ui_get_b, ui_set_b,
    bind_text, bind_enabled, bind_hidden, computed_s)
import std.worker

slow_save(name: string) -> ptr { return null }

main() {
    name = ui_state_s("")
    status = ui_state_s("ready")
    busy = ui_state_b(0)
    greeting = ui_state_s("")
    computed_s(|| { ui_set_s(greeting, "Hello, ${ui_get_s(name)}") }, name, name)

    window("Saver", 420, 200) {
        vstack(8) {
            textfield_bound("Your name", name)     // typing sets `name`
            bind_text(text(""), greeting)          // follows `greeting`
            hstack(8) {
                spacer()
                save = btn("Save") callback {
                    if ui_get_b(busy) == 1 { return }
                    ui_set_b(busy, 1)
                    ui_set_s(status, "saving...")
                    n = ui_get_s(name)
                    _ok = worker.run(
                        || { return slow_save(n) },
                        |_r: @keep ptr| {
                            ui_set_b(busy, 0)
                            ui_set_s(status, "saved ${n}")
                        })
                }
                bind_enabled(save, busy, 1)        // greyed while busy is 1
            }
            spinner = text("working...")
            bind_hidden(spinner, busy, 1)          // shown only while busy
            bind_text(text(""), status)            // the status line
        }
    }
}
```

The Save handler never touches a widget: it sets `busy` and `status`, and
the button, the spinner and the status line follow. An app with several
background tasks keeps one status cell and one busy cell in its state
struct, and every task reports through them.

## The state cells

One handle space, each cell typed. Getting or setting a cell as the wrong
type reads zero or does nothing; it is never converted.

| Make | Read | Write | Holds |
|---|---|---|---|
| `ui_state_s("")` | `ui_get_s(h)` | `ui_set_s(h, "x")` | a string |
| `ui_state_i(0)` | `ui_get_i(h)` | `ui_set_i(h, 3)` | an int |
| `ui_state_b(0)` | `ui_get_b(h)` | `ui_set_b(h, 1)` | a bool (0 or 1) |
| `ui_state(0.0)` | `ui_get(h)` | `ui_set(h, 1.5)` | a float |
| `ui_state_list(l)` | `ui_get_list(h)` | `ui_set_list(h, l)` | a `std.list` |

A set applies to every binding at once, on the UI thread. Set state from the
UI thread, as every ui call is made: from a callback, or from a
`worker.run` done closure, which aether-ui runs on the UI thread.

## Binding a widget to a cell

| Binding | What follows the state |
|---|---|
| `bind_text(w, st)` | a label's text (an int-valued float shows as `42`) |
| `bind_text_fmt(w, st, 1)` | a label's text, a float to that many decimals |
| `bind_enabled(w, st, invert)` | enabled while `st` is truthy; `invert = 1` greys it while truthy |
| `bind_hidden(w, st, invert)` | hidden while `st` is truthy; `invert = 1` shows it only while truthy |
| `command_bind_checked(cmd, st)` | a check mark on the command's menu items while `st` is 1 |
| `bind_value(field, st)` | a textfield's text, both ways: typing sets the state |
| `textfield_bound("…", st)`, `textarea_bound("…", st)` | the same two-way link, made with the field |
| `text_bound(st, "prefix ", " suffix")` | a new label showing a float state between two strings |
| `each_bind(group, list_state)` | an `each()` group's rows, rebuilt whenever the list state is set |

"Truthy" is non-zero for a bool, int or float, and non-empty for a string.
A binding takes a widget handle, so it is written after the widget's block,
or around it: `bind_text(text(""), status)` makes the label and binds it on
one line.

## Derived state

`computed_s(recompute, a, b)` runs `recompute` whenever state `a` or `b`
changes, and once straight away; `recompute` reads its inputs and sets a
derived cell, which widgets bind to like any other. Watching one input,
pass it twice.

A `computed_s` lives as long as the program. For an observer with an end,
`token = state_observe(a, b) callback { … }` runs its block whenever `a` or `b`
is set (once for a `ui_batch` that sets both) until `state_unobserve(token)`:
a panel that follows a cell while it is open stops when it closes. Unlike
`computed_s` it does not run once at the start.

`ui_batch() callback { ... }` makes several sets one change: derived state
recomputes once when the batch closes, not after each set. Bindings still
apply on each set.

## When not to bind

A value nothing else reads, set in one place, can stay a `set_text`. Binding
pays off when a value is written in several places (a status line every
task reports to) or read by several widgets (a busy flag that greys one
button and shows a spinner).

## See also

- `examples/bindings_demo`: every cell type, bound to labels, a field, an
  enabled and a hidden flag, with a driver spec.
- `examples/rbind_demo`: `computed_s` and `each_bind`.
- `docs/design/reactivity-unification.md`: the design behind the typed
  cells.
- [dsl-with-scope.md](dsl-with-scope.md): the builder blocks these widgets
  live in.
