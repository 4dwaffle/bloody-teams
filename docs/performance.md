# Performance

What a user has to wait for, how it is measured, and what keeps it short.

## Targets, with 150 ms for each answer of a server

| What | Target |
|---|---|
| Signed in until the first page of chats and all teams are on screen | 2 s |
| Signed in until the list is complete | 8 s |
| Start with a cache until the list is on screen and usable | 0.7 s |
| Click on a chat with cached messages until they are on screen | 100 ms |
| Click on a chat without cached messages | 600 ms |
| A turn of the window's loop, also while everything syncs | under 16 ms, never over 50 ms |
| Program start to the first picture, the first time | 0.3 s |
| Program start to the first picture, any other time | 50 ms, on macOS 120 ms |

## How to measure

- `tools/bench.sh` starts the real app without a window, with an account of a real size on a scripted Teams, and prints a table.
  `--pace 150 --runs 1` takes half a minute, `--targets` ends with 1 when a target is missed.
- `blood test teams/bench` holds the targets that are about waiting, on a clock that does not depend on the computer.
- The app writes a timeline into its diagnostics log, always: `start +N ms: ..` for each step of a start, `slow turn` for a turn of the loop over 50 ms,
  `slow jobs` for jobs that waited over 1 s for a worker, `slow request` for more than 3 s. Counts and kinds only, no names, ids, titles or addresses.

## A start, measured

`tools/bench.sh --pace 150 --runs 3` on 2026-12-24: 200 chats, 15 teams with 70 channels, 150 ms for each answer. Milliseconds, middle of three runs.
"Before" is 2026-12-23, when other builds kept the computer busy, which matters little for the steps that wait for answers.

| Step | Before | Now | Before, with cache | Now, with cache |
|---|---|---|---|---|
| Signed in until the first chats and all teams | 9448 | 1402 | 625 | 93 |
| Signed in until the list is complete | 9448 | 3789 | 974 | 525 |
| Program start until chats are on screen | 9656 | 1486 | 831 | 183 |
| Click on a new chat | 955 | 195 | 720 | 203 |
| Click on a chat with cached messages | 33 | 14 | 23 | 17 |
| Longest turn of the window's loop | 2091 | 27 | 131 | 44 |
| Requests to services | 253 | 230 | 79 | 92 |

Until 2026-12-30 the benchmark itself was slow: its window without a screen slept through wake-ups on Windows and macOS, up to 250 ms each time, its Teams
started in the time that was measured, and its answers came later than `--pace` says. So these tables do not compare with later ones. With that corrected,
150 ms for each answer and 30 ms for a token, first start until the first chats are on screen, middle of 12:

| | f5ede348 | Now |
|---|---|---|
| MacBook Air | 766 ms | 198 ms |
| Linux (x64) | 788 ms | 202 ms |
| Windows (Ryzen 9 9950X) | 780 ms | 210 ms |

In a real window on the MacBook, with answers that take no time (11 starts each): 708 ms before, 184 ms now.

## Compared with Rusty Teams

`tools/compare-rusty-teams.ps1 -Rusty <its program>` on 2026-12-26: the package of e620200 and the Windows x64 release 0.12.0 of
[Rusty Teams](https://github.com/danieldaeschle/rusty-teams/releases/tag/v0.12.0), both with `--demo`, which shows nearly the same in both. Ryzen 9 9950X,
Windows 11, over Remote Desktop, window of 2506 x 1653 pixels, with other programs open. The two start in turns, and the first start of each does not count.

| Middle of 10 starts (lowest to highest) | Bloody Teams | Rusty Teams |
|---|---|---|
| Program with its libraries | 89 MB | 192 MB |
| Start until the window is there | 201 ms (173 to 358) | 287 ms (246 to 331) |
| Start until its content is there | 405 ms (326 to 524) | 1030 ms (971 to 1106) |
| Processor time until then | 281 ms (156 to 344) | 492 ms (359 to 578) |
| Private memory, window open | 245 MB (242 to 254) | 161 MB (161 to 162) |
| Working set, window open | 153 MB (151 to 155) | 103 MB (102 to 103) |
| Processor time in a second, window open and untouched | 10.9 ms (6.2 to 16.1) | 14.3 ms (10.4 to 19.3) |
| Threads | 85 (85 to 96) | 62 (62 to 62) |

- "Content" is the first picture of the window in which 90 % of what is not background looks as it does three seconds later. Taking the pictures
  costs both programs some time.
- The open window is measured for 30 seconds, from ten seconds after the start. The demo shows a running clock and a spinner, so neither program is
  quite idle, and the two ranges overlap: that row shows no clear winner.
- Memory depends on the graphics driver and the size of the window: compare only numbers of one run.
- Not compared: sync, scrolling, calls, macOS and Linux. The start with a scripted Teams above has no counterpart in Rusty Teams.

## Size, memory and the first picture

`tools/compare-builds.ps1 -Programs <a.exe>,<b.exe>` starts builds in turns and prints a table. Only numbers of one table compare: memory depends on the
driver, the screen and what else runs. On 2026-12-28, Ryzen 9 9950X, Windows 11 over Remote Desktop, while other builds ran:

| `--demo`, the window and its cards, middle of 12 starts (lowest to highest) | f329ef8 with Blood 0.0.25 | Package of this change |
|---|---|---|
| Program | 54.9 MB | 39.2 MB |
| Start until the window is there | 169 ms (152 to 190), unfinished | 236 ms (195 to 282), finished |
| Start until its content is there | 404 ms (318 to 454) | 296 ms (258 to 334) |
| Private memory | 351 MB (346 to 354) | 212 MB (210 to 215) |
| Working set | 253 MB (246 to 256) | 176 MB (174 to 178) |
| Threads | 94 | 42 |
| Processor time in a second, untouched, over 10 s | 29 ms (23 to 51) | 12 ms (5 to 25) |
| **An empty account, one window** (another run): private memory, working set | 217 MB, 151 MB | 136 MB, 128 MB |

Both were programs with windows here. A plain build is a console program: started through the shell, Windows opens a console for it first, which takes about
75 ms that the package never needs. The scripts start programs without the shell for that reason.

A second round, also on 2026-12-28, both as finished packages in turns:

| | Package of the first round | Package of the second |
|---|---|---|
| Cached account: start until the window is there (14 starts) | 255 ms (222 to 283) | 203 ms (193 to 224) |
| Cached account: start until 95 % of the picture is there | 589 ms (482 to 633) | 409 ms (380 to 551) |
| `--demo`: content is there (12 starts) | 340 ms (302 to 1355) | 334 ms (298 to 628), no clear difference |
| `--demo`: private memory, threads | 185 MB, 42 | 157 MB, 34 |
| An empty account, one window: private memory, threads | 136 MB, 44 | 119 MB, 32 |
| Program | 39.2 MB | 38.4 MB |

On a MacBook (Apple silicon, macOS 27.3) in use, packages in turns. The older one is 3ad438d, which has neither of the two rounds:

| macOS | 3ad438d | Package of the second |
|---|---|---|
| Scripted account with a cache: start until the window and its chats are there (7 starts) | 213 ms (198 to 236) | 153 ms (143 to 160) |
| The same: memory footprint, threads | 189 MB, about 110 | 176 MB, about 43 |
| `--demo`: window is there (8 starts) | 387 ms (378 to 523) | 360 ms (339 to 365) |
| `--demo`: memory footprint, threads | 399 MB, 83 | 357 MB, 21 |
| First start without a cache: chats are there (9 starts) | | 448 ms (445 to 456), 687 ms (448 to 715) before the splash went on time |

A window with a graphics device and nothing else takes 38 MB and 10 threads here: that is the driver, and the floor of the memory.

What keeps it so:

- A window shows with its first finished frame (`present_slot` in `vendor/ui/app/runner.blood`). A list learns its height and its rows learn theirs from the
  frame before, so the first two or three frames are not right yet, and nobody sees them.
- A thread costs about 1.5 MB, because Blood gives each an arena of 1 MB. The workers beside the window start when a job finds none free and leave after ten
  seconds without one (`teams/app/lanes.blood`). Do not start a worker that only waits.
- The queues of an organization and of the calls have one waiter each, and a task only for work that is there (`teams/state/dispatch.blood`).
- Until the window shows it cannot have the focus. What depends on the focus asks `State.main_comes` too, or a start behaves as if nobody looked.
- A hidden window measures and lays out its text while the graphics device still opens, and waits for the device only when it draws (`start_renderer`).
- What wakes the loop is remembered until the loop looks (`g_woken`, on Windows and macOS). A message alone gets lost between two sleeps, and an answer then waits up to 250 ms.
- The splash of a first start goes in the turn that brings the first chats, and without fading when it was up for less than 400 ms (`Splash.hide`).
- The syncs begin before the window has its state (`run_account_home`). With a browser that is there already, the first tokens and the places of the
  services are looked up while the store opens (`with_early_session`).
- Who waits for the same token or the same places goes on at once when they are there, not one after the other (`lock_until`, `endpoints_resolve`).
- A layer around `teams.net.Http` hands `warm_up` on, or the first request pays for opening the network.
- One task hands out the jobs of all lanes and starts the player, the previews, the watch of the themes and the agents when they are first needed
  (`serve_background`). A task that ends reports its own number, because tasks may start in another order than asked for.
- `Task.cancel` cancels the whole scope. What signs off at the server when the app quits needs a scope in which nothing is cancelled (`run_org`).
- Fonts, icons and tables are packed (`tools/pack-ui-assets.py`): run it after a change in `teams/ui_kit/assets`. A test compares every file.
- Each window has a renderer of its own. Its buffers begin small and grow; the arrays a frame is put together in are borrowed for it.
- Of the Noto font the program holds only the flags and keycaps (`tools/pack-noto-flags.py`), and translations are compressed (`tools/pack-locales.py`).
  Run these after a change of the font or of `teams/base/locales`; tests compare the translations.
- The Windows package is built for size with a profile that the script makes while it builds. Without a profile `--opt s` makes turns slower.

The floor: the driver takes 70 to 85 ms to open a graphics device and Windows another 10. The program asks for it after 15 ms, so no window can show before
about 100 ms, and with an account and a cache the first turn is done after about 115.

## Rules

- Measure first, change then, measure again. Give both numbers. A guess is not a finding.
- Not more requests than before: `teams/app/request_tests.blood` and `teams/state/request_rate_tests.blood` stay green, also with `RATE_HOURS=1`. At
  once instead of one after the other is fine, up to the limit that `teams.session` keeps for each host; a 429 with Retry-After is always respected.
- What a user sees may arrive in steps, but must not jump: rows keep their place, the selection and the scroll position stay, nothing flickers.
- Nothing is loosened to make a test pass. New behaviour has tests, with a virtual clock where time matters.

## Pictures and the build

Measured with `teams.picture_times` and with `--demo`, on a computer where five other builds ran.

| What | Before | After |
|---|---|---|
| A face from its file to pixels | 0.91 ms | 0.33 ms |
| A small emoji | 0.57 ms | 0.03 ms |
| A photo of 12 megapixels in a message, in memory | 46 MB | 3.3 MB |
| Turns over 16 ms while 18,000 new pictures scroll past (3,000 turns) | 1125 to 1332 | 4 to 9 |
| Memory in an hour of that (7,200 steps before, 3,600 after) | at most 281 MB | at most 228 MB |
| The texts of a German window | 16.4 ms | 2.7 ms |

- A release build defaults to `-O3` and AVX2 for Blood and C. The C files in `teams.store` use `-Os` on all three systems.
  That took the Windows executable from 57,957,888 to 57,390,592 bytes. `blood build` without a flag is a
  release build too, `--dev` is the slow one: 2 to 4 times for what is written in Blood.
- `--lto thin` made nothing measurably faster and the program 4 MB larger, so the package is built without it.
- `package-info.txt` holds size, start time and memory. `tools/package-windows.ps1` warns when a new package is clearly worse than the one it replaces.

## The first picture

A start with a cache shows the window as the user left it, before anything of it is read (`teams/app/first_picture.blood`, `ui.FirstPicture`). The
window is the real one: the program takes it over, and its first real frame has the same pixels. Until then clicks and keys wait in it.

Real windows on 2026-12-30, 200 chats, no network, milliseconds since the process began, middle of 9 to 13 starts, with and without in turns:

| | Windows | Linux (sway) | macOS (M4) |
|---|---|---|---|
| The picture is on screen | 34 | 38 | 114 |
| The live window, with a picture | 174 | 201 | 235 |
| The live window, without | 175 | 189 | 205 |

- The live window comes up to 30 ms later with a picture, because it waits for the photos that are on it. Without one its first frame has initials.
- On macOS AppKit alone takes 75 ms until a window is on screen, in this program as in an empty one (`sharedApplication`, the first `NSWindow`, the
  first flush), so 50 ms are out of reach there.
- "On screen" in the timeline is what the program believes. Look from outside: sway showed nothing for 200 ms until the window answered its configure.

What keeps it so:

- Nothing slow goes before `show_first_picture`, and what the state reads from the store goes into `FirstReads`, on a thread beside it.
- `State.looks_as_after_start` says which windows may be kept. Whatever is new and lies over the main window without a backdrop belongs there.
- None is kept with a dialog, a banner or a notice in the window, in full screen, or once the user signs out, and none is shown before a sign-in or
  before a guest organization opens (`picture_fits`).
- A picture belongs to one version, place, scale and look of the system. If any of them differs, there is none, and the start is an ordinary one.
- The file shows messages, as the cache beside it does. A sign-out removes both (`ACCOUNT_ENTRIES`).

## Turns of the window's loop

`TEAMS_DEMO_MEASURE=<file>` with `--demo` plays a first sync, bursts of changes, scrolling, typing, menus, tabs, organizations and a quiet time on 200
chats, 15 teams and 70 channels, and writes how long the turns took (`teams/app/measure.blood`). Set `BLOOD_UI_NO_VSYNC=1` with it: otherwise a turn
waits for the screen, and the numbers are the refresh rate. "Work" is the time the thread had the processor, so other programs do not change it.
`TEAMS_DEMO_LARGE=1` fills the demo the same way to look at it, and `teams.trial_cloud --large` is a scripted Teams of that size. A turn over 50 ms
also stands in the diagnostics, with its parts and the kind of its longest message, never with content (`teams/app/turn_times.blood`).

What keeps a turn short, and has to stay so:

- The runner draws the window after every message it hands over. What the workers and the syncs send goes into `State.waiting` and through one
  message, `Msg.Waiting`, for at most 6 ms a turn. New code in the loop pushes there and does not call `Runner.post`.
- `State.settle` notes in `list_stale` that the list changed; it is read once, after the last message (`State.fresh_list`). Whoever uses `s.list`
  calls that first. What an event surely does not change there stands in `shows_in_list`.
- News of a sync that say the same are heard once (`latest_of`).
- `teams.sidebar.on` builds the rows only when something they are made of changed (`State.shape`). What only a menu shows is read when it opens.
- Clocks do not draw: the one of the notification cards runs in the loop (`quiet_clock.blood`), and `Msg.Tick` comes only when something shows (`State.tick_shows`). A label that
  counts seconds has to say so there.
- Searching the messages and opening the cache of a guest organization are jobs.

## Channels

Seen in a real log: 50 posts with their replies took 3.6 to 4.6 s, and then up to 90 pictures shared four workers with photos and presence, oldest first, so
the last waited 33 s.

- The first page of a channel is 20 posts (`SyncConfig.channel_page_size`).
- Pictures in messages have sixteen workers of their own, and the one asked for last comes first (`Lane.Newest`).

Measured on 2026-12-24, release, work of the window's thread for a turn in ms (median / 95 % / maximum); debug is about the same:

| What | Before | After |
|---|---|---|
| 200 chats change at once | 2.6 / 5.0 / 260 | 2.3 / 10.2 / 38.8 (debug 12.4, during a call 16.0) |
| 100 answers of workers at once | 2.3 / 82.7 / 86.9 | 2.3 / 2.9 / 5.3 |
| A page of 40 chats in the first sync | 2.6 / 4.7 / 8.7 | 2.8 / 4.1 / 7.4 |
| Scrolling the chat list | 5.5 / 10.0 / 13.7 | 4.1 / 6.6 / 8.4 |
| Hovering the chat list | 3.4 / 4.3 / 7.4 | 2.1 / 2.7 / 3.2 |
| Filtering the list | 3.2 / 8.1 / 9.6 | 2.9 / 5.3 / 6.5 |
| Scrolling a long chat | 6.9 / 9.9 / 17.8 | 6.3 / 9.7 / 14.3 |
| Typing | 3.4 / 5.3 / 7.3 | 2.9 / 4.1 / 5.1 |
| Changing the width of the list | 7.4 / 9.9 / 12.1 | 7.0 / 8.6 / 11.5 |
| Switching tabs | 2.2 / 12.0 / 15.0 | 1.8 / 10.3 / 16.0 |
| Opening chats | 2.1 / 12.8 / 18.4 | 2.1 / 11.8 / 17.0 |
| Switching organizations in the demo | 1.7 / 8.2 / 111 | 1.9 / 9.6 / 120 |

The last one paints the pictures of the invented people, and so does the start of the demo; an account does neither.
