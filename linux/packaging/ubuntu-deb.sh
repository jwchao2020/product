#!/usr/bin/env bash
# Package the combined x86-64 Ubuntu GNOME Wayland and X11 host.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root"
build=$(realpath "${1:-linux/build}")
version=2.1.0+ubuntu.1
artifact=Gongchan-2.1.0-ubuntu22.04-amd64.deb
case "${2:-}" in
    --local)
        version+=.local.3
        artifact=Gongchan-2.1.0-local.3-ubuntu22.04-amd64.deb
        ;;
    "") ;;
    *) echo "Usage: $0 [build-directory] [--local]" >&2; exit 2 ;;
esac
for lib in GIO PIPEWIRE XDESK; do
    grep -q "^${lib}_FOUND:INTERNAL=1" "$build/CMakeCache.txt"
done
"$build/tailremote" --version | grep -F "tailremote $version "
if readelf -d "$build/tailremote" | grep -E 'RPATH|RUNPATH'; then
    echo 'Build with -DCMAKE_SKIP_RPATH=ON' >&2
    exit 1
fi
mkdir -p dist
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
p="$tmp/pkg"
mkdir -p "$p/DEBIAN" "$p/usr/share/tailremote" "$tmp/debian"
install -Dm755 "$build/tailremote" "$p/usr/bin/tailremote"
strip --strip-unneeded "$p/usr/bin/tailremote"
if [[ ${2:-} == --local ]]; then
    # Include edits to tracked assets without picking up untracked local files.
    git ls-files -z -- web | tar -cf - --null -T - | tar -xC "$p/usr/share/tailremote"
else
    git archive HEAD web | tar -xC "$p/usr/share/tailremote"
fi
install -Dm644 web/icon.svg "$p/usr/share/icons/hicolor/scalable/apps/tailremote.svg"
entry="$p/usr/share/applications/tailremote-x11.desktop"
install -Dm644 linux/packaging/tailremote-x11.desktop "$entry"
sed -i 's|^Exec=.*|Exec=/usr/bin/tailremote up --direct --web-dir /usr/share/tailremote/web|' "$entry"
desktop-file-validate "$entry"
doc="$p/usr/share/doc/tailremote-x11"
install -Dm644 LICENSE "$doc/copyright"
install -m644 THIRD_PARTY_LICENSES.md linux/X11.md linux/GNOME.md "$doc/"
echo "https://github.com/spinor001/gongchan/tree/$(git rev-parse HEAD)" >"$doc/source-url"
find "$p" -type d -exec chmod 755 {} +
find "$p" -type f ! -path '*/bin/tailremote' -exec chmod 644 {} +
cd "$tmp"
echo 'Source: tailremote-x11' >debian/control
deps=$(dpkg-shlibdeps -O -epkg/usr/bin/tailremote)
cat >pkg/DEBIAN/control <<CONTROL
Package: tailremote-x11
Version: $version
Architecture: amd64
Section: net
Priority: optional
Maintainer: spinor001 <42192235+spinor001@users.noreply.github.com>
Homepage: https://github.com/spinor001/gongchan
Installed-Size: $(du -sk pkg/usr | cut -f1)
Depends: ${deps#shlibs:Depends=}, xclip
Recommends: libva2, libva-drm2, pipewire
Conflicts: tailremote
Description: 共产 remote desktop for Ubuntu GNOME Wayland and Xorg
 WebRTC desktop sharing using Mutter and PipeWire on GNOME Wayland,
 or XRandR and XTest on X11. Requires a hardware video encoder.
 Start sharing manually from the applications menu.
CONTROL
(cd pkg; find usr -type f -print0 | sort -z | xargs -0 md5sum >DEBIAN/md5sums)
dpkg-deb --root-owner-group -Zxz --build pkg "$root/dist/$artifact"
