# Unreleased — Unset groups and anchored set members answer as they should

## Fixed

- **A capturing group under a count of zero (`(a){0}b`, `(b)(a){0}`, `((a){0}){2}b`) counts and reads as unset**, as
  `re`'s. It read as matched at offset 0 or, on some routes, the result held fewer groups than the pattern: in Python
  `Match.span`, `start`, `end`, `group`, `regs` and `expand` then read past the match's own storage, and the C
  interface left the group's offsets in the caller's buffer unwritten. The pattern alone is enough: **update if you
  compile patterns you did not write.** Such a pattern now runs on the general engine.
- **A pattern anchored at the start (`^a`, `\Ab`) in a large `RegexSet` no longer matches further on.** Once a set searches
  its members in one pass (56 of them, or 24 after a megabyte of text), a subject whose first byte starts no member
  had the next candidate read as if it stood at offset 0: `RegexSet(["^a", ...]).which("xa")` reported `^a`. In C++,
  `real::dfa::which_matched` too.
- **`RegexSet.is_match` stops at the first hit** on those sets as on the small ones; it read the whole subject. In C++,
  `real::dfa::any_matched` is new.

## Added

- **`real::error`**, a base of `real::regex_error` and `real::dfa_error`: one handler takes either.

## Changed

- **Building from source asks for setuptools 77.0.1**, the first that reads the license as `pyproject.toml` writes it; the
  message about SciForge's missing headers is in English.
- The documentation dates `re`'s change on `\B` in an empty subject right: Python 3.14.
- **Development only:** CI runs the Python suite on 3.12 and 3.13 too, and builds once with the oldest build requirements.
