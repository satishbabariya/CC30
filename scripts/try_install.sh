#!/bin/sh
# Installs c30c from http://127.0.0.1:8000 and follows docs/getting-started.md.
set -eux
here=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
export C30_DOWNLOADS=http://127.0.0.1:8000 C30_INSTALL_DIR="$tmp/bin"
sh "$here/install.sh"
sh "$here/install.sh" # again, as an update
PATH="$tmp/bin:$PATH"
cd "$tmp"
# Each "```c" block after a line "`<file>`:" in the guide is that file.
awk -v q='```' '
  /^`[^`]*`:$/ { file = substr($0, 2, length($0) - 3); next }
  index($0, q) == 1 && inside { inside = 0; file = ""; close(out); next }
  index($0, q) == 1 && file != "" { inside = 1; out = file; n = split(file, part, "/"); d = ""
    for (i = 1; i < n; i++) { d = d part[i] "/"; system("mkdir -p " d) } next }
  inside { print > out }' "$here/docs/getting-started.md"
find . -type f
out=$(c30c run hello.c30)
test "$out" = "Hello from CC30"
c30c hello.c30 -o hello --release
./hello
out=$(c30c run header.c30)
test "$out" = "12"
if c30c check leak.c30 2>leak.txt; then exit 1; fi
out=$(awk '/^error\[E0422\]/ { on = 1 } on && /^```/ { exit } on { print }' "$here/docs/getting-started.md")
test "$out" = "$(cat leak.txt)"
sed 's/let p = alloc.*/& defer free(p);/' leak.c30 >fixed.c30
out=$(c30c run fixed.c30)
test "$out" = "42"
cd counter
out=$(c30c run)
test "$out" = "3 words"
c30c test
c30c build --release
./target/release/counter

# Every C library defines this in another way.
cat >stdout.c30 <<'END'
import legacy "stdio.h";
fn main() { unsafe { fprintf(stdout, "written\n"); } }
END
out=$(c30c run stdout.c30)
test "$out" = written
