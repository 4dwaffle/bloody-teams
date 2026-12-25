# Bloody Teams

This is slop rewrite of [Rusty Teams](https://github.com/danieldaeschle/rusty-teams) to Blood

A native Microsoft Teams client for Windows, written in [Blood](https://blood-lang.org/).

![Bloody Teams with demo data](docs/demo.png)

The interface is native. A hidden WebView2 is used for the Microsoft sign-in, for parts of personal accounts, and for app pages inside cards.

> [!NOTE]
> Unofficial, not affiliated with Microsoft. It uses the web APIs of the Teams web app, which can change at any time. Calls are untested with real people.

## Build and run

Needs Windows x64, Blood 0.0.23, LLVM 21 and the MSVC build tools of Visual Studio.

```sh
export SOURCE_DATE_EPOCH=1767225600                    # otherwise every build compiles all C files again
blood pkg fetch
export WEBVIEW2_LOADER=/path/to/WebView2Loader.dll     # see below
pwsh -File teams/media/native/webrtc/build.ps1         # once: downloads libwebrtc for calls
pwsh -File tools/package-windows.ps1                   # the app, in dist/windows
```

`WebView2Loader.dll` lies in `runtimes/win-x64/native` of the NuGet package
[Microsoft.Web.WebView2 1.0.3800.47](https://www.nuget.org/packages/Microsoft.Web.WebView2/1.0.3800.47), a zip file.
Without the variable, the build takes it from the NuGet cache.

| Start | What it does |
|---|---|
| `bloody-teams.exe` | Asks for the email, then opens Microsoft's sign-in |
| `bloody-teams.exe --demo` | Invented chats, no account, no network |
| `bloody-teams.exe --read-only` | Your account, but nothing is changed on the server |

Data lies in `%LOCALAPPDATA%\bloody-teams`.

## Code

| Folder | Content |
|---|---|
| `teams/app` | The program and its window |
| `teams/core`, `teams/state`, `teams/store` | Sync, app state, cache |
| `teams/ui_kit`, `teams/widgets` | Theme and widgets |
| `teams/*` | One package for each feature |
| `vendor` | Patched copy of Blood's `ui` ([what is changed](vendor/PATCH.md)) |

`blood check` checks everything, `blood test teams/<package>` tests one package. More in [AGENTS.md](AGENTS.md).

## License

[MIT](LICENSE). Parts of other projects keep their own licences; the package lists them in `licences/README.txt`.
