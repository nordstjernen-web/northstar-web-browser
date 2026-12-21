# Northstar on Fedora — COPR packaging

The Fedora package recipe is `packaging/fedora/northstar.spec`. The package
is named `northstar`, like the command it installs, and is built in
[COPR](https://copr.fedorainfracloud.org), Fedora's build service for
community repositories. For plain build-from-source instructions see
[building.md](building.md). The openSUSE package has its own spec at the
repository root.

## Install it

```sh
sudo dnf copr enable andreasrosdal/northstar-browser
sudo dnf install northstar
```

Updates then arrive through `dnf`. To remove it again:

```sh
sudo dnf remove northstar
sudo dnf copr remove andreasrosdal/northstar-browser
```

The package is built for `x86_64`, `aarch64` and `ppc64le`. WAMR has call
stubs for the first two only, so `ppc64le` is built without WebAssembly.
Only `x86_64` has been run; the others are known to compile, and so is
`i686`, in a COPR test build of 1.0.32. `s390x` is
excluded in the spec: the engine has never been built or run on a
big-endian machine.

## What the package builds

Fedora's `%meson` passes `--auto-features=enabled`, so every `auto` feature
in `meson.options` is required and its dependency is in `BuildRequires`:
AV1 (dav1d), VP9 (libvpx), H.264 (OpenH264), GStreamer, AVIF, WebGL
(libepoxy and glslang), WebAssembly (on `x86_64` and `aarch64`) and audio. Media Foundation, the
Windows video backend, is switched off for the same reason, and one
feature is left out:

    -Dpdfjs=disabled    # PDF.js is published as minified script with
                        # prebuilt WebAssembly modules

A PDF then shows a notice with a link to the file.

Video is decoded through GStreamer by default, so MP4 playback needs a
GStreamer H.264 decoder at runtime: `gstreamer1-plugins-bad-free` for
VA-API, which the package recommends, or a software decoder such as
`gstreamer1-plugin-openh264`.

## Licensing

Northstar is GPL-3.0-or-later. The `License` tag adds the licenses of the
statically linked components, each also declared as a `bundled()` provide:

| Component | License |
|-----------|---------|
| QuickJS | MIT |
| lexbor | Apache-2.0, with BSD-2-Clause number conversion |
| web-text-lib, the Pango fork (`src/web-text-lib/`) | LGPL-2.0-or-later, with LGPL-2.1-or-later, Apache-2.0 and ICU parts |
| Wuffs | Apache-2.0 OR MIT |
| WebAssembly Micro Runtime | Apache-2.0 WITH LLVM-exception |
| pl_mpeg | MIT |

The texts are installed with `%license`: the browser's own `LICENSE` and
`THIRD-PARTY-LICENSES.md`, and each bundled component's licence file under
a name that carries the component, such as `LICENSE.quickjs`.

MP3 audio is decoded by GStreamer (`mpg123audiodec` from
`gstreamer1-plugins-good`, which the package recommends, or `avdec_mp3`);
the tree carries no MP3 decoder.

Fedora packages neither QuickJS nor lexbor. Its `quickjs-ng` is a fork
with a different API, and Northstar builds Fabrice Bellard's QuickJS with eleven
patches its security checks depend on, so both stay bundled.

## Sources and the offline build

COPR builders have no network access, so the source RPM carries what
meson's wraps would download:

- `Source0` — the GitHub archive of a release tag, or of a commit when
  the package is ahead of the last tag (the `commit` macro).
- `Source1`, `Source2` — Wuffs and WAMR, as cleaned archives made by
  `packaging/fedora/clean-sources.sh`. The script fetches the releases
  named in `subprojects/wuffs.wrap` and `subprojects/wamr.wrap`, checks
  them against the wraps' SHA-256, and repacks them without what a Fedora
  source package cannot carry: Wuffs' `test/` (17 MB of sample files with
  no licence statement) and, for WAMR, everything but the interpreter, its
  platform layer and the licence files (the rest holds about 280 prebuilt
  `.wasm` modules, an unlicensed benchmark and CC0-1.0 code). Two runs
  give the same bytes.
- `Source3`, `Source4` — QuickJS and lexbor at the commits pinned in
  `subprojects/quickjs.wrap` and `subprojects/lexbor.wrap`.

`%prep` does for all four what meson's wraps would: it unpacks each into
`subprojects/`, copies the build file from `subprojects/packagefiles/`
and applies the patches the wrap lists.

When a wrap moves to a new release or commit, change the matching
`wuffs_dir` / `wamr_dir` or `quickjs_commit` / `lexbor_commit` macro and
the `bundled()` version, and run the cleaning script again.

## Publish a release

On a Fedora machine or in a Fedora container, with `copr-cli`,
`rpmdevtools` and `rpm-build` installed:

1. Set `Version` in `packaging/fedora/northstar.spec` to the release tag
   and add a `%changelog` entry.
2. Download the sources and build the source RPM:

   ```sh
   rpmdev-setuptree
   sh packaging/fedora/clean-sources.sh ~/rpmbuild/SOURCES
   spectool -g -R packaging/fedora/northstar.spec
   rpmbuild -bs packaging/fedora/northstar.spec
   ```

3. Optionally build the binary RPM locally first:

   ```sh
   sudo dnf builddep packaging/fedora/northstar.spec
   rpmbuild -bb packaging/fedora/northstar.spec
   ```

4. Submit it; COPR builds every enabled chroot:

   ```sh
   copr-cli build northstar-browser ~/rpmbuild/SRPMS/northstar-<version>-*.src.rpm
   ```

`copr-cli` reads its API token from `~/.config/copr`; copy it from
<https://copr.fedorainfracloud.org/api/> while signed in.
