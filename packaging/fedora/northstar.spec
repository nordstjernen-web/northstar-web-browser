Name:           northstar
Version:        1.0.31
Release:        3%{?dist}
Summary:        Small GTK web browser written in C

# The browser is GPL-3.0-or-later. The other terms are the statically linked
# components listed as bundled() below:
#   quickjs, pl_mpeg                MIT
#   lexbor                          Apache-2.0
#   web-text-lib (Pango fork)       LGPL-2.0-or-later, with LGPL-2.1-or-later,
#                                   Apache-2.0 and ICU parts
#   wuffs                           Apache-2.0 OR MIT
#   wasm-micro-runtime              Apache-2.0 WITH LLVM-exception
#   minimp3                         CC0-1.0
#   Unicode tables                  Unicode-3.0
# The AppStream metainfo file is CC0-1.0.
License:        GPL-3.0-or-later AND LGPL-2.0-or-later AND LGPL-2.1-or-later AND MIT AND Apache-2.0 AND (Apache-2.0 OR MIT) AND Apache-2.0 WITH LLVM-exception AND ICU AND Unicode-3.0 AND CC0-1.0
URL:            https://nordstjernen.org
Source0:        https://github.com/nordstjernen-web/northstar-web-browser/archive/refs/tags/%{version}.tar.gz#/%{name}-%{version}.tar.gz
# The sources that subprojects/*.wrap would download. Wuffs and WAMR are
# release tarballs meson takes from subprojects/packagecache; QuickJS and
# lexbor are pinned commits, unpacked into subprojects/ in prep.
%global quickjs_commit 6daaa0f12ac4614ffe81376f6f86cc962d4693e7
%global lexbor_commit  ebcc90bd1826e14149fb5a024d27f1c5a57b55e4
Source1:        https://github.com/google/wuffs/archive/refs/tags/v0.4.0-alpha.13.tar.gz#/wuffs-0.4.0-alpha.13.tar.gz
Source2:        https://github.com/bytecodealliance/wasm-micro-runtime/archive/refs/tags/WAMR-2.4.6.tar.gz#/wasm-micro-runtime-WAMR-2.4.6.tar.gz
Source3:        https://github.com/bellard/quickjs/archive/%{quickjs_commit}.tar.gz#/quickjs-%{quickjs_commit}.tar.gz
Source4:        https://github.com/lexbor/lexbor/archive/%{lexbor_commit}.tar.gz#/lexbor-%{lexbor_commit}.tar.gz

# WAMR's call stubs and the seccomp filter cover x86-64 and 64-bit Arm.
ExclusiveArch:  x86_64 aarch64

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
Recommends:     gstreamer1-plugins-bad-free

# QuickJS is built with patches the browser's security checks depend on, and
# the Pango fork (src/web-text-lib) adds a process-wide shaping cache under
# renamed symbols so it can share a process with the system Pango GTK loads.
Provides:       bundled(quickjs) = 2026.06.04
Provides:       bundled(pango) = 1.59.0
# lexbor, Wuffs and WAMR are not packaged in Fedora. Wuffs is released as a
# single generated C file meant to be compiled into its user.
Provides:       bundled(lexbor) = 3.0.1
Provides:       bundled(wuffs) = 0.4.0~alpha.13
Provides:       bundled(wasm-micro-runtime) = 2.4.6
# Single-header decoders without releases or a library build.
Provides:       bundled(pl_mpeg)
Provides:       bundled(minimp3)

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
%autosetup -n northstar-web-browser-%{version}
mkdir -p subprojects/packagecache
cp %{SOURCE1} %{SOURCE2} subprojects/packagecache/
# Stand in for meson's git wraps: unpack the pinned commit, then add the
# build file and patches the wrap names.
tar -xzf %{SOURCE3} -C subprojects
mv subprojects/quickjs-%{quickjs_commit} subprojects/quickjs
cp -a subprojects/packagefiles/quickjs/. subprojects/quickjs/
for p in $(sed -n 's/^diff_files *= *//p' subprojects/quickjs.wrap | tr ',' ' '); do
    patch -d subprojects/quickjs -p1 < subprojects/packagefiles/$p
done
tar -xzf %{SOURCE4} -C subprojects
mv subprojects/lexbor-%{lexbor_commit} subprojects/lexbor
cp -a subprojects/packagefiles/lexbor/. subprojects/lexbor/

%build
# PDF.js is published as minified script with prebuilt WebAssembly modules.
# Media Foundation is the Windows video backend; %%meson would require it.
%meson \
    -Dpdfjs=disabled \
    -Dmediafoundation=disabled
%meson_build

%install
%meson_install

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/org.northstar.WebBrowser.desktop
appstream-util validate-relax --nonet %{buildroot}%{_datadir}/metainfo/org.northstar.WebBrowser.metainfo.xml

%files
%doc README.md
%dir %{_datadir}/northstar
%license %{_datadir}/northstar/LICENSE
%license %{_datadir}/northstar/THIRD-PARTY-LICENSES.md
%{_datadir}/northstar/i18n/
%{_datadir}/northstar/safebrowsing.list
%{_bindir}/northstar
%{_bindir}/open-internet-browser
%{_datadir}/applications/org.northstar.WebBrowser.desktop
%{_datadir}/metainfo/org.northstar.WebBrowser.metainfo.xml
%{_datadir}/icons/hicolor/scalable/apps/northstar.gif
%{_datadir}/icons/hicolor/scalable/apps/northstar*.svg

%changelog
* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.31-3
- Require the default sans, serif and monospace fonts, and recommend the
  emoji font.

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.31-2
- Rebuild from the moved 1.0.31 tag: ten fixes ported from Nordstjernen and
  newer QuickJS, lexbor and minimp3.

* Mon Dec 21 2026 Andreas Røsdal <andreas.rosdal@gmail.com> - 1.0.31-1
- Release 1.0.31, the first build in Fedora COPR.
