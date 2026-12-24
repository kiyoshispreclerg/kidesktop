#!/bin/sh
# build-deb.sh - builds the kidesktop-core, kidesktop-base, kidesktop-kim and kidesktop-extras
# .debs into dist/ for the distro it runs on (see
# debian/README.source). Needs debhelper, dpkg-dev and the Build-Depends of
# debian/control installed.
#
# Version: KIDESKTOP_VERSION if set, else the exact git tag (v1.2.3 ->
# 1.2.3), else <VERSION file>+git<commit date>.<commit>; always followed by
# ~<distro><release> (~ubuntu22.04, ~debian12), which sorts below the bare
# version, so a later official package still upgrades over it.
set -eu
cd "$(dirname "$0")/.."

. /etc/os-release
suffix="~${ID}${VERSION_ID:-}"

if [ -n "${KIDESKTOP_VERSION:-}" ]; then
	base="${KIDESKTOP_VERSION#v}"
elif tag=$(git describe --tags --exact-match 2>/dev/null); then
	base="${tag#v}"
else
	base="$(tr -d ' \t\r\n' < VERSION)+git$(git log -1 --format=%cd --date=format:%Y%m%d).$(git rev-parse --short HEAD)"
fi
version="${base}${suffix}"

cat > debian/changelog <<CHANGELOG
kidesktop (${version}) unstable; urgency=medium

  * Build of $(git rev-parse --short HEAD 2>/dev/null || echo unknown).

 -- Kiyoshi Spreclerg <kiyoshi_pip@protonmail.com>  $(date -R)
CHANGELOG

# libvte-dev (GTK2 VTE, kiterm only) does not exist on newer releases such as
# Ubuntu 26.04: drop it from Build-Depends for this build, the suite then
# builds without kiterm (see Makefile).
if ! pkg-config --exists vte 2>/dev/null; then
	# Outside debian/: dpkg-source --after-build deletes *.orig there.
	control_bak=$(mktemp)
	cp debian/control "$control_bak"
	trap 'cp "$control_bak" debian/control; rm -f "$control_bak"' EXIT
	sed -i '/^[[:space:]]*libvte-dev,\?[[:space:]]*$/d' debian/control
fi

dpkg-buildpackage -b -us -uc

mkdir -p dist
arch=$(dpkg --print-architecture)
for pkg_arch in "kidesktop-core $arch" "kidesktop-base $arch" "kidesktop-kim all" "kidesktop-extras all"; do
	set -- $pkg_arch
	mv "../$1_${version}_$2.deb" dist/
	rm -f "../$1-dbgsym_${version}_$2.ddeb" "../$1-dbgsym_${version}_$2.deb"
	echo "build-deb: dist/$1_${version}_$2.deb"
done
rm -f "../kidesktop_${version}_${arch}.buildinfo" "../kidesktop_${version}_${arch}.changes"
