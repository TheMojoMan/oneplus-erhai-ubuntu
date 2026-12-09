#!/bin/bash
# Build oneplus-erhai-camera_<version>_arm64.deb from the
# oneplus-erhai-camera/ staging tree.
#
#   ./build-camera-deb.sh -> debs/oneplus-erhai-camera_<version>_arm64.deb
#
# Plain binary-package layout like build-bluetooth-deb.sh: DEBIAN/control +
# DEBIAN/postinst, erhai-cam-arm.service (+ its arm script) that arms both
# sensors at boot, 70-erhai-cam-i2c.rules uaccess rules (session-user rw on
# the CCI adapter AND the cn3927 lens subdev), the manual erhai-cam-focus /
# erhai-cam-exposure scripts (runtime-resolved CCI bus, VCM slave 0x0c /
# sensor slave 0x36), the erhai-autofocus contrast-AF prototype, compiled
# from src/erhai-autofocus.cpp (port of CFM880/nabu-camera's nabu-autofocus;
# needs the kernel cn3927 module), and the browser webcam relay:
# src/v4l2-relay.c + the shared erhai-cam-core, two per-user systemd units,
# the v4l2loopback options/udev rules and the prebuilt v4l2loopback 0.15.4
# module for the 7.3.6 and 7.4-rc4 lines (source tarball under /src).
# The erhai-cam-focus@erhai.local shell extension was REMOVED in 1.3:
# ErhaiCam (oneplus-erhai-erhaicam >= 1.5) owns focus/exposure natively
# (NPU-driven AE/AF + manual sliders).
# Depends on i2c-tools + gtk4/gstreamer runtime libs. The compile step needs
# libgtk-4-dev, libgstreamer1.0-dev, libgstreamer-plugins-base1.0-dev and
# libswscale-dev.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../ppa-common.sh"
SRC="$HERE/oneplus-erhai-camera"
PKG=$(awk '/^Package:/ {print $2}' "$SRC/DEBIAN/control")
VER=$(awk '/^Version:/ {print $2}' "$SRC/DEBIAN/control")
ARCH=$(awk '/^Architecture:/ {print $2}' "$SRC/DEBIAN/control")

for f in usr/local/sbin/erhai-cam-arm.sh \
	 etc/systemd/system/erhai-cam-arm.service \
	 etc/systemd/system/erhai-cci-resident.service \
	 etc/udev/rules.d/70-erhai-cam-i2c.rules \
	 etc/udev/rules.d/99-erhai-cci-no-suspend.rules \
	 etc/udev/rules.d/99-erhai-hide-raw-cameras.rules \
	 etc/modprobe.d/erhai-camera.conf \
	 etc/modules-load.d/erhai-camera.conf \
	 usr/lib/systemd/user/erhai-camera-front.service \
	 usr/lib/systemd/user/erhai-camera-back.service \
	 usr/lib/modules/7.3.6-sm8750-themojoman/extra/v4l2loopback.ko \
	 usr/lib/modules/7.4.0-rc4-sm8750-themojoman/extra/v4l2loopback.ko \
	 usr/lib/modules/7.4.0-rc6-sm8750-themojoman/extra/v4l2loopback.ko \
	 src/erhai-autofocus.cpp \
	 src/v4l2-relay.c; do
	[ -f "$SRC/$f" ] || { echo "missing $f in $SRC" >&2; exit 1; }
done

# erhai-autofocus: GTK4 + GStreamer contrast autofocus driving the kernel
# lens subdev. Compiled here so the deb always matches its shipped source.
PKGS="gstreamer-app-1.0 gstreamer-video-1.0 gtk4 libswscale"
pkg-config --exists $PKGS || {
	echo "missing pkg-config deps ($PKGS); install libgtk-4-dev," \
	     "libgstreamer1.0-dev, libgstreamer-plugins-base1.0-dev," \
	     "libswscale-dev" >&2
	exit 1
}
mkdir -p "$SRC/usr/local/bin"
# -fdebug-prefix-map/--ffile-prefix-map + the strip below: a -g build embeds the
# ABSOLUTE build paths of THIS pad (workspace tree, tmp/gst-dev include dirs) in
# the DWARF, and they shipped in 1.3's public .deb (personal-data audit
# 2026-10-26, caught by ppa-guard.sh).  The shipped tool needs no debug info.
${CXX:-g++} -O2 -g -std=c++20 -Wall -Wextra -Wpedantic \
	-fdebug-prefix-map="$HERE"=. -ffile-prefix-map="$HERE"=. \
	$(pkg-config --cflags $PKGS) \
	-o "$SRC/usr/local/bin/erhai-autofocus" \
	"$SRC/src/erhai-autofocus.cpp" \
	$(pkg-config --libs $PKGS)

# v4l2-relay: libcamerasrc -> BGRA appsink -> libswscale -> v4l2loopback, with
# the shared AE/AF core.  The core lives in the erhaicam source tree; the
# binary is self-contained (no runtime dependency on that package).
mkdir -p "$SRC/usr/local/lib/erhai"
${CC:-gcc} -O2 -g -std=gnu11 -Wall -Wextra \
	-fdebug-prefix-map="$HERE"=. -ffile-prefix-map="$HERE"=. \
	$(pkg-config --cflags gstreamer-1.0 gstreamer-app-1.0 libswscale) \
	-I"$HERE/oneplus-erhai-erhaicam/src" \
	-o "$SRC/usr/local/lib/erhai/v4l2-relay" \
	"$SRC/src/v4l2-relay.c" \
	"$HERE/oneplus-erhai-erhaicam/src/erhai-cam-core.c" \
	$(pkg-config --libs gstreamer-1.0 gstreamer-app-1.0 libswscale) -lm

# the shared scrub also refuses a payload that still carries the build path
ppa_scrub_debug "$SRC"

find "$SRC" -type d -exec chmod 755 {} \;
chmod 755 "$SRC"/DEBIAN/postinst "$SRC"/DEBIAN/prerm \
	  "$SRC"/DEBIAN/postrm "$SRC"/usr/local/sbin/*.sh \
	  "$SRC"/usr/local/bin/erhai-autofocus \
	  "$SRC"/usr/local/lib/erhai/v4l2-relay
( cd "$SRC" && find . -path ./DEBIAN -prune -o -type f -print0 |
	sed -z 's|^\./||' | sort -z | xargs -0 -r md5sum > DEBIAN/md5sums )
dpkg-deb --build --root-owner-group "$SRC" "$DEB_DIR/${PKG}_${VER}_${ARCH}.deb"

if [ "${NO_PPA:-0}" != 1 ]; then
	ppa_copy "$DEB_DIR/${PKG}_${VER}_${ARCH}.deb"
fi
echo "built ${PKG}_${VER}_${ARCH}.deb"
