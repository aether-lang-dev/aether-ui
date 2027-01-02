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

## A title bar the app draws (`sona`): built

`window_titlebar(win, height) { … }` is the whole of it for most apps
(`examples/titlebar_demo`); `window_own_titlebar`, `window_titlebar_room` and
`window_drag_area` are what it is made of. The system's buttons stay the
system's on macOS and Linux (`GtkWindowControls`, over a title bar that shows
nothing, so GTK still draws the window's frame). On Windows they go with the
title bar, so aether-ui draws its own and tells Windows what they are
(`WM_NCHITTEST`), for Snap and screen readers. Full screen has no buttons and
no room kept for them. Under Wine, run it in Wine's own desktop (`wine explorer
/desktop=x,1024x768 app.exe`): in a window of X's, Wine leaves out the strip
where it takes the window manager to draw a title bar.

## Accelerometer and gyroscope (`hello`)

`sensor_available(kind)`, `sensor_start(kind, hz, cb)`, `sensor_stop(kind)`; the
callback has x, y, z in g, or radians a second. Core Motion on iOS,
`ASensorManager` on Android; neither asks the user. Stopped while the app is
put aside. The desktops have none.

## Media keys and Now Playing (`sona`)

Done on macOS (`examples/nowplaying_demo`), with "stop" as a key too, and
"seek" with its place in seconds. Elsewhere `now_playing` answers 0 so far.
What was proposed:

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

The title bar is done, and media keys on macOS. Then the sensors, then media
keys elsewhere. The camera last; only one app wants it.
