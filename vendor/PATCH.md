# Patched copy of Blood's `ui`

Source: Blood 0.0.23, tag `v0.0.23`, folders `pkg/ui`, `pkg/abi` and `pkg/verify`. Licence: `LICENSE`,
`THIRD-PARTY-NOTICES.md` and `UNICODE-LICENSE.txt` in this folder, unchanged.

The unmodified copy is commit `9522dbc1`. To read every patch as a diff:

```
git diff 9522dbc1:vendor HEAD:vendor
```

To move to a new Blood version: copy the new sources over a branch at that commit, then merge.

Patches are for Windows. The macOS, Linux, iOS, Android and web sources are not in this copy.

## What was left out of the copy

- Native sources of other systems, the terminal host, examples, `win/smoke_*.c`, `build-dxil.sh`, `AGENTS.md`.
- Tests that compile or read those files: the Android, Linux shell and macOS tests, `win_shell_tests.blood`,
  `app/guide_tests.blood`, and about 22 single tests in other files.
- Two tests of `rounded_clip_tests.blood` for shader scripts that are not here.
- `engine_layout_tests."a host change invalidates cached measurements..."`: it failed on Windows before any patch.

## Package files

Batch and test paths say `vendor/` instead of `pkg/`. `ui` also compiles `win/icon_win.c` and links `shell32`.
`ui.app` declares the `blood_ui_*` symbols its tests reach.

## Windows host (`ui/win`)

| Patch | Where |
|---|---|
| Right and middle button, with capture kept while another button is down | `shell_win.c`, `window/core.blood` |
| The pointer leaving the window clears hover, but not while a button is held | `shell_win.c` |
| The wheel goes to what is under the pointer even before it moved, and as far as a browser scrolls (100 points for the usual 3 lines) | `shell_win.c` |
| Borderless window with its own title bar: `borderless: true`, `Style.window_area`, snap layouts on the maximize button | `shell_win.c`, `host/abi.blood`, `window/shell.blood`, `app/spec.blood` |
| Files dragged in: `InputKind.Files` over, drop and leave | `shell_win.c`, `ui_inbox.h`, `step.blood` |
| Window state, minimize, maximize, close, activate, flash, saved placement: `Window.state/op/placement/set_placement`, `Cmds.window(op)` | `shell_win.c`, `window/shell.blood`, `app.blood` |
| `ui.Waker`: any thread wakes the UI loop | `shell_win.c`, `host/abi.blood` |
| `ui.Waker.warm_up`: a thread opens the graphics device while the program loads, so the first window does not wait for it | `d3d12_win.c` (`warm_up_main`), `host/abi.blood` |
| `set_ui_scale` from 0.5 to 4 zooms like a browser: the window keeps its size | `shell_win.c` |
| Color emoji, bidi shaping and order, fonts from memory (`register_font`, `"mem:name"`), caret stops from the shaped line | `text_win.c`, `dwrite_c.h` |
| SVG icons drawn as glyphs (`register_icon`) | `icon_win.c` (new), `text_win.c` |
| 1024 images per window instead of 256 | `d3d12_win.c` |
| The app goes on while Windows moves or resizes the window, or shows its menu: messages are pumped on a fiber, which goes back to the app from inside Windows' own loop | `shell_win.c` (`pump_yield`) |
| Punctuation keys go by the place of the key, not by the layout; F11 is a key like any other | `shell_win.c` (`us_key_char`) |
| `ui.FONT_OBLIQUE` in the weight of a font slants its letters | `text_win.c`, `gpu/abi.blood` |
| `Window.screenshot` of a window on screen; the first call only asks for it | `d3d12_win.c` |
| New pixels for an image of the same size go into its texture with the next frame, without a new texture and without waiting for the GPU: videos | `d3d12_win.c` (`stage_image`) |
| A new image gets its pixels with the next frame too, and a released one goes when the GPU is done with it. Each did wait for the GPU before, up to half a second when others keep it busy | `d3d12_win.c` (`bury_image`, `sweep_images`) |
| `WindowOp.EnterFullscreen` and `LeaveFullscreen`: full screen by name. `Window.state` and `WindowInfo.fullscreen` say where the window is | `shell_win.c`, `host/abi.blood` |
| `Window.native_window`, `Runner.native_window`: the HWND, which `host_handle` is not | `shell_win.c`, `host/abi.blood`, `window/shell.blood`, `app/runner.blood` |
| Colors mix as sRGB values, as in a browser, and no longer as linear light; the shaders write sRGB themselves | `shaders.hlsl` (`target`), `d3d12_win.c` |
| Letters for the stripes of the screen (ClearType) where Windows has that on, with the contrast and gamma of DirectWrite | `shaders.hlsl` (`glyph_fs`), `text_win.c` (`raster_glyph`), `d3d12_win.c` (second blend source) |
| `Style.window_area: .Drag` also moves a `FloatingPanel` | `shell_win.c`, `window/shell.blood` |
| `Runner.take_waited_ns`: how long the loop waited, so the app knows how long its turns are | `app/runner.blood` |
| `BLOOD_UI_NO_VSYNC` in the environment: a frame does not wait for the screen, to measure frames | `d3d12_win.c` |

## Desktop (`ui/desktop`)

| Patch | Where |
|---|---|
| `Host` and `DesktopSys` are `shareable`, so a job on a worker can show a dialog while the window goes on drawing | `desktop.blood`, `system.blood` |
| A file dialog belongs to the topmost window of the program, which takes no input until the answer; without an owner it opened behind it | `win/desktop_win.c` |

## Toolkit

| Patch | Where |
|---|---|
| `Style.nudge_x/nudge_y`: a node and its children move without changing the layout | `slab/layout.blood`, `slab/slab.blood` |
| `Style.cursor`, taken from the hovered node or its containers | `slab/slab.blood`, `step.blood`, `app/runner.blood` |
| `Style.placed` and `InputEvent.places`: a handler learns where many nodes are | `slab/slab.blood`, `view.blood`, `step.blood` |
| `Style.reports` and `InputKind.Layout`: a handler hears after a frame that sizes or places changed, its own place too unless it scrolls | `slab/slab.blood`, `step.blood` |
| An event a handler passes goes on to the next container with a handler, in the same drawing. Blood 0.0.23 sends a move to every container by itself, one drawing each; that is off (`next_ancestor` in `step.blood`) | `view.blood`, `step.blood`, `text/stops.blood` |
| `Scene.waiting_effects`: the floor for `pop_next_send`, whose field is private now | `step.blood` |
| `InputEvent.held` | `view.blood`, `step.blood` |
| `View.next_input` and `View.answer`: `on_input` without a closure, so the handler can measure text | `text/stops.blood` (new) |
| `View.text_stops`: caret stops of a line; an input handler that misses a measurement is asked again | `text/stops.blood`, `text/measure_cache.blood`, `window/core.blood`, `step.blood` |
| A ring around every control with the focus in a window whose root has a `Style.pressed_border`, in that color | `routing/projection.blood`, `gpu/encode.blood` |
| `View.text_line`: text at least as high as asked; `View.time_ns` | `view.blood` |
| `View.note`, `View.hint`, `Scene.hint`, `View.ime_caret`, `View.closed_id` | `text/stops.blood`, `slab/slab.blood`, `slab/field.blood` |
| `Scene.take_key_releases`, `Runner.slot_key_releases`: the keys and modifiers let go in a window, wherever the focus is. For what lasts as long as a key is held | `text/stops.blood`, `step.blood`, `window/core.blood`, `app/runner.blood` |
| `Runner.post`, `slot_notes`, `slot_hint`, `slot_image`, `slot_release_image`, `slot_handle`, `slot_typing` | `app/runner.blood` |
| 16384 measured texts instead of 1024, 4096 new ones per pass instead of 256: a chat has more words than that | `text/measure_cache.blood` |

## Changed tests

Expected values that name a patched limit or size: `Style` has 464 bytes instead of 456, two tests of
`measure_text_tests.blood` use the new limits, and the two mock layers there and in `input_handler_tests.blood` answer the
new `MeasureTextHost.stops`. `field_offsets_tests.blood` expects the native caret map.
`window_host_tests.blood` reads `shell_win.c` and expected F11 to toggle full screen there; it now expects that it does not. New: `patch_tests.blood`.
Five tests of `input_handler_tests.blood` for moves sent to every container are gone, and `probe_prune_tests.blood` allows the allocations of the way up.
`quick_wins_tests.blood` no longer asks for equal weight of all letters: DirectWrite's curve makes gray and light ones 7 to 21 % heavier than black.

## Known gaps

- One shadow per node. A flyout should have two (a soft ambient one and the key shadow); only the key shadow is there.
- A color emoji without a picture in `teams.ui_kit` is drawn by Segoe UI Emoji, not by a Noto font.
- Touch: a finger scrolls (`Input.Pan`), but a long press is no right click.
