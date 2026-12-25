# How a feature package is built

Read `blood guide ui` first; this is what Bloody Teams adds. The working proof is `teams/ui_example`: a counter that saves
itself, twice inside a parent, with tests. `teams/gallery` shows every widget in use: copy from it.

## The parts

A feature is a namespace with these names. It knows nothing of its parent.

```blood
namespace teams.sidebar

pub struct State { .. }                       // everything the feature remembers
pub enum Msg { .. }                           // everything that can happen in it
pub enum Job { .. }                           // work for a background thread: plain data

pub fn draw(s: State, e: teams.ui_kit.Env, mut v: ui.View<Msg>)
pub fn on(mut s: State, move msg: Msg, mut fx: teams.ui_kit.Fx<Msg, Job>)
pub fn run(job: Job) -> Msg needs { .. }      // on a worker
pub fn overlay(s: State, e: teams.ui_kit.Env, mut v: ui.View<Msg>)   // only with menus or dialogs
```

- `draw` reads and never changes anything. No clock, no files, no services.
- `on` changes the state. It must be quick: it runs on the UI thread.
- The window is drawn again after every message.

## A parent embeds a child

The parent's `Msg` and `Job` have a variant that wraps the child's. Say which child it was when there are several.

```blood
enum Msg { Sidebar { msg: teams.sidebar.Msg }, .. }
enum Job { Sidebar { job: teams.sidebar.Job }, .. }

// draw
v.scope("sidebar", { move msg: teams.sidebar.Msg => Msg.Sidebar { msg } }) { mut v => teams.sidebar.draw(s.sidebar, e, mut v) }

// on
.Sidebar { msg } => fx.scope({ move msg => Msg.Sidebar { msg } }, { move job => Job.Sidebar { job } }) { mut fx =>
    teams.sidebar.on(mut s.sidebar, move msg, mut fx)
}

// run
.Sidebar { job } => .Sidebar { msg: teams.sidebar.run(job) }
```

A child that needs its parent returns something: let its `on` give back an action enum
(`Selection.on` gives `TextAction`), and let the parent match it. Do not send messages upwards.

## Side effects and background work

| You want | In `on` |
|---|---|
| Slow work: network, store, files, decoding | `fx.run(Job.Load { .. })`; the answer is a later `Msg` |
| Another message right after this one | `fx.send(msg)` |
| A message after some time | `fx.after(std.time.millis(500), msg)` |
| Focus | `fx.focus(id)` |
| Minimize, maximize, flash | `fx.window(.Minimize)` |
| The clipboard | `needs { teams.ui_kit.clipboard.Clipboard }` on `on`, then `Clipboard.write(..)` |

A job is data. It holds everything it needs, because it cannot see the state. A job that is no longer wanted still
answers: put an id in the job and its message, and ignore old ids in `on`.

`teams.ui_example.run_app` is the whole loop with workers. `teams.gallery.run_gallery` adds pictures, hints and fonts.
Something outside, such as a push connection, sends its messages into the same `done` channel and calls `ui.Waker.wake()`.

## Shared app state

`Env` carries what every screen reads: `palette`, `strings`, `images`, `emoji`, `now_ms`. The shell builds one per
frame. The chats, the people and the signed-in account are `teams.state.AppState`, which the shell (`teams.app`) owns. A feature
that needs it takes it as one more parameter, and `on` also the `Cx` its methods write to:

```blood
pub fn draw(s: State, app: teams.state.AppState, e: teams.ui_kit.Env, mut v: ui.View<Msg>)
pub fn on(mut s: State, mut app: teams.state.AppState, move msg: Msg, mut cx: teams.state.Cx, mut fx: ..)
```

The shell empties the `Cx` after every message: jobs go to the workers, their answers and the timers to `AppState.deliver`.

A feature goes into the shell in three places: its flag in `built_in` (`teams/app/features.blood`), its `Msg` and `Job` in the
shell's, its `draw` in `teams/app/panes.blood`. The rail, the shortcuts and the search box appear with the flag.

Only one `on` runs at a time, so there are no locks.

## Colors, fonts, texts

- `e.palette.text()`, `.surface()`, `.accent()`: the colors of the chosen scheme.
- Faces: `teams.ui_kit.theme.FACE_REGULAR`, `FACE_SEMIBOLD`, `FACE_BOLD`, `FACE_ITALIC`, `FACE_MONO`, `FACE_MONO_BOLD`.
- `e.tr("common.save")` and `e.tr_with("calendar.minutes_before", [("count", "5")])` read the app's own catalogs in
  `teams/base/locales`.
- `p.flyout_at(0).surface(style)`, `p.dialog().surface(style)`, `p.toast().surface(style)` lift a surface.

- Slanted faces: `FACE_BOLD_ITALIC`, `FACE_MONO_ITALIC`; `italic_of(face)` finds the one for a face.

## Widgets with Teams in them

In `teams.widgets`: `avatar` (people, bots, chats, `with_presence`), `title_bar`, `shortcuts` (which keys do what, `keys_for_label`
for hints), `camera_menu`, `proposal_parts`, `app_hooks` (what a feature may ask of the shell). They take values, not the app state.
A shortcut is not bound by a feature: the shell binds all of them for where the focus is and hands the `Action` on.

## Widgets

In `teams.ui_kit.widgets`: buttons, badges, rows of settings, fields, tabs, menus, dialogs, lists, text input. The rules:

- **Width is a parameter** where text wraps. The window's size is `window_size(mut v)`; a page subtracts what it
  puts beside the text. That way a height is known while the list around it is drawn.
- **`press`** makes any content a button: `press(mut v, key, box, style, name, msg) { mut v => .. }`.
- **Hints:** `v.hint("Copy")` after a control. The loop shows it when the pointer rests there.
- **Pictures:** `e.picture(mut v, key)` gives the picture or nothing, and has it loaded. `square_key(source, side)` is its middle
  square in the right size. Round corners come from a container with `clip_children`. A key is an asset path, a file or a
  url; the app's `Load` job fetches urls. Never draw them inside `v.memo`: a skipped body asks for nothing.
- **Something moves:** call `keep_moving(mut v)` while it is on screen and draw it from `e.now_ms`.
- **Text of a few lines:** `clamped(.., lines, e)`, or `RichText.max_lines`, ends it with an ellipsis.
- **Menus:** keep `Option<Menu<Action>>` in the state. Open it in `on` with the place the message carries
  (`ev.rect` for a button, `TextAction.Menu { x, y }` for a message), draw it with `draw_menu` in `overlay`,
  answer with `menu_on`. `m.nest(ix, rows)` puts rows into a menu beside row `ix`. The parent calls every `overlay` last, in the root stack of the window.
- **Long lists:** `List` in the state, `draw_list` in `draw`, `l.set_rows(keys)` when the rows change. Keys are
  stable ids, not positions. It starts at the end for a chat and keeps its place when older rows come.

## Text people can mark

One `Selection` and one `TextArea` per list of messages, not per message:

```blood
let area = teams.ui_kit.render.TextArea.new(s.selection)
let g = v.open_col("messages", ui.Box.fill())
// .. draw_blocks(blocks, mut v, key, width, look, mut area, mut order) for every message
v.end(move g)
area.listen(mut v) { move msg => Msg.Text { msg } }      // directly after v.end
```

`order` sorts the paragraphs and must not change while the list does: give message `n` the range from `n << 16`.
`Selection.on` answers what is left to do: open a link, show the link's or the message's menu, copy, jump to a quote.
Right clicks on a message arrive there too, with the paragraph's `order`.

A `Down`, wheel or key that a handler passes (`.Pass`) goes on to the container around it. Controls inside the area
keep their clicks.

## Tests

`teams.ui_kit.testing.Probe` draws without a window and feeds input:

```blood
test "saving asks for the job and shows the answer" {
    let p = teams.ui_kit.testing.Probe.open<Msg, Job>(400.0, 300.0)
    let s = State.new()
    let row = ui.key("counter")
    p.click(row.child("save"), mut s, draw, on)          // draws, moves, presses, releases, handles
    assert p.jobs == [Job.Save { count: 0 }]             // what on asked for
    p.deliver(run(p.jobs[0]), mut s, draw, on)           // the answer
    assert p.text(row.child("count")) == "1"
}
```

- An id is the path of keys from the root: `ui.key("shell").child("left").child("counter")`. `v.scope` adds a level.
- `click_at`, `right_click`, `drag`, `key`, `type_text`, `input` (anything), `wait(ms)` for timers, `settle` for lists that measure
  themselves, `texts()` for all text on screen, `hint()` for the hint under the pointer.
- `draw` with more parameters: pass a closure, `{ s, mut v => draw(s.sidebar, s.app, env(s), mut v) }`.
- A service is replaced with `provide { TestLayer }` around the test. `run` is tested on its own.
- Headless text is 0.6 of its size wide per character. Real widths, fonts and colors need the gallery and a look.

`gallery.exe 1 --shot page.png` saves a picture of one page of the gallery. Build a feature into a small program like it to
see it with invented content.

## Traps

- **Ctrl is `mods.cmd`.** `mods.ctrl` is the Windows key, and `ui.Mods { ctrl: true }` binds that. A test that sends `ctrl` proves
  nothing: send what a real window sends, `cmd`.
- `v.last_id()` is the last node *declared*, also one inside a container; `v.closed_id()` is the node just closed.
- `if x is .Some(m) { m.field = 1 }` changes a copy. Take the value out with `std.mem.replace` and put it back.
- `trim`, `replace` and slices may lend their source. To keep the result: `teams.ui_kit.own(text)` or `"${text[a..b]}"`.
- A closure is passed on directly as an argument. One used at two places needs the function without `@inline`.
- `v.paint_rect` and `v.paint_text` come before the first child of their container.
- A button of the toolkit has a fill of its own. Give it `bg: .Some(ui.Color.clear())`, or use `press`.
- A key bound with `v.key` works in the whole window, wherever the focus is and whichever container is open. Only a backdrop
  (`blocks_input: true`) limits it: keys bound inside the topmost one win, those behind it are off. So bind the keys of a dialog
  inside its backdrop, and none in a panel that is not alone on screen.
- The order for one key is: `v.on_key` on the node with the focus, what that node handles itself (`v.next_input`), `v.key`, then
  the toolkit's own keys. A `v.key(.Enter, ..)` therefore also takes the Enter of a focused button.
- For a key in one text field, call `v.on_key(key, mods, msg)` directly after `v.field`; `text_field` takes the message for Enter itself. It works only while the
  field has the focus. After `draw_edit` it would bind to a node inside the input that never has the focus; use
  `teams.people.text_area` with `text_area_key` there.
- An `overlay` style inside a backdrop needs `blocks_input: false`, or it counts as a backdrop itself.
