# Changelog

Versions follow [Semantic Versioning](https://semver.org).

## 0.1.1 (2026-12-31)

### Fixed

- **Zoom of the patch window (Pd Vanilla):** objects follow the zoom of Pd 0.57, at any level, and the 2x zoom of
  earlier versions. The picture is drawn again at the new size, so it stays sharp, and inlets and outlets sit on the
  border of the object (#1). Pictures are limited to 24 million pixels, which only matters for large objects at very
  high zoom.
- Pd could freeze when a `gr.webview` was created or a graphical object was deleted.
- `gr.buf~` and `gr.playlist~`: Pd could freeze when they were deleted while loading or resampling a file.
- `gr.send~`, `gr.receive~`:
  - silence, instead of the last block repeated, when every sender is turned off by `[switch~]`;
  - correct sum in subpatches with overlap or upsampling (`[block~ 64 4]`, `[block~ 64 1 2]`);
  - an error in the Pd window when senders and receivers have different block sizes, instead of plain silence.
- `gr.soundview~`, `gr.play_ctl`, `gr.rec_ctl`: `@datafps` no longer depends on the redraw rate (`@guifps`).
- `gr.agent`: escaped spaces and backslashes are kept in the patches it writes; closing it during a question to Pd
  no longer waits up to 20 seconds.
- `gr.agent` (security): a backslash inside a name (`sh\ell`, `s p\d`) could hide an object that needs confirmation.
- The `arguments` message, which recreates an object with new arguments, could crash Pd and connected the cables to the
  wrong objects.
- plugdata: possible memory corruption in that same message, and changes in the macOS properties panel applied outside
  Pd's thread.
- Global themes and settings no longer change environment variables while other threads may read them.
- `gr.webview`: a file was left in `/dev/shm` (Linux) or `/tmp` (macOS) when Pd quit before the first picture of the
  page.
- Helps: empty cells of the reference tables showed the word "comment"; the help of `gr.adc~` was out of date;
  the helps of `gr.net.server` and `gr.amb.manipulate~` printed errors when opened.

### Added

- `gr.mtx.ctl`: rectangular cells. Resizing the box changes width and height separately; `@cellw`, `@cellh` and the
  messages `cellw`, `cellh` set them. `setcellsize` still makes square cells.
- `gr.send~`: new help, with notes on block sizes and `[switch~]`.

### Changed

- Building without WebKitGTK (Linux) or the WebView2 SDK (Windows) gives the same warning: `gr.webview` and the native
  window of `gr.agent` are left out. Windows said nothing before.
- `gr.mtx.ctl`: in a box that is not in the proportion of the grid, the cells now fill it instead of staying square.
- Externals built with the sources of 0.1.0 do not share the global theme with those of 0.1.1: build them again.

## 0.1.0 (2026-12-20)

First public release.
