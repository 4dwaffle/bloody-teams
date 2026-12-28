# AGENTS.md

Bloody Teams: a native Microsoft Teams client in Blood for Windows, macOS (Apple silicon) and Linux (x64). It must behave like the Teams web client.

## Commands

Run from the top folder. `tools/blood-slot.sh <verb> ..` runs `blood` with the right environment and at most five at once on this computer.

| Task | Command |
|---|---|
| Check | `tools/blood-slot.sh check` |
| Test one package | `tools/blood-slot.sh test teams/<package>` |
| Build | `tools/blood-slot.sh build teams.app.main -o app.exe`, then `app.exe --demo` |
| Measure | `tools/bench.sh --pace 150` ([docs/performance.md](docs/performance.md)) |
| Package | `pwsh -File tools/package-windows.ps1`, `tools/package-macos.sh`, `tools/package-linux.sh` |

- Blood 0.0.25, which `workspace.blood` pins. Look things up with `blood guide`, `blood map --sig 'std.text.*'` and `blood show --docs`. Do not guess an API.
- One `blood` command at a time in a checkout: a second one ends the first.
- The cache of Blood stays under 20 GB for all checkouts together (`BLOOD_CACHE_MAX_GB`, set by the script). Do not raise it.
- `teams.media` needs its library once in each checkout: `pwsh -File teams/media/native/webrtc/build.ps1`, or `build.sh` on macOS and Linux.
- Linux needs wgpu-native once in each checkout: `tools/fetch-linux-deps.sh`.
- `blood check` accepts things `blood build` refuses, so build the app before you hand over: code that uses something from a `*_tests.blood` file, and a
  `race`, `all` or `with_timeout` that captures too much (`UseUninit`, anomalyco/blood#581). So layers under the calls keep no state of their own.

## Behaviour

- Contents, texts, click paths, shortcuts, defaults and everything other people see are those of Teams. Look, speed and local storage may differ.
  One default differs on purpose: chats and channels are separate until the user chooses the combined view.
- No button for something that does not work. No own properties or message formats on the server.
- Not more requests than needed: `teams/app/request_tests.blood` and `teams/state/request_rate_tests.blood` hold the number.
- `--read-only` changes nothing on the server.

## Rules

- No real account in tests, logs or pictures: no names, ids or tokens, and no connection to Teams. Use `--demo`, `teams.core.scripted` and 127.0.0.1.
- `%LOCALAPPDATA%\bloody-teams` (`~/Library/Application Support/bloody-teams`, `~/.local/share/bloody-teams`) holds the user's session. Tests never touch it; a trial sets `BLOODY_TEAMS_HOME` to an empty folder.
- Network goes through `teams.net`, never through Blood's own TLS or crypto packages, which are unaudited.
- Native code is a small C shim in the package that needs it; its symbols start with `rt_<package>_`. Every system has all symbols of a service:
  what is the same lies once, the rest in `win`, `mac`, `linux`, or `posix` for the last two. `check` does not link, so build on each system you changed.
- In Blood, ask `std.os.target()` only where the systems really differ, and keep the answer in one place.
- Whatever depends on `teams.net` says `allow_ffi: true`, or the whole workspace is refused.
- IO, clock and network are services with a `Live` layer and one for tests.
- Translations, icons, fonts and tables are packed in Git: after a change in `teams/base/locales` run `python tools/pack-locales.py`, after one in
  `teams/ui_kit/assets` run `python tools/pack-ui-assets.py`, and commit what they write. Tests of both packages compare them.
- Control characters in strings are escapes: Git changes real line endings.
- Screens: [docs/ui.md](docs/ui.md).
