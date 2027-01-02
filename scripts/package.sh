#!/bin/sh
# Puts a c30c built with -DC30_STATIC=ON into an archive for a release:
#   scripts/package.sh <path to c30c> <directory for the archive>
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
os=$(uname -s | tr '[:upper:]' '[:lower:]')
arch=$(uname -m)
[ "$os" = darwin ] && os=macos
[ "$arch" = arm64 ] && arch=aarch64
name=c30c-$os-$arch
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/$name/licenses" "$2"

strip -o "$tmp/$name/c30c" "$1"
cp "$here/LICENSE" "$tmp/$name/"
cp -r "$here/examples" "$tmp/$name/"

# The licenses of what is linked into c30c.
if [ "$os" = linux ]; then
  for p in llvm-18-dev zlib1g-dev libzstd-dev libncurses-dev libc6-dev libstdc++-13-dev; do
    cp -L "/usr/share/doc/$p/copyright" "$tmp/$name/licenses/$p.txt"
  done
  cp -L /usr/share/common-licenses/LGPL-2.1 /usr/share/common-licenses/GPL-3 "$tmp/$name/licenses/"
  # Nothing may be needed from the system that it runs on.
  if readelf -d "$tmp/$name/c30c" | grep NEEDED; then
    echo "error: c30c needs these libraries" >&2
    exit 1
  fi
else
  cp "$(brew --prefix llvm@18)/LICENSE.TXT" "$tmp/$name/licenses/llvm.txt"
  cp "$(brew --prefix zstd)/LICENSE" "$tmp/$name/licenses/zstd.txt"
  codesign --force --sign - "$tmp/$name/c30c" # stripping it may have broken the signature
  if otool -L "$tmp/$name/c30c" | tail -n +2 | grep -v '^[[:space:]]*/usr/lib/'; then
    echo "error: c30c needs these libraries" >&2
    exit 1
  fi
fi
"$tmp/$name/c30c" --version
tar -czf "$2/$name.tar.gz" -C "$tmp" "$name"
