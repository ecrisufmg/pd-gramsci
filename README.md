
<p align="center">
  <img src="dist/gramsci/gramsci-readme.png" alt="gr.amsci" height="110"> <span style="display: inline-block; width: 80px;"></span>  <a href="https://ecris.cc"><img src="dist/gramsci/logo_ecris-readme.png" alt="ECrIS - espaço de criação e investigação sonora" height="110"></a>
  </p>


**GRAMSCI**: *General Resources and Apparatuses for Modeling, Sketching and Composing Interactions*.

Graphical interface objects (plus control and signal objects) for **Pure Data** (Vanilla 0.55+) and **plugdata**, written in C++17, with no Lua and no third-party runtime libraries. Every object compiles to a single binary from the header-only core `src/core/gramsci.hpp`, and the same binary runs in Pure Data Vanilla and in plugdata.

> A Portuguese (Brazil) version of the long object reference is kept in [`README.pt-BR.md`](README.pt-BR.md).

- **Objects**: sliders, knobs, meters, buffers and players, a webview, Ambisonics and spatialization tools, physical-modelling building blocks, a sequencer, an AI agent object and more. The catalogue (categories and one-line summaries) is `docs/catalog.toml`; every object has a help file, `dist/gramsci/<name>-help.pd`. Start from `dist/gramsci/gramsci-help.pd`.
- **Properties**: every configurable object has a properties panel (a dialog in Vanilla, the native panel or Inspector in plugdata) built from the same declaration as its creation arguments.
- **Indices** start at 0 everywhere the user sees or sends them, except the sound card channel numbers of `gr.adc~` and `gr.dac~`, which start at 1 like `adc~` and `dac~`.

## Install a release

1. Download the package for your system (`gramsci-macos.zip`, `gramsci-linux-amd64.tar.gz` or `gramsci-windows-amd64.zip`) and unpack it.
2. Put the `gramsci` folder in a folder Pure Data searches (for example `~/Documents/Pd/externals`), or add it in *Preferences > Path*. In plugdata, add it to the search paths (plugdata 0.9.3 and 0.9.4 store this setting separately).
3. Keep the folder whole. The objects find their helper programs, themes, filters and examples next to the binaries.
4. **macOS and Windows may refuse to run the files at first**; see [Making macOS and Windows trust the binaries](#making-macos-and-windows-trust-the-binaries).

| | macOS | Windows | Linux |
|---|---|---|---|
| Object extension | `.d_fat` (arm64 + x86_64, macOS 11+) | `.m_amd64` | `.l_amd64` (glibc 2.38+) |
| `gr.webview` helper | `webview_host` (WKWebView) | `webview_host.exe` (WebView2) | `webview_host.l_amd64` (WebKitGTK) |
| `gr.agent` window helper | `gr_agent_host` | `gr_agent_host.exe` (WebView2) | browser, via Python 3.9+ (`@mode python`) |
| `gr.movie~` | AVFoundation | Media Foundation | system FFmpeg libraries |

The extensions differ, so the binaries of the three systems can sit in the same folder.

## What you need to build

You only need this to compile from source; release packages already contain binaries.

| | macOS | Windows | Linux |
|---|---|---|---|
| Compiler | Apple clang (C++17), from Xcode or the Command Line Tools (`xcode-select --install`) | [MSYS2](https://www.msys2.org/) UCRT64: `mingw-w64-ucrt-x86_64-gcc` and `mingw-w64-ucrt-x86_64-make` | `g++` or `clang++` (C++17) and `make` |
| Pure Data | headers are bundled; no Pd needed to build | Pure Data Vanilla 0.55+ 64-bit, for `pd.dll` to link against (default `C:/Program Files/Pd/bin/pd.dll`) | headers are bundled |
| `gr.webview` | nothing extra (WKWebView) | WebView2 SDK: `python tools/get_webview2.py` (header and `WebView2Loader.dll`; end users need the WebView2 Runtime, included in Windows 11) | `pkg-config`, WebKitGTK 4.1 (2.40+) and GTK 3 dev packages |
| `gr.movie~` | nothing extra | nothing extra | `pkg-config` and the FFmpeg dev packages (6.1 or newer) |
| Other | Python 3 (examples and tools only) | Python 3 for the WebView2 download | Python 3 (examples and tools only) |

Linux packages:

| | Arch / Manjaro | Debian / Ubuntu |
|---|---|---|
| WebKitGTK | `webkit2gtk-4.1` | `libwebkit2gtk-4.1-dev` |
| FFmpeg | `ffmpeg` | `libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev` |

Without the optional libraries `make` warns and skips only `gr.webview` and `gr.movie~` (on Windows, also the `gr.agent` window, which then falls back to `@mode python`); everything else is built.

## How to build

```sh
make            # builds the binaries into dist/gramsci/
make clean      # removes the binaries of the target system
```

### macOS

```sh
make                          # universal arm64 + x86_64, macOS 11+
make MAC_ARCHS=arm64          # one architecture only (extension .d_arm64)
make MACOS_MIN=12.0           # another deployment target
```

Output: the `*.d_fat` externals and the helpers `webview_host`, `gr_agent_host` and `gr_server_host` in `dist/gramsci/`.

### Windows

In an MSYS2 **UCRT64** terminal (or PowerShell with `C:\msys64\ucrt64\bin` on the `PATH`):

```sh
python tools/get_webview2.py                       # once, for gr.webview and the gr.agent window
mingw32-make                                       # PD_DLL defaults to C:/Program Files/Pd/bin/pd.dll
mingw32-make PD_DLL="D:/Pd/bin/pd.dll"             # Pd installed elsewhere
```

Windows output: the `*.m_amd64` externals, `webview_host.exe`, `gr_agent_host.exe` and `WebView2Loader.dll` (with the WebView2 SDK) and `gr_server_host.exe` (the helper of `gr.net.server`, which talks to Pd through a local socket because Windows has no `socketpair()`).

The externals are statically linked against the compiler runtime, so they do not need MSYS2 DLLs. plugdata loads its own `Pd.dll` when an external asks for `pd.dll`, so the same files serve both programs.

### Linux

```sh
make CXX=g++
```

`gr.movie~` loads the system FFmpeg libraries when the first file opens, and each FFmpeg major version needs its own build (`libavcodec.so.60` = 6.1, `.61` = 7, `.62` = 8, `.63` = 9). Rebuild after an update that changes the major version: `make clean && make CXX=g++`. A Linux binary needs the glibc of the machine that built it, or newer.

If the page of `gr.webview` stays blank with an NVIDIA card, start Pure Data with `WEBKIT_DISABLE_DMABUF_RENDERER=1`.

### Cross-compiling and building all three at once

`PLATFORM` (`darwin`, `linux`, `windows`) selects the target and `CXX` the cross compiler:

```sh
make PLATFORM=windows CXX=x86_64-w64-mingw32ucrt-g++ PD_DLL=/path/to/pd.dll
```

The macOS target only builds on a Mac. Linux and Windows binaries can be built from a Mac, Linux or WSL with Docker: a Linux container for `PLATFORM=linux` (the glibc of the image is the minimum glibc of the binaries; Ubuntu 24.04 gives 2.38) and a Fedora 42 container with the MinGW-w64 UCRT toolchain (`dnf install make ucrt64-gcc-c++ ucrt64-winpthreads-static unzip`, plus the official Pd 0.55 `pd.dll` for linking, and a link `eventtoken.h` > `EventToken.h` in the MinGW include folder) for `PLATFORM=windows` (`make PLATFORM=windows CXX=x86_64-w64-mingw32ucrt-g++ PD_DLL=/path/pd.dll`). Run `make` inside the container with the repository mounted, for example for Linux:

```sh
docker run --rm --platform linux/amd64 -v "$PWD:/src" -w /src ubuntu:24.04 sh -c '
  apt-get update && apt-get install -y g++ make pkg-config libwebkit2gtk-4.1-dev \
    libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libswresample-dev &&
  make -j$(nproc) CXX=g++'
```

The three systems use different extensions, so the results can sit side by side in `dist/gramsci/`. To make one package per system, zip (macOS, Windows) or tar (Linux) the `dist/gramsci` folder keeping only that system's binaries.

## Making macOS and Windows trust the binaries

The objects are native code plus a few helper programs that Pure Data or plugdata start: `webview_host` (the page renderer of `gr.webview`), `gr_agent_host` (the `gr.agent` window) and `gr_server_host`. Operating systems treat unsigned downloaded code with suspicion. Nothing here is a bug in the objects, but the files need either a signature or your explicit consent.

### macOS

Anything downloaded with a browser gets a *quarantine* flag. Gatekeeper then refuses to load a quarantined library or run a quarantined program that is not signed with a **Developer ID** certificate and **notarized** by Apple. Typical symptoms: "*gr.slider.d_fat cannot be opened because the developer cannot be verified*", "*... is damaged and can't be opened*", or the web page of `gr.webview` staying blank because `webview_host` never starts.

**If you built it yourself, or you just want to use it** (no Apple account needed): remove the flag from the unpacked folder once.

```sh
xattr -dr com.apple.quarantine /path/to/gramsci
```

Files compiled on your own Mac are never quarantined. On Apple Silicon the linker already adds an ad-hoc signature; if you copy or patch a binary and macOS kills it, re-sign it: `codesign --force --sign - /path/to/file.d_fat`.

**If you publish binaries for other people** (needs the Apple Developer Program, US$99 per year): sign every Mach-O file with a *Developer ID Application* certificate, hardened runtime and a secure timestamp, then notarize.

1. Install the certificate in the Keychain and check it: `security find-identity -v -p codesigning` must list `Developer ID Application: Your Name (TEAMID)` ("Apple Development" certificates are not enough).
2. Create an app-specific password at appleid.apple.com and store the credentials once:

   ```sh
   xcrun notarytool store-credentials gramsci-notary --apple-id YOUR_APPLE_ID --team-id YOUR_TEAMID
   ```
3. Build, sign, package, submit and check:

   ```sh
   make
   ID="Developer ID Application: Your Name (TEAMID)"
   # every Mach-O file: externals, dylibs and the helper programs
   find dist/gramsci -type f | while read -r f; do
     file -b "$f" | grep -q Mach-O && codesign --force --timestamp --options runtime --sign "$ID" "$f"
   done
   find dist/gramsci -type f | while read -r f; do
     file -b "$f" | grep -q Mach-O && codesign --verify --strict "$f"
   done
   ditto -c -k --keepParent dist/gramsci gramsci-macos.zip
   xcrun notarytool submit gramsci-macos.zip --keychain-profile gramsci-notary --wait
   ```

   If the result is not `Accepted`, `xcrun notarytool log <id> --keychain-profile gramsci-notary` names the rejected file. To check the result as a user would: unpack the zip somewhere, add the quarantine flag (`xattr -w com.apple.quarantine "0081;00000000;test;" <folder>/gramsci/webview_host`) and run `spctl -a -vvv -t exec <folder>/gramsci/webview_host`.

A `.zip` cannot carry the notarization ticket; Gatekeeper fetches it online the first time. For offline machines ship a signed `.dmg` instead, and staple it (`xcrun stapler staple gramsci.dmg`). The helpers need no special entitlements. Pure Data and plugdata are hardened apps; signed externals are the supported way to load third-party code into them, but this has not been verified against every Pd and plugdata release.

### Windows

Windows has no notarization. Files that come from a browser carry the *Mark of the Web*, and **SmartScreen** warns about unsigned programs ("*Windows protected your PC*"); the DLL externals (`*.m_amd64`) are loaded by Pure Data without such a prompt, but the helper programs (`webview_host.exe`, `gr_agent_host.exe`) can be blocked, and antivirus products sometimes flag unsigned executables.

**To use the files:** unblock the whole folder once, in PowerShell:

```powershell
Get-ChildItem -Recurse C:\path\to\gramsci | Unblock-File
```

(or right-click the downloaded `.zip` > Properties > *Unblock* **before** unpacking). If SmartScreen still shows its warning for a helper, choose *More info > Run anyway*. Files compiled on your own machine are not marked.

**To publish:** sign the executables and DLLs with an Authenticode code-signing certificate (an `.pfx` from a certificate authority such as DigiCert or Sectigo). An EV certificate removes the SmartScreen warning at once; an OV certificate builds reputation over time.

```sh
brew install osslsigncode                      # or your Linux package
for f in dist/gramsci/*.m_amd64 dist/gramsci/webview_host.exe dist/gramsci/gr_agent_host.exe; do
  osslsigncode sign -pkcs12 certificate.pfx -pass "$PFX_PASSWORD" -n pd-gramsci \
    -t http://timestamp.digicert.com -h sha256 -in "$f" -out "$f.signed" && mv "$f.signed" "$f"
done
osslsigncode verify dist/gramsci/webview_host.exe     # then zip the folder again
```

For a certificate on a USB token (common with EV), run `signtool sign /fd sha256 /tr http://timestamp.digicert.com /td sha256 /a <file>` on Windows over the same files.

### Linux

No signature is required. To let users verify a download, publish a checksum next to the package (`shasum -a 256 gramsci-linux-amd64.tar.gz`) and, optionally, a detached GPG signature. The helper `webview_host.l_amd64` needs a graphical session (Wayland or X11).

## plugdata

The binaries are the same as for Pure Data Vanilla; the object recognises the host at run time. Properties open in the native panel (0.9.3: Shift+Option+click or the `properties` message) or in the Inspector (0.9.4). Image objects (`gr.webview`, `gr.movie~`, `gr.sonogram~`) send their image straight to the object texture on macOS (0.9.3 and 0.9.4), Windows (0.9.4) and Linux x86_64 (0.9.4, not tested in the real program). This relies on plugdata internals and may stop working on another version; `GRAMSCI_PLUGDATA_GPU=0` turns it off.

## `gr.webview`

Renders HTML5, Canvas, WebGL, p5.js and three.js pages in a separate process (WKWebView, WebView2 or WebKitGTK) that never blocks audio.

```
[gr.webview page.html|URL @width 480 @height 300 @guifps 24]
```

Messages: `url <address>`, `readfile <file>`, `html <text>`, `back`, `forward`, `reload`, `size <w> <h>`, `guifps`, `js <code>`, `properties`. Anything else reaches the page in `window.pd.onMessage((sel, ...args) => ...)`; the page answers with `window.pd.send('selector', ...)`. Named parameters shared by JavaScript and Pd:

```js
const freq = pd.param('freq', 440, {min: 20, max: 2000});
freq.onChange(v => { /* ... */ });
freq.set(880);       // changes it in JS and tells Pd ("freq 880")
```

Examples: `dist/gramsci/examples/p5-index.pd`, `three-index.pd` and `examples/params/`.

## `gr.agent`

An object that talks to an AI tool you already use (`claude`, `opencode`, `gemini`, `agy`, Ollama on your computer, or an OpenAI-compatible server) to explain, fix and generate patches. Nothing is sent before you accept the safety notice shown on first use, and requests and the patch content go to the AI service you chose, under its costs and privacy rules. See the help file `gr.agent-help.pd`, [`src/agent/SAFETY.md`](src/agent/SAFETY.md) and [`src/agent/NOTICE.md`](src/agent/NOTICE.md).

## Repository layout

```text
src/core/gramsci.hpp     header-only core: SDF rasteriser, PNG, SVG/Lucide, Pd Vanilla and plugdata backends
src/objects/             one .cpp per object
src/webview/             helper programs (WKWebView, WebView2, WebKitGTK) and shared memory
src/agent/               gr.agent helpers (C++ and Python), page and instructions
src/third_party/         Pure Data headers, stb_truetype, nlohmann/json
dist/gramsci/            self-contained folder: help files, examples, themes (binaries are built here)
docs/                    object catalogue and site sources
tools/get_webview2.py    downloads the WebView2 SDK for Windows builds
```

## Bundled third-party material

- Binaural filters (`dist/gramsci/gr_amb/irsOrd*.wav`): derived from the [SADIE II](https://www.york.ac.uk/sadie-project/database.html) set, subject D1 (Neumann KU 100), University of York, Apache 2.0, with the changes described in `dist/gramsci/gr_amb/NOTICE.md`.
- FdnReverb from the [IEM Plug-in Suite](https://github.com/kronihias/IEMPluginSuite) (Sebastian Grill, Daniel Rudrich, IEM Graz, GPL-3.0), adapted without JUCE; notice in `src/objects/NOTICE.md`.
- [JSON for Modern C++](https://github.com/nlohmann/json) (MIT), [stb_truetype](https://github.com/nothings/stb) (public domain or MIT), [Lucide](https://lucide.dev) icons (ISC), [p5.js](https://p5js.org/) 1.9.4 (LGPL 2.1), three.js r149, [tkdnd](https://github.com/petasis/tkdnd) 2.9.5 (permissive licence in `license.terms`), and the [Pure Data](https://puredata.info/) headers.
- The Microsoft [WebView2](https://learn.microsoft.com/microsoft-edge/webview2/) SDK (BSD) is not in the repository; `tools/get_webview2.py` downloads it to `src/third_party/webview2/` for Windows builds.

## License

`pd-gramsci` is distributed under the **GNU General Public License v3.0 or later** ([`LICENSE`](LICENSE)). Third-party notices are in [`src/objects/NOTICE.md`](src/objects/NOTICE.md), [`src/agent/NOTICE.md`](src/agent/NOTICE.md) and [`dist/gramsci/gr_amb/NOTICE.md`](dist/gramsci/gr_amb/NOTICE.md).
