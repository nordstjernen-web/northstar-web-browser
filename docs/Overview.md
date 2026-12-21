# Northstar Web Browser — overview

What Northstar is, how it relates to the other Nordstjernen browsers, and
what it supports. The short version is in the root [README](../README.md);
building is in [building.md](building.md) and the libraries it needs in
[Dependencies.md](Dependencies.md).

## The browser editions

* This repo, [Northstar Web Browser](https://github.com/nordstjernen-web/northstar-web-browser), is a minimalist, simple and good web browser: one process, one page per window, GPL only. It is more about research into browser technology.
* [Nordstjernen Sol](https://github.com/nordstjernen-web/nordstjernen-sol-browser) is the Nordstjernen web browser, the most complete, fully featured web browser, with tabs in sandboxed renderer processes and builds for desktop and Android.
* [Southstar](https://github.com/nordstjernen-web/southstar-browser) is Nordstjernen Sol rewritten in Rust, with the Boa JavaScript engine.

We are doing web browser innovation, research and development, and part of this is
making multiple web browser variants to test and compare.

**Downloads** of the three browser variants:

| Browser | All releases | Latest release |
|---------|--------------|----------------|
| [Nordstjernen Sol Browser](https://github.com/nordstjernen-web/nordstjernen-sol-browser) | [![GitHub All Releases](https://img.shields.io/github/downloads/nordstjernen-web/nordstjernen-sol-browser/total?style=flat-square&logo=github)](https://github.com/nordstjernen-web/nordstjernen-sol-browser/releases) | [![GitHub Release](https://img.shields.io/github/downloads/nordstjernen-web/nordstjernen-sol-browser/latest/total?style=flat-square&logo=github)](https://github.com/nordstjernen-web/nordstjernen-sol-browser/releases/latest) |
| [Southstar Browser](https://github.com/nordstjernen-web/southstar-browser) | [![GitHub All Releases](https://img.shields.io/github/downloads/nordstjernen-web/southstar-browser/total?style=flat-square&logo=github)](https://github.com/nordstjernen-web/southstar-browser/releases) | [![GitHub Release](https://img.shields.io/github/downloads/nordstjernen-web/southstar-browser/latest/total?style=flat-square&logo=github)](https://github.com/nordstjernen-web/southstar-browser/releases/latest) |
| [Northstar Web Browser](https://github.com/nordstjernen-web/northstar-web-browser) | [![GitHub All Releases](https://img.shields.io/github/downloads/nordstjernen-web/northstar-web-browser/total?style=flat-square&logo=github)](https://github.com/nordstjernen-web/northstar-web-browser/releases) | [![GitHub Release](https://img.shields.io/github/downloads/nordstjernen-web/northstar-web-browser/latest/total?style=flat-square&logo=github)](https://github.com/nordstjernen-web/northstar-web-browser/releases/latest) |

## Principles

**Web standards:** Behaviour is measured against the specification text,
section by section, not against another browser. The engine runs
web-platform-tests through headless mode; see
[docs/compliance.md](compliance.md) for the current per-area scores
and the known structural gaps.

**Security:** on Linux the browser runs behind a Landlock filesystem
sandbox (plus `PR_SET_NO_NEW_PRIVS`) and a default-deny seccomp syscall
filter, which also refuses executable memory, new namespaces and signals
to other processes, in both GUI and headless/tooling modes. On macOS a
sandbox profile confines writes, and on Windows the process runs with
mitigation policies. There is no JIT. Frames, workers and extensions are
held to their own origin and Content-Security-Policy, and a frame from
another origin runs in a JavaScript realm of its own, sharing no objects
with the page that embeds it. See
[docs/security-model.md](security-model.md) for the exact per-mode posture and the known
gaps.

**Minimalism:** one page per window, one browser process. The GTK shell
runs on the main thread and the page engine on one dedicated thread with
its own main loop, so a slow page never freezes the window; the shell posts
requests to that thread and gets rendered frames back, all inside the
same process. The engine is a compact body of C — about 239,000 lines of
original C, excluding the vendored web-text-lib and audio decoders and the
fetched lexbor, QuickJS, WAMR and Wuffs subprojects — small enough for one person to read and audit end-to-end. See
[docs/architecture.md](architecture.md) for how it fits together.

## What this edition is

This edition strips Nordstjernen down to a tab-less, single-process
desktop browser, based on the
[Nordstjernen project](https://github.com/nordstjernen-web/nordstjernen-sol-browser).
It deliberately omits tabs, per-tab renderer processes, WebGPU
and AI-style web APIs. WebGL 1 and 2 are supported through the system's
OpenGL driver, which runs inside the browser process; they can be turned
off in Settings (see [docs/webgl.md](webgl.md)). PDFs open in a viewer built on Mozilla's PDF.js,
run as ordinary page script under a sandboxing policy that gives it an
opaque origin, so it cannot read the hosting site's cookies or storage. It does not send telemetry
or update pings; the only service it contacts on its own is Google Safe
Browsing, and only in a build made with a Safe Browsing API key (see
[Safe browsing](#browser-features) below). A build from source has no key, so it contacts no service on its
own.

Audio and video still play in-process (MP3, MP2, AAC, Ogg Opus/Vorbis;
MPEG-1, and AV1, VP9 and H.264 when their decoders are present — on Linux
through GStreamer by default, so YouTube streams with the system's
GStreamer plugins, and on Windows through the system's Media Foundation
codecs). Images
decode in-tree (PNG/APNG, GIF, BMP, JPEG and WebP via Wuffs, AVIF
through libavif when available, and SVG in the engine).

## Browser features

- **HTML** parsed to a DOM by lexbor, with `<dialog>` and popovers;
  **CSS** by the engine's own cascade — flex, grid and subgrid,
  transforms, gradients, `@keyframes`, scroll snap, container queries,
  cascade layers, `@scope`, `:has()`, nesting, `@property`, `oklch()`
  and `color-mix()` colours, `text-decoration-skip-ink`, `word-break:
  keep-all`, sticky positioning (table headers included), and typed
  `calc()` math over lengths, angles, times and resolutions.
- **JavaScript** on Fabrice Bellard's QuickJS interpreter — DOM, Shadow DOM, Mutation/Intersection/Resize/
  Performance observers, `Intl`, Canvas 2D (`Path2D`, `ImageBitmap`,
  `DOMMatrix`, `OffscreenCanvas`), WebCrypto (`crypto.subtle` over
  OpenSSL).
- **Custom elements** — autonomous and customized built-in elements.
- **Workers** — dedicated workers with structured-clone messaging,
  message channels and broadcast channels.
- **Storage** — IndexedDB over SQLite, `localStorage`/`sessionStorage`
  and the Cache API (`caches`, request/response pairs per the Service
  Workers specification, kept in IndexedDB), each partitioned by
  origin.
- **Live connections** — WebSockets (with libcurl 8.11 or newer, or one
  built with WebSocket support) and server-sent events.
- **Navigation API** — `window.navigation` for single-page routing.
- **Service workers** — origin-scoped registration, persistence,
  controlled-page fetch interception and offline pages served from the
  Cache API.
- **WebExtensions** — installed local extensions with manifest content
  scripts, `storage.local` kept apart per extension, `i18n`,
  declarativeNetRequest rule sets, and packaged resources that pages can
  load only when the extension lists them in `web_accessible_resources`.
  Background pages and service workers, messaging, `tabs`, `webRequest`
  and toolbar popups are not implemented, so add-ons that need them —
  NoScript and the full uBlock Origin among them — do not run. To install
  an extension, unpack it into its own folder under
  `~/.local/share/northstar-extensions/` (an `.xpi` file is a zip archive:
  `unzip addon.xpi -d ~/.local/share/northstar-extensions/addon`), or set
  `NS_EXTENSIONS_DIR`; it loads at the next start.
- **Networking** over HTTP/2 with libcurl — HTTP/3 through Alt-Svc when
  the linked libcurl provides it — HTTPS-first navigation, HSTS,
  optional DNS-over-HTTPS, CSP, subresource-integrity (SRI) checks for
  scripts and stylesheets, and cookies partitioned by site — one libcurl
  cookie store per site, shared by `document.cookie` and that site's
  network requests. `--ignore-certificate-errors` opens a self-signed
  site, such as a home lab server, after a warning, while every other
  host keeps full certificate checks.
- **Safe browsing** — every top-level navigation and redirect is checked
  against a local SHA-256 host blocklist and, in a build made with a
  Google API key, against
  [Google Safe Browsing](https://safebrowsing.google.com/) (v5,
  local-list mode); a match shows a warning page naming the threat.
  Google's phishing, malware and unwanted-software hash-prefix lists are
  kept on the device and updated in the background; only a 4-byte hash
  prefix is sent to Google, and only when an address matches one, never
  the address itself. On by default; turn it off under Settings → Privacy
  → "Block dangerous sites". about:northstar shows its status and list
  sizes. The key comes from `NS_SAFE_BROWSING_API_KEY` at compile time (or
  at run time). This repository's CI release builds have one, the
  AppImage excepted. A build from source — your own, the npm package or a
  distribution's package — has none unless one is supplied, and never
  contacts Google: it uses only the local lists, which are the bundled
  `safebrowsing.list`, plus `~/.config/northstar/safebrowsing.list` or the
  file named by `NS_SAFEBROWSING_LIST`.
  Google offers Safe Browsing for non-commercial use; see Google's
  [terms](https://developers.google.com/safe-browsing/terms).
- **Media** — images (PNG/APNG, GIF, BMP, JPEG, WebP, optional AVIF,
  SVG); audio (`<audio>`) decodes and plays in the browser process,
  alongside a Web Audio graph.
  `<video>` plays MPEG-1 (`video/mpeg`) decoded in-tree by the same
  pl_mpeg that already handles MP2 audio, a program stream's MP2 track
  included, with no extra dependency or licence. Streaming sites play
  through Media Source Extensions: `MediaSource` and `SourceBuffer`
  demux fragmented MP4 and WebM, a decoder thread per video decodes AV1,
  VP9 or H.264 a few frames ahead, and
  the sound decodes AAC-LC (in-tree) or Opus (libopus). A plain MP4 or
  WebM file in `<video src>` is fetched progressively with HTTP range
  requests and plays through the same path. Decoded pictures are kept
  only a few frames ahead of the playhead, and `controls` draws a
  play/pause button, seek bar, time and mute button.
- **Video decoding through GStreamer** — on Linux, GStreamer is the
  default video decoder: each `<video>` gets a small pipeline
  (`[parser] ! decoder ! videoconvert ! appsink`) built from the
  highest-ranked installed software decoder for its codec (for example
  `dav1ddec` or `av1dec` for AV1, `vp9dec` or `avdec_vp9` for VP9, and
  `avdec_h264` or `h264parse ! openh264dec` for H.264), fed one coded
  frame at a time on the decoder thread. YouTube (tested with
  <https://www.youtube.com/watch?v=iqL1BLzn3qc>) plays this way in real
  time at 720p. The plugins are loaded before the sandbox starts, since
  the sandbox refuses the executable mappings `dlopen` needs; Orc runs
  its portable C kernels for the same reason. Hardware (VA-API)
  decoders are opt-in with `NS_GST_HARDWARE=1`, and
  `NS_VIDEO_DECODER=native` switches back to the built-in libdav1d,
  libvpx and OpenH264 backends. Where GStreamer is not built in, or has
  no decoder for a codec, those native backends are used.
- **Video decoding through Media Foundation** — on Windows, the
  system's own Media Foundation decoders are the default: the H.264
  decoder that ships with Windows, and the AV1 and VP9 Video Extensions
  where installed. YouTube (tested with
  <https://www.youtube.com/watch?v=iqL1BLzn3qc>) plays its AV1 stream
  this way. `mfplat.dll` is loaded at run time, so Windows N editions
  without the Media Feature Pack still start and use the native
  backends, as does `NS_VIDEO_DECODER=native`.
- **Camera** — `getUserMedia` video capture through V4L2 on Linux, asked
  for per site; a frame shares the page's permission only when it is
  same-origin or delegated with `allow="camera"`.
- **Printing** — `Ctrl+P` lays the page out for paper and hands the sheets
  to the operating system's own print dialog through `GtkPrintOperation`:
  CUPS on Linux, the Win32 dialog on Windows, the Cocoa panel on macOS.
  `@media print` matches, `@page` sets the sheet size and margins, and
  `break-before` / `break-after` / `break-inside` decide where a sheet
  ends.
- **MathML** — a minimalist presentation-MathML renderer.
- **Spell checking** — optional, via the Enchant library.
- **WebAssembly** — the JavaScript API over WAMR's fast interpreter, a
  pinned subproject; no JIT and no ahead-of-time compilation. Exception
  handling (`-fwasm-exceptions`) and threads (shared memory, atomics,
  modules and memories posted to workers, for cross-origin isolated
  pages) are supported, enough to run Emscripten ports such as
  SuperTuxKart. Built by default on x86-64 and 64-bit Arm (not Arm
  Windows).
- **One process, no tabs** — each window shows one page (*New Window*
  opens another in the same process), and the page engine runs on its own
  thread inside the shell process; there are no renderer processes.
  After a crash, the next launch opens the start page with a note that
  Northstar crashed.
- **UI** — bookmarks, history, downloads, find-in-page, zoom, full
  screen, printing, save page (`Ctrl+S`), save as image, page
  source, developer tools with Console, Network, Performance, Layout and
  Elements tabs (`F12`, `Ctrl+Shift+I` or `Ctrl+Shift+J`; `Ctrl+Shift+E`
  opens them on Network and `Ctrl+Shift+K` on Console), settings, private
  browsing (`--private`), and a UI available in 40 languages that
  follows the operating-system language.
- **Headless mode** — text, DOM, layout and PNG dumps, scripted
  input and web-platform-tests runs from the command line; see
  [docs/building.md](building.md#headless-mode-scripting--testing).
