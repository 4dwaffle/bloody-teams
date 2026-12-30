# Patched copy of Blood's `ui`

Source: Blood 0.0.23, tag `v0.0.23`, folders `pkg/ui`, `pkg/abi` and `pkg/verify`. Licence: `LICENSE`,
`THIRD-PARTY-NOTICES.md` and `UNICODE-LICENSE.txt` in this folder, unchanged.

The compiler and all other packages are 0.0.25. This copy is not: 0.0.24 brought letters for the stripes of the screen, icons and growing buffers of its
own to `ui`, where the patches below have others, so taking it over means to choose between them, file by file.

The unmodified copy is commit `9522dbc1`. To read every patch as a diff:

```
git diff 9522dbc1:vendor HEAD:vendor
```

To move to a new Blood version: copy the new sources over a branch at that commit, then merge.

Patches are for Windows, macOS and Linux. The iOS, Android and web sources are not in this copy.

## What was left out of the copy

- Native sources of iOS, Android and the web, the terminal host, examples, `win/smoke_*.c`, `build-dxil.sh`, `AGENTS.md`.
- Tests that compile or read those files: the Android, Linux shell and macOS tests, `win_shell_tests.blood`,
  `app/guide_tests.blood`, and about 22 single tests in other files.
- Two tests of `rounded_clip_tests.blood` for shader scripts that are not here.
- `engine_layout_tests."a host change invalidates cached measurements..."`: it failed on Windows before any patch.

## Package files

Batch and test paths say `vendor/` instead of `pkg/`. `ui` also compiles `win/icon_win.c`, `mac/icon_mac.c` and new files of `linux`, and links `shell32`.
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
| `ui.Waker`: any thread wakes the UI loop, also when it wakes it between two sleeps, and also without a window on screen | `shell_win.c`, `host/abi.blood` |
| `ui.Waker.warm_up`: a thread opens the graphics device while the program loads, so the first window does not wait for it | `d3d12_win.c` (`warm_up_main`), `host/abi.blood` |
| `ui.FirstPicture`: a window shows at once what it showed last, from a file, while the program starts. The next borderless window the program opens is this one, and its first frame takes the place of the picture. GDI paints it under the DirectComposition visual; a thread makes the swap chain meanwhile | `ui_first_picture.h` (new, for every host), `shell_win.c` (`blood_ui_first_picture_show`, `take_early_window`, `starter_main`), `host/abi.blood` |
| `Runner.keep_picture` draws a window beside the screen, without hover, and keeps that for `ui.FirstPicture`; `hold_first_frame`, `has_drawn` | `app/runner.blood`, `step.blood` (`show_hover`), `routing/projection.blood` (`has_backdrop`) |
| `set_ui_scale` from 0.5 to 4 zooms like a browser: the window keeps its size | `shell_win.c` |
| Color emoji, bidi shaping and order, fonts from memory (`register_font`, `"mem:name"`), caret stops from the shaped line | `text_win.c`, `dwrite_c.h` |
| SVG icons drawn as glyphs (`register_icon`) | `icon_svg.h` (new, for every host), `icon_win.c` (new), `text_win.c` |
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
| Atlas, upload slots and DirectWrite caches begin small and grow; the arrays a frame is put together in are borrowed, not one set for each window | `d3d12_win.c` (`ensure_frame_upload`, `ensure_atlas_upload`, `borrow_scratch`), `text_win.c` |
| `BLOOD_UI_NO_VSYNC` in the environment: a frame does not wait for the screen, to measure frames | `d3d12_win.c` |

## macOS host (`ui/mac`)

What the Windows table asks for is there too, unless this says otherwise. `shaders.metallib` is built from `shaders.metal.inc` by
`build-metallib.sh`, which needs Xcode's Metal toolchain; without a fitting library the program compiles the shaders at its start.

| Patch | Where |
|---|---|
| Right and middle button. A press with Control is one of the right button, as in a browser | `shell_mac.m` (`push_button`) |
| The pointer leaving the window clears hover, but not while a button is held. The wheel already went to what is under the pointer, 40 points for each step as in Chromium; trackpads stay native | `shell_mac.m` |
| `borderless: true`: the content covers the title bar and the traffic lights stay, centered in the topmost `Style.window_area: .Drag`. They end 67 points from the left; the app leaves that room. The strip moves the window, a double click does what the system settings say, controls in it get their clicks | `shell_mac.m` (`title_bar_press`, `place_traffic_lights`) |
| `Style.window_area: .Drag` moves a `FloatingPanel` | `shell_mac.m` |
| Files dragged in | `shell_mac.m` (window delegate) |
| Window state, operations and placement. macOS needs a second for full screen: the state says where the window is going, and the last wish wins. `.Flash` lets the icon in the Dock jump once. `WindowPlacement` counts in pixels of the window's screen from the top left of the first screen | `shell_mac.m` |
| The first picture (see the Windows table) lies in a view over everything else; the renderer is attached when the program opens its window. No zoom of an opening window then, and the traffic lights stand where the title bar in the picture has them | `shell_mac.m` (`blood_ui_first_picture_show`, `take_early_window`) |
| Origins of panels and `DisplayMetrics` count from the top left, not from the bottom left | `shell_mac.m` (`top_left`) |
| `Window.native_window`: the CGWindowID. `[NSApp windowWithWindowNumber:]` finds the window, and a shared window of another program has a number of the same kind | `shell_mac.m` |
| `ui.Waker` and `warm_up`: any thread wakes the loop, also when it wakes it between two sleeps; a thread opens the device and all pipelines, which every window then shares | `shell_mac.m`, `metal_mac.m` |
| Zoom from 0.5 to 4 | `shell_mac.m` |
| Punctuation and digits go by the place of the key; letters by their label, and by their place where the label is not Latin | `shell_mac.m` (`key_base_char`) |
| Lock Screen (Ctrl+Cmd+Q) and Log Out (Cmd+Shift+Q) of the Apple menu work while a window has the focus | `shell_mac.m` (`menu_bar_perform_key`) |
| Fonts from memory; `FONT_OBLIQUE` takes the italic face of the family, or slants the letters | `metal_mac.m` |
| SVG icons, in the icon atlas, up to 256 pixels sharp | `icon_mac.c` (new), `metal_mac.m` |
| 1024 images. New pixels for one already went into a free texture of its own | `metal_mac.m` |
| Colors mix as sRGB values; letters mix by their coverage alone, as CoreGraphics does | `shaders.metal.inc` (`to_target`), `metal_mac.m` |
| `BLOOD_UI_NO_VSYNC` | `metal_mac.m` |
| The cursor changes at once under a pointer that stays in the view, as from a text to a link in it | `shell_mac.m` (`show_cursor_under_pointer`) |
| A panel that takes no keyboard stays when the app is hidden. macOS does not restore windows by itself. A click on the icon in the Dock brings back a window the app has hidden | `shell_mac.m` |

Already there in Blood: color emoji, text in both directions, caret stops, cursors, key releases, screenshots (the first call saves one).
Not there: the app stands still while a menu of the menu bar is open; while the window is resized only drawing goes on.

## Linux host (`ui/linux`)

What the Windows table asks for is there too, unless this says otherwise. Wayland comes first, X11 is the fallback. wgpu-native is linked in
statically; `tools/fetch-linux-deps.sh` gets it, and without it the build stops.

| Patch | Where |
|---|---|
| Text is new: bidi order, caret stops, color emoji, fallback fonts, fonts from memory, `FONT_OBLIQUE`; HarfBuzz, FriBidi, FreeType, Fontconfig, and Cairo for the emoji | `text_linux.c`, `text_shape.h`, `text_faces.h` |
| SVG icons | `icon_linux.c` (new) |
| The first picture (see the Windows table) goes to the compositor in shared memory, on Wayland only. A compositor that gives the window another size gets none. Frames beside the screen: `ui_gpu_draw_aside` | `shell_linux.c`, `wayland_linux.c` (`wayland_show_picture`), `wgpu_linux.c` |
| One graphics device for all windows, opened by `ui.Waker.warm_up`; 1024 images, new pixels go into the texture there is; screenshots of a window on screen; `BLOOD_UI_NO_VSYNC` | `wgpu_linux.c` |
| Colors mix as sRGB values; letters are gray, never for the stripes of the screen | `shaders.wgsl.inc`, `wgpu_linux.c` |
| Right and middle button, the wheel as far as in a browser, touchpads by the pixel with a run-out | `wayland_linux.c`, `x11_linux.c` |
| `borderless: true`: own edges to resize, the `.Drag` area moves the window, a double click maximizes it and a right click opens the window menu. X11 has no such menu | `shell_linux.c` (`frame_press`) |
| Window state, operations, placement. Wayland tells no program where its window is and lets none choose, so there only the size counts. `.Flash` asks for attention with xdg-activation | `wayland_linux.c`, `x11_linux.c` |
| Panels lie at their place through layer-shell (Hyprland, KDE, sway). GNOME has no layer-shell and places them itself | `wayland_linux.c` |
| Scales between whole numbers (fractional-scale, viewporter), sharp | `wayland_linux.c` |
| Input methods: text-input-v3. Not on X11, where dead keys and Compose still work | `wayland_linux.c` |
| Files dragged in, on both; the clipboard with several formats, for `teams.ui_kit` | `clipboard_linux.c` (new) |
| `ui.Waker`; the loop waits for the events of all windows, and an `EnterFullscreen` holds before the window is on screen | `shell_linux.c` |
| Punctuation and digits go by the place of the key; letters by their label, and by their place where the label is not Latin; F11 is a key like any other | `shell_linux.c` (`key_name`) |
| `Window.native_window` is the host handle, since Wayland has no number for a window. `window_linux.h` says what `teams.desktop` can do with it | `window_linux.h` (new) |

Not there: the accessibility tree (AT-SPI stays off, as in Blood).

## Desktop (`ui/desktop`)

| Patch | Where |
|---|---|
| `Host` and `DesktopSys` are `shareable`, so a job on a worker can show a dialog while the window goes on drawing | `desktop.blood`, `system.blood` |
| A file dialog belongs to the topmost window of the program, which takes no input until the answer; without an owner it opened behind it. On macOS it is a sheet when a worker asks, so the window goes on drawing | `win/desktop_win.c`, `mac/desktop_mac.m` (`desktop_ask`) |
| Linux: file dialogs and links through the desktop portal, with the window as owner; notifications of `org.freedesktop.Notifications`; the number on the icon by the launcher signal KDE and docks read. A dialog takes files or folders, not both | `linux/desktop_linux.c` (new, instead of `desktop_stub.c`) |

## Toolkit

| Patch | Where |
|---|---|
| `Style.nudge_x/nudge_y`: a node and its children move without changing the layout | `slab/layout.blood`, `slab/slab.blood` |
| `Style.cursor`, taken from a `placed` node under the pointer, else from the hovered node or its containers | `slab/slab.blood`, `step.blood`, `app/runner.blood` |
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
| A new window shows with its first finished frame: up to four frames wait while handlers with `Style.reports` have yet to hear of the layout. Windows opens it hidden for that, as macOS did already; `Runner.is_revealed` says when it is there | `app/runner.blood`, `step.blood`, `shell_win.c` (`UI_PRESENT_REVEAL`, `placing_hidden`) |
| Quitting the app (Cmd+Q, the Dock, an Apple Event) is not closing its windows: `Shell.on_quit` hears it once, and no `Shell.on_close` does | `app/runner.blood` |
| `Runner.post`, `slot_notes`, `slot_hint`, `slot_image`, `slot_release_image`, `slot_handle`, `slot_typing` | `app/runner.blood` |
| 16384 measured texts instead of 1024, 4096 new ones per pass instead of 256: a chat has more words than that | `text/measure_cache.blood` |

## Changed tests

Expected values that name a patched limit or size: `Style` has 464 bytes instead of 456, two tests of
`measure_text_tests.blood` use the new limits, and the two mock layers there and in `input_handler_tests.blood` answer the
new `MeasureTextHost.stops`. `field_offsets_tests.blood` expects the native caret map.
`window_host_tests.blood` reads `shell_win.c` and expected F11 to toggle full screen there; it now expects that it does not. New: `patch_tests.blood`.
Five tests of `input_handler_tests.blood` for moves sent to every container are gone, and `probe_prune_tests.blood` allows the allocations of the way up.
`quick_wins_tests.blood` no longer asks for equal weight of all letters: DirectWrite's curve makes gray and light ones 7 to 21 % heavier than black.

On Linux `s_tier_layout_tests.blood` lets bold be as wide as regular, `window_host_tests.blood` no longer compiles `wgpu_linux.c` by itself,
and `desktop_tests.blood` opens nothing on the desktop.

## Known gaps

- One shadow per node. A flyout should have two (a soft ambient one and the key shadow); only the key shadow is there.
- A color emoji without a picture in `teams.ui_kit` is drawn by the font of the system, not by a Noto font.
- Touch: a finger scrolls (`Input.Pan`), but a long press is no right click.
