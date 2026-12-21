Name:           northstar
Version:        1.0.32
Release:        4%{?dist}
Summary:        Small GTK web browser written in C

# The browser is GPL-3.0-or-later. The other terms are the statically linked
# components listed as bundled() below:
#   quickjs, pl_mpeg                MIT
#   lexbor                          Apache-2.0, with BSD-2-Clause number
#                                   conversion (core/dtoa.c, strtod.c, diyfp.c)
#   web-text-lib (Pango fork)       LGPL-2.0-or-later, with LGPL-2.1-or-later,
#                                   Apache-2.0 and ICU parts
#   wuffs                           Apache-2.0 OR MIT
#   wasm-micro-runtime              Apache-2.0 WITH LLVM-exception
#   Unicode tables                  Unicode-3.0
# CC0-1.0 is the AppStream metainfo file, which is content, not code.
License:        GPL-3.0-or-later AND LGPL-2.0-or-later AND LGPL-2.1-or-later AND MIT AND Apache-2.0 AND (Apache-2.0 OR MIT) AND Apache-2.0 WITH LLVM-exception AND ICU AND BSD-2-Clause AND Unicode-3.0 AND CC0-1.0
URL:            https://nordstjernen.org
Source0:        https://github.com/nordstjernen-web/northstar-web-browser/archive/refs/tags/%{version}.tar.gz#/%{name}-%{version}.tar.gz
# The sources that subprojects/*.wrap would download, unpacked into
# subprojects/ in prep. QuickJS and lexbor are pinned commits. Wuffs and WAMR
# are the upstream releases the wraps name, repacked by
# packaging/fedora/clean-sources.sh without test data that has no licence,
# prebuilt WebAssembly modules and code the browser does not compile:
#   sh packaging/fedora/clean-sources.sh .
%global wuffs_dir wuffs-0.4.0-alpha.13
%global wamr_dir  wasm-micro-runtime-WAMR-2.4.6
%global quickjs_commit 6daaa0f12ac4614ffe81376f6f86cc962d4693e7
%global lexbor_commit  ebcc90bd1826e14149fb5a024d27f1c5a57b55e4
Source1:        %{wuffs_dir}-clean.tar.gz
Source2:        %{wamr_dir}-clean.tar.gz
Source3:        https://github.com/bellard/quickjs/archive/%{quickjs_commit}.tar.gz#/quickjs-%{quickjs_commit}.tar.gz
Source4:        https://github.com/lexbor/lexbor/archive/%{lexbor_commit}.tar.gz#/lexbor-%{lexbor_commit}.tar.gz

# Big-endian is untested: the engine has never been built or run on s390x.
ExcludeArch:    s390x

# WAMR has call stubs for x86-64 and 64-bit Arm only; the other
# architectures are built without WebAssembly.
%ifarch x86_64 aarch64
%bcond wasm 1
%else
%bcond wasm 0
%endif
# Installs the about-page logo, a GIF, in the browser's data directory and
# not in the icon theme's scalable directory. Upstream, part of the release
# after 1.0.32.
Patch0:         https://github.com/nordstjernen-web/northstar-web-browser/commit/a70c09e636c21e3269a8de6c95fc749d83c511b2.patch#/northstar-1.0.32-logo-gif-datadir.patch
# The browser is started as northstar only: no open-internet-browser link.
Patch1:         https://github.com/nordstjernen-web/northstar-web-browser/commit/6e4c5556e79373a67bb2159b07c7700676083f3f.patch#/northstar-1.0.32-no-launcher-link.patch

BuildRequires:  gcc
BuildRequires:  gcc-c++
BuildRequires:  meson
BuildRequires:  ninja-build
BuildRequires:  python3
BuildRequires:  pkgconf-pkg-config
BuildRequires:  desktop-file-utils
BuildRequires:  libappstream-glib
# Fedora's glslang ships static libraries only.
BuildRequires:  glslang-devel
BuildRequires:  pkgconfig(cairo)
BuildRequires:  pkgconfig(cairo-ft)
BuildRequires:  pkgconfig(dav1d)
BuildRequires:  pkgconfig(enchant-2)
BuildRequires:  pkgconfig(epoxy)
BuildRequires:  pkgconfig(fontconfig)
BuildRequires:  pkgconfig(freetype2)
BuildRequires:  pkgconfig(fribidi)
BuildRequires:  pkgconfig(gio-2.0)
BuildRequires:  pkgconfig(glib-2.0)
BuildRequires:  pkgconfig(gobject-2.0)
BuildRequires:  pkgconfig(gstreamer-1.0)
BuildRequires:  pkgconfig(gstreamer-app-1.0)
BuildRequires:  pkgconfig(gstreamer-video-1.0)
BuildRequires:  pkgconfig(gtk4)
BuildRequires:  pkgconfig(harfbuzz)
BuildRequires:  pkgconfig(libavif)
BuildRequires:  pkgconfig(libbrotlidec)
BuildRequires:  pkgconfig(libcrypto)
BuildRequires:  pkgconfig(libcurl)
BuildRequires:  pkgconfig(libpsl)
BuildRequires:  pkgconfig(libseccomp)
BuildRequires:  pkgconfig(libthai)
BuildRequires:  pkgconfig(libzstd)
BuildRequires:  pkgconfig(openh264)
BuildRequires:  pkgconfig(opus)
BuildRequires:  pkgconfig(opusfile)
BuildRequires:  pkgconfig(sdl3)
BuildRequires:  pkgconfig(sqlite3)
BuildRequires:  pkgconfig(vorbisfile)
BuildRequires:  pkgconfig(vpx)
BuildRequires:  pkgconfig(zlib)

Requires:       hicolor-icon-theme
# MP3 audio and VP9 video are decoded by GStreamer plugins.
Recommends:     gstreamer1-plugins-good
Recommends:     gstreamer1-plugins-bad-free

# QuickJS is built with patches the browser's security checks depend on, and
# the Pango fork (src/web-text-lib) adds a process-wide shaping cache under
# renamed symbols so it can share a process with the system Pango GTK loads.
Provides:       bundled(quickjs) = 2026.06.04
Provides:       bundled(pango) = 1.59.0
# Fedora packages quickjs-ng, a fork with a different API, and not QuickJS.
# lexbor, Wuffs and WAMR are not packaged in Fedora. Wuffs is released as a
# single generated C file meant to be compiled into its user.
Provides:       bundled(lexbor) = 3.0.1
Provides:       bundled(wuffs) = 0.4.0~alpha.13
%if %{with wasm}
Provides:       bundled(wasm-micro-runtime) = 2.4.6
%endif
# A single-header decoder without releases or a library build.
Provides:       bundled(pl_mpeg)

# A minimal Fedora install has no serif font, and fontconfig then answers
# "serif" with Standard Symbols PS: serif text was drawn in Greek letters.
Requires:       default-fonts-core-sans
Requires:       default-fonts-core-serif
Requires:       default-fonts-core-mono
Recommends:     default-fonts-core-emoji

%description
Northstar Web Browser is a clean-room web browser written in C, with a
GTK 4 user interface and a libcurl network stack. It is built to be small,
secure, and readable by a single person end to end.

  * A from-scratch HTML5, CSS, and JavaScript engine, not a forked one.
  * One window, one page, one process: the page engine runs in the shell
    process behind a seccomp and Landlock sandbox.
  * No JIT, which keeps the JavaScript attack surface small.
  * No telemetry: it does not phone home and does not track the user.

%prep
%autosetup -p1 -n northstar-web-browser-%{version}
# Stand in for meson's wraps: unpack each source, then add the build file
# and patches its wrap names.
tar -xzf %{SOURCE1} -C subprojects
cp -a subprojects/packagefiles/wuffs/. subprojects/%{wuffs_dir}/
patch -d subprojects/%{wuffs_dir} -p1 < subprojects/packagefiles/wuffs-jpeg-16bit-dqt.patch
tar -xzf %{SOURCE2} -C subprojects
cp -a subprojects/packagefiles/wamr/. subprojects/%{wamr_dir}/
patch -d subprojects/%{wamr_dir} -p1 < subprojects/packagefiles/wamr-northstar.patch
tar -xzf %{SOURCE3} -C subprojects
mv subprojects/quickjs-%{quickjs_commit} subprojects/quickjs
cp -a subprojects/packagefiles/quickjs/. subprojects/quickjs/
for p in $(sed -n 's/^diff_files *= *//p' subprojects/quickjs.wrap | tr ',' ' '); do
    patch -d subprojects/quickjs -p1 < subprojects/packagefiles/$p
done
tar -xzf %{SOURCE4} -C subprojects
mv subprojects/lexbor-%{lexbor_commit} subprojects/lexbor
cp -a subprojects/packagefiles/lexbor/. subprojects/lexbor/
# The licence texts of the statically linked components, under names that
# do not collide.
mkdir bundled-licenses
cp subprojects/quickjs/LICENSE bundled-licenses/LICENSE.quickjs
cp subprojects/lexbor/LICENSE bundled-licenses/LICENSE.lexbor
cp subprojects/%{wuffs_dir}/LICENSE-APACHE bundled-licenses/LICENSE-APACHE.wuffs
cp subprojects/%{wuffs_dir}/LICENSE-MIT bundled-licenses/LICENSE-MIT.wuffs
cp subprojects/%{wamr_dir}/LICENSE bundled-licenses/LICENSE.wasm-micro-runtime
cp src/web-text-lib/COPYING bundled-licenses/COPYING.web-text-lib

%build
# PDF.js is published as minified script with prebuilt WebAssembly modules.
# Media Foundation is the Windows video backend; %%meson would require it.
%meson \
    -Dpdfjs=disabled \
    -Dmediafoundation=disabled \
    %{!?with_wasm:-Dwasm=disabled}
%meson_build

%install
%meson_install
install -Dpm 0644 debian/northstar.1 %{buildroot}%{_mandir}/man1/northstar.1

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/org.northstar.WebBrowser.desktop
appstream-util validate-relax --nonet %{buildroot}%{_datadir}/metainfo/org.northstar.WebBrowser.metainfo.xml

%files
%doc README.md
%dir %{_datadir}/northstar
%license %{_datadir}/northstar/LICENSE
%license %{_datadir}/northstar/THIRD-PARTY-LICENSES.md
%license bundled-licenses/*
%{_datadir}/northstar/i18n/
%{_datadir}/northstar/safebrowsing.list
%{_datadir}/northstar/northstar.gif
%{_bindir}/northstar
%{_mandir}/man1/northstar.1*
%{_datadir}/applications/org.northstar.WebBrowser.desktop
%{_datadir}/metainfo/org.northstar.WebBrowser.metainfo.xml
%{_datadir}/icons/hicolor/scalable/apps/northstar*.svg

%changelog
* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.32-4
- Drop the open-internet-browser link: the browser is started as northstar.

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.32-3
- Add a man page for open-internet-browser, pointing at northstar(1).

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.32-2
- Install the about-page logo in the browser's data directory.
- Exclude s390x: the engine has never been built or run big-endian.

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.32-1
- Release 1.0.32, built from its tag.

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.31^20261221git0924ca2-1
- Install the man page.
- Add BSD-2-Clause to the License tag, for lexbor's number conversion.
- Drop WAMR's unused platform layers from the cleaned archive.
- Build the commit whose WAMR call stub is marked CET-compatible, and which
  has the new screenshot.

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.31^20261221gitba22028-1
- Build the commit that decodes MP3 through GStreamer and removes minimp3.
- Build Wuffs and WAMR from cleaned source archives.
- Install the licence texts of the bundled components.
- Build on every architecture; WebAssembly stays x86_64 and aarch64 only.

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.31-3
- Require the default sans, serif and monospace fonts, and recommend the
  emoji font.

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.31-2
- Rebuild from the moved 1.0.31 tag: ten fixes ported from Nordstjernen and
  newer QuickJS, lexbor and minimp3.

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.31-1
- Release 1.0.31, the first build in Fedora COPR.
