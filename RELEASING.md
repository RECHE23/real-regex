# Releasing REAL

What a release promises, when one goes out, and when an answer was last found wrong. The full policy, with the C ABI's
and the Go module's rules, is [Versioning and stability](docs/site/developer/versioning.md); the commands are in
[CONTRIBUTING.md](CONTRIBUTING.md).

## Versions and breaking changes

`YEAR.MONTH.PATCH`, the patch counting the month's releases. The year is the major version, as Cargo and pip read it: a
release inside a year adds and fixes, and a change that can break code waits for the first release of a year
(`YEAR.1.0`), with a migration section in its notes. A stable name goes only after three months deprecated. An answer
corrected because it was wrong is a fix, not a break. The C++ headers, the Python package, the Rust crate and the C ABI
carry the same version; the Go module carries its own `v0` line.

## Release cadence

A change goes out when it is ready: a correctness fix, an addition or a speed-up is released once `make check-release`
passes and CI is green on the commit, carrying `main` as it is. `make release` cuts it.

## Stable surface

What the documentation site publishes: the C++ and Python references, the Rust crate's public items, the functions of
`bindings/c/real_capi.h`, and the Go package's exported names, with the behaviour they document. `real::detail`,
`real::prof`, the names the references do not show, and those `docs/site/reference/unpublished.yaml` lists as
experimental are internal, and change in any release.

## Correctness record

<!-- correctness-record -->
Every correctness finding in a released version — a wrong match, a read or write past an operand, a crash or a hang —
newest first, with the release that fixed it. REAL is called mature once six weeks have passed without one, and six
weekly long fuzzing campaigns (`.github/workflows/fuzz-long.yml`) are green beside the differential oracles (PCRE2, RE2,
Python's `re`, Go's `regexp`).

| Found | What | Found by | Fixed in |
| --- | --- | --- | --- |
| 2026-12-28 | a capturing group under a count of zero (`(a){0}b`) read as matched, or past the match's storage in Python and the C interface ([GHSA-85x3-j43x-xqqm](https://github.com/RECHE23/real-regex/security/advisories/GHSA-85x3-j43x-xqqm)) | an external audit | 2026.12.0 |
| 2026-12-28 | a member anchored at the start (`^a`) of a large `RegexSet` matched further on | an external audit | 2026.12.0 |
| 2026-10-15 | a read one byte past the subject, a lost match in bytes mode, a signed overflow in `\U` | the long fuzzing campaign | 2026.10.16 |
