# QuickJS

Northstar Web Browser runs its JavaScript on [QuickJS](https://github.com/bellard/quickjs),
Fabrice Bellard's engine. It is the only engine the browser builds on;
there is no option to pick another. Up to 1.0.27 the default was
quickjs-ng, with QuickJS as a build option (`-Djs_engine=quickjs`); 1.0.28
removed quickjs-ng and the option.
[js-engine-comparison.md](js-engine-comparison.md) is the measured
comparison of the two from that time.

| | |
|---|---|
| Source | [bellard/quickjs](https://github.com/bellard/quickjs) |
| Wrap | `subprojects/quickjs.wrap`, always the subproject; a system QuickJS is never used |
| Version | master `1febd3c` (after the 2026-06-04 release) |
| `about:northstar` | `JavaScript (QuickJS) 2026-06-04` |

## How the engine is built

`subprojects/quickjs.wrap` pins the upstream repository by commit.
Upstream ships only a Makefile, so the wrap's `patch_directory` lays
`subprojects/packagefiles/quickjs/meson.build` over the checkout. It
compiles the library objects the Makefile builds (`quickjs.c`, `dtoa.c`,
`libregexp.c`, `libunicode.c`, `cutils.c`) with the same defines
(`_GNU_SOURCE`, `CONFIG_VERSION`, `-fwrapv`, and `__USE_MINGW_ANSI_STDIO`
on Windows) into a static library. Nothing is installed, and no `qjs` or
`qjsc` is built.

Nine source patches ride on top, named by `diff_files`:

- `quickjs-external-buffer-transfer.patch`:
  `ArrayBuffer.prototype.transfer()` refuses a buffer created without a
  free function, which in the browser is only a `WebAssembly.Memory`
  buffer. Unpatched, a same-length transfer moves the linear memory's
  address into a new buffer that nothing detaches when the memory grows or
  its instance is freed, and any other length calls the missing free
  function.
- `quickjs-cross-realm-compile-check.patch`: adds
  `JS_SetCrossRealmCompileCheck` and `JS_GetCallerRealmOrNull`, which the
  browser uses to refuse `eval` and `Function` reached through another
  realm's constructor.
- `quickjs-caller-realm-outside.patch`: adds `JS_GetCallerRealmOutside`,
  the realm of the nearest caller outside a given one.
- `quickjs-pending-job-context.patch`: adds `JS_GetPendingJobContext`, the
  realm of the next queued job.
- `quickjs-repoint-arraybuffer.patch`: adds `JS_RepointArrayBuffer`, which
  points an embedder-managed `ArrayBuffer` at another block and keeps its
  typed arrays and DataViews valid. `WebAssembly.Memory` uses it when a
  module imports a memory created in JavaScript, so views made before
  instantiation stay valid.
- `quickjs-reset-global-lexicals.patch`: adds `JS_ResetGlobalLexicals`,
  which drops a realm's global `let`, `const` and `class` bindings. It
  releases what the realm of a navigated or removed frame document held.
- `quickjs-regexp-legacy-statics.patch`: the legacy `RegExp` statics every
  browser engine has: `RegExp.$1`…`$9`, `lastMatch`, `lastParen`,
  `leftContext`, `rightContext` and `input`, with their `$&`, `$+`,
  `` $` ``, `$'` and `$_` aliases, recorded per realm on each successful
  match.
- `quickjs-function-caller.patch`: `Function.prototype.caller` returns the
  sloppy function that called the receiver, or `null`, as in V8, instead of
  throwing. Strict, built-in and non-plain functions are hidden, and so
  are functions of another realm and source-stripped engine code.
- `quickjs-serialize-map-set-regexp.patch`: `JS_WriteObject` and
  `JS_ReadObject` carry `Map`, `Set` and `RegExp` values. Messages to a
  worker and IndexedDB records go through them; PDF.js posts a `Map` to
  its worker. A `RegExp` travels as source and flags and is compiled
  again by the reader, so no regexp bytecode is taken from the input.
- `quickjs-weak-lookup-key.patch`: a `WeakMap` or `WeakSet` lookup tests
  whether the stored key is still alive, not the key being looked up.
  Upstream master tests the looked-up key, so `weakMap.get(null)` or
  `weakSet.has(1)` read through a value that is not a pointer; YouTube
  does this and crashed or hung.
- `quickjs-date-parse-unicode-space.patch`: `Date.parse` reads every
  white space character as a space, as V8 does. `toLocaleString` puts
  U+202F and U+00A0 in dates; upstream turned them into `x`, so such a
  string did not parse.
- `quickjs-regexp-backpatch-oom.patch`: the regexp compiler checks its
  bytecode buffer for an allocation failure before it patches a jump
  offset into it. The buffer stops growing when memory runs out, and the
  patch then wrote outside it.

The browser does not link without them, which is why a system QuickJS is
never taken.

To move to a newer upstream commit, point `revision` in the wrap at it,
run `meson subprojects update --reset quickjs`, regenerate any patch that
no longer applies, and rerun the checks below.

## The adapter: `src/quickjs_compat.h`

Engine code includes `"quickjs_compat.h"`, never `<quickjs.h>`. The
adapter keeps the call sites in `src/js.c` and its satellites to one
spelling of each engine call, and adds what the public QuickJS API lacks:

- **Class tests without a context.** `JS_IsArray`, `JS_IsError` and
  `JS_IsDataView` compare class IDs the adapter learns once, from objects
  made in the first context; `JS_NewContext` is wrapped to do that.
  `JS_IsBigInt` reads the value tag.
- **External ArrayBuffers.** `JS_NewArrayBuffer` takes a realloc-style
  callback and a maximum length (which must be 0: an externally managed
  buffer cannot be resizable).
- **Argument padding.** The typed-array constructor reads three arguments
  whatever `argc` says, so `JS_NewTypedArray` pads short argument lists
  with `undefined`.
- **Rebuilt from public calls.** `JS_GetUint8Array`,
  `JS_ThrowDOMException`, `JS_IsStrictEqual`, `JS_GetPropertyInt64`,
  `JS_GetVersion`, and a `JS_WriteObject2` that returns the
  SharedArrayBuffer table as one struct. `JS_EvalThis2` pads the source
  with newlines, because `JS_EvalThis` takes no starting line, so errors
  still name the right line of the HTML document; a script that opens
  with a `#!` line is evaluated unpadded.
- **Browser behaviour.** The wrapped `JS_NewContext` also gives
  `Error.prototype.stack` a V8-style getter and a setter that stores any
  value as an own data property, and prints native functions as
  `function f() { [native code] }`.

The bytecode cache lives in `~/.cache/northstar/jsbc/quickjs-<version>/`,
so bytecode from another engine version is never read.

## What QuickJS lacks

- **Language built-ins.** `Error.captureStackTrace`,
  `Error.prepareStackTrace`, `Error.stackTraceLimit`, `Array.fromAsync`,
  `using` declarations with `DisposableStack`, `AsyncDisposableStack` and
  `SuppressedError`, the `Iterator.zip`/`zipKeyed` statics and `chunks`,
  `windows`, `join` and `includes` iterator methods, and the
  immutable-`ArrayBuffer` methods. Northstar Web Browser's own code and polyfills
  use none of them.
- **Stored data from 1.0.27 and earlier.** quickjs-ng serialized values
  differently, so an IndexedDB database written by a quickjs-ng build
  reads back as empty values.

## Checking a change

Build with no warnings, GCC and Clang, and run the smoke tests:

```sh
meson setup builddir && meson compile -C builddir
./scripts/dev.sh smoke
```

A change that needs an engine function QuickJS lacks goes into
`src/quickjs_compat.c`, not an `#ifdef` at the call site.
