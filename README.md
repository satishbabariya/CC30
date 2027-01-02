# CC30 - C 2030

A safer C for 2030, specified in [rfcs/](rfcs) and implemented here in C++20 on
LLVM 18.

```c
fn work() -> Result<i32, MemError> {
    let p = alloc<i32>(1)?;     // p owns the memory
    defer free(p);              // leaving this out is a compile error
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

## Status

The core language works end to end: ownership, borrow and null checking,
generics, protocols, tagged unions and `match`, `Result` and `?`, `defer`,
closures, threads, atomics, locks and channels, modules, compile-time
execution, `unsafe`, and C: headers can be imported and C files built alongside.
The standard library has vectors, hash maps, strings, files and arenas.
The one command `c30c` also builds projects incrementally, compiles for other
machines, formats code and writes its documentation.
[docs/decisions.md](docs/decisions.md) lists what is missing, and what the
compiler does where the RFCs disagree.

## Install

On Linux (x86-64 or 64-bit ARM) and Macs with Apple silicon (macOS 15 or later):

```sh
curl -fsSL https://raw.githubusercontent.com/satishbabariya/CC30/rfc/install.sh | sh
```

It also needs a C compiler, and clang to import C headers.
[docs/getting-started.md](docs/getting-started.md) has the details and a first
program and project.

```sh
c30c run hello.c30                 # compile and run
c30c hello.c30 -o hello --release  # optimized executable
c30c check hello.c30               # report errors only
c30c test tests.c30                # run @test functions
c30c main.c30 driver.c -I include  # with C code
c30c header stdio.h                # what `import legacy "stdio.h"` offers
c30c fmt hello.c30                 # standard layout
c30c doc hello.c30                 # documentation from /// comments
c30c --help
```

Larger programs are projects: a directory with a `project.c30.toml` and modules in
`src`, starting in `src/main.c30`.

```toml
[project]
name = "hello"

[dependencies]
shapes = { path = "../shapes" }
# or from Git: { git = "https://example.com/shapes.git", tag = "v1.0.0" }
```

`c30c build` compiles what changed to `target/debug/hello`. `c30c run`, `test`,
`check` and `clean` work the same way, and `--release` optimizes.
`--target=aarch64-linux` compiles for 64-bit ARM, `riscv64-linux` for RISC-V,
`arm-linux` for 32-bit ARM, and `--sanitize=address` or
`thread` helps to find mistakes in `unsafe` and C code. `c30c build --emit-makefile`
prints a Makefile that builds the project. `project.c30.lock` records the commits of
dependencies from Git, and `c30c update` looks for newer ones.

## Build it yourself

On Ubuntu 24.04:

```sh
sudo apt-get install llvm-18-dev clang-18 cmake ninja-build g++ python3
# optional, for more tests: gdb gcc-aarch64-linux-gnu gcc-riscv64-linux-gnu gcc-arm-linux-gnueabihf qemu-user
cmake -S . -B build -G Ninja && cmake --build build
ctest --test-dir build --output-on-failure
```

On macOS, `brew install llvm@18 cmake ninja` and add
`-DCMAKE_PREFIX_PATH="$(brew --prefix llvm@18)"` to the first `cmake`. The tests also
need `brew install gnu-sed make`, with the `libexec/gnubin` directories of both first in `PATH`.
`-DC30_STATIC=ON` makes a `c30c` that also runs on other machines, which is how
[the downloads](.github/workflows/downloads.yml) are built.

## License

[Apache License 2.0 with LLVM Exceptions](LICENSE)
(`Apache-2.0 WITH LLVM-exception`). Programs built with CC30 contain parts of its
standard library; the exception means you need not include this license or its notices with them.

## Compiler Repo Structure

```
src/support    source locations and diagnostics
src/syntax     lexer, parser, AST
src/legacy     import of C headers
src/sema       modules, types, inference, lowering to MIR, comptime interpreter
src/mir        the intermediate representation every later stage works on
src/analysis   ownership, null and borrow checks
src/codegen    LLVM IR and object files
src/driver     command line, projects and incremental builds
lib/           the prelude, embedded in the compiler
tests/run      programs with expected output; tests/fail: programs with expected errors;
               tests/project: projects and what c30c prints for them;
               tests/fmt: programs before and after c30c fmt
install.sh     installs a release; scripts/ has what makes and tests the downloads
examples/      programs that use SQLite, zlib and sockets through their C headers
```

## CC30 Compiler Repository Structure (Proposed) (Self-contained)
```
cc30/                          # Root of the compiler repo
├── rfcs/                      # All RFC documents
│   ├── RFC-0001-Overview.md
│   ├── RFC-0002-Lexical-Grammar.md
│   ├── ...
│   └── RFC-0014-Language-Evolution.md
│
├── src/                        # Compiler core source code
│   ├── compiler/               # Compiler internals
│   │   ├── lexer/
│   │   ├── parser/
│   │   ├── semantic/
│   │   ├── codegen/
│   │   ├── backend/            # Target-specific backends (x86, ARM, WASM)
│   │   └── main.cc30           # Compiler entry point
│   │
│   └── boot/                   # Compiler bootstrapping and prelude
│
├── lib/                        # Libraries (standard, optional, experimental)
│   ├── std/                     # Standard library (collections, I/O, string, etc.)
│   ├── alloc/                   # Allocators (global, arenas, pools)
│   ├── concurrency/             # Threading, atomics, synchronization
│   ├── diagnostics/             # Runtime diagnostics, profiling
│   ├── math/                    # Math utilities
│   ├── fs/                      # File system utilities / VFS
│   ├── net/                     # Networking (TCP/UDP, sockets)
│   ├── experimental/            # Optional or experimental libraries
│   └── third_party/             # External libraries packaged for C2030
│
├── tools/                       # CLI and developer tooling
│   ├── cc30-cli/               # Compiler CLI wrapper
│   │   └── main.cc30
│   ├── cc30-format/            # Code formatter (like clang-format)
│   ├── cc30-lint/              # Static analysis / linter
│   ├── cc30-debug/             # Debugger interface / runtime debugging hooks
│   ├── cc30-profiler/          # Runtime profiler & memory/ownership tracking
│   ├── cc30-langserver/        # Language server for IDE integration
│   └── cc30-pkg/               # Package manager for C2030 libraries
│
├── include/                     # Public headers for C interop / embedding
│
├── tests/                       # Unit, integration, and system tests
│   ├── compiler/                # Compiler internal tests
│   ├── lib/                     # Library tests
│   ├── examples/                # Sample C2030 code used for testing
│   └── kernel/                  # Kernel/embedded target tests
│
├── examples/                    # Example programs for users
│   ├── hello_world/
│   ├── fs_demo/
│   ├── concurrency_demo/
│   └── embedded_demo/
│
├── scripts/                     # Build scripts, CI/CD helpers
│   ├── build.sh
│   ├── test.sh
│   └── package.sh
│
├── docs/                        # Documentation
│   ├── getting_started.md
│   ├── compiler_architecture.md
│   ├── libraries.md
│   ├── tooling.md
│   └── migration_playbook.md   # From RFC 0010
│
├── benchmarks/                  # Performance tests and benchmarks
│
├── ci/                          # Continuous integration configuration
│
├── .gitignore
├── LICENSE
└── README.md
```

