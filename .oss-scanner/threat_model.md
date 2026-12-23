# Threat model

`docs/security-model.md` is the full description of the defences and the
known gaps, and `SECURITY.md` says what counts as a security bug. This file
is the short version for a scan.

## What this project does and where untrusted input enters

Northstar is a small web browser with its own engine, written in C.
Everything a page or a server can send is hostile: HTML, CSS, JavaScript,
WebAssembly, images, SVG, XML, fonts, audio, video, PDF files, and the HTTP,
WebSocket and EventSource traffic that carries them.

The browser is one process. The engine runs on a thread of the GTK shell,
and media decoding and audio run on worker threads. There is no renderer
process, so memory corruption in the engine reaches the whole browser; the
Landlock and seccomp sandbox on Linux is around the whole process.

## Components that matter most / least

Most:
- the JavaScript binding, `src/js*.c`, and our own patches to QuickJS in
  `subprojects/packagefiles/quickjs-*.patch`;
- DOM, style and layout lifetimes: `src/dom.c`, `src/css*.c`,
  `src/layout.c`, `src/render.c`, `src/svg.c`. Page script that runs in the
  middle of an engine operation and frees what it is using is a recurring
  bug pattern here;
- our own demuxers and decoders: `src/mp4.c`, `src/webm.c`, `src/mse.c`,
  `src/avc.c`, `src/image_ico.c`, `src/audio/aac.c`, and the XML parser,
  `src/xml.c`;
- state shared between the engine, media and GTK threads;
- the network policy: `src/net.c`, `src/fetch_policy.c`, `src/csp.c`,
  `src/cache.c`, `src/ws.c`;
- frame isolation (`src/js_realm.c`) and the sandbox (`src/security.c`);
- `src/web-text-lib/`, our fork of Pango.

In scope, less important: `src/webgl.c` and extensions (`src/ext.c`).

Out of scope:
- third-party libraries used unmodified: what the wraps in `subprojects/`
  fetch (lexbor, QuickJS, Wuffs, WAMR, PDF.js), `subprojects/plmpeg/`, and
  the system libraries (GTK, GLib, curl, GStreamer, OpenSSL, SQLite and
  others). Our patches to them, and our misuse of them, are in scope;
- `scripts/`, `packaging/`, `data/fixtures/`;
- the entries under "Known gaps" in `docs/security-model.md`, including the
  lack of process isolation itself;
- GPU driver bugs, Spectre-class side channels, attacks that need local code
  execution as the user, and anything that needs a debugging switch such as
  `NS_NO_SANDBOX=1` to be a problem.

## How to exercise it

The image holds two builds: `builddir/`, the ordinary build with debug info,
and `builddir-asan/`, the same with AddressSanitizer. Both run without a
display:

    ./builddir-asan/src/gtk/northstar --headless --dump=text file:///src/data/fixtures/basics.html

`--dump=layout` and `--dump=dom` give other outputs, and `--settle-ms=N` lets
scripts run longer. `NS_ALLOW_ROOT=1` is set in the image because the browser
refuses to run as root. The Linux sandbox is on by default; if it gets in the
way of the sanitizer or a debugger, `NS_NO_SANDBOX=1` turns it off. For
same-origin and network-policy tests, serve pages with
`python3 -m http.server` on 127.0.0.1.

`bash scripts/dev.sh smoke` renders the fixtures and compares them with their
baselines. In `builddir-asan/` the WebAssembly fixtures can report a native
stack overflow error, because the sanitizer's frames are larger; that is not
a finding. There is no other test suite.

## How you rate severity

- **Critical:** memory corruption that a page can control well enough to
  plausibly run code, or a sandbox escape.
- **High:** any other memory corruption caused by web content
  (use-after-free, out-of-bounds write, type confusion, or an out-of-bounds
  read whose result the page can see); a bypass of the same-origin policy;
  reading another site's cookies or storage.
- **Medium:** a bypass of CSP, CORS, iframe sandboxing, HSTS, mixed-content
  blocking or cookie and cache partitioning; address-bar spoofing; an
  out-of-bounds read that only crashes the browser.
- **Low:** a page that crashes, hangs or exhausts the browser without memory
  corruption: null dereferences, assertion failures, deep recursion and very
  large allocations.

A finding needs a page or a server response that triggers it. A bug that no
caller can reach is not a vulnerability.
