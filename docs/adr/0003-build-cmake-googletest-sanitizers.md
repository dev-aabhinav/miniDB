# 0003: CMake + GoogleTest, with ASan/UBSan and TSan builds

- **Status:** Accepted
- **Date:** 2026-12-08
- **Milestone:** M0

## Context
We need a build that works on a laptop, in CI and in a Docker image, a unit-test framework, and a
way to catch C++ memory errors, undefined behaviour and data races automatically.

## Decision
- CMake (3.16+) with Ninja. One static library `minidb_engine`; tests and benchmarks link it.
- GoogleTest for unit tests (system package if present, else a pinned `v1.14.0` via FetchContent).
- Two sanitizer configurations, selectable with options: `ENABLE_SANITIZERS` (ASan + UBSan) and
  `ENABLE_TSAN`. They are mutually exclusive because ASan and TSan cannot share a binary.
- CI builds and tests Release, ASan/UBSan and TSan on every push, with `-Werror`.

## Alternatives considered
| Option | Why rejected |
|---|---|
| Bazel | Hermetic and fast at scale, but heavy setup for a one-person project; fewer people know it. |
| Plain Makefiles | No dependency fetching, poor IDE integration, hand-written dependency tracking. |
| Catch2 | Pleasant syntax, but the existing ~100 tests are GoogleTest; switching gives nothing new. |
| Valgrind instead of sanitizers | 20-50x slower; sanitizers are ~2x slower and catch UB and races too. Valgrind is still used for cachegrind benchmarks. |

## Consequences and trade-offs
- Three CI jobs instead of one: a few extra minutes per push, in exchange for catching bugs early.
- Sanitizer builds are Debug, so their timings are never used as benchmark numbers.

## How I would explain this in an interview
CMake is the de-facto C++ build system and GoogleTest the most common test framework, so anyone can
build and read the tests. Every push runs the suite three times: optimised, under ASan plus UBSan for
memory errors and undefined behaviour, and under TSan for data races.
