# Decisions where the RFCs are silent or disagree

The compiler has to pick one behavior wherever two RFCs contradict each other or
none says what should happen. This lists each choice. Changing one is a change
to the language, so the RFC in question should be amended once it is confirmed.

## Contradictions

| # | Question | What the RFCs say | What the compiler does |
|---|---|---|---|
| 1 | Do moves need `move(x)`? | RFC-0004 §6.1: transfer must be explicit. RFC-0019: `let b = a;` moves. Many examples pass owned values plainly. | Using an owned value where ownership is required moves it. `move(x)` is accepted and means the same. |
| 2 | Are containers dropped automatically? | RFC-0004: release is explicit. RFC-0009: containers drop on scope exit, yet its example writes `defer drop(v)`. | Never automatic. Forgetting to release is a compile error (`E0422`). |
| 3 | Do deferred statements run on panic? | RFC-0004 §8.2: yes, during unwinding. RFC-0001 and RFC-0007: there is no unwinding. | No. A panic or trap prints a message and ends the process, or only its thread if that was started with `spawn`. |
| 4 | Is a trailing expression the return value? | RFC-0009, 0010 and 0012 end functions with `Ok(())`. RFC-0019 and others require `return`. | `return` is required. |
| 5 | How are exported symbols named? | RFC-0006: module prefix only. RFC-0012: a signature hash is appended. | `net_tcp_connect` for `connect` in `net.tcp`, no hash. `@link_name("x")` overrides the name of an `extern` function. |
| 6 | `@attr` or `#[attr]`? | RFC-0002 has `@packed` and `@aligned(8)`; RFC-0012, 0013 and 0014 use `#[align(8)]`. | Only `@attr`. |
| 7 | Is `let v = Vec::new(); v.push(1);` valid? | RFC-0019 §6 uses it. RFC-0015 and RFC-0020 say `let` cannot be borrowed mutably. | No. It has to be `var`. |
| 8 | Are uninitialized variables allowed? | RFC-0005 forbids reading them. RFC-0016 fills `T[N] a;` element by element. | Reading one is an error. Arrays of plain data start out zeroed, because element-wise initialization cannot be tracked. |
| 9 | Do conditions have to be `bool`? | RFC-0003 has no implicit conversions; RFC-0007 and 0016 test integers directly. | Conditions also accept integers and nullable pointers. |
| 10 | Does `?` convert errors? | RFC-0019 §10.3 says error types "must convert", but no RFC defines how. | Both error types must be identical. |
| 11 | Are ranges inclusive? | RFC-0018 patterns include both ends. Slices are not specified. | Patterns include both ends. `a[lo..hi]` excludes `hi`. |
| 12 | Rust-style syntax in some examples | `let mut`, `static mut` and `[u8; N]` in RFC-0009. | Rejected in favor of the grammar in RFC-0002 and 0015. |
| 13 | Is a lock released automatically? | RFC-0008: yes, when the guard goes out of scope. RFC-0004: release is explicit. | Yes. `let g = m.lock();` holds it until the block ends. This is the only thing released without being written down. |

## Gaps

**Pointers**
- There was no way to spell a raw pointer where the default is `@borrowed` or
  `@owned`, so there is a `@raw` qualifier. Dereferencing, indexing and casting
  raw pointers needs `unsafe`. Raw pointers are not checked for null.
- Defaults without a qualifier: parameters are `@borrowed`, return types are
  `@owned`, casts are `@raw`, and a local takes its ownership from its
  initializer. Fields, union payloads and statics must say it (RFC-0004).
- Taking an owned value out of a borrow is an error. `replace(&mut place, v)`
  is the way to do it.
- `free(p)` is an error while something `p` points to may still own memory, and
  so is overwriting an owned value behind a pointer or in an array.
- Lending a variable with `&mut` counts as giving it something to own, if its
  type can: whoever borrows it may store an owned value there. It then has to be
  released, even if it held null before.
- `drop(v)` releases anything that owns something: an owned pointer with what it
  points to, a struct without a `drop` of its own field by field in order, an
  array element by element. It is an error (`E0415`) for a value that owns
  nothing, except for a struct, number or array in generic code.
- A type whose `drop` is `unsafe` is never released automatically.
- Each `*` of a nested pointer takes one group of qualifiers, outermost first:
  `@mut @borrowed @owned Node**` is a mutable borrow of an owned pointer.
- `drop(xs)` releases every element of a fixed array. Single elements cannot be
  moved out, only taken with `replace`.
- `alloc<T>` is rejected if zeroed memory is not a valid `T`, for example when
  `T` holds a pointer that cannot be null.
- `Vec.push` and `HashMap.insert` release the new element if they fail for lack
  of memory, because their signatures cannot give it back. An element that the
  compiler cannot release, such as a `@move closure`, leaks in that case.
- Fields of `@packed` structs that need alignment cannot be borrowed.
- Different fields of a struct can be borrowed at the same time. RFC-0020 §9.1
  used to forbid that and has been amended. Array elements are not told apart by
  index, and a function that is given the struct still borrows all of it.

**Statements**
- `defer free(p)` is cancelled if `p` was moved before the scope ends.
- `free(p)`, deferred or not, counts as a use of the borrows stored in `*p`, so
  what they point to must be declared before the `defer`.
- `guard name = place else {...}` moves a whole variable and borrows a field.
- `match` borrows what it inspects. `match move x` consumes it.
- An arm written as a block has no value.
- `return`, without a value, can be an arm as `break` and `continue` can.
- There is no `? :` operator. `match c { true => a, false => b }` does that, and
  `?` after an expression passes on an error.
- `defer spawn_scoped(...)` is an error, because the threads of the block are
  joined before its deferred statements run.

**Types and values**
- `type X = f64` creates a distinct type for numbers and `bool`. For anything
  else it is another name for the same type.
- `i32[3][2]` reads left to right: two arrays of three.
- An enum needs an underlying type; without one it is `i32`, with a warning.
- A tagged union is a 32 bit tag followed by the payload.
- Signed overflow, division by zero, oversized shifts and invalid enum values
  trap. Unsigned arithmetic wraps. Float to integer casts saturate. `@wrap` and
  `@saturate` change this for a whole function.
- Array indexing and slicing accept any integer type and are bounds checked.
- `==` and `!=` compare the contents of `string` and `array<u8>`, in any
  combination. Other slices cannot be compared.
- `alloc` returns zeroed memory.

**Functions and modules**
- `impl Type { ... }` without a protocol defines methods. Those not marked
  `export` are private to the module.
- Struct fields are visible wherever the struct is, unless they are marked
  `private`. RFC-0006 had no such marker; it has now been added there.
- `(name)(x)` is a cast. Call a function held in a variable as `name(x)`.
- Members of a module are reached with `::`, as in `config::port()`.
- The body of a generic function is checked for each instance, so mistakes in
  one that is never used are not reported.
- `Numeric` and `Copy` are built-in protocols.
- `init` blocks run in dependency order before `main`. Calling a foreign
  function and touching a mutable `static` both need `unsafe`.
- Closures store up to 48 bytes of captures inside themselves, because the RFCs
  rule out hidden allocations but also want to return and store closures. What
  they may do with the captures is part of the type: `closure`, `@mut closure`,
  `@owned closure` (release with `drop`) and `@move closure` (runs once, holds
  no borrows, as `spawn` needs). RFC-0017 has been amended with the rules.
- A closure without captures is a function pointer.
- The body of a closure that can run again is checked as if it ran in a loop
  (RFC-0017 §7.2), because borrows that it stored in captured variables are still
  there.
- What a function stores behind a parameter, or a closure in a captured variable,
  counts as used until it is replaced (RFC-0020 §5.5). If a call in between may
  have stored a borrow there, going by its types, it is taken to have done so.
- `guard` is an ordinary name except at the start of a statement, because
  RFC-0008 names its lock guards that way.
- The `Callable` protocol of RFC-0017 §10 was dropped: closure types already
  hide what was captured.
- Every function follows the calling convention of C on the target (RFC-0012
  §4.1), so structs and unions pass by value between CC30 and C in both
  directions. A tagged union is a C struct of an `int` tag and a union. Fixed
  arrays and closures have no counterpart in C; `extern` functions cannot take
  them by value. x86-64, AArch64, 64-bit RISC-V and 32-bit ARM are supported, except on
  Windows.
- Code for RISC-V is for rv64gc with the lp64d calling convention, as Linux
  distributions use it. This is also so with `riscv64-none`, where clang itself
  would not use floating-point registers; C files are compiled to match.
- `arm` is ARMv7 with 32-bit `usize` and pointers. On Linux floating-point
  arguments have their own registers (`gnueabihf`). `arm-none` is `eabi` without
  any floating-point instructions. Division and floating-point numbers then call
  functions of the C compiler's own library, such as `__aeabi_idiv`, which the
  program has to link (`--link-lib=gcc`).
- An index wider than `usize` is checked before it is cut to 32 bits. A pointer
  can be cast to `u64` on every target, and back only from `usize` and types of
  its size.
- In imported headers `size_t` and `uintptr_t` are `usize`, and `ssize_t`,
  `ptrdiff_t` and `intptr_t` are `isize`, whatever C makes them from.
- On a Mac, `x86_64-macos` and `aarch64-macos` are targets too, and programs for
  them run on macOS 11 and later. Without `--target`, Apple's linker decides:
  programs need the version of this Mac, or `$MACOSX_DEPLOYMENT_TARGET` if that is
  set. Other systems cannot link for macOS. Locks and channels wait as on
  FreeBSD, and a shared library ends in `.dylib`.
- FreeBSD is compiled for, but programs have only been checked up to their object
  files. Linking needs `--sysroot` with a FreeBSD system. A thread that waits
  there sleeps for 50 microseconds and looks again, where Linux wakes it.

**Threads** (RFC-0008 has been amended with these)
- `spawn` returns a `Thread` that must be joined or detached. Nothing in a
  `@move closure` can be a borrow, so what it captures can always be sent.
  Raw pointers can be captured too; using them needs `unsafe` anyway.
- `spawn_scoped` threads are joined at the end of the nearest block that stands
  on its own or is a function body. Bodies of `if`, loops, `match` arms and
  `unsafe` do not count, so a loop can start several threads that run together.
- Two threads can share whatever two borrows can share. Only `atomic<T>` and
  `Mutex<T>` can change through a shared borrow.
- Safe code can use a `static` if its type is an `atomic`, a `Mutex`, or an
  array or struct of only those.
- A panicking thread releases its locks, which marks them: locking them again
  panics as well. It joins its scoped threads. What it owned leaks, and a
  `Sender` it held never closes.
- A second lock in the same function is a compile error, and one taken by a
  called function panics. `unsafe` code may hold several.
- A `Mutex` and a channel cannot contain borrows, and an atomic holds an
  integer, `bool` or `@raw` pointer.
- `fetch_add` and the other operations wrap. `compare_exchange` returns
  `Ok(old)` or `Err(actual)`.
- `thread_local` numbers, `bool`s, enums, functions and raw pointers can be read
  and written in safe code. Borrowing one, or using any other type, needs
  `unsafe`.
- There are no tuples, so `channel` returns a struct with the fields `sender`
  and `receiver`.
- Waiting uses futexes on Linux and short sleeps elsewhere.

## C headers and C files (RFC-0006, RFC-0010)

- "Legacy mode" is the C compiler: `.c` files on the command line are compiled
  by `$CC` and linked. CC30 does not implement C's rules itself.
- `import legacy "x.h"` needs clang at compile time (`$CLANG`, `clang-18` or
  `clang`). RFC-0006 lists how each C declaration is translated, and
  `c30c header x.h` prints the result.
- `_GNU_SOURCE` and other macros cannot be set yet; a small header that defines
  them and includes the real one does it.
- Files that import C headers may use names starting with `__`, which are
  otherwise reserved.
- A literal of a struct from a C header may leave out fields, which are then
  zero as in C. CC30 structs need all of them.
- `null` can be passed where a C function takes a function pointer. CC30
  function pointers are never null.
- A constant string can be passed where C expects `char*`. The compiler puts a
  zero byte behind every string literal. Other strings may not have one.
- `%s` prints a `@raw u8*` up to its zero byte, in `unsafe` code.

## Projects and separate compilation (RFC-0021 has been amended)

- `c30c build` compiles each module to its own object file, in parallel, and only
  if the module or an interface that it depends on changed. An optimized build
  compiles the program as a whole, so that functions of other modules can be
  inlined. That replaces LTO.
- A `.c30i` file is CC30 source. Generic and `comptime` functions keep their
  bodies, and the private declarations that they use stay private. Errors that
  name them still say so.
- Lines of an interface count in the file it was made from, because panic
  messages show them. Moving a generic function to another line therefore
  recompiles the modules that depend on it. Other functions can move freely.
- Each object file has its own copy of the generic instances it uses. Merging
  them by symbol name is only safe once the names are unique for each type.
- `init` blocks run when a CC30 `main` starts. A C program that links a CC30
  library does not run them.
- Dependencies have a `path` or come from a `git` repository. There is no central
  registry: it would need a service that someone runs, and Git hosts already do
  this job (RFC-0021 §16, questions 1 and 2).
- A dependency from Git names a `tag`, a `branch`, a `rev` (a complete hash) or
  nothing, which is the default branch. `path` is then inside the repository. Its
  own dependencies with a `path` may not leave it.
- `project.c30.lock` records the commit of each. Only the lock file of the project
  that is built counts. It changes when `project.c30.toml` asks for something else,
  or with `c30c update`. `--locked` makes a necessary change an error, for CI.
- `version` is checked against the manifest in the repository. It does not choose
  a tag.
- Copies are in `.c30cache/git`, so paths in messages and debug information are
  the same on every machine. `c30c clean` keeps them. Submodules are not fetched.

## Opaque structs and conditional imports (RFC-0006 has been amended)

- `struct X;` means that C defines `X`. CC30 modules hide the contents of their
  own types with private fields instead.
- RFC-0006 does not say what `feature("name")` checks. RFC-0014 has feature flags
  that must be enabled explicitly, so it is true for names given with `--feature`.
- `arch(...)`, `os(...)` and `feature(...)` work in every expression. The `#if`
  forms do not exist, as there is no preprocessor.

## Standard library (RFC-0009 has been amended with these)

- Everything is available without an import, like `Vec` and `Result` in the
  RFCs' examples. A module's own names and its imports come first.
- `File` has methods (`File::open`, `f.read(buf)`) instead of the functions
  `open`, `read`, `write` and `close`, which would be names in every program.
- Containers release what is in them when they are dropped. `drop` also works on
  a tagged union such as `Option<String>`.
- `HashMap` lookups return a pointer that may be null. Hashes are not seeded, so
  a program that hashes untrusted keys can be slowed down on purpose.
- `String` gives access to its text as `@borrowed array<u8>`. The type `string`
  has no lifetime, so it only ever refers to constants. A `string` converts to
  `@borrowed array<u8>` by itself.
- `format("...", args)` takes what `printf` takes and returns a
  `Result<String, StringError>`. The error is `Invalid` if the output is not
  UTF-8, for example because a precision cut a character in half. No format may
  contain `\0`, where C would silently stop.
- `String::from` and `append` stop the program if the constant they are given is
  not valid UTF-8 (`"\xFF"`). That is a mistake in the program, not in its input.
- An `Arena` lends its memory instead of returning `@owned` pointers, which
  would have to be freed one by one. `reset` needs every loan to have ended.
- A method that borrows `self` and returns a borrow returns a part of `self`
  (RFC-0020 §5.4), so the key given to `get` is free again after the call.
- Methods of library types that are not exported cannot be called.

## Allocators (RFC-0009 §4.2, RFC-0003 §11.3 and §11.4)

- RFC-0009 wanted allocators to return `@owned T*`. Such a pointer could be given
  to `free`, which would be wrong for any other allocator, and `T` would have to
  be valid when zeroed. So `Allocator` works with raw memory and is `unsafe`.
- Containers name their allocator in their type, as in Rust, instead of calling
  it through a pointer. `Vec<T>` costs nothing extra for it.
- RFC-0009 §11 asks for containers with a capacity set at compile time. That
  needed numbers as generic arguments and defaults, which RFC-0003 now has.
- `String` always uses the heap. Text in an arena can be built in a
  `Vec<u8, @borrowed Arena*>`.
- `make<4>()` and `f(i < 4, j > (k))` start alike. A list whose last argument is
  a number and that is followed by `(` is a list of generic arguments.
- A call may store an argument behind another one only if the types allow it:
  after `v.extend(&xs)` a `Vec<i32, @borrowed Arena*>` cannot hold a borrow of
  `xs`. An `Arena` and raw memory can contain any type.
- `&[1, 2]` takes its element type from where it is used, as `[1, 2]` does.

## Debug information (RFC-0021 §6.2)

- `-g` adds DWARF, at every optimization level. Without it there is none, and
  `-g` also applies to `.c` files compiled along.
- There is no DWARF language code for CC30, so programs are marked as C and
  values are shown with C syntax. Types and functions keep their CC30 names, such
  as `i32`, `Pair<i8, bool>` and `Node::sum`.
- A tagged union appears as its `tag` and a `payload` with one part per variant.
  `string` and `array<T>` appear as `data` and `length`.
- Library functions carry no debug information, so `step` goes over them.

## Protocols called through pointers (RFC-0015 §5.5)

- A pointer to a `@dynamic` protocol holds the address of a value and the
  address of a table with its functions, so it is 16 bytes long. A pointer to a
  value converts to it by itself and keeps its ownership and mutability.
- Every function of the protocol takes `self` by pointer, is not generic and
  mentions `Self` nowhere else. This is checked where the protocol is declared
  (`E0508`), not where it is first used.
- `drop(p)` releases an `@owned` pointer to a protocol: what the value owns, by
  its `drop` method or field by field, and then its memory. `free(p)` is an error
  because it could not tell whether the value still owns something.
- A value that contains borrows does not convert (`E0509`). The protocol type
  has no way to say how long they last. Generic functions accept such values.
- The protocol type satisfies a bound on the same protocol, and `impl Shape`
  adds functions to it.
- A function of a protocol may be `unsafe`, and is then `unsafe` in every
  implementation. One that is not cannot have an `unsafe` implementation.
- C has no counterpart of these pointers, so `extern` functions cannot take them.

## Formatter and documentation (RFC-0021 §11, §12)

- `c30c fmt` decides spaces and indentation alone, and line breaks together with
  the author, as gofmt does. Statements get their own lines, `{` stays on the
  line before it, and there is at most one empty line in a row. A block written
  on one line stays so if it fits in 100 characters.
- A list whose first item starts on a new line gets its closing bracket on a new
  line and a comma before it. In a list on one line that comma goes away. Other
  breaks between items are kept, so tables of numbers keep their rows.
- A longer line is broken at the outermost block or list, one item per line,
  then at `||` or `&&`. Arithmetic and strings are left as they are.
- Comments at the end of adjacent lines stay aligned if they were.
- Names are not changed, so the naming rules of §12.1 are for the author.
- A file with syntax errors is left alone. The result is compared with the
  original before it is written: only spaces and those commas may differ.
- `c30c doc` needs the source to parse, not to compile. It lists what a module
  exports, with or without a comment. A `///` comment before `module` describes
  the module. Private fields are only mentioned.
- A reference such as [`connect`] also finds [`Type::method`], [`module`] and
  [`module.name`]. One that leads nowhere is a warning.

## Makefiles (RFC-0021 §13.1)

- `c30c build --emit-makefile` prints a Makefile for GNU make that builds the
  same program or library as `c30c build` with the other options given. It calls
  `c30c` for each module, so `make -j` works and only what changed is compiled.
  With `--release` all modules are compiled at once, as in `c30c build`.
- Its object files are in `.c30cache/make`, apart from those of `c30c build`.
- The Makefile does not notice new modules, new imports or a changed
  `project.c30.toml`. It has to be made again then, as its first lines say.
- After a change that leaves a module's interface as it was, `make -q` keeps
  saying that something is to be done, although `make` then compiles nothing.
- `--root` may be given more than once. Modules are looked up in that order.

## Error codes

`E01xx` syntax, `E02xx` tokens, `E03xx` types and names, `E04xx` ownership,
`E05xx` protocols, `E06xx` modules, `E07xx` functions and `Result`, `E08xx`
unsafe code and threads, `E16xx` compile-time code, `E17xx` closures, `E18xx` patterns, `E20xx` borrows. Warnings
start with `W`.
