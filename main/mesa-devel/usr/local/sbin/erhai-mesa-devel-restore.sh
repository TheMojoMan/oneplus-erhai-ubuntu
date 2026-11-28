#!/bin/bash
# erhai-mesa-devel-restore.sh -- hand the six Mesa packages back to Ubuntu.
#
# The six packages the mesa-devel meta pulls in (libgbm1, mesa-libgallium,
# libgl1-mesa-dri, libglx-mesa0, libegl-mesa0, mesa-vulkan-drivers) keep
# Ubuntu's NAMES and sit in /usr at a HIGHER version, so nothing but an
# explicit downgrade can put Ubuntu's own copies back.  Removing mesa-devel
# asks for exactly that: its postrm starts this script a few seconds later,
# outside the dpkg/apt lock (a nested apt-get inside a maintainer script would
# deadlock -- waydroid's postinst defers the same way).
#
#   sudo erhai-mesa-devel-restore.sh --dry-run   print the apt command, change nothing
#   sudo erhai-mesa-devel-restore.sh             downgrade the six to Ubuntu's Mesa
#   sudo erhai-mesa-devel-restore.sh --force     ... on a release other than 26.10
#
# 26.10 only by default: that release boots stock Mesa.  On 26.04 stock Mesa
# does not drive the Adreno 830, so the automatic path refuses there and the
# override is a deliberate --force.
#
# THE TARGET is the best version Ubuntu's archive offers.  Everything erhai
# built is excluded twice (an "erhai" Debian revision, or a source on
# themojoman.github.io), so the script needs no per-release version table: a
# later stock Mesa update is picked up on its own, and the same script stays
# correct on 26.04.
#
# The swap reaches a session only at LOGIN (the six are replaced in /usr while
# the running one keeps the old mapping).
set -uo pipefail

META=mesa-devel
SIX=(libgbm1 mesa-libgallium libgl1-mesa-dri libglx-mesa0 libegl-mesa0 mesa-vulkan-drivers)
TARGET_RELEASE=26.10

say() { echo "erhai-mesa-devel-restore: $*"; }
die() { say "$*"; exit 1; }

usage() { sed -n '2,/^$/{s/^# \{0,1\}//;p}' "$0"; }

DRY_RUN=0
FORCE=0
for a in "$@"; do
	case "$a" in
		--dry-run|-n) DRY_RUN=1 ;;
		--force|-f) FORCE=1 ;;
		-h|--help) usage; exit 0 ;;
		*) die "unknown argument '$a' (see --help)" ;;
	esac
done

# --- which release is this? ------------------------------------------------
REL=""
if [ -r /etc/os-release ]; then
	REL="$(. /etc/os-release; printf '%s' "${VERSION_ID:-}")"
fi
if [ "$REL" != "$TARGET_RELEASE" ] && [ "$FORCE" != 1 ]; then
	say "this is Ubuntu ${REL:-unknown}; the stock-Mesa rollback is only"
	say "implemented for $TARGET_RELEASE (the erhai Mesa IS the Adreno 830"
	say "driver here).  Repeat with --force to do it anyway."
	exit 2
fi

# --- the meta must be gone first -------------------------------------------
# Its Depends floor is the erhai generation, so a downgrade underneath it is an
# unsatisfiable dependency -- apt would either refuse the task or remove the
# meta itself.  Both want 'apt remove mesa-devel' first; the automatic path
# reaches this script from that very postrm.
if [ "$DRY_RUN" != 1 ] &&
	[ "$(dpkg-query -W -f='${Status}' "$META" 2>/dev/null || true)" = "install ok installed" ]; then
	die "$META is still installed -- run 'sudo apt remove $META' first"
fi

installed_version() { dpkg-query -W -f='${Version}' "$1" 2>/dev/null || true; }

# highest non-erhai version apt knows for $1; empty when the lists have none
system_version() {
	local pkg=$1 best="" v src
	while IFS=$'\t' read -r v src; do
		[ -n "$v" ] || continue
		case "$v" in *erhai*) continue ;; esac
		case "$src" in *themojoman.github.io*) continue ;; esac
		if [ -z "$best" ] || dpkg --compare-versions "$v" gt "$best"; then
			best=$v
		fi
	done < <(apt-cache madison "$pkg" 2>/dev/null | awk -F'|' '
		NF >= 2 { v = $2; s = (NF >= 3 ? $3 : "")
		          gsub(/^[ \t]+|[ \t]+$/, "", v); gsub(/^[ \t]+|[ \t]+$/, "", s)
		          print v "\t" s }')
	printf '%s' "$best"
}

# --- build the downgrade list ----------------------------------------------
TARGETS=()
MISSING=()
collect() {
	TARGETS=()
	MISSING=()
	local p cur v
	for p in "${SIX[@]}"; do
		cur="$(installed_version "$p")"
		if [ -z "$cur" ]; then
			say "skip $p (not installed)"
			continue
		fi
		case "$cur" in
			*erhai*) ;;
			*) say "skip $p ($cur is already Ubuntu's package)"; continue ;;
		esac
		v="$(system_version "$p")"
		if [ -z "$v" ]; then
			MISSING+=("$p")
			continue
		fi
		TARGETS+=("$p=$v")
	done
}

collect
if [ "${#MISSING[@]}" -gt 0 ]; then
	if [ "$DRY_RUN" = 1 ]; then
		die "no Ubuntu version of ${MISSING[*]} in the apt lists (apt-get update first)"
	fi
	say "the apt lists know no Ubuntu version of ${MISSING[*]}; running apt-get update"
	apt-get update -q -o DPkg::Lock::Timeout=600 -o Acquire::Retries=3 || \
		die "apt-get update failed -- check the network and re-run this script"
	collect
	[ "${#MISSING[@]}" -eq 0 ] || die "no Ubuntu version of ${MISSING[*]} in the apt lists"
fi

if [ "${#TARGETS[@]}" -eq 0 ]; then
	say "nothing to do: none of the six is an erhai build"
	exit 0
fi

APT=(env DEBIAN_FRONTEND=noninteractive apt-get install -y --allow-downgrades
	--no-install-recommends -o DPkg::Lock::Timeout=600 -o Acquire::Retries=3
	"${TARGETS[@]}")

if [ "$DRY_RUN" = 1 ]; then
	say "would run (nothing changed):"
	printf '  sudo'
	printf ' %q' "${APT[@]}"
	echo
	for t in "${TARGETS[@]}"; do say "   $t"; done
	exit 0
fi

say "downgrading the six Mesa packages to Ubuntu's versions"
if ! "${APT[@]}"; then
	say "apt-get install failed -- the erhai Mesa is still in place"
	say "re-run when the cause is fixed:  sudo $0"
	exit 1
fi

say "back on Ubuntu's Mesa:"
for t in "${TARGETS[@]}"; do say "   $t"; done
say "log out and back in before the session uses them."
say "note: a later 'apt upgrade' picks the erhai Mesa again while the"
say "      oneplus-erhai stonking suite is in the sources."
# the copy prerm staged into /run is done with its job
case "$0" in /run/*) rm -f -- "$0" ;; esac
exit 0
