# RFC 0008

## Concurrency & Atomics

**Status:** Draft
**Category:** Language Core
**Edition:** 2030
**Author:** C 2030 Working Group
**Last Updated:** 2026-03-23

---

## 1. Abstract

C 2030 introduces a **first-class concurrency and atomic model** designed to:

* Enable **deterministic multithreading**
* Integrate with **ownership and memory safety rules** (RFC 0004)
* Eliminate **data races** in safe code
* Provide **fine-grained control** in `unsafe` code
* Preserve **low-level kernel and embedded semantics**

This RFC specifies:

* Threads & tasks
* Atomic types and operations
* Memory ordering
* Synchronization primitives
* Concurrency safety rules

---

## 2. Motivation

Traditional C concurrency is:

* Unstructured (POSIX threads)
* Data-race-prone
* Compiler optimizations often break assumptions
* No ownership or lifetime integration

C 2030 ensures:

* Safe defaults (`safe` code is race-free)
* Predictable memory models
* Full control in `unsafe` code
* Auditability for kernel-level correctness

---

## 3. Threads & Tasks

### 3.1 Thread Creation

```c
fn spawn(closure() -> void @move run) -> Thread;
```

* Takes a **move-capture closure** (see RFC-0017) — all captured variables are moved into the closure
* Returns a **handle** that owns the thread: it must be joined or detached
* Thread runs independently

Example:

```c
let t = spawn(move || {
    printf("Hello from thread\n");
});
```

The `move` keyword ensures no `@borrowed` references escape to the new thread (RFC-0004 §7, RFC-0017 §6). A value that contains no borrows is **sendable**. `@raw` pointers are sendable because using them needs `unsafe` in any case.

---

### 3.2 Thread Join

```c
t.join(); // waits for completion
```

* Ensures thread’s resources are cleaned
* Returns `Result<(), ThreadError>`: `Err(ThreadError::Panic)` if the thread panicked

```c
t.detach(); // lets it run on its own
```

* A detached thread is stopped when `main` returns

---

### 3.3 Scoped Threads

```c
fn scoped_example(@mut @borrowed i32* data) {
    spawn_scoped(mut || {
        *data += 1; // safe, cannot escape scope
    });
} // joined here
```

* Scoped threads enforce **lifetime constraints**
* Borrowed data cannot escape thread
* Compiler guarantees memory safety

`spawn_scoped` takes a `@mut closure() -> void`, or a `@move closure` that gives away what it captured. The thread is joined when the **enclosing block** ends, before anything else the end of the block does. The enclosing block is the nearest function or closure body, or `{ ... }` statement. A deferred statement runs after that join, so `defer spawn_scoped(...)` is an error (`E0806`) and `defer { spawn_scoped(...); }` is fine. The bodies of `if`, `match`, `unsafe` and loops are not enclosing blocks, so a loop can start threads that run side by side:

```c
{
    for (var usize i = 0; i < 4; i++) {
        spawn_scoped(|| count(&hits));
    }
} // all four are joined here
printf("%d\n", load(hits));
```

The closure's borrows last until that point. Two threads that change the same variable, or the parent reading it too early, are therefore ordinary borrow errors (RFC-0020). If a scoped thread panics, the block panics after joining the others.

---

## 4. Atomics

C 2030 introduces **first-class atomic types**:

```c
atomic<i32> counter;
```

* Atomic operations are **memory-safe**
* Default memory ordering is **sequentially consistent**
* Explicit orderings are available

---

### 4.1 Supported Types

| Atomic Type    | Backing Type    |
| -------------- | --------------- |
| `atomic<u8>`   | 8-bit unsigned  |
| `atomic<i32>`  | 32-bit signed   |
| `atomic<u64>`  | 64-bit unsigned |
| `atomic<bool>` | boolean         |
| `atomic<@raw T*>` | raw pointer |

Every other integer type works as well.

* Atomic structs, floats, and owned or borrowed pointers are **unsupported** (use locks)
* An atomic is initialized with a plain value: `atomic<i32> counter = 0;`
* An atomic cannot be copied, only borrowed or moved
* Atomic operations work through a shared borrow, and on a `static` without `unsafe`

---

### 4.2 Operations

```c
load(a)           // atomic read
store(a, val)     // atomic write
fetch_add(a, val) // atomic addition
exchange(a, val)  // stores val, returns the old value
fetch_sub, fetch_and, fetch_or, fetch_xor
compare_exchange(a, expected, desired) // CAS
```

`a` is an atomic variable or a pointer to one. The `fetch_` functions return the old value and wrap on overflow. `compare_exchange` returns `Result<T, T>`: `Ok(old)` if it stored `desired`, `Err(actual)` if it did not.

Optional memory order:

```c
load(a, Relaxed);
store(a, Release);
fetch_add(a, AcquireRelease);
```

---

## 5. Memory Ordering

C 2030 supports standard memory orderings:

| Ordering               | Semantics                                             |
| ---------------------- | ----------------------------------------------------- |
| Relaxed                | No ordering guarantees, atomic only                   |
| Acquire                | Prevents later reads/writes from moving before load   |
| Release                | Prevents earlier reads/writes from moving after store |
| AcquireRelease         | Combines acquire and release semantics                |
| SequentiallyConsistent | Full global ordering                                  |

Rules:

* Safe code defaults to **SequentiallyConsistent**
* **Acquire**, **Release**, and **AcquireRelease** orderings are allowed in safe code — they provide sufficient guarantees to prevent data races
* **Relaxed** ordering is allowed only in `unsafe` — it provides no ordering guarantees beyond atomicity, which can lead to subtle correctness bugs
* A `load` cannot be Release or AcquireRelease, and a `store` cannot be Acquire or AcquireRelease
* The ordering has to be written out at the call
* Compiler may reorder non-atomic accesses respecting ownership & lifetime

---

## 6. Locks & Mutexes

### 6.1 Mutex

```c
struct Mutex<T> {
    private atomic<i32> state;
    private atomic<bool> poisoned;
    private T data;
}

static Mutex<i32> total = Mutex::new(0);
```

* Lock is **scoped**:

```c
let guard = mutex.lock(); // @mut @borrowed T*
*guard += 1;
```

* Unlock occurs at the end of the block that declares the guard. Borrows of the data cannot be used after that.
* `lock()` may only be used to initialize a variable, so that it is always visible how long the lock is held
* `mutex.with(|v| *v += 1)` holds the lock for one call
* `mutex.into_inner()` consumes the mutex and returns the data
* `T` cannot contain borrows
* If a thread panics while it holds the lock, every later `lock()` panics too

---

### 6.2 Spinlocks

* Provided for low-level kernel or embedded use
* Only in `unsafe` code: `SpinLock::new()`, `acquire()` and `release()`

---

### 6.3 Deadlock Prevention

* Safe code prohibits nested lock acquisition: within one function it is a compile error, and a function that is called while its caller holds a lock panics if it takes another
* `unsafe` code may acquire multiple locks, responsibility is on programmer

---

## 7. Channels & Message Passing

Optional lightweight channels:

```c
fn channel<T>(usize capacity) -> Channel<T>; // has the fields `sender` and `receiver`
```

* `Sender` and `Receiver` own their end and are released with `drop`
* `tx.clone()` makes another sender
* Blocking: `tx.send(v)` returns `Err(v)` once the receiver is gone, `rx.recv()` returns `None` once the channel is empty and every sender is gone
* Non-blocking: `tx.try_send(v)` and `rx.try_recv()` return an error that tells "full" or "empty" from "closed"
* Messages cannot contain borrows
* Messages are **moved**, enforcing ownership rules

---

## 8. Data Race Rules

* Safe code is **race-free by design**

* Compiler enforces:

  1. Only immutable data, atomics and mutexes may be shared across threads
  2. Borrowed pointers cannot escape thread boundaries, except into scoped threads
  3. Mutating shared state requires atomic or lock protection

* Unsafe code allows data races but **requires explicit `unsafe` block**

---

## 9. Thread-Local Storage

```c
thread_local u32 counter;
```

* Initialized at thread start
* Not visible to other threads
* Lifetime bound to thread
* Starts out as zero if no value is given
* Numbers, `bool`, enums, functions and raw pointers can be read and written in safe code. Borrowing a thread-local variable, or using one of another type, needs `unsafe`.

---

## 10. Integration with Ownership & Lifetimes

* Ownership prevents **dangling references** across threads
* `@borrowed` pointers cannot escape threads
* `@owned` resources must be moved or consumed by threads

Example:

```c
fn process(@owned Buffer* buf) {
    spawn(move || {
        consume(buf); // ownership transferred
    }).detach();
}
```

---

## 11. Panics in Multithreaded Code

* Panic inside a thread triggers **defined trap** for that thread
* Join returns `Err(ThreadError::Panic)`
* Does **not abort the process** unless main thread panics
* There is no unwinding: deferred statements do not run and what the thread owned is not released. Its locks are released and marked (§6.1), and its scoped threads are joined.

---

## 12. Legacy C Interoperability

* POSIX threads can be wrapped using `unsafe spawn`
* Atomic operations map to `stdatomic.h` primitives
* Compiler provides verification for `safe` thread usage

---

## 13. Compiler Enforcement

* Safe code: data race-free, atomic-only shared mutation, scoped threads only
* Unsafe code: warnings on potential races, but compilation allowed
* Lifetime checker ensures no cross-thread dangling pointers

---

## 14. Comparison Table

| Feature               | C 2030 | Rust | Zig | C  |
| --------------------- | ------ | ---- | --- | -- |
| Safe threads          | ✅      | ✅    | ⚠️  | ❌  |
| Atomic types          | ✅      | ✅    | ✅   | ⚠️ |
| Memory ordering       | ✅      | ✅    | ✅   | ⚠️ |
| Scoped threads        | ✅      | ✅    | ⚠️  | ❌  |
| Ownership integration | ✅      | ✅    | ⚠️  | ❌  |

---

## 15. Summary

C 2030 concurrency:

* Provides **thread-safety in safe code by default**
* Integrates **atomics, locks, channels, and thread-local storage**
* Enforces **lifetime and ownership rules** across threads
* Preserves **kernel and embedded low-level control** in `unsafe`
* Provides **auditable, deterministic multithreading**

---

Next RFCs would include:

* **RFC 0009 — Standard Library & Allocators**
* **RFC 0010 — Linux Kernel Migration Playbook**

