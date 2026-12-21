# Third-party software notices

Northstar Web Browser links to (and in some cases statically includes) the
following open-source libraries. Their copyright notices and license
texts are reproduced below. For libraries shipped dynamically in the
release bundles, you are entitled by the LGPL terms to replace them
with modified versions; the binary will continue to function with any
ABI-compatible replacement.

The Northstar Web Browser source code itself is licensed under the GNU General
Public License, version 3 or later; see `LICENSE`.

---

## Statically linked

### lexbor — Apache License 2.0

> HTML / CSS / WHATWG URL parser.
> <https://github.com/lexbor/lexbor>
>
> Copyright (c) 2018-2025 Alexander Borisov

Licensed under the Apache License, Version 2.0 (the "License"); you may
not use this software except in compliance with the License. You may
obtain a copy of the License at:

  <http://www.apache.org/licenses/LICENSE-2.0>

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
implied. See the License for the specific language governing permissions
and limitations under the License.

lexbor's number conversion (`source/lexbor/core/dtoa.c`, `strtod.c` and
`diyfp.c`, with their headers) comes from njs and is under the BSD
2-Clause License:

> Copyright (C) 2015-2019 NGINX, Inc.
> Copyright (C) 2019-2025 F5, Inc.
> Copyright (C) 2015-2021 Igor Sysoev
> Copyright (C) 2017-2025 Dmitry Volyntsev
> Copyright (C) 2019-2022 Alexander Borisov
> Copyright (C) 2022-2025 Vadim Zhestikov
> All rights reserved.
>
> Redistribution and use in source and binary forms, with or without
> modification, are permitted provided that the following conditions
> are met:
> 1. Redistributions of source code must retain the above copyright
>    notice, this list of conditions and the following disclaimer.
> 2. Redistributions in binary form must reproduce the above copyright
>    notice, this list of conditions and the following disclaimer in the
>    documentation and/or other materials provided with the distribution.
>
> THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
> ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
> IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
> ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
> FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
> DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
> OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
> HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
> LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
> OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
> SUCH DAMAGE.

### web-text-lib — GNU LGPL 2.1 or later

> Text itemization, shaping and line breaking. Nordstjernen's fork of
> Pango, carrying a process-wide glyph-string cache and a per-context
> metrics cache, trimmed to what the browser calls, with every symbol
> renamed to `ns_pango_*` / `NsPango*` so it can coexist with the system
> Pango that GTK loads into the same process. Vendored in
> `src/web-text-lib/` (shared with Nordstjernen Sol) and linked
> statically.
> <https://github.com/nordstjernen-web/nordstjernen-sol-browser/tree/main/src/web-text-lib>,
> <https://gitlab.gnome.org/GNOME/pango>
>
> Copyright the GNU Project, the Pango contributors, and the
> Nordstjernen contributors. See `src/web-text-lib/COPYING`.

Licensed under the GNU Lesser General Public License version 2.1, or (at
your option) any later version. The full license text is available at:

  <https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html>

Because web-text-lib is linked statically rather than dynamically, LGPL
section 6 is satisfied through source availability: the library's
complete source ships in `src/web-text-lib/` alongside Nordstjernen Web
Browser's own GPL-3.0-or-later source, so a recipient can modify the
library and rebuild the binary against it.

### Wuffs — Apache License 2.0

> Memory-safe PNG / APNG / GIF / BMP / JPEG / WebP decoders, transpiled
> from the Wuffs language to C. The single-file release `release/c/wuffs-v0.4.c`
> of the tag pinned in `subprojects/wuffs.wrap`, fetched at setup, with one
> patch: `subprojects/packagefiles/wuffs-jpeg-16bit-dqt.patch` decodes JPEGs
> whose quantization tables use 16-bit precision.
> <https://github.com/google/wuffs-mirror-release-c>
>
> Copyright (c) 2017 The Wuffs Authors.

Licensed under the Apache License, Version 2.0. See the lexbor section
above for the license text (same license).

### QuickJS — MIT License

> JavaScript engine.
> <https://github.com/bellard/quickjs>
>
> Copyright (c) 2017-2021 Fabrice Bellard
> Copyright (c) 2017-2021 Charlie Gordon

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be included
in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

### WebAssembly Micro Runtime (WAMR) — Apache License 2.0 with LLVM exceptions

> WebAssembly runtime. The release pinned in `subprojects/wamr.wrap`,
> fetched at setup, with the local changes in
> `subprojects/packagefiles/wamr-northstar.patch`.
> <https://github.com/bytecodealliance/wasm-micro-runtime>
>
> Copyright (c) The WebAssembly Micro Runtime contributors.

Licensed under the Apache License, Version 2.0, with LLVM exceptions.
See the lexbor section above for the base Apache 2.0 text; the full
license including the LLVM exceptions is the `LICENSE` file of the
fetched release.

### PDF.js — Apache License 2.0 (optional, `-Dpdfjs`)

> PDF viewer library. Not in the source tree: the pinned `pdfjs-dist`
> release is fetched by `subprojects/pdfjs-dist.wrap` at build time and
> its `pdf.min.mjs`, `pdf.worker.min.mjs`, WebAssembly image decoders and
> the Foxit standard fonts are embedded in the binary.
> <https://github.com/mozilla/pdf.js>
>
> Copyright Mozilla Foundation.

Licensed under the Apache License, Version 2.0. See the lexbor section
above for the text. The embedded WebAssembly decoders carry their own
licences, shipped in the package's `wasm/` directory: OpenJPEG
(BSD 2-Clause), the JBIG2 decoder from PDFium (BSD 3-Clause) and qcms
(MIT). The embedded standard fonts are the Foxit fonts from PDFium
(`standard_fonts/Foxit*.pfb`, Copyright 2014 PDFium Authors, BSD
3-Clause, text in the package's `standard_fonts/LICENSE_FOXIT`). The
package's Liberation Sans fonts, under GPL-2.0 with a font exception,
are not embedded.

### pl_mpeg — MIT License

> MPEG-1 Part 2 video decoder for `<video>` and MPEG-1 Audio Layer II
> (MP2) decoder for in-process audio playback.
> Vendored as the `plmpeg` meson subproject
> (`subprojects/plmpeg/pl_mpeg.h`), with a local change.
> <https://github.com/phoboslab/pl_mpeg>
>
> Copyright (c) 2019 Dominic Szablewski

Licensed under the MIT License. See the QuickJS section above for the
full text (same license).

### libcurl — curl license (MIT-like)

> HTTP/TLS client.
> <https://curl.se>
>
> Copyright (c) 1996-2026 Daniel Stenberg, and many contributors.

Permission to use, copy, modify, and distribute this software for any
purpose with or without fee is hereby granted, provided that the above
copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES
OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE
FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY
DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER
IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.

### OpenSSL (libcrypto) — Apache License 2.0

> Web Cryptography (`crypto.subtle`) primitives and the TLS backend used
> transitively by libcurl.
> <https://www.openssl.org>
>
> Copyright (c) 1998-2026 The OpenSSL Project Authors. All Rights Reserved.

Licensed under the Apache License, Version 2.0. See the lexbor section
above for the license text (same license).

### libpsl — MIT License

> Public Suffix List handling for cookie / origin policy.
> <https://github.com/rockdaboot/libpsl>
>
> Copyright (c) 2014-2024 Tim Rühsen

Licensed under the MIT License. See the QuickJS section above for the
full text (same license).

### SQLite — public domain

> Embedded SQL database used for history, bookmarks, and caches.
> <https://www.sqlite.org>

SQLite is in the public domain. The authors disclaim copyright to the
source code; it may be used for any purpose, commercial or
non-commercial, without restriction.

### zlib — zlib License

> DEFLATE compression behind `CompressionStream` and `DecompressionStream`,
> and a dependency of libcurl, Cairo, FreeType and GLib.
> <https://zlib.net>
>
> Copyright (c) 1995-2024 Jean-loup Gailly and Mark Adler

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any damages
arising from the use of this software. Permission is granted to anyone to
use this software for any purpose, including commercial applications, and
to alter it and redistribute it freely, subject to the restrictions in
the zlib license: the origin of this software must not be misrepresented;
altered source versions must be plainly marked as such; and this notice
may not be removed from any source distribution.

### libseccomp — GNU LGPL 2.1 (Linux only)

> Syscall-filter sandbox for the browser and headless/tooling processes.
> Linked only on Linux.
> <https://github.com/seccomp/libseccomp>
>
> Copyright (c) Paul Moore and the libseccomp contributors.

Licensed under the GNU Lesser General Public License version 2.1. See the
LGPL section below for terms and obligations.

### GTK 4, GLib, Pango, gdk-pixbuf — GNU LGPL 2.1 or later

> UI toolkit and core utilities.
> <https://www.gtk.org>, <https://gitlab.gnome.org/GNOME/glib>,
> <https://gitlab.gnome.org/GNOME/pango>,
> <https://gitlab.gnome.org/GNOME/gdk-pixbuf>
>
> Copyright the GNU Project and contributors.

These libraries are licensed under the GNU Lesser General Public
License version 2.1, or (at your option) any later version. The full
license text is available at:

  <https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html>

Per LGPL section 6, since Northstar Web Browser links to these libraries
dynamically, you are entitled to modify them and re-link Northstar Web Browser
against the modified copies. On the Windows bundle the libraries are
shipped alongside the executable as ordinary DLLs that you can replace;
on Linux distributions they are loaded from the system package manager.

### SDL3 — zlib License

> Cross-platform audio output (WASAPI / CoreAudio / PipeWire / PulseAudio /
> ALSA) for in-process audio playback.
> <https://www.libsdl.org>
>
> Copyright (c) 1997-2026 Sam Lantinga and the SDL contributors.

Licensed under the zlib License. See the zlib section above for the
full text (same license). Linked into the browser when SDL3 is present
at build time (meson `audio` feature); the Windows bundle ships
`SDL3.dll`.

### Cairo — LGPL-2.1 or MPL-1.1

> 2D drawing.
> <https://www.cairographics.org>
>
> Copyright Carl Worth, Behdad Esfahbod, and the Cairo contributors.

Dual-licensed under the GNU Lesser General Public License 2.1 or the
Mozilla Public License 1.1. See:

- <https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html>
- <https://www.mozilla.org/MPL/1.1/>

### libavif — BSD 2-Clause

> AVIF image decoding (AV1 still images). Optional and auto-detected
> (meson `avif` feature); `-Davif=disabled` drops it.
> <https://github.com/AOMediaCodec/libavif>
>
> Copyright the AOMedia / libavif authors.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the BSD 2-Clause conditions
are met. See:

  <https://github.com/AOMediaCodec/libavif/blob/main/LICENSE>

### Optional dynamic dependencies

These are linked only when present on the build host, or reached
transitively through a library Northstar Web Browser does link. When a build bundles
them, their notices apply:

- **libepoxy** — MIT License, © 2013-2014 Intel Corporation. OpenGL
  function-pointer management, used by GTK's GL renderer and, when WebGL
  is built (meson `webgl` feature), linked directly for `src/webgl.c`.
- **glslang** — BSD 3-Clause, BSD 2-Clause, MIT and Apache 2.0 (with
  GPL-compatible terms for the bundled preprocessor), © The Khronos Group
  and contributors. The GLSL front end that validates every WebGL shader
  (`src/glsl_validate.c`); linked only when WebGL is built.
- **Fontconfig** — MIT-style license, © Keith Packard and contributors.
- **FreeType** — FreeType License (BSD-style with credit clause) or GNU
  GPL 2.0, at your option, © The FreeType Project.
- **HarfBuzz** — MIT ("Old MIT") License, © the HarfBuzz contributors.
  Text shaping, called by web-text-lib.
- **GNU FriBidi** — GNU LGPL 2.1 or later, © the FriBidi contributors.
  Bidirectional text, called by web-text-lib.
- **libthai** — GNU LGPL 2.1 or later, © the libthai contributors.
  Optional Thai word breaking in web-text-lib, linked when present.
- **Enchant** — GNU LGPL 2.1 or later, © the AbiSource / Enchant
  contributors. Optional on-screen spell-checking.
- **opusfile / libopus / vorbisfile / libvorbis / libogg** — BSD 3-Clause,
  © the Xiph.Org Foundation. Optional Ogg Opus / Vorbis decode in the
  in-process audio mixer.
- **OpenH264** — BSD 2-Clause, © Cisco Systems and the OpenH264
  contributors. Optional H.264 video decode (meson `h264` feature). The
  H.264 patent license Cisco pays for covers only the binaries Cisco
  builds and distributes, not builds from source.

---

## NOTICE files

Apache 2.0 section 4(d) requires propagating any `NOTICE` files
shipped with the upstream sources. As of this release:

- lexbor ships no `NOTICE` file.
- Wuffs ships no `NOTICE` file.
- WAMR ships no `NOTICE` file separate from its `LICENSE`, which is
  part of the fetched release.

If a future upstream release adds one, it will be included verbatim
in this section.

## Modifications to upstream sources

Where Northstar Web Browser changes a third-party source, the change is carried as a
patch rather than as an edited copy, so what was modified stays legible
and separable:

- `subprojects/packagefiles/quickjs-external-buffer-transfer.patch` —
  `ArrayBuffer.prototype.transfer()` refuses a buffer the embedder
  manages, which in the browser is a `WebAssembly.Memory` buffer.
- `subprojects/packagefiles/quickjs-cross-realm-compile-check.patch` —
  adds `JS_SetCrossRealmCompileCheck` and `JS_GetCallerRealmOrNull`, so
  the browser can refuse `eval` and `Function` reached through another
  realm's constructor.
- `subprojects/packagefiles/quickjs-caller-realm-outside.patch` — adds
  `JS_GetCallerRealmOutside`, the realm of the nearest caller outside a
  given one.
- `subprojects/packagefiles/quickjs-pending-job-context.patch` — adds
  `JS_GetPendingJobContext`, the realm of the next queued job.
- `subprojects/packagefiles/quickjs-repoint-arraybuffer.patch` — adds
  `JS_RepointArrayBuffer`, which points an embedder-managed `ArrayBuffer`
  at another block and keeps its typed arrays valid; `WebAssembly.Memory`
  uses it when a module adopts a memory created in JavaScript.
- `subprojects/packagefiles/quickjs-reset-global-lexicals.patch` — adds
  `JS_ResetGlobalLexicals`, which drops a realm's global `let`, `const`
  and `class` bindings; used to release the realm of a frame document
  that is gone.
- `subprojects/packagefiles/quickjs-regexp-legacy-statics.patch` — adds
  the legacy `RegExp` statics every browser engine has (`RegExp.$1` to
  `$9`, `lastMatch`, `lastParen`, `leftContext`, `rightContext`,
  `input`), recorded per realm on each successful match.
- `subprojects/packagefiles/quickjs-function-caller.patch` — makes
  `Function.prototype.caller` return the calling sloppy function of the
  same realm, or `null`, instead of throwing.
- `subprojects/packagefiles/quickjs-serialize-map-set-regexp.patch` —
  `JS_WriteObject` and `JS_ReadObject` carry `Map`, `Set` and `RegExp`
  values.
- `subprojects/packagefiles/quickjs-date-parse-unicode-space.patch` —
  `Date.parse` reads every white space character as a space.
- `subprojects/packagefiles/quickjs-regexp-backpatch-oom.patch` — the
  regexp compiler checks for an allocation failure before patching a
  jump offset into its bytecode buffer.

Meson applies them to the fetched sources at `meson setup`; the wrap
files name them under `diff_files`. QuickJS ships no meson
build, so `subprojects/packagefiles/quickjs/meson.build` is also laid over
its checkout (`patch_directory` in `subprojects/quickjs.wrap`). lexbor is unpatched, so a system lexbor, which
the build prefers when it finds one, is equivalent. pl_mpeg carries its local change in
the vendored copy directly, as does web-text-lib, whose changes from
upstream Pango are described in `src/web-text-lib/README.md`. Northstar Web Browser's own source is
GPL-3.0-or-later.
