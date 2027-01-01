# Getting started with CC30

This takes you from nothing to a small tested project. It helps if you have
written some C.

## Install

On Linux (x86-64 or 64-bit ARM) and Macs with Apple silicon (macOS 15 or later):

```sh
curl -fsSL https://raw.githubusercontent.com/satishbabariya/CC30/rfc/install.sh | sh
```

This puts one file, `c30c`, into `~/.local/bin`, and tells you if that directory
is not in your `PATH` yet. Run it again to update, and delete the file to
uninstall. On Windows, use it inside
[WSL](https://learn.microsoft.com/windows/wsl/install).

`c30c` needs a C compiler to link programs, and clang to read C headers:

| System | Command |
|---|---|
| Ubuntu, Debian | `sudo apt install gcc clang` |
| Fedora | `sudo dnf install gcc clang` |
| Alpine | `sudo apk add gcc musl-dev clang` |
| macOS | `xcode-select --install` |

Without the script, take the archive for your system from the
[latest release](https://github.com/satishbabariya/CC30/releases/latest) and put the
`c30c` in it anywhere in your `PATH`. On a Mac, use the script: macOS refuses to
start programs that a browser downloaded and Apple has not approved.

## A first program

`hello.c30`:

```c
fn main() {
    printf("Hello from CC30\n");
}
```

```sh
c30c run hello.c30                       # compile and run
c30c hello.c30 -o hello --release        # make an optimized program
```

## What the compiler checks

Memory has an owner, and the owner has to release it. Here that is forgotten.

`leak.c30`:

```c
fn work() -> Result<i32, MemError> {
    let p = alloc<i32>(1)?;
    *p = 41;
    return Ok(*p + 1);
}

fn main() {
    match work() {
        Ok(v) => printf("%d\n", v),
        Err(_) => printf("out of memory\n"),
    }
}
```

`c30c check leak.c30` reports it, without compiling anything:

```
error[E0422]: 'p' owns a value that is not released on every path
  --> leak.c30:2:9
    |
  2 |     let p = alloc<i32>(1)?;
    |         ^
  --> leak.c30:4:5
  4 |     return Ok(*p + 1);
    |     ------------------ it goes out of scope here
    = help: free it, move it, or add 'defer free(...)' after creating it

1 error
```

Add `defer free(p);` below the `alloc`, and it runs. `defer` does something when
the block ends, however it ends. The `?` returns the error to the caller if there is no memory.
Using memory after it was released, and pointers that may be null, are errors in the same way.

## Use C libraries

C headers can be imported as they are. Calling C is `unsafe`, because the
compiler cannot check what it does.

`header.c30`:

```c
import legacy "string.h";

fn main() {
    unsafe { printf("%zu\n", strlen("twelve chars")); }
}
```

`c30c header string.h` shows what a header offers. For a library, add
`--link-lib=z`, for example. [examples/](../examples) has programs that use SQLite, zlib and sockets.

## A project

Larger programs are a directory with a `project.c30.toml` and modules in `src`.

`counter/project.c30.toml`:

```c
[project]
name = "counter"
```

`counter/src/text/words.c30`:

```c
module text.words;

/// How many words `text` has, with spaces between them.
export fn count(string text) -> usize {
    var usize words = 0;
    var inside = false;
    for (var usize i = 0; i < text.length; i++) {
        let space = text[i] == ' ';
        if (!space && !inside) words++;
        inside = !space;
    }
    return words;
}
```

`counter/src/main.c30`:

```c
import text.words;

fn main() {
    printf("%zu words\n", words::count("one two  three"));
}
```

`counter/tests/words_test.c30`:

```c
module words_test;

import text.words;

@test
fn counts_words() {
    assert(words::count("") == 0);
    assert(words::count("  a bc ") == 2);
}
```

In `counter`:

```sh
c30c run                 # build and run the program
c30c test                # run the functions marked @test
c30c build --release     # make target/release/counter
c30c fmt                 # put the code in the standard layout
c30c doc --open          # show the documentation from the /// comments
```

## Where to go next

- `c30c --help` lists all commands and options.
- [examples/](../examples) and [tests/run/](../tests/run) have many more programs.
- [rfcs/](../rfcs) specifies the language. Start with the
  [overview](../rfcs/RFC-0001-Overview.md) and [ownership](../rfcs/RFC-0004-Ownership-Lifetimes.md).
- [docs/decisions.md](decisions.md) lists what the compiler does differently from them, and what is missing.
