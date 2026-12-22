# Northstar Web Browser

[![License: GPL-3.0-or-later](https://img.shields.io/badge/license-GPL--3.0--or--later-blue?style=flat-square)](LICENSE)
[![Latest release](https://img.shields.io/github/v/release/nordstjernen-web/northstar-web-browser?style=flat-square)](https://github.com/nordstjernen-web/northstar-web-browser/releases/latest)
[![Best viewed in Northstar Browser](docs/best-viewed-in-northstar-badge.svg)](https://nordstjernen.org)

Northstar is a minimalist web browser in C, started in 2026: one process,
one page per window, with its own HTML, CSS and layout engine and no Gecko,
WebKit or Blink code. Linux is the primary platform; macOS, Windows and the
BSDs are also supported.

![Northstar Web Browser showing the Wikipedia article on Linux](docs/screenshot.png)

**Current release:** **1.0.33** (December 2026) — see [Changelog.md](Changelog.md).

Northstar is the small research edition of
[Nordstjernen Sol](https://github.com/nordstjernen-web/nordstjernen-sol-browser),
the complete browser of the project, which has tabs in sandboxed renderer
processes and ready-made builds for Windows, macOS, Linux and Android.

## Download

| Platform | Download |
|----------|----------|
| Windows | [Microsoft Store](https://apps.microsoft.com/detail/9p39zb79jv0t) |
| Fedora 44, 45, Rawhide (x86_64, aarch64) | [`andreasrosdal/northstar-browser`](https://copr.fedorainfracloud.org/coprs/andreasrosdal/northstar-browser/) on Fedora COPR: `sudo dnf copr enable andreasrosdal/northstar-browser` — see [docs/Fedora.md](docs/Fedora.md) |
| Arch Linux | package recipe in `packaging/arch/` — see [docs/Arch.md](docs/Arch.md) |
| npm (Linux, macOS, BSD, Windows) | `sudo npm install -g northstar-browser` (no `sudo` on Windows), which builds from source — see [npm/README.md](npm/README.md) |
| Everything else | build from source, below |

## What it is

- **Independent.** Its own CSS, layout and rendering engine in about 239,000
  lines of C, small enough for one person to read and audit. HTML is parsed
  by lexbor and JavaScript runs on QuickJS.
- **Standards first.** Behaviour is measured against the specification text
  and web-platform-tests; the scores are in
  [docs/compliance.md](docs/compliance.md).
- **Secure.** A Landlock filesystem sandbox and a default-deny seccomp filter
  on Linux, a sandbox profile on macOS, mitigation policies on Windows, and
  no JIT. See [docs/security-model.md](docs/security-model.md).
- **Private.** No telemetry and no update pings. A build from source
  contacts no service on its own.
- **Minimal.** No tabs, no renderer processes, no WebGPU and no AI-style web
  APIs.

The full feature list and the other browser editions (Nordstjernen Sol,
Southstar) are in [docs/Overview.md](docs/Overview.md).

## Build

On Debian 13 or Ubuntu 26.04:

```sh
sudo apt install build-essential git pkg-config meson ninja-build \
    libgtk-4-dev libcurl4-openssl-dev libssl-dev \
    libharfbuzz-dev libfribidi-dev libcairo2-dev libfontconfig-dev \
    libfreetype-dev libpsl-dev libsqlite3-dev libseccomp-dev libsdl3-dev \
    libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev zlib1g-dev
git clone https://github.com/nordstjernen-web/northstar-web-browser.git
cd northstar-web-browser
meson setup builddir && meson compile -C builddir
./builddir/src/gtk/northstar
```

Other Linux distributions, older Debian and Ubuntu releases (which lack
SDL3), macOS, Windows and building with muon are in
[docs/building.md](docs/building.md); every library and its minimum version
is in [docs/Dependencies.md](docs/Dependencies.md).

Development happens on `main`. Each release has a maintenance branch,
`maint-<version>` (now
[`maint-1.0.33`](https://github.com/nordstjernen-web/northstar-web-browser/tree/maint-1.0.33)),
which starts at the release tag and takes only fixes.

## Documentation

- [docs/Overview.md](docs/Overview.md) — features, principles and the browser editions.
- [docs/README.md](docs/README.md) — index of all documentation.
- [docs/architecture.md](docs/architecture.md) — how the browser is put together.
- [docs/security-model.md](docs/security-model.md) — the threat model; report a vulnerability through [SECURITY.md](SECURITY.md).
- [docs/building.md](docs/building.md) — building, the command line, headless mode and configuration.
- [Changelog.md](Changelog.md) — what changed in each release.

## License

GNU General Public License, version 3 or later — see [LICENSE](LICENSE).
Bundled third-party components keep their own licenses
([THIRD-PARTY-LICENSES.md](THIRD-PARTY-LICENSES.md)).

Project home: <https://nordstjernen.org/northstar-browser/>

## Builds
[![linux](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/linux.yml/badge.svg?branch=main)](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/linux.yml)
[![linux-i386](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/linux-i386.yml/badge.svg?branch=main)](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/linux-i386.yml)
[![musl](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/musl.yml/badge.svg?branch=main)](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/musl.yml)
[![muon](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/muon.yml/badge.svg?branch=main)](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/muon.yml)
[![macos](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/macos.yml/badge.svg?branch=main)](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/macos.yml)
[![windows](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/windows.yml/badge.svg?branch=main)](https://github.com/nordstjernen-web/northstar-web-browser/actions/workflows/windows.yml)

![Best viewed in Northstar Web Browser](docs/best-viewed-in-northstar.gif)

----

Copyright 2026 Andreas Røsdal
