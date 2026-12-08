# 0002: Engine language is C++17

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0

## Context
The project starts from an existing, tested C++17 index engine (4 KB pages, buffer pool with LRU and
LRU-K, B+ tree, extendible hashing, about 100 GoogleTest tests). A database engine needs direct
control over memory layout (structs read straight out of 4 KB page buffers), file I/O
(`pread`/`pwrite`/`fsync`) and threads.

## Decision
Keep C++17 for the engine, the SQL layer and the API server.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Rust | Memory safety would prevent whole bug classes, but rewriting a working, tested engine is weeks of work with no new learning about databases. Page-buffer reinterpretation needs `unsafe` anyway. |
| Go | Garbage collector adds pauses and hides memory layout; you cannot cast a 4 KB buffer to a struct as directly. Good for the API server, weaker for the storage engine. |
| Java | Same GC and layout concerns; off-heap `ByteBuffer` code is more verbose than C++ structs. |
| C++20 | Concepts and `std::span` are nice but not needed, and C++17 is supported by every compiler and CI image we use. |

## Consequences and trade-offs
- We reuse all existing code and tests; effort goes to new features (WAL, concurrency, SQL).
- C++ allows memory bugs and data races, so we must run ASan/UBSan and TSan in CI (ADR 0003).
- One language end to end for the backend: no FFI boundary between engine and server.

## How I would explain this in an interview
I already had a tested C++ storage engine, and a database needs exact control over page layout and
I/O, which C++ gives directly. The cost is memory-safety risk, which I offset by running every test
under AddressSanitizer, UBSan and ThreadSanitizer in CI.
