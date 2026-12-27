# ASK: Aether's Windows manifest should name the Windows versions it supports

**RESOLVED in Aether 0.1035.0**, by its release notes: the manifest names Vista
to 11 and asks to run `asInvoker`. Seen on Windows 11, linked with 0.1036.0's
manifest: `overlay_demo`'s modal dims the window again, and the three specs
named below pass whole.

**To:** aether. **From:** aether-ui. **Date:** 2026-12-26.
**Severity:** every aether-ui overlay, modal dialog, scrim and toast was
invisible on a real Windows screen in a program built with Aether 0.1034.0.
aether-ui now works round it (below), with less: no dimming scrim, no fades,
no see-through widgets.

## What happens

`runtime/windows/aether.manifest` is linked into every Windows executable
`ae build` makes (and `build.sh` links `lib/aether_manifest.o` when the
install has one). It sets `activeCodePage` and `longPathAware` and nothing
else. A program has one manifest, so MinGW's default manifest
(`windows-default-manifest`), which the linker would otherwise have added, is
no longer in the program, and that one is where the `<compatibility>` section
with the five `supportedOS` ids came from.

A program whose manifest names no supported OS runs in Windows' Vista
context. Among the things Windows withholds from it: **`WS_EX_LAYERED` on a
child window**, which exists from Windows 8 and only for a program that says
it supports Windows 8. To any other, a layered child window is one that never
shows.

aether-ui's Win32 backend makes an overlay's card, a modal's scrim, a toast
and any widget with `opacity()` a layered child. So in a program built with
Aether 0.1034.0 they were there, took clicks and typing, answered the driver,
and showed nothing. Built with 0.1020.0 on the same machine, whose install
has no `aether_manifest.o`, the same source shows them.

## Seen

Windows 11 (26300), a real desktop, real screenshots, aether-ui 155d688:

- `examples/overlay_demo`, built with `./build.sh` under each toolchain.
  "Show toast" and "Confirm": with 0.1020.0 the toast and the dimmed modal
  appear; with 0.1034.0 neither does, not even the scrim.
- `strings` of the two executables: the 0.1020.0 one carries MinGW's manifest
  with `supportedOS Id="{e2011457-...}"` and four more; the 0.1034.0 one
  carries Aether's, with `activeCodePage` and no `supportedOS`.
- A probe in aether-ui (`w32_child_layers`: create a `WS_EX_LAYERED` child,
  `SetLayeredWindowAttributes` on it) answers yes in the first, no in the
  second.

Every driver spec passes in both, since the driver reads widgets, not pixels.

## Asked for

Add the compatibility section to `runtime/windows/aether.manifest`, as
MinGW's default has it:

```xml
<compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
  <application>
    <supportedOS Id="{e2011457-1546-43c5-a5fe-008deee3d3f0}"/> <!-- Vista -->
    <supportedOS Id="{35138b9a-5d96-4fbd-8e2d-a2440225f93a}"/> <!-- 7 -->
    <supportedOS Id="{4a2f28e3-53b9-4441-ba9c-d69d4a4a6e38}"/> <!-- 8 -->
    <supportedOS Id="{1f676c76-80e1-4239-95bb-83d0f6d0da78}"/> <!-- 8.1 -->
    <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/> <!-- 10, 11 -->
  </application>
</compatibility>
```

and, MinGW's default having it too, `<trustInfo>` with
`requestedExecutionLevel level="asInvoker"`, so that an executable whose name
has "setup" or "install" in it is not taken for an installer and asked to
elevate.

A check that would have caught it: link a program, and fail if its manifest
has no `supportedOS`. It affects more than layered windows: the same context
decides what `GetVersionEx` answers and several DPI and high-contrast
behaviours.

## What aether-ui does meanwhile

`w32_child_layers()` asks Windows once. Where the answer is no, an overlay's
card is a plain child kept above the rest (the rest clip to it), a modal has
no scrim (the body is disabled under it, and a click on the body dismisses),
nothing fades, `opacity()` on a child is not shown, and
`overlay_material_effective` answers `"none"`. `overlay_demo`'s,
`overlaytr_demo`'s and `material_demo`'s specs fail three, one and two cases
in such a build, each being a thing that cannot be had there.
