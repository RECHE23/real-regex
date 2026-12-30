# Unreleased — One handler for every error, Python threads without the GIL

## Added

- **`real::argument_error` and `real::size_error`**, thrown by a misused `dfa_munch_memo` or `dfa_munch_progress` and
  by a full `static_vec`: each is a `real::error` and still the `std::invalid_argument` or `std::length_error` it was,
  so `catch (const real::error&)` now takes everything REAL throws of its own.
- **The Python binding builds for a free-threaded CPython (3.14t)** and declares that it runs without the GIL: what a
  `Pattern`, a `Match` or an iterator fills on first use is filled under a lock there, and an iterator shared by
  threads yields each match once. CI runs the suite on 3.14t, threads sharing patterns, iterators and matches
  included. No wheel ships for it yet.
- **`NOTICE`** names the Unicode Character Database the tables come from, with its licence, in the sdist, the wheels,
  the Rust crate and the Go module. **`RELEASING.md`** holds the version policy, the stable surface and the
  correctness record, each wrong answer found in a release on its own line.

## Changed

- **`import real` refuses an extension built from other headers than the package's**, naming both versions: an
  in-place build left from another version answered with the old engine. `real._real.version` names it.
- The include guards and the `\file` of each header name its path under `include/` (`REAL_CORE_PROGRAM_HPP`); the
  guards are internal.

## Development

- `SECURITY.md` states the threat model: malformed input, cost, wrong answers, threads.
- CI pins SciForge 2026.12.1, opens each workflow with a read-only token, checks that no commit credits an AI tool
  (`tools/check_commits.sh`), and builds the tests with `-Wsign-conversion`.
- `make headers-alone` compiles each public header alone under Clang and GCC, in the commit tier; `make test-gcc`,
  `make actionlint` and `make python` are the family's names for `test-gcc-or-skip`, `check-workflows` and
  `python-build`, which stay.
