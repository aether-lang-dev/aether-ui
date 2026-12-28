# Being opened by a link, being put aside

## A link of the app's own

`on_open_link(scheme, cb)`, before `window(...)`, hears links such as
`folio://note/2`:

```aether
main() {
    on_open_link("folio") callback |link: string| { open_note(link) }
    window("Folio", 800, 600) { ... }
}
```

The callback gets the whole link, after the app's widgets are made, whether
the link started the app or came while it ran. `examples/applink_demo` is a
whole app.

**Check what you are given.** Any page or program can write such a link. Treat
its text as something typed in by a stranger: never run it, and ask the person
before a link deletes, sends or pays.

On Linux and Windows the system starts the program again for each link. That
second copy hands the link to the one running, which comes to the front (as far
as the desktop allows), and ends inside `on_open_link`. So put nothing above
that call that must not happen twice. A program started without a link is an
ordinary second copy, as before.

### Telling the system that the scheme is yours

This is done when the app is installed or packaged; aether-ui does not register
anything by itself.

| System | What to do |
|---|---|
| macOS | In the bundle's `Info.plist`: `CFBundleURLTypes`, an array of one dict with `CFBundleURLName` (your bundle id) and `CFBundleURLSchemes` (`["folio"]`). Only a bundle gets links, not a bare program. |
| Linux | In the app's `.desktop` file: `Exec=/path/to/folio %u` and `MimeType=x-scheme-handler/folio;`. Then `update-desktop-database`, or for one person `xdg-mime default folio.desktop x-scheme-handler/folio`. |
| Windows | Under `HKCU\Software\Classes\folio`: a default value `URL:Folio`, an empty value named `URL Protocol`, and `shell\open\command` with the default value `"C:\path\folio.exe" "%1"`. |
| iOS | `IOS_LINK_SCHEME=folio tools/ios-app.sh ...` puts the scheme in the app's `Info.plist`. |
| Android | `ANDROID_LINK_SCHEME=folio tools/android-apk.sh ...` puts the intent filter in the manifest. |

Pick a scheme nobody else would (`com.example.folio` is allowed): no system
settles which of two apps owns one.

## Put aside, and taken up again

```aether
on_app_pause() callback { save_draft() }
on_app_resume() callback { refresh() }
```

The app is aside when nothing of it can be seen: a phone has gone to another
app, or on a desktop every window is minimised or the app is hidden.
`app_is_paused()` asks. A window that another program merely covers is still
seen, and closing the last window is an end and not a pause (for that,
`window_on_close` and `window_may_close`).

A phone may end an app that is aside without another word, so save there.

On Wayland a program is not told that it was minimised. GTK 4.12 and later pass
on the desktop's own word that a window cannot be seen, where the desktop gives
it; where it does not, neither callback runs.

## In a test

| Route | What it does |
|---|---|
| `POST /app/pause`, `POST /app/resume` | runs the callbacks as the system would; no window is touched |
| `GET /app` | `{"paused":false}` |
| `POST /app/link?url=folio%3A%2F%2Fnote%2F2` | a link comes; `{"told":true}` when an `on_open_link` heard it |

`tests/applink_demo` uses all of them, and starts a real second copy.
