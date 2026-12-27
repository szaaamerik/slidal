<div align="center">
  <img src="resources/slidal.png" width="128" alt="Slidal logo">
  <h1 align="center">
    Slidal
  </h1>
  <div align="center">
    <h3>A fast, native desktop client for TIDAL</h3>
    <p>Built from the ground up for speed. Slidal brings native performance to TIDAL, with quick library browsing and responsive playback controls.</p>
  </div>
  <p>
    <a href="LICENSES/GPL-3.0-or-later.txt"><img src="https://img.shields.io/badge/license-GPL--3.0--or--later-blue" alt="License: GPL-3.0-or-later"></a>
    <a href="https://api.reuse.software/info/github.com/szaaamerik/slidal"><img src="https://api.reuse.software/badge/github.com/szaaamerik/slidal" alt="REUSE status"></a>
    <a href="https://github.com/szaaamerik/slidal/releases"><img src="https://img.shields.io/github/downloads/szaaamerik/slidal/total" alt="Downloads across all releases"></a>
    <a href="https://github.com/szaaamerik/slidal/releases"><img src="https://img.shields.io/github/v/release/szaaamerik/slidal?display_name=tag&include_prereleases&sort=semver&label=release" alt="Latest release"></a>
    <a href="https://discord.gg/w5zNrqgqjc"><img src="https://img.shields.io/badge/chat-Discord-5865f2?style=flat&logo=discord&labelColor=white" alt="Chat on Discord"></a>
  </p>
</div>

![Slidal in dark and light themes, showing My Daily Discovery and the lyrics panel](resources/slidal-preview.png)

## Getting started

Download Slidal for your platform, then open it and sign in with your TIDAL account. [Browse GitHub Releases](https://github.com/szaaamerik/slidal/releases).

Nightly builds are manually published from `main` for Windows and Linux. The three most recently published nightlies are available under tags such as `nightly-a1b2c3d` on [GitHub Releases](https://github.com/szaaamerik/slidal/releases).

### Windows specifics

On Windows, if Slidal says WebView2 is missing, install the [Microsoft Edge WebView2 Runtime](https://go.microsoft.com/fwlink/?LinkId=2124703) and reopen the app.

Windows N editions require the [Media Feature Pack](https://support.microsoft.com/en-us/windows/experience/platform-variants/media-feature-pack-for-windows-n).

### Linux specifics

The AppImage needs WebKitGTK 6.0 and GStreamer from your distro. If those are missing, try the Flatpak.

If **Open at login** is unavailable in the Flatpak, check whether your desktop provides the Background portal. If you change the setting outside Slidal, its toggle can show the old value until you use it again.

## Features

Slidal has nearly full feature parity with the official TIDAL desktop client. Stream in HiRes Lossless, watch music videos, and follow along with lyrics. Browse your saved music, start radio from a track or artist, or put on one of your mixes. Slidal supports bit-perfect playback in exclusive mode.

## Privacy

Slidal connects directly to TIDAL for sign-in and playback. It keeps you signed in with a refresh token in your system keychain. Signing out clears that token. Slidal also stores recent searches and caches cover art on your device.

Slidal doesn't send telemetry to the project maintainers. See the [TIDAL Privacy Notice](https://tidal.com/privacy) for how TIDAL handles your account and activity.

## Performance

| App                   | Idle memory (Private bytes) | Startup Time    | Avg. CPU% (visible) | Avg. CPU% (minimized) | Avg. GPU (fullscreen video) |
| --------------------- | --------------------------- | --------------- | ------------------- | --------------------- | --------------------------- |
| Slidal (CPU renderer) | **32.21-33.88 MiB**         | **~1.02-1.36s** | 0%-0.5%             | **0%**                | N/A                         |
| Slidal (GPU renderer) | 246.16-249.79 MiB (+650%)   | **~1.02-1.36s** | **0%-0.2%**         | **0%**                | 3.6%-3.8%                   |
| TIDAL                 | 613.94-619.11 MiB (+1,766%) | ~3.92s-4.21s    | 1.8%                | 0.1%                  | **0.9%-1%**                 |

> Memory percentages are relative to Slidal with the CPU renderer. Playback started in about the same time in both apps during testing.

### Test environment

- Tests ran on an AMD Ryzen 7 5700X, 32 GB 3600MT/s CL16, RX7800XT, Windows 10 IOT Enterprise LTSC (19044.7846), and a 600/150 Mbps connection.
- Slidal was built in Release mode using MSVC `19.51.36256` from commit `7ea590420e5a342876a0012ab3d30375618a10aa`.
- TIDAL was tested with client version `2.48.0.25-release (W: 2026.11.19) (NP: 3.1.5.322)`.

### Benchmark methodology

- Startup was timed from executable launch until the music page fully loaded.
- Idle memory is the lowest and highest private-bytes reading during the 15 seconds after the music page loaded.
- CPU usage was averaged during playback of the same four-minute, 24-bit, 96kHz track. For the visible-window test the mouse cursor was outside of the window.
- GPU usage was averaged during playback of the same three-minute 1080p 30 FPS clip in fullscreen (maximized window for Slidal).

## Platform support

Windows and Linux are the only supported platforms today. There's no timeline for macOS support.

## Building

See [Building Slidal from source](docs/building.md) for Windows and Linux setup.

## Community

Join the [Discord Community](https://discord.gg/w5zNrqgqjc) to ask questions, report bugs, or talk about development.

## Keyboard Shortcuts

Not available, and currently not planned. Slint loses track of keyboard focus once a text field has it, so shortcuts keep dying. If you want them, open a PR.

## Discord Rich Presence

Slidal has no built-in Discord status, and we plan to keep it that way. [Music Presence](https://github.com/ungive/discord-music-presence) shows what you play on Discord and works with Slidal out of the box. It supports Windows, macOS, and Linux. Install it once and any player you use gets a presence, not just this one.

## TIDAL Connect

Control playback in Slidal from the TIDAL app on your phone. See the [TIDAL Connect setup guide](docs/tidal-connect.md).

## Last.fm

If you link your Last.fm account, Slidal uses the TIDAL desktop app's Last.fm API credentials to report what you're playing and submit scrobbles. Last.fm will show the connection as TIDAL when you authorize it.

## License

Slidal is licensed under [GPL-3.0-or-later](LICENSES/GPL-3.0-or-later.txt). GPL is required by the Slint toolkit this project builds against.

File and snippet licensing is documented in [REUSE.toml](REUSE.toml) and in source headers, with license texts in [LICENSES/](LICENSES/)

## AI-assisted development

Most of the code was written with AI. I used AI to draft implementations and then iterate on them, then reviewed the resulting code myself. I take responsibility for what ships.

## Special thanks

- [@huankinder](https://github.com/huankinder) - a huge amount of work on Slidal behind the scenes. He also maintains [his own fork](https://github.com/huankinder/slidal).

## Acknowledgements

- [Slint](https://slint.dev) - declarative UI toolkit (GPL-3.0)
- [miniaudio](https://miniaud.io) and [dr_libs](https://github.com/mackron/dr_libs) - audio playback and FLAC decoding (public domain / MIT-0), vendored in `third_party/`
- [Kawarp 1.2.0](https://github.com/better-lyrics/kawarp) - Shared wgpu and CPU backdrop renderers adapted from Better Lyrics (MIT, copyright 2026 Better Lyrics).
- [Bento4](https://github.com/axiomatic-systems/Bento4) - fragmented MP4 demuxing (GPL-2.0-or-later)
- [FAAD](https://github.com/FreewareAdvancedAudio/faac) - AAC decoding (LGPL-2.1-or-later), vendored in `third_party/faad/`
- [date](https://github.com/HowardHinnant/date) - ISO timestamp parsing (MIT), vendored as `third_party/date.h`
- [cpr](https://github.com/libcpr/cpr) and [curl](https://curl.se) - HTTP client (MIT / curl)
- [simdjson](https://simdjson.org) - JSON parsing (Apache-2.0)
- [ada](https://github.com/ada-url/ada) - URL parsing (Apache-2.0 / MIT)
- [mbed TLS](https://www.trustedfirmware.org/projects/mbed-tls/) - TLS (Apache-2.0 / GPL-2.0-or-later)
- [pugixml](https://pugixml.org) - XML parsing (MIT)
- [saucer](https://github.com/saucer/saucer) - embedded webview used for login (MIT)
- [keychain](https://github.com/hrantzsch/keychain) - OS keychain access (MIT)
- [Quicksand](https://fonts.google.com/specimen/Quicksand) and [JetBrains Mono](https://www.jetbrains.com/lp/mono/) fonts ([OFL 1.1 with Reserved Font Name](LICENSES/OFL-1.1-RFN.txt) and [OFL 1.1](LICENSES/OFL-1.1.txt), respectively)
- [Font Awesome Free v7.3.1](https://fontawesome.com) - icon path data, copyright 2026 Fonticons, Inc. ([CC BY 4.0](LICENSES/CC-BY-4.0.txt))
- [Solar Icons](https://www.figma.com/community/file/1166831539721848736/solar-icons-set) by 480 Design - sidebar toggle icons adapted to Slint paths ([CC BY 4.0](LICENSES/CC-BY-4.0.txt))
- [Material Design Icons speaker](https://pictogrammers.com/library/mdi/icon/speaker/) - icon by Google, distributed by Pictogrammers ([Apache 2.0](LICENSES/Apache-2.0.txt))
- [Tabler Icons](https://tabler.io) - HD and SD badge icon path data (MIT)
- [Dolby](https://www.dolby.com) - Dolby and Dolby Atmos are trademarks of Dolby Laboratories; the Dolby double-D mark path data in `ui/icons.slint` is used to indicate Dolby Atmos content per TIDAL metadata.

## Notice

Slidal is an unofficial desktop client for TIDAL. It connects to TIDAL for sign-in and playback. Slidal is developed independently and is not affiliated with, endorsed by, or supported by TIDAL.
