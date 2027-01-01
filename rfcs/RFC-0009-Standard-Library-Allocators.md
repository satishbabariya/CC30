# RFC 0009

## Standard Library & Allocators

**Status:** Draft
**Category:** Language Core
**Edition:** 2030
**Author:** C 2030 Working Group
**Last Updated:** 2026-01-27

---

## 1. Abstract

C 2030 introduces a **modern standard library** and **allocator framework** designed for:

* Predictable, auditable memory management
* Tight integration with ownership and lifetimes (RFC 0004)
* Kernel and embedded system friendliness
* Minimal runtime overhead
* Explicit error handling (RFC 0007)

This RFC formalizes:

* Core data types
* Memory allocation primitives
* Container libraries
* File, IO, and string abstractions
* Interaction with ownership and concurrency

---

## 2. Motivation

Classic C standard library suffers from:

* Implicit memory ownership (`malloc`/`free`)
* Unchecked error handling (`fopen`, `strtol`)
* Unsafe string and container APIs
* Inconsistent cross-platform behavior

C 2030 seeks:

1. Safe and explicit memory ownership
2. Integrable error handling (`Result<T, E>`)
3. Deterministic performance
4. Kernel / embedded friendly design

---

## 3. Design Principles

1. **Ownership-aware API** — Allocated memory is `@owned`
2. **Explicit deallocation** — No hidden GC or leaks
3. **Typed errors** — All fallible operations return `Result<T, E>`
4. **Modular design** — Only exported symbols are available
5. **Zero-cost abstractions** — No runtime overhead in safe code

---

## 4. Memory Allocators

### 4.1 Global Allocator

```c
fn alloc<T>(usize count) -> Result<@owned T*, MemError>;
fn dealloc<T>(@owned T* ptr, usize count);
```

* `alloc` returns `@owned` pointer
* Ownership is explicit and checked
* Errors are returned via `Result`

Example:

```c
@owned i32* buffer = alloc<i32>(1024)?;
dealloc(buffer, 1024);
```

---

### 4.2 Custom Allocators

Custom allocators implement:

```c
protocol Allocator {
    unsafe fn alloc<T>(@borrowed Self* self, usize count) -> Result<@raw T*, MemError>;
    unsafe fn resize<T>(@borrowed Self* self, @raw T* ptr, usize old, usize count) -> Result<@raw T*, MemError>;
    unsafe fn dealloc<T>(@borrowed Self* self, @raw T* ptr, usize count);
}
```

* Users may provide **arena allocators**, **pools**, or **bump allocators**
* The default allocator `Heap` uses the system heap (`malloc`/`free`)
* The functions work with raw memory that is not initialized, so they are
  `unsafe` and return `@raw` pointers. `free` releases only what the global
  `alloc` returned
* `count` is never 0. Memory has to be aligned for `T`, and `dealloc` and
  `resize` get the `count` it was allocated with
* If `resize` fails, the old memory stays valid
* `move_to_new(allocator, ptr, old, count)` is a `resize` for allocators that
  cannot grow memory in place
* A container stores its allocator. An allocator that is shared, such as an
  `Arena`, is implemented for the pointer: `impl Allocator for @borrowed Pool*`.
  The container is then a borrow of the allocator and cannot outlive it

```c
let arena = Arena::new(4096)?;
defer drop(arena);
var v = Vec::new_in(&arena);      // Vec<i32, @borrowed Arena*>
defer drop(v);
v.push(1)?;
```

---

### 4.3 Stack and Arena Allocators

```c
impl Arena {
    fn new(usize size) -> Result<Arena, MemError>;
    unsafe fn from_buf(@mut @borrowed array<u8> buffer) -> Arena;
    fn alloc<T: Copy>(@borrowed Self* self, usize count, T fill) -> Result<@mut @borrowed array<T>, MemError>;
    fn used(@borrowed Self* self) -> usize;
    fn reset(@mut @borrowed Self* self);
    fn drop(Self self);
}
```

* Lifetime of allocated memory bound to **arena lifetime**: it is a borrow of the
  arena, so `reset` and `drop` are errors while any of it is still used
* Values that own memory cannot be stored in an arena, because nothing would
  release them
* Several threads can allocate from the same arena
* Perfect for temporary allocations in kernel or embedded loops

---

## 5. Containers

C 2030 provides **ownership-aware containers**.

### 5.1 Dynamic Array

```c
struct Vec<T, A: Allocator = Heap> {
    @owned T*? ptr;
    usize length;
    usize capacity;
    A allocator;
}
```

* `Vec::new()` uses the system heap and `Vec::new_in(allocator)` any other
  allocator
* Automatically resizes using the allocator
* `drop` releases the elements and the memory. As for every owned value, the
  compiler reports a vector that goes out of scope without it
* `push`, `pop`, `get` enforce lifetime and ownership rules

Example:

```c
var v = Vec<i32>::new();
defer_on_err drop(v);
v.push(10)?;
v.push(20)?;
drop(v);
```

---

### 5.2 Hash Map

```c
struct HashMap<K, V, A: Allocator = Heap> { ... }

impl<K: Hashable + Comparable, V> HashMap<K, V> {
    fn new() -> HashMap<K, V>;
}

impl<K: Hashable + Comparable, V, A: Allocator> HashMap<K, V, A> {
    fn new_in(A allocator) -> HashMap<K, V, A>;
    fn len(@borrowed Self* self) -> usize;
    fn is_empty(@borrowed Self* self) -> bool;
    fn insert(@mut @borrowed Self* self, K key, V value) -> Result<Option<V>, MemError>; // the old value
    fn get(@borrowed Self* self, @borrowed K* key) -> @borrowed V*?;
    fn get_mut(@mut @borrowed Self* self, @borrowed K* key) -> @mut @borrowed V*?;
    fn contains(@borrowed Self* self, @borrowed K* key) -> bool;
    fn remove(@mut @borrowed Self* self, @borrowed K* key) -> Option<V>;
    fn each(@borrowed Self* self, @mut closure(@borrowed K*, @borrowed V*) -> void f);
    fn each_mut(@mut @borrowed Self* self, @mut closure(@borrowed K*, @mut @borrowed V*) -> void f);
    fn clear(@mut @borrowed Self* self);
    fn drop(Self self);
}
```

* The map owns its keys and values, and releases them with `clear` and `drop`
* Insertion reports a lack of memory; a lookup returns null for a missing key
* The order of the entries is not specified

---

### 5.3 Strings

```c
struct String { ... }   // a Vec<u8> that is always valid UTF-8

impl String {
    fn new() -> String;
    fn from(string text) -> Result<String, MemError>;
    fn from_utf8(@borrowed array<u8> bytes) -> Result<String, StringError>;
    fn len(@borrowed Self* self) -> usize;                 // in bytes
    fn is_empty(@borrowed Self* self) -> bool;
    fn as_bytes(@borrowed Self* self) -> @borrowed array<u8>;
    fn append(@mut @borrowed Self* self, string text) -> Result<(), MemError>;
    fn append_string(@mut @borrowed Self* self, @borrowed String* other) -> Result<(), MemError>;
    fn push(@mut @borrowed Self* self, u32 character) -> Result<(), MemError>;
    fn clone(@borrowed Self* self) -> Result<String, MemError>;
    fn equals(@borrowed Self* self, @borrowed array<u8> other) -> bool;
    fn starts_with(@borrowed Self* self, @borrowed array<u8> prefix) -> bool;
    fn ends_with(@borrowed Self* self, @borrowed array<u8> suffix) -> bool;
    fn find(@borrowed Self* self, @borrowed array<u8> part) -> Option<usize>;
    fn clear(@mut @borrowed Self* self);
    fn drop(Self self);
}

format("%d of %d", 1, 2)      // Result<String, StringError>, with the rules of printf.
                             // Invalid if the output is not UTF-8
fn is_utf8(@borrowed array<u8> bytes) -> bool;
fn parse_int(@borrowed array<u8> text) -> Result<i64, ParseError>;
```

A `string` can be passed where `@borrowed array<u8>` is expected.

* UTF-8 by default
* Memory managed via allocator
* Provides concatenation, slicing, and formatting
* Error handling integrated

```c
let s = String::from_utf8(buf)?; // propagates error
```

---

## 6. File I/O

C 2030 standard library provides **ownership-aware file handles**:

```c
struct File { ... }   // owns an open file, so it has to be closed
enum FileMode { Read, Write, Append, ReadWrite }

impl File {
    fn open(@borrowed array<u8> path, FileMode mode) -> Result<File, IOError>;
    unsafe fn from_fd(i32 fd) -> File;
    fn fd(@borrowed Self* self) -> i32;
    fn read(@borrowed Self* self, @mut @borrowed array<u8> buf) -> Result<usize, IOError>;
    fn read_all(@borrowed Self* self) -> Result<Vec<u8>, IOError>;
    fn write(@borrowed Self* self, @borrowed array<u8> data) -> Result<usize, IOError>;
    fn write_all(@borrowed Self* self, @borrowed array<u8> data) -> Result<(), IOError>;
    fn close(Self self);
}
```

* `Write` empties the file first and `Append` adds to its end. All modes except
  `Read` create a missing file

* Ownership guarantees safe closing
* Error handling via `Result`
* Compatible with kernel and embedded file abstractions

---

## 7. Memory Safety Integration

* All allocations produce `@owned` pointers
* `defer` ensures automatic cleanup in scope exit
* Containers drop automatically on scope exit
* Borrowed references cannot escape container lifetime

```c
fn example() -> Result<(), MemError> {
    @owned Vec<i32> v = Vec::new();
    defer drop(v);
    v.push(42)?;
    Ok(())
}
```

---

## 8. Error Propagation

* All fallible APIs return `Result<T, E>`
* Standard library uses **typed errors**:

```c
enum IOError { NotFound, PermissionDenied, Unknown }
enum MemError { OutOfMemory, InvalidFree }
```

* Error handling integrates with `?` operator (RFC 0007)
* `Option` has the methods `is_some`, `is_none`, `expect`, `unwrap`, `unwrap_or`,
  `map` and `ok_or`; `Result` has `is_ok`, `is_err`, `expect`, `unwrap`,
  `unwrap_or`, `ok`, `map` and `map_err`. They release whatever they discard

---

## 9. Thread-Safe Allocators

* Default allocator is **thread-safe**
* Arena and pool allocators can be single-threaded for performance
* Compiler enforces **ownership and lifetimes** to prevent data races (RFC 0008)

---

## 10. Compatibility & Legacy C

* Standard library provides **wrappers** for C functions:

```c
fn malloc(usize) -> Result<@owned u8*, MemError>;
fn free(@owned u8* ptr);
```

* Legacy C code may be imported as modules
* Wrappers translate unsafe memory usage into ownership-aware APIs

---

## 11. Kernel and Embedded Considerations

* All allocations can be statically sized or arena-backed
* No hidden global state
* `FixedVec<T, N>` is a vector with a **compile-time capacity**. Its elements are
  stored in the struct itself, so it never allocates. It has the methods of
  `Vec`; `push` and `extend` return `MemError::OutOfMemory` when it is full

Example:

```c
static u8[4096] arena_buf = [0];

fn setup() {
    unsafe { let a = Arena::from_buf(&mut arena_buf); }   // nothing else may use arena_buf
}
```

```c
var events = FixedVec<Event, 32>::new();
events.push(e)?;
```

* Deterministic allocation and deallocation

---

## 12. Comparison Table

| Feature                    | C 2030 | C | C++ | Rust | Zig |
| -------------------------- | ------ | - | --- | ---- | --- |
| Ownership-aware memory     | ✅      | ❌ | ✅   | ✅    | ✅   |
| Error-aware allocators     | ✅      | ❌ | ⚠️  | ✅    | ✅   |
| Thread-safe default        | ✅      | ❌ | ⚠️  | ✅    | ⚠️  |
| Scoped resource cleanup    | ✅      | ❌ | ✅   | ✅    | ✅   |
| Kernel / embedded friendly | ✅      | ✅ | ⚠️  | ⚠️   | ✅   |

---

## 13. Summary

C 2030’s **standard library and allocator system**:

* Provides **ownership-aware memory management**
* Integrates **typed error handling**
* Provides **safe, deterministic containers**
* Supports **thread-safe and arena-based allocation**
* Enables **kernel and embedded-grade abstractions**
* Avoids hidden runtime overhead

This RFC completes the foundation for **safe, modern, auditable C programming**.

---

Next RFCs could include:

* **RFC 0010 — Linux Kernel Migration Playbook**
* **RFC 0011 — Language Tooling & Static Analysis**
* **RFC 0012 — ABI & Linker Contracts**

