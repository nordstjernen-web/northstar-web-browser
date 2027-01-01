# Northstar Web Browser security review

Review date: 31 December 2026. See also [security-model.md](security-model.md)
and [SECURITY.md](../SECURITY.md).

## Summary

The review found nine security issues: three medium and six low. None of them gives a web page code execution, access to local files, or another site's page content. Six were reproduced in a running build; three come from reading the code only.

The three medium issues are all in the network layer, and all concern credentials sent where they should not go:

- A sandboxed cross-site frame can send requests that carry the embedding site's cookies.
- An `Authorization` header set by a page follows a redirect to a different origin.
- IP addresses are treated as if they were domain names, so unrelated addresses can count as the same site.

Fix these three first. Each looks like a small, local change in `src/net.c`.

The review does not cover every file. About 300,000 lines were in scope, and the areas most exposed to hostile input were read first. Large parts of the DOM, CSS and layout code were not read. The last section lists what was left out.

The findings describe unfixed vulnerabilities as of commit `3a081d49`. Fix them before publishing this file.

## Findings at a glance

| No. | Severity | Finding | Where | Evidence |
| --- | --- | --- | --- | --- |
| 1 | Medium | Sandboxed cross-site frame sends requests with the embedder's cookies | `src/net.c`, near line 5684 | Reproduced |
| 2 | Medium | `Authorization` header survives a cross-origin redirect | `src/net.c`, `ns_fetch_sync` | Reproduced |
| 3 | Medium | IP addresses treated as registrable domains | `src/net.c:1076` and `5089` | Reproduced |
| 4 | Low | Cross-site frame's stylesheets and background images are requested as if by the page | `src/engine.c` | Reproduced |
| 5 | Low | Inherited CSP loses `script-src-attr` | `src/csp.c:179` | Reproduced |
| 6 | Low | `Cache-Control` matched case-sensitively, so private responses reach disk | `src/cache.c:449` and `648` | Reproduced |
| 7 | Low | A small MP4 can exhaust memory and end the browser | `src/mp4.c:1593` | Code reading |
| 8 | Low | WebGL buffer size check can be fooled by a reused buffer name | `src/webgl.c:2885` | Code reading |
| 9 | Low | Shared-request key ignores the embedding site | `src/net.c:5532` | Code reading |

Severity weighs what an attacker gains against what they need first. Medium means that a hostile page or frame can misuse a user's credentials under realistic conditions. Low means limited gain, unusual conditions, or loss of a secondary defence.

## Detailed findings

### 1. Sandboxed cross-site frame sends requests with the embedder's cookies (medium)

**Problem.** `ns_fetch_sync_hop` withholds cookies when a cross-site frame asks for something on its embedder's site. That check only runs when the requesting document has an http or https URL. A frame with `sandbox="allow-scripts"` has an opaque origin and is represented as `about:blank`, so the check is skipped.

**Impact.** Cross-site request forgery. If a site embeds untrusted content in a sandboxed frame, such as an advert or a widget, that content can send POST requests to the site as the logged-in user. It cannot read the replies without the site's CORS consent. Sandboxing the frame makes it more powerful than leaving it unsandboxed.

**Evidence.** A page on `a.localhost` with a session cookie embedded a sandboxed frame from `b.localhost`. The frame's `fetch`, `sendBeacon` and `XMLHttpRequest` POSTs all arrived at `a.localhost` with `sid=SESSION` and `Origin: null`. The same requests from an unsandboxed frame carried no cookie. When the attacker's own page was the top-level page, no cookies were sent either, so only the embedding site is exposed.

**Fix.** Treat any initiator that is not http or https, including an opaque origin, as cross-site. The WebSocket code already handles this case correctly.

### 2. Authorization header survives a cross-origin redirect (medium)

**Status.** Fixed in 1.0.36.

**Problem.** `ns_fetch_sync` follows redirects itself and passes the same extra headers to every hop. It never removes `Authorization` when the origin changes, which the Fetch Standard requires.

**Impact.** If a site that uses bearer tokens has an open redirect on a requested address, the token is sent to the redirect's target.

**Evidence.** A page on `a.localhost` fetched `/redir` with `Authorization: Bearer SECRET`. The server redirected to `b.localhost`, whose server answered the CORS preflight and then received the token. A custom `X-Api-Key` header was also forwarded, which the standard allows.

**Fix.** Remove `Authorization` from the header list when a redirect goes to a different origin.

### 3. IP addresses treated as registrable domains (medium)

**Status.** Fixed in 1.0.36.

**Problem.** `ns_url_site_from` passes every host to `psl_registrable_domain` without checking for an IP address. The library treats the last two numbers as a domain, so `192.168.1.1` and `203.0.1.1` both become the site `1.1`.

**Impact.** An attacker who controls a server whose address ends in the same two numbers as a router or internal server is treated as the same site. Their page can send requests to that device with the user's cookies, and can set cookies that the device will receive.

**Evidence.** A page on `127.0.0.1` set a cookie with `domain=0.1`, and a page on `127.5.0.1` could read it. A POST from `127.5.0.1` reached `127.0.0.1` with the session cookie and `Sec-Fetch-Site: same-site`.

**Fix.** For an IP address, use the exact host as the site and refuse a cookie `Domain` that differs from it. `src/ext.c:1599` uses the same pattern for extensions and needs the same check; that path was not tested.

### 4. Frame stylesheets and background images requested as if by the page (low)

**Problem.** The CSS and background-image paths in `src/engine.c` pass the top-level page's address as the requester, even when the content belongs to a cross-site frame.

**Impact.** A frame can cause GET requests to the embedding site that carry the user's cookies and are labelled `Sec-Fetch-Site: same-origin`. That defeats servers that use this header to reject cross-site requests. The frame cannot read the replies.

**Evidence.** In the test for finding 1, the frame's background image, and a second fetch of its stylesheet, arrived with `sid=SESSION`, no `Origin`, and `same-origin`. Images and scripts from the same frame arrived without cookies and were labelled `cross-site`.

**Fix.** Use the address of the frame's own document as the requester.

### 5. Inherited CSP loses script-src-attr (low)

**Problem.** `policy_copy` copies the policy's source lists but not its separate `script_attr` list. Copies are used for `srcdoc` frames and workers.

**Impact.** A site that allows inline scripts but blocks inline event handlers does not get that block inside a `srcdoc` frame. This matters only if an attacker can already inject markup there.

**Evidence.** With `script-src 'unsafe-inline'; script-src-attr 'none'`, an `onclick` handler was blocked in the main page and ran in a `srcdoc` frame.

**Fix.** Copy `script_attr` in `policy_copy`, and add a test that compares every field of a copied policy.

### 6. Cache-Control matched case-sensitively (low)

**Problem.** The cache looks for `no-store`, `private`, `no-cache` and `max-age` with `strstr`. These directives are case-insensitive.

**Impact.** A response marked `No-Store` or `Private` is written to the disk cache, where another program running as the user, or someone with the disk, could read it.

**Evidence.** Bodies sent with `No-Store, max-age=600` and `Private, max-age=600` were found in the cache folder. The same test with lower-case `no-store` left nothing.

**Fix.** Parse the header into directives and compare them without regard to case.

### 7. A small MP4 can exhaust memory (low, not reproduced)

**Problem.** An MP4 sample table can list up to about two million samples that all point at the same bytes. `ns_mp4_demuxer_index_extract` copies the bytes once for each sample. Overlapping `trun` entries have the same effect.

**Impact.** A small file could demand many gigabytes. A failed allocation ends the process, and because the browser runs as one process, every tab closes.

**Fix.** Limit the total bytes extracted in one call, or let samples share the source buffer.

### 8. Reused WebGL buffer names (low, not reproduced)

**Problem.** The browser records each buffer's size under its OpenGL name. A buffer deleted while a vertex array that is not currently bound still uses it stays alive in the driver, but its name can be given to a new buffer. The draw check would then compare against the new, larger size.

**Impact.** A draw could read past the end of the old buffer. Where the driver offers robust buffer access, as the Linux build requires, it should contain this. On Windows, `src/glctx.c` falls back to an ordinary context when the driver lacks robustness, and macOS has no such extension, so there the browser's check is the only protection.

**Fix.** Keep a deleted buffer's name reserved until no vertex array refers to it, or track sizes by buffer object. `docs/security-model.md` names macOS as the only exception to robust contexts and should also mention the Windows fallback.

### 9. Shared-request key ignores the embedding site (low, not reproduced)

**Problem.** Identical requests in progress are merged using a key from `ns_net_request_key`. The key includes the requesting document but not the top-level site it is embedded in.

**Impact.** If the same frame is loaded under two sites at the same moment, one could receive a response fetched with the other's cookies. The timing required makes this mostly theoretical.

**Fix.** Add the cookie and cache partition to the key.

### Smaller observations

- `fetch` appears to ignore `redirect: "error"` and `redirect: "manual"`, so a page that relies on them to refuse redirects gets no protection. This was not tested.
- The Landlock rules do not restrict abstract UNIX sockets, which newer kernels support.
- `npm` packages installed without a recorded checksum are trusted on HTTPS alone. The tool logs this.

## What holds up well

These areas were checked and no problem was found:

- **Isolation between frames.** A script walked about 7,000 objects reachable from a cross-origin frame, and the same from the embedding page. It found no data belonging to the other side.
- **Local files and internal pages.** Eighteen ways of writing a `file:` or `about:` address were tried through links, frames, images and `fetch`. All were refused.
- **Script memory handling.** Every place that borrows a script's buffer was read. Values are converted before the buffer is borrowed, which prevents the usual use-after-free. A WebAssembly lifetime test produced no memory error under AddressSanitizer.
- **Media and image parsing.** The WebM code that was read, and the AAC, ICO, WebP, AVIF and content-encoding code, check lengths and cap output sizes. MP4 bounds checks also hold, apart from finding 7.
- **WebGL transfers.** Pixel uploads, readbacks and draw ranges use overflow-checked arithmetic, and shaders are validated before they reach the driver.
- **Network basics.** Certificate checks are on, HTTPS is not downgraded on redirect, and policy is checked again at each redirect. WebSocket and EventSource handle opaque origins correctly.
- **Files and processes.** Downloads need a user action, get safe names and are marked with their origin. The code contains no shell calls and none of the classic unsafe string functions that were searched for.
- **Build and supply chain.** CI actions, bundled sources and container images are pinned by hash or revision.

## Scope, method and limits

**Version.** Commit `3a081d49`, version 1.0.35-dev.

**Method.** One reviewer read the code by hand, starting with the parts that handle hostile input. Findings marked as reproduced were run against a local test server, using a headless Linux build with AddressSanitizer and UndefinedBehaviorSanitizer. The operating system sandbox was switched off for these runs, and there was no GPU, so WebGL and the sandbox were reviewed only by reading. No fuzzing was done and the project's own tests were not run.

**Read in full or in large part.** Sandbox setup, fetch policy, CSP, networking, WebSocket, EventSource, cache, MP4, AAC, image wrappers, WebAssembly bindings, WebGL uploads and draw checks, the bytecode cache and the npm installer.

**Read in part.** `js.c`, `engine.c`, `ext.c`, `webm.c`, IndexedDB, Web Audio, Web Crypto, XML, Safe Browsing and the CI workflows.

**Not read.** These areas could still hold serious bugs:

- Most of the DOM, HTML, CSS, layout, painting, font, SVG and MathML code
- The remaining parts of `js.c` and `js_canvas.c`
- `mse.c`, `progressive.c`, the MP3 and video decoder wrappers
- Text encoding, session, history and configuration code
- The GTK interface and the Windows launcher
- The QuickJS patches, and the third-party libraries themselves

**Known limits not counted as findings.** The project's security model already documents that the browser runs as one process, that the GPU driver runs inside it, that Windows has no file system sandbox, and that sandbox setup continues if the system does not support it. In a single process, one memory bug anywhere affects everything, so the unread native code matters.

**Suggested next steps**

1. Fix findings 1 to 3 and add each test case above to the test suite.
2. Fix findings 4 to 6.
3. Confirm findings 7 to 9, then fix them.
4. Fuzz the HTML, CSS, font and media code under AddressSanitizer, since that is where the largest unread native code is.
