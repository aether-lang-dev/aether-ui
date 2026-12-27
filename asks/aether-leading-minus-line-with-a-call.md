# A line that starts with `-` and has a call in it is still silently a statement

**RESOLVED in Aether 0.1038.0** (#4238): the program below is refused with
E0702. (0.1034.0 still printed 6.)

For Aether. Found 2026-12-25 in aether-ui's `vg/backend/pixels.ae`; Aether
0.1027.0 and 0.1029.0 both.

## What happens

E0702 already refuses the plain case:

```aether
main() {
    a = 10 + 2
           - 5          // error[E0702]: this line is a negation whose value is discarded
    println("${a}")
}
```

With a call in the second line there is no error and no warning, and the
program computes something else:

```aether
f(i: int) -> int { return i }
main() {
    area = 0
    for (i = 0; i < 3; i++) {
        area = area + f(i) * f(2)
                    - f(1) * f(i)
    }
    println("${area}")      // prints 6; the sum meant is 3
}
```

The second line is compiled as a statement of its own (a negated product,
evaluated and dropped), presumably let through because a statement that
calls something may be there for its effect.

## What it cost

`_poly_edges` worked out a polygon's signed area this way, with
`floatarr.get_unchecked(...)` calls in both lines, to turn every piece of a
stroke one way round before filling them together. The sum was of the first
products alone, always positive, and nothing was ever turned. It went unseen
for months because the sub-scanline filler mostly hid it; an exact-area fill
showed it at once as a hole in every bevel join.

## Wanted

E0702 for a statement that is a unary minus (or plus) applied to anything,
calls included: a negation whose value is discarded is never what was meant,
whatever it calls on the way. A call for its effect is written without the
minus.
