# Bloody Teams

This is slop rewrite of [Rusty Teams](https://github.com/danieldaeschle/rusty-teams) to Blood

A native Microsoft Teams client for Windows, macOS and Linux, written in [Blood](https://blood-lang.org/).

![Bloody Teams with demo data](docs/demo.png)

The interface is native. A hidden web view (WebView2, WKWebView or WebKitGTK) is used for the Microsoft sign-in, for parts of personal accounts, and for app pages inside cards.

> [!NOTE]
> Unofficial, not affiliated with Microsoft. It uses the web APIs of the Teams web app, which can change at any time. Calls are untested with real people.

## Build and run

Needs Blood 0.0.23, and `export SOURCE_DATE_EPOCH=1767225600` (otherwise every build compiles all C files again). Then `blood pkg fetch`, and:

### Windows x64

Needs LLVM 21 and the MSVC build tools of Visual Studio.

```sh
export WEBVIEW2_LOADER=/path/to/WebView2Loader.dll     # see below
pwsh -File teams/media/native/webrtc/build.ps1         # once: downloads libwebrtc for calls
pwsh -File tools/package-windows.ps1                   # the app, in dist/windows
```

`WebView2Loader.dll` lies in `runtimes/win-x64/native` of the NuGet package
[Microsoft.Web.WebView2 1.0.3800.47](https://www.nuget.org/packages/Microsoft.Web.WebView2/1.0.3800.47), a zip file.
Without the variable, the build takes it from the NuGet cache.

### macOS on Apple silicon

Needs Xcode.

```sh
teams/media/native/webrtc/build.sh                     # once: downloads libwebrtc for calls
tools/package-macos.sh                                 # Bloody Teams.app, in dist/macos
```

The app is signed for this Mac only. On another one, open it with a right click the first time.

### Linux x64

Needs clang, a Vulkan driver, and the development files of: Wayland, xkbcommon, XCB, FreeType, HarfBuzz, Fontconfig, D-Bus, OpenSSL,
libcurl, WebKitGTK 4.1, PulseAudio (or PipeWire's), libpng, libjpeg-turbo with TurboJPEG, and libwebp. Passwords need a Secret Service
such as GNOME Keyring or KWallet, with libsecret. Videos in chats need libmpv.

```sh
tools/fetch-linux-deps.sh                              # once: downloads wgpu-native
teams/media/native/webrtc/build.sh                     # once: downloads libwebrtc for calls
tools/package-linux.sh                                 # the app, in dist/linux; install.sh in it adds it to the menu
```

### Start

| Start | What it does |
|---|---|
| `bloody-teams` | Asks for the email, then opens Microsoft's sign-in |
| `bloody-teams --demo` | Invented chats, no account, no network |
| `bloody-teams --read-only` | Your account, but nothing is changed on the server |

Data lies in `%LOCALAPPDATA%\bloody-teams`, `~/Library/Application Support/bloody-teams` or `~/.local/share/bloody-teams`.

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
