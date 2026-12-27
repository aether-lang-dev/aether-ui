# ASK: default arguments left out in front of a trailing block

**RESOLVED in Aether 0.1038.0** (#4238), named arguments too: ae2d's `at` takes
a turn and a size, and `placed` is gone. (Seen with 0.1027.0 and 0.1036.0.)

**To:** aether. **From:** aether-ui, for ae2d's `ae2d/picture.ae`.
**Severity:** worked round, with a second function.

```aether
extern malloc(size: int) -> ptr
root() -> ptr { return malloc(8) }
at(_ctx: ptr, x: float, degrees: float = 0.0) -> ptr { println("${x} ${degrees}"); return malloc(8) }

main() {
    root() {
        at(1.0)                       // fine: 1 0
        at(2.0) { println("in") }     // error[E0200]: Argument 2 'degrees' of 'at': expected float, got fn
    }
}
```

The block is taken for the next argument, where the default should have been
filled in. docs/closures-and-builder-dsl.md says that in a trailing block "the
call gives the parameters after `_ctx`, and any defaults among them fill what
it leaves out"; that holds for a call with no block of its own.

**Wanted:** defaults filled the same way when a block follows, so one `at` can
be written `at(x, y) { … }` and `at(x, y, 45.0) { … }`.

**Meanwhile:** `at(x, y)`, `turned(degrees)` and `placed(x, y, degrees, size)`,
none with defaults.
