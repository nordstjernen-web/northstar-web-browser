# Dependencies

Every library Northstar is built from or links, with its minimum version.
The per-platform package names and install commands are in
[building.md](building.md).

Northstar Web Browser's engine is its own — it contains no forked
browser engine (no Gecko, WebKit, or Blink). It is the GPL edition of the
[Nordstjernen project](https://github.com/nordstjernen-web/nordstjernen-sol-browser).

**Pinned upstream meson subprojects** (`subprojects/*.wrap`), fetched by
`meson setup`:

| Component | Role |
|-----------|------|
| [lexbor](https://github.com/lexbor/lexbor) master commit `ebcc90b` (after v3.0.1) | HTML5 → DOM parser and the WHATWG URL module |
| [QuickJS](https://github.com/bellard/quickjs) 2026-06-04 (master `6daaa0f`) | JavaScript engine — no JIT |
| [pdfjs-dist](https://www.npmjs.com/package/pdfjs-dist) 6.5.438 | Mozilla's PDF.js, embedded at build time for the PDF viewer (`-Dpdfjs`) |
| [WAMR](https://github.com/bytecodealliance/wasm-micro-runtime) 2.4.6 | WebAssembly fast interpreter (`-Dwasm`), release archive pinned by SHA-256 with Northstar's patch applied |
| [Wuffs](https://github.com/google/wuffs) 0.4.0-alpha.13 | Memory-safe image decoding — PNG/APNG, GIF, BMP, JPEG, WebP — release archive pinned by SHA-256 with one Northstar patch applied |

lexbor (3.0 or newer) and Wuffs take a system copy instead when the
build finds one; QuickJS and WAMR are always the patched subprojects.

**Vendored in-tree** (checked into this repository — under `src/`, or
`subprojects/plmpeg/` — so no network or submodules):

| Component | Role |
|-----------|------|
| [pl_mpeg](https://github.com/phoboslab/pl_mpeg) (MIT) | In-process MPEG-1 video and MP2 audio decode |
| [minimp3](https://github.com/lieff/minimp3) (CC0) | In-process MP3 audio decode |
| web-text-lib (`src/web-text-lib/`, LGPL 2.1+) | Text itemization, shaping and line breaking — Nordstjernen's Pango fork with a cross-layout shaping cache, shared with Nordstjernen Sol |

**Required system libraries:**

| Library | Minimum version | Notes |
|---------|-----------------|-------|
| GTK 4 | 4.14 (4.22.1 on Windows) | 4.22 or newer is preferred, for the newer GSK renderers |
| GLib, GObject, GIO | 2.80 | |
| Cairo (with cairo-ft) | 1.18 | |
| HarfBuzz | 8.3 | |
| FriBidi | 1.0.6 | |
| fontconfig | 2.15 | |
| FreeType | any | |
| libcurl | 8.5 | WebSockets need 8.11 or newer, or a libcurl built with WebSocket support |
| OpenSSL (libcrypto) | any | WebCrypto and Safe Browsing hashes |
| libpsl | any | Registrable domains, for cookies partitioned by site |
| SQLite | any | IndexedDB |
| zlib | any | |
| libseccomp | any | Linux only: the syscall filter |
| SDL3 | 3.2 | Audio output; `-Daudio=disabled` builds without it and plays no sound |

Ubuntu 24.04, Debian 13 and Fedora 40 meet every minimum except, on
Ubuntu 24.04, SDL3, which Ubuntu packages only from 26.04 (see
[Installing SDL3](building.md#installing-sdl3)); Ubuntu 22.04 and
older cannot build it. The engine lays text out through
web-text-lib rather than the system Pango; GTK still links the system
Pango for its own widgets, and the two coexist because every symbol in
the fork is renamed.

**Optional libraries**, each used when the build finds it. A feature
option set to `enabled` makes it required, and `disabled` leaves it out:

| Library | Minimum version | Provides | Option |
|---------|-----------------|----------|--------|
| opusfile, vorbisfile | any | In-process Ogg Opus and Vorbis audio (with SDL3) | |
| libopus | any | Opus audio in WebM and MP4 | |
| GStreamer with gst-plugins-base (`gstreamer-1.0`, `-app-1.0`, `-video-1.0`) | 1.18 | The default video decoder on Linux, through whichever decoder plugins are installed: gst-plugins-good for VP9, gst-plugins-bad for AV1 and the H.264 parser, gst-libav. Off by default on other systems. | `gstreamer` |
| Media Foundation (system) | — | The default video decoder on Windows | `mediafoundation` |
| libdav1d | 1.0 | AV1 video | `av1` |
| libvpx | 1.8 | VP8 and VP9 video | `vp9` |
| OpenH264 | 2.0 | H.264 video | `h264` |
| libavif | any | AVIF images | `avif` |
| libepoxy and glslang | any | WebGL 1 and 2 | `webgl` |
| libbrotlidec, libzstd | any | Brotli and zstd `Content-Encoding` | |
| Enchant 2 | any | Spell checking | |
| libthai | 0.1.9 | Thai line breaking | |

## Leaving features out

Meson feature options include `-Davif=disabled`, `-Daudio=disabled`, `-Dwebgl=disabled`,
`-Dpdfjs=disabled`, `-Dwasm=disabled`, `-Dgstreamer=disabled`, `-Dmediafoundation=disabled`, `-Dav1=disabled`,
`-Dvp9=disabled` and `-Dh264=disabled` for smaller builds; only Cisco's prebuilt OpenH264
binaries carry Cisco's H.264 patent licence, so `-Dh264=disabled` drops
it where that matters.

pl_mpeg, minimp3 and web-text-lib are vendored in-tree. lexbor,
QuickJS, WAMR, Wuffs and PDF.js are pinned upstream subprojects (see
`subprojects/*.wrap`) that `meson setup` fetches; see
[docs/building.md](building.md#updating-a-pinned-dependency) for how
a pin is moved.
