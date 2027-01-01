# Four things moi's ports ask for: proposal

Not built. Each needs functions in `backend/aether_ui_backend.h`, so each
waits for a yes. Asked for in `ported-moi-apps/GAPS.md`. Sizes are estimates,
for all the backends together, tests included.

| | New header functions | Size | Where it is real |
|---|---|---|---|
| A title bar the app draws | 3 | about 400 lines | macOS, Linux, Windows |
| Accelerometer and gyroscope | 3 | about 250 lines | iOS, Android |
| Media keys and Now Playing | 4 | about 900 lines | all but the web |
| Camera | 7 | about 1,800 lines | all but the web |

On a platform that has none, each says so (0, or "unavailable") and does
nothing else, and the driver stands in for it, so that an app is tested
without the device.

## A title bar the app draws (`sona`)

```aether
window("Sona", 900, 600) {
    if own_titlebar(40) == 1 {
        hstack(8) { window_drag_area(); padding_h(titlebar_room("left"), titlebar_room("right")); text("Sona") }
    }
}
```

- `window_own_titlebar(win, height) -> int`: the content goes up under the
  system's buttons, which stay the system's. 0 where it cannot be had.
- `window_titlebar_room(win, side) -> float`: how wide the buttons are on that
  side, 0 in full screen. Linux's may be on either side.
- `widget_drag_area(h)`: a press on it that no control takes moves the window,
  and a double click does what the system does with one.

macOS: a full-size content view, a clear title bar, `performWindowDrag`. GTK4:
`GtkWindowHandle` and `GtkWindowControls`. Win32: `WM_NCCALCSIZE` and
`WM_NCHITTEST`, and the three buttons drawn by us, which is half the work.

## Accelerometer and gyroscope (`hello`)

`sensor_available(kind)`, `sensor_start(kind, hz, cb)`, `sensor_stop(kind)`; the
callback has x, y, z in g, or radians a second. Core Motion on iOS,
`ASensorManager` on Android; neither asks the user. Stopped while the app is
put aside. The desktops have none.

## Media keys and Now Playing (`sona`)

`now_playing(title, artist, album, art_png, seconds)`, `now_playing_state(playing,
position)`, `on_media_key(cb)` ("play", "pause", "next", "previous", "seek"),
`now_playing_clear()`. MediaPlayer on macOS and iOS, MPRIS over D-Bus on Linux
(GTK brings the D-Bus code). Windows' is a WinRT interface called from C.
Android's is a Java `MediaSession`, and playing on behind another app needs a
service, which is left out at first.

## Camera (`camera`)

`camera_devices`, `camera_open`, `camera_status` (pending, ready, denied,
disconnected, unavailable, busy), `camera_frame` into a canvas image,
`camera_size`, `camera_png`, `camera_close`. AVFoundation, Media Foundation,
Camera2 and, on Linux, V4L2 (a sandboxed app would need the portal as well).
The permission is asked for at `camera_open` and never before, and an app
needs its reason in its `Info.plist` or manifest. Tests use a made-up camera,
never a real one.

## Order

The title bar first: the smallest that a desktop app is waiting for. Then the
sensors, then media keys. The camera last; only one app wants it.
