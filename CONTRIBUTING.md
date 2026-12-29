# Contributing to REAL

Thanks for your interest. REAL is a header-only C++20 regex engine with an abi3 Python binding; a few
conventions keep it consistent and safe to change.

## Building and testing

The library itself needs only a C++20 compiler. The test suite, the binding and the lint/doc tooling need
[SciForge](https://github.com/RECHE23/sciforge) checked out **as a sibling** (the shared test harness, lint
config and benchmark substrate):

```
Projects/
  real-regex/      <- here
  sciforge/        <- git clone https://github.com/RECHE23/sciforge
```

Then, from `real-regex/`:

```sh
make full-local-gate    # the gate of record: format, layering, tests (clang + g++), sanitizers, MISRA,
                        # lint, doc + strict-Doxygen doc-check, the Python suites, coverage floor
```

Run it before every push. Individual steps (`make test`, `make lint`, `make coverage`, `make doc`) are in
`make help`.

## Conventions that the gate enforces

- **Header layering.** `include/real/` is partitioned into dependency tiers (`core` < `unicode` < the
  `engine`/`automata` runtime < `frontend` < the public root); a header may include only from its own tier
  or a lower one. `tools/check_layers.py` (the `check-layers` gate) fails the build on any upward include.
  See [docs/design.dox §8](docs/design.dox).
- **No libc++ `std::hash` in shipped headers.** The engine headers use no `std::hash` and no
  `std::unordered_map` / `set`: their out-of-line `__hash_memory` symbol (LLVM 19+) fails to resolve against
  an older runtime libc++, a toolchain drift invisible on the machine that built it. Use an in-house FNV over
  bucket-vectors, or a sorted vector, instead. Enforced by the `symbol-hygiene` check where applicable.
- **Coverage: 95 % of the lines, by exception.** The other SciForge libraries hold 100 % of the lines, regions, branches
  and functions; REAL's floor (`make coverage-check`) is 95 % of the lines. The differential fuzzers and the seam matrix
  below check what a line count does not: that every route gives the same answer.
- **32-bit safety.** The x64 MSVC CI cannot see a `size_t` narrowing (its `size_t` is 64-bit); the
  `win32-narrowing` CI job compiles the engine headers `-m32` so it does. Accumulate hashes in a fixed 64-bit
  width and truncate at the boundary.
- **Public API is stable.** `<real/real.hpp>` and the opt-in `<real/dfa.hpp>` are the only supported include
  paths; internal headers say so at the top and may move.
- **Moving OR deleting a path? Grep `.github/` first.** The local gate does not run every CI workflow, and the
  reusable SciForge workflows reference consumer paths by convention (e.g. `cmake/smoke/` is the find_package
  smoke that `build-cpp.yml` configures). A relocation or deletion that greps only source/docs will pass the
  local gate and only fail in CI — this bit a `python/` move once and a `cmake/smoke/` delete once. Grep
  `.github/` (and the SciForge reusable workflows) for the path before you commit.
- **A new fast-path runner arming a `pattern_hints` field needs a seam-matrix entry.** Three shipped
  correctness bugs (the wb `\b`+pos>0 fix, the possessive-capture fix in 7.38, ASCII-mode `\s`) were each a
  fast-path runner whose local invariant silently diverged from the general Pike VM, caught by fuzzing only
  after shipping. `tests/engine/test_fastpath_seam_matrix.cpp` proves every runner dispatched in
  `pike_vm::run()` agrees with the general VM on spans **and** groups (a span-only check would have missed
  7.38's own bug) via the same hint-blanking differential `test_prefilter.cpp` already used
  (`without.program.hints = {}` forces `run_general` deterministically without changing the compiled
  bytecode). Adding or changing a dispatch condition in `pike_vm::run()`: add a pattern that arms it to that
  file, and add the corresponding hint-field assertion to its `seam_matrix_coverage_manifest` test (which
  catches the table's own patterns silently losing coverage — it cannot, by itself, catch a brand-new hint
  field with no manifest line at all; this bullet is that other half).
- **A new edge that can make a route contradict the general VM also needs the cartesian product.**
  `tests/engine/test_route_vs_general.cpp` is the gate the per-runner seams are not: one shared
  subject corpus (newline-ending included) times one pattern list that arms every route, compared
  hint-blanked and per disable-knob. `\s$` over `"ab\n"` is a named witness in that file; dropping
  either is a red. Add the pattern (and the subject, if it is a new edge) there, not only to the
  curated seam-matrix pair.

## Releases

Calendar-versioned (`YEAR.MONTH.patch`). The GitHub releases page is the changelog — what shipped,
release by release; `docs/release-notes/` holds each note in-tree. `CHANGELOG.md` at the root is a
different record: the benchmark-stamp journal (which train moved the tables and which did not), not a
feature list. Releases push the branch first, let CI go green, then tag (option-B): the tag's annotation
becomes the release notes, and the tagged commit is what CI already validated.

The version is single-sourced from `pyproject.toml` and `make version-check` asserts every surface agrees:
`bindings/python/real/__init__.py`, the CMake-derived C++ `version.hpp`, and the Rust crate's `bindings/rust/Cargo.toml`.

**The Rust crate (`real-regex` on crates.io).** It carries the same CalVer — the CalVer is valid SemVer, so
the crate's first publish is the current calendar version, not a `0.0.1` placeholder. Two consequences to keep
in mind:

- **crates.io is immutable.** A published version can only be *yanked* (hidden from new resolves), never
  deleted or overwritten. So a crate publish happens only *after* the matching release is live and verified,
  by hand, once the tag has shipped. Never publish a version you have not already released. The flow, with the
  dry-run as its gate:

  ```
  make rust-publish-check          # vendors include/ + bindings/c into the crate, then cargo publish
                                     # --dry-run COMPILES the packaged tarball — the real gate
  cd bindings/rust && cargo publish  # token in ~/.cargo/credentials.toml
  ```

  The dry-run is load-bearing: `cargo package --list` shows the vendored files but does not build them, so
  only `--dry-run` proves the crate compiles standalone (nothing off crates.io can reach `../../include`). The
  engine sources are vendored into `bindings/rust/vendor/` (git-ignored; carried into the package by the
  `include = [… "vendor/**"]` whitelist in `Cargo.toml`) — regenerate them with `make rust-vendor`, never
  edit them by hand.
- **The year is the major.** What each surface promises, how a deprecation runs and how a break ships
  (on the `next` branch, released as the next year's first version) is the
  [versioning and stability policy](docs/site/developer/versioning.md); a release follows it.
