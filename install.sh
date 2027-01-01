#!/bin/sh
# Installs c30c, the CC30 compiler, for the current user:
#   curl -fsSL https://raw.githubusercontent.com/satishbabariya/CC30/rfc/install.sh | sh
# It can be run again to update. Settings, as environment variables:
#   C30_VERSION      such as 0.6.0 (default: the latest release)
#   C30_INSTALL_DIR  where c30c goes (default: ~/.local/bin)
#   C30_DOWNLOADS    a URL to take the files from, instead of the release
set -eu

fail() {
  echo "error: $*" >&2
  exit 1
}

get() { # <url> <file>
  if command -v curl >/dev/null; then
    curl -fsSL --retry 3 -o "$2" "$1"
  elif command -v wget >/dev/null; then
    wget -qO "$2" "$1"
  else
    fail "this needs curl or wget"
  fi
}

main() {
  arch=$(uname -m)
  case $(uname -s) in
    Linux) os=linux ;;
    Darwin)
      os=macos
      # A shell for Intel processors also runs on the others.
      [ "$(sysctl -n hw.optional.arm64 2>/dev/null || true)" = 1 ] && arch=arm64
      macos=$(sw_vers -productVersion)
      [ "${macos%%.*}" -ge 15 ] || fail "c30c needs macOS 15 or later, and this is $macos"
      ;;
    *) fail "there are only downloads for Linux and macOS. On Windows, run this in WSL" ;;
  esac
  case $arch in
    x86_64 | amd64) arch=x86_64 ;;
    aarch64 | arm64) arch=aarch64 ;;
    *) fail "there is no download for $arch processors; the README says how to build c30c" ;;
  esac
  [ "$os-$arch" != macos-x86_64 ] || fail "there is no download for Macs with Intel processors; the README says how to build c30c"

  releases=https://github.com/satishbabariya/CC30/releases
  version=${C30_VERSION:-}
  from=${C30_DOWNLOADS:-$releases/${version:+download/v${version#v}}}
  [ -n "${C30_DOWNLOADS:-}$version" ] || from=$releases/latest/download
  name=c30c-$os-$arch
  dir=${C30_INSTALL_DIR:-$HOME/.local/bin}

  tmp=$(mktemp -d)
  trap 'rm -rf "$tmp"' EXIT
  echo "Downloading $from/$name.tar.gz"
  get "$from/$name.tar.gz" "$tmp/$name.tar.gz" && get "$from/SHA256SUMS" "$tmp/SHA256SUMS" ||
    fail "the download failed. The files of a new release appear about 15 minutes after it; releases before 0.6.0 have none"
  (
    cd "$tmp"
    grep " $name.tar.gz\$" SHA256SUMS >sum || fail "SHA256SUMS does not list $name.tar.gz"
    if command -v sha256sum >/dev/null; then sha256sum -c sum; else shasum -a 256 -c sum; fi >/dev/null
  ) || fail "the download is damaged"
  tar -xzf "$tmp/$name.tar.gz" -C "$tmp"
  installed=$("$tmp/$name/c30c" --version) || fail "c30c does not run on this computer"

  mkdir -p "$dir"
  cp "$tmp/$name/c30c" "$dir/.c30c.new"
  mv -f "$dir/.c30c.new" "$dir/c30c"
  echo "Installed $installed as $dir/c30c"

  if [ "$os" = macos ]; then
    xcode-select -p >/dev/null 2>&1 || echo "c30c needs Apple's command line tools. Install them with: xcode-select --install"
  else
    command -v "${CC:-cc}" >/dev/null ||
      echo "c30c needs a C compiler to link programs. Install gcc or clang with your system's package manager."
    command -v clang >/dev/null || command -v clang-18 >/dev/null ||
      echo "To use C headers in programs (import legacy), also install clang."
  fi
  case :$PATH: in
    *:"$dir":*) ;;
    *)
      echo "$dir is not in your PATH. Add this line to the file that your shell reads at the start, such as ~/.bashrc or ~/.zshrc:"
      echo "  export PATH=\"$dir:\$PATH\""
      ;;
  esac
}

# At the end, so that nothing happens if the script arrives incomplete.
main
