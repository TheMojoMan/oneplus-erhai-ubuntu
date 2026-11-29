#!/bin/bash
# Build the release-independent mesa-devel meta .deb.
#
#   ./build-mesa-devel-deb.sh            -> debs/mesa-devel_<gen>_all.deb
#   NO_PPA=1 ./build-mesa-devel-deb.sh   -> keep it local (no ppa_copy)
#
# WHAT IT IS: mesa-devel is the single name that pulls in the erhai Mesa /usr
# replacement -- the six Ubuntu-named packages built per release by
# resolute|stonking/build-mesa-usr-debs.sh -- with a version floor, not an exact
# "=", so the SAME meta package is installable on 26.04 and 26.10 and apt still
# refuses it on a release that has no erhai Mesa generation.  Its only payload
# is the removal helper (usr/local/sbin/erhai-mesa-devel-restore.sh): removing
# the meta downgrades the six back to Ubuntu's Mesa on 26.10.
#
# VERSION: mirrors the Mesa generation (e.g. 27.0.0~devel.git234733.g8df830aa844-1erhai1)
# taken from the per-suite staging controls, so a mesa refresh always rebuilds
# the meta.  The dependency floor is the OLDEST generation found: that keeps the
# meta installable on both releases when the suites are built at different
# commits (an unpublished, newer set must never raise the floor above what the
# other release has).
#
# TEST BUILD: MESA_TEST=-test-01 appends the suffix to the package version only
# (the Depends floor keeps the released generation), so an owner test build can
# be installed over the released one without becoming a publish candidate.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
. "$HERE/../ppa-common.sh"
SRC="$HERE/mesa-devel"
PKG=$(awk '/^Package:/ {print $2}' "$SRC/DEBIAN/control")

GEN=""
for stage in "$HERE/../resolute/oneplus-erhai-mesa" "$HERE/../stonking/oneplus-erhai-mesa"; do
	[ -f "$stage/DEBIAN/control" ] || continue
	# a staging tree only counts once it carries a built /usr payload -- the
	# placeholder control of a suite that has not been built yet must not set
	# the version/floor (it would drag both down to Ubuntu's mesa version)
	[ -d "$stage/usr/lib/aarch64-linux-gnu" ] || continue
	v=$(awk '/^Version:/ {print $2}' "$stage/DEBIAN/control")
	[ -n "$v" ] || continue
	if [ -z "$GEN" ] || dpkg --compare-versions "$v" lt "$GEN"; then
		GEN="$v"
	fi
done
GEN="${MESA_GEN:-$GEN}"
[ -n "$GEN" ] && [ "$GEN" != 0.0 ] || {
	echo "FATAL: no Mesa generation found in resolute|stonking/oneplus-erhai-mesa" >&2
	exit 1
}

TESTSUF="${MESA_TEST:-}"
case "$TESTSUF" in
	""|-[0-9A-Za-z]*) ;;
	*) echo "FATAL: MESA_TEST must be empty or '-<suffix>' (got '$TESTSUF')" >&2; exit 1 ;;
esac
# The meta's own revision: MESA_META_REV=<n> re-revisions the generation part
# as "-1erhai<n>" for a META-ONLY change (e.g. the removal helper) that has to
# be strictly newer than the published meta without pretending a new mesa
# generation.  The Depends floor is NOT touched by it, so a bumped meta still
# installs over the six on a release that was not republished.
if [ -n "${MESA_META_REV:-}" ]; then
	case "$GEN" in
		*-*erhai*) META_VER="${GEN%-*erhai*}-1erhai$MESA_META_REV" ;;
		*)	echo "FATAL: MESA_META_REV: cannot derive the upstream version from '$GEN'" >&2
			exit 1 ;;
	esac
else
	META_VER="$GEN"
fi
VER="$META_VER$TESTSUF"

# honest size + a real md5sums manifest (dpkg -V verifies the helper)
size="$(du -sk --exclude=DEBIAN "$SRC" | cut -f1)"
sed -i "s/^Installed-Size: .*/Installed-Size: $size/" "$SRC/DEBIAN/control"
sed -i "s/^Version: .*/Version: $VER/" "$SRC/DEBIAN/control"
sed -i "s/(>= [^)]*)/(>= $GEN)/g" "$SRC/DEBIAN/control"
rm -f "$SRC/DEBIAN/md5sums"
( cd "$SRC" \
  && find . -path ./DEBIAN -prune -o -type f -print0 \
  | sed -z 's|^\./||' \
  | sort -z \
  | xargs -0 -r md5sum > DEBIAN/md5sums )
chmod 644 "$SRC/DEBIAN/control" "$SRC/DEBIAN/md5sums"
chmod 755 "$SRC/DEBIAN/prerm" "$SRC/DEBIAN/postrm" \
	"$SRC/usr/local/sbin/erhai-mesa-devel-restore.sh"

OUT="$DEB_DIR/${PKG}_${VER}_all.deb"
fakeroot dpkg-deb --build --root-owner-group "$SRC" "$OUT"
echo "built $OUT"
dpkg-deb --info "$OUT" | sed -n '1,12p'

if [ "${NO_PPA:-0}" != 1 ]; then
	ppa_copy "$OUT"
else
	echo "NO_PPA=1: not published; stays in $DEB_DIR"
fi
