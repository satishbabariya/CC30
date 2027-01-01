# RFC 0006 — Modules & Visibility

*C 2030 Language Specification*

---

## Status

**Draft**

## Author(s)

C 2030 Working Group

## Target

C 2030 Compiler & Toolchain

## Motivation

C’s historical compilation model is built around **textual inclusion** (`#include`) and **global symbol visibility**. This leads to:

* ODR-like violations without diagnostics
* Header / source duplication and divergence
* Macro pollution across translation units
* Slow, order-dependent builds
* Unclear API boundaries

Modern systems (Linux kernel, embedded firmware, kernels, runtimes) need:

* Explicit dependency graphs
* Fast incremental builds
* Clear ABI and API boundaries
* Zero-overhead abstractions

C 2030 introduces **first-class modules** while preserving C’s performance, link model, and interoperability.

---

## Goals

1. Eliminate textual headers as the primary interface mechanism
2. Provide **explicit visibility and exports**
3. Preserve predictable object layout and ABI
4. Enable fast compilation and tooling
5. Maintain compatibility with existing C and linker models

---

## Non-Goals

* No runtime module loading (handled externally)
* No reflection or RTTI
* No mandatory namespaces for C legacy code
* No dependency on C++ modules or toolchains

---

## Core Concepts

### Module

A **module** is the fundamental compilation and encapsulation unit.

Each module defines:

* Its exported interface
* Its private implementation
* Its dependencies

---

## Module Declaration

```c
module net.ipv4;
```

Rules:

* Must appear at the top of the file
* One module per source file
* Module names are hierarchical identifiers

---

## Exporting Symbols

### Explicit Export

```c
export struct ip_header {
    u8  version;
    u8  ihl;
    u16 length;
};

export int ipv4_send(packet_t *pkt);
```

Rules:

* Only explicitly `export`ed symbols are visible outside the module
* Unexported symbols are module-private

---

### Private Struct Fields

A field marked `private` can be reached only inside the module that declares the struct:

```c
module collections.buffer;

export struct Buffer {
    private @owned u8*? data;
    private usize capacity;
    usize length;               // visible wherever Buffer is
}
```

Rules:

* Fields are visible by default, so that plain data structs keep working as in C
* Outside the module, a private field cannot be read, written, borrowed or matched
* A struct with a private field cannot be built with a literal outside its module. The module exports a function for that
* A pattern outside the module does not have to mention private fields
* `private` does not change the layout of the struct

Rationale: `unsafe` code often depends on an invariant, such as `length <= capacity`. Without private fields, safe code in any other module could break it.

Zeroed memory is the one exception: `alloc<T>` can create a `T` whose fields are all zero, so a struct that is valid when zeroed must treat that as a meaningful state.

---

## Importing Modules

```c
import net.ipv4;
import crypto.sha256;
```

Rules:

* Imports are **semantic**, not textual
* Import order has no semantic meaning
* Cyclic imports are forbidden (compile-time error)

---

## Visibility Rules

| Symbol Type | Default Visibility |
| ----------- | ------------------ |
| Functions   | Private            |
| Structs     | Private            |
| Enums       | Private            |
| Globals     | Private            |
| Macros      | Private            |
| Types       | Private            |

Visibility must be **explicitly elevated** using `export`.

---

## Private Symbols

Symbols not marked `export`:

* Are invisible to other modules
* Cannot be referenced, even via `extern`
* May be renamed or eliminated freely by the compiler

```c
static int fast_checksum(...); // module-private
```

---

## Replacing Headers

### Legacy Model

```c
// ipv4.h
struct ip_header;
int ipv4_send(...);
```

### C 2030 Model

```c
module net.ipv4;

export struct ip_header { ... };
export int ipv4_send(...);
```

No duplication. No `#ifdef`. No macro leakage.

---

## Macros and Modules

### Macro Containment

* Macros are **module-local by default**
* Macros do NOT leak across module boundaries
* **Implementation:** The compiler preprocesses each module independently. Macro definitions from one module are not visible during preprocessing of another module, even if imported. This differs from C's textual `#include` model.

```c
#define PAGE_SHIFT 12 // private to this module
```

In new C 2030 code, prefer `comptime` constants over macros (see RFC-0016):

```c
comptime usize PAGE_SHIFT = 12;  // preferred
```

### Exported Macros (discouraged, legacy only)

```c
export macro PAGE_SHIFT 12;
```

Rules:

* Exported macros must be explicitly declared
* Tooling must warn on exported macros
* New code should use `comptime` (RFC-0016) instead

---

## Module Initialization

Optional module initializer:

```c
module fs.vfs;

init {
    register_filesystem(&vfs);
}
```

Rules:

* Runs before `main()`
* Execution order follows dependency DAG (topological sort; dependees initialize before dependents)
* No global constructor ordering hacks
* At most **one** `init` block per module
* `init` blocks may access module-private symbols
* `init` blocks **may fail** by returning `Result<(), E>` — failure aborts program startup with a diagnostic
* `init` blocks must not spawn threads or perform unbounded I/O

---

## ABI & Linking Model

* Modules compile to standard object files
* Exported symbols map directly to linker symbols
* No name mangling beyond module prefixing

Example linker symbol:

```
net_ipv4_ipv4_send
```

ABI remains stable and inspectable.

---

## Forward Declarations

Forward declaration across modules is **not allowed**.

```c
// ❌ illegal
extern struct ip_header;
```

Rationale:

* Prevents type mismatches
* Forces explicit dependency declaration

---

## Conditional Compilation

Modules replace most `#ifdef` usage. In new code, prefer `comptime` (RFC-0016) over preprocessor directives:

```c
// Preferred: comptime conditional compilation
comptime if (ARCH == Architecture::x86_64) {
    import arch.x86;
}

// Legacy: preprocessor conditional (transitional only)
#if arch(x86_64)
import arch.x86;
#endif
```

### Built-in Platform Predicates

The following predicates are available in both `#if` and `comptime if`:

* `arch(x86_64)`, `arch(aarch64)`, `arch(riscv64)` — CPU architecture
* `os(linux)`, `os(none)` — target operating system
* `feature("name")` — compiler feature check (see RFC-0014)

---

## Header Interoperability (Transitional)

Legacy headers may be imported:

```c
import legacy "linux/list.h";
```

Rules:

* Legacy imports are isolated
* Symbols must be explicitly re-exported to escape

---

## Linux Kernel Impact (Illustrative)

### Today

* `include/linux/*.h`
* Widespread macro leakage
* Implicit dependencies

### With C 2030

```
kernel/
 ├── mm/
 │   ├── module mm.page
 │   ├── module mm.vma
 ├── net/
 │   ├── module net.ipv4
 │   ├── module net.tcp
```

Benefits:

* Compile-time dependency validation
* Faster incremental builds
* Cleaner subsystem boundaries

---

## Tooling Benefits

* IDE symbol resolution without preprocessing
* Accurate dependency graphs
* Deterministic builds
* Cacheable module interfaces

---

## Comparison Snapshot

| Feature           | C 2030 | Rust | Zig | C3 |
| ----------------- | ------ | ---- | --- | -- |
| Explicit exports  | ✅      | ✅    | ✅   | ✅  |
| Headerless        | ✅      | ✅    | ✅   | ✅  |
| Macro containment | ✅      | ❌    | ❌   | ❌  |
| ABI transparency  | ✅      | ❌    | ✅   | ✅  |
| Kernel-friendly   | ✅      | ⚠️   | ⚠️  | ⚠️ |

---

## Open Questions

1. Should re-exports be allowed?
2. Should module aliasing exist?
3. Should module versioning be language-level or tooling-level?

---

## Summary

C 2030 modules:

* Eliminate header hell
* Enforce encapsulation
* Preserve C’s zero-cost model
* Scale to kernel-level systems

They modernize C **without turning it into C++ or Rust**.

