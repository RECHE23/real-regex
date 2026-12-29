"""Behavioral tests for the real module (API shape, types, errors)."""

import re
import sys
import unittest

import real


class TestCompile(unittest.TestCase):
    """Tests for real.compile and compilation-time behavior."""

    def test_compile_returns_pattern(self):
        """compile() returns a Pattern with the expected attributes."""
        p = real.compile(r"\d+")
        self.assertIsInstance(p, real.Pattern)
        self.assertEqual(p.pattern, r"\d+")
        self.assertEqual(p.groups, 0)

    def test_compile_pattern_passthrough(self):
        """compile() returns an already-compiled Pattern unchanged."""
        p = real.compile(r"x")
        self.assertIs(real.compile(p), p)
        with self.assertRaises(ValueError):
            real.compile(p, real.I)

    def test_cache(self):
        """Repeated compile() calls for the same pattern return the same object."""
        self.assertIs(real.compile(r"abc"), real.compile(r"abc"))
        real.purge()

    def test_invalid_patterns_raise_error(self):
        """Invalid syntax raises real.error."""
        for pattern in [r"(", r")", r"a**", r"[z-a]", r"(?>a|b)",  # atomic groups: Tier 1 bodies only; a compound/alternating body is not
                        r"(?P=name)", r"(?P<1>x)", r"\q", "a\\"]:
            with self.assertRaises(real.error, msg=pattern):
                real.compile(pattern)

    def test_unsupported_flags_raise(self):
        """Unsupported re flags raise real.error."""
        import re
        for flag in (re.L, re.DEBUG):
            with self.assertRaises(real.error):
                real.compile("a", int(flag))

    def test_verbose_flag(self):
        """VERBOSE/X ignores unescaped whitespace and # comments outside classes."""
        self.assertTrue(real.compile(r"a b c", real.X).fullmatch("abc"))
        self.assertTrue(real.compile(r"\d{4} - \d{2}", real.VERBOSE).fullmatch("2026-06"))
        self.assertTrue(real.compile("a # note\nb", real.X).fullmatch("ab"))
        self.assertTrue(real.compile(r"[ ]", real.X).fullmatch(" "))  # literal in class
        self.assertTrue(real.compile(r"(?x) a b c").fullmatch("abc"))  # inline (?x)

    def test_ascii_and_unicode_flags(self):
        """A restricts \\d \\s (and folding) to ASCII; U is a no-op (Unicode is the default)."""
        self.assertTrue(real.compile("a", real.A).match("a"))  # no effect on a plain literal
        self.assertTrue(real.compile("a", real.U).match("a"))
        self.assertEqual(real.findall(r"\d", "٣5", real.A), ["5"])   # A: ASCII digits only
        self.assertEqual(real.findall(r"\d", "٣5", real.U), ["٣", "5"])  # U: Unicode (default)

    def test_program_size_limit(self):
        """Patterns exceeding the compiled-program size cap raise real.error."""
        # Under cap (a{200} ~200 instr) still works and matches.
        p = real.compile("a{200}")
        self.assertTrue(p.match("a" * 200))
        # Over cap (nested unroll product >> 262144) raises cleanly.
        # This is the #1 security fix: prevents DoS from tiny patterns.
        with self.assertRaises(real.error):
            real.compile("((a{400}){400}){2}")


class TestMatchObject(unittest.TestCase):
    """Tests for the real.Match object accessors."""

    def test_basic_accessors(self):
        """group(), groups(), groupdict(), span(), start(), end() work as expected."""
        m = real.search(r"(?P<y>\d{4})-(\d{2})", "on 2026-06-10!")
        self.assertEqual(m.group(), "2026-06")
        self.assertEqual(m.group(0), "2026-06")
        self.assertEqual(m.group(1), "2026")
        self.assertEqual(m.group("y"), "2026")
        self.assertEqual(m.group(1, 2), ("2026", "06"))
        self.assertEqual(m[2], "06")
        self.assertEqual(m["y"], "2026")
        self.assertEqual(m.groups(), ("2026", "06"))
        self.assertEqual(m.groupdict(), {"y": "2026"})
        self.assertEqual(m.span(), (3, 10))
        self.assertEqual(m.start(2), 8)
        self.assertEqual(m.end("y"), 7)
        self.assertEqual(m.string, "on 2026-06-10!")
        self.assertIs(m.re, real.compile(r"(?P<y>\d{4})-(\d{2})"))

    def test_unset_group(self):
        """Unset groups return None (or the default) and span (-1, -1)."""
        m = real.fullmatch(r"(a)|(b)", "b")
        self.assertIsNone(m.group(1))
        self.assertEqual(m.groups(), (None, "b"))
        self.assertEqual(m.groups(default=""), ("", "b"))
        self.assertEqual(m.span(1), (-1, -1))

    def test_bad_group_raises(self):
        """Out-of-range or unknown groups raise IndexError."""
        m = real.search(r"(a)", "a")
        with self.assertRaises(IndexError):
            m.group(2)
        with self.assertRaises(IndexError):
            m.group("nope")

    def test_non_ascii_subject_uses_char_indices(self):
        """Span indices are character offsets, not byte offsets."""
        m = real.search(r"au", "café au lait")
        self.assertEqual(m.span(), (5, 7))
        self.assertEqual(m.group(), "au")
        m = real.search(r"l\w+", "café au lait")
        self.assertEqual(m.span(), (8, 12))


class TestBytes(unittest.TestCase):
    """Tests for bytes patterns and subjects."""

    def test_bytes_pattern_and_subject(self):
        """Bytes patterns work on bytes subjects."""
        p = real.compile(rb"(\d+)")
        m = p.search(b"a 42!")
        self.assertEqual(m.group(0), b"42")
        self.assertEqual(m.span(), (2, 4))
        self.assertEqual(p.findall(b"1 22"), [b"1", b"22"])
        self.assertEqual(p.sub(rb"<\1>", b"a 42!"), b"a <42>!")

    def test_type_mixing_is_rejected(self):
        """Mixing str and bytes patterns/subjects raises TypeError."""
        with self.assertRaises(TypeError):
            real.compile(rb"a").search("a")
        with self.assertRaises(TypeError):
            real.compile(r"a").search(b"a")
        with self.assertRaises(TypeError):
            real.compile(r"a").sub(b"x", "a")


class TestSub(unittest.TestCase):
    """Tests for sub() / subn() replacement templates."""

    def test_template_references(self):
        """Numeric and named back-references are expanded correctly."""
        self.assertEqual(real.sub(r"(\w+)@(\w+)", r"\2:\1", "bob@host"), "host:bob")
        self.assertEqual(real.sub(r"(?P<u>\w+)@", r"\g<u>!", "bob@x"), "bob!x")
        self.assertEqual(real.sub(r"(a)", r"\g<1>\g<0>", "a"), "aa")
        self.assertEqual(real.sub(r"a", r"\n\\", "a"), "\n\\")
        self.assertEqual(real.sub(r"a", r"\!", "a"), r"\!")  # punct keeps backslash

    def test_template_errors(self):
        """Invalid back-references raise what re raises for them -- which is not one class.

        An out-of-range NUMBER and a bad escape are re.error (real.error derives from it). An
        unknown group NAME is IndexError, raised by hand in re/_parser.py: a different hierarchy
        for the same class of mistake in the same call. Copied rather than tidied, because
        `except IndexError` is what code written against re has around sub/expand; the catchability
        parity is asserted against re itself in test_parity.
        """
        with self.assertRaises(real.error):
            real.sub(r"(a)", r"\2", "a")
        with self.assertRaises(real.error):
            real.sub(r"a", r"\q", "a")
        with self.assertRaises(IndexError):
            real.sub(r"a", r"\g<zz>", "a")

    def test_a_sub_callable_must_return_a_string(self):
        """Documented divergence, and the doc is checked here so it cannot rot.

        CPython reads a callable's None as an empty replacement, which its own documentation does
        not promise -- re says the function must return a replacement string. REAL raises rather
        than erase silently. `return ''` is the portable form and agrees in both; an int raises in
        both. The re side is asserted too, so the day CPython changes its mind this test says so
        instead of the divergences page quietly becoming wrong.
        """
        import re as stdlib
        self.assertEqual(stdlib.sub(r"a", lambda m: None, "xax"), "xx")   # unspecified, but current
        with self.assertRaises(TypeError):
            real.sub(r"a", lambda m: None, "xax")
        for module in (real, stdlib):
            with self.subTest(module=module.__name__):
                self.assertEqual(module.sub(r"a", lambda m: "", "xax"), "xx")  # the portable erase
                with self.assertRaises(TypeError):
                    module.sub(r"a", lambda m: 1, "xax")

    def test_named_chars_are_not_rewritten_inside_comments(self):
        """`re` never parses a comment's text, so a bogus \\N{...} there must not raise here.

        The rewrite is textual, so it needs just enough context to know where NOT to look:
        (?#...), # to end-of-line under VERBOSE, and neither of those inside a character class.
        """
        for pat, flags in [(r"(?# \N{NOT_A_REAL_NAME})abc", 0),
                           ("a  # \\N{NOT_A_REAL_NAME}\nb", real.X),
                           ("(?x)a # \\N{NOT_A_REAL_NAME}\nb", 0)]:
            with self.subTest(pat=pat):
                self.assertIsNotNone(real.compile(pat, flags))
                self.assertIsNotNone(re.compile(pat, flags))  # the oracle agrees
        # And a REAL name still resolves everywhere it did before.
        for pat, flags in [(r"\N{BULLET}", 0), (r"[\N{BULLET}]", 0), (r"(?#c)\N{BULLET}", 0),
                           (r"[#\N{BULLET}]", real.X), (r"[]\N{BULLET}]", 0)]:
            with self.subTest(pat=pat):
                self.assertIsNotNone(real.compile(pat, flags))
        # Residue, asserted so it stays deliberate: a SCOPED (?x:...) turns VERBOSE on and is not
        # tracked — following it means a flag-scope stack, which the C++ parser already owns.
        with self.assertRaises(real.error):
            real.compile("(?x:a # \\N{NOT_A_REAL_NAME}\n)")

    def test_regexset_resolves_named_characters(self):
        """RegexSet skipped the \\N{NAME} rewrite compile() does, so a named member was refused
        by the very message that says the binding resolves it."""
        s = real.RegexSet([r"\N{LATIN SMALL LETTER A}", r"(?# \N{NOT_A_REAL_NAME})b", r"\d+"])
        self.assertEqual(s.matches("a"), [True, False, False])
        self.assertEqual(s.matches("b"), [False, True, False])
        with self.assertRaises(real.error):
            real.RegexSet([r"\N{NOT_A_REAL_NAME}"])

    def test_negative_count_and_maxsplit_do_nothing(self):
        """re reads a NEGATIVE count/maxsplit as "none", not "unlimited" — and -1 is exactly what a
        caller arriving from Go's `n` or Rust writes to mean "all". REAL replaced/split everything,
        silently, which is the one shape of this divergence that corrupts data instead of raising."""
        self.assertEqual(real.sub(r"\d", "X", "123", count=-1), "123")
        self.assertEqual(real.subn(r"\d", "X", "123", count=-1), ("123", 0))
        self.assertEqual(real.split(r"\d", "a1b2c", maxsplit=-1), ["a1b2c"])
        self.assertEqual(real.split(r"(\d)", "a1b", maxsplit=-1), ["a1b"])
        self.assertEqual(real.sub(rb"\d", b"X", b"123", count=-1), b"123")
        self.assertEqual(real.sub(r"\d", lambda m: "X", "123", count=-1), "123")
        # 0 still means unlimited, and a positive count still bounds it.
        self.assertEqual(real.sub(r"\d", "X", "123", count=0), "XXX")
        self.assertEqual(real.sub(r"\d", "X", "123", count=2), "XX3")
        self.assertEqual(real.split(r"\d", "a1b2c", maxsplit=1), ["a", "b2c"])
        # The template is still parsed: an invalid one raises even though nothing is replaced.
        with self.assertRaises(real.error):
            real.sub(r"(a)", r"\9", "a", count=-1)

    def test_callable_and_count(self):
        """Callable replacements and count limits work."""
        self.assertEqual(real.sub(r"\d+", lambda m: str(int(m.group()) * 2), "3 4"),
                         "6 8")
        self.assertEqual(real.sub(r"x", "-", "xxx", 2), "--x")
        self.assertEqual(real.subn(r"x", "-", "xxx"), ("---", 3))


class TestModuleFunctions(unittest.TestCase):
    """Tests for the module-level convenience functions."""

    def test_match_vs_search_vs_fullmatch(self):
        """match, search and fullmatch differ in anchoring semantics."""
        self.assertIsNone(real.match(r"b", "ab"))
        self.assertIsNotNone(real.search(r"b", "ab"))
        self.assertIsNone(real.fullmatch(r"a", "ab"))
        self.assertIsNotNone(real.fullmatch(r"ab", "ab"))

    def test_findall_shapes(self):
        """findall returns the right shape depending on group count."""
        self.assertEqual(real.findall(r"\d+", "a1 b22"), ["1", "22"])
        self.assertEqual(real.findall(r"(\d)\d", "12 34"), ["1", "3"])
        self.assertEqual(real.findall(r"(a)|(b)", "ab"), [("a", ""), ("", "b")])

    def test_regex_set_which_matched(self):
        """RegexSet which-matched: construction order, any-match, compile-fail."""
        s = real.RegexSet([r"alpha", r"beta", r"gamma"])
        self.assertEqual(len(s), 3)
        self.assertEqual(s.matches("xx beta yy"), [False, True, False])
        self.assertEqual(s.which("xx beta yy"), [1])
        self.assertTrue(s.is_match("please find beta"))
        self.assertFalse(s.is_match("nothing"))
        # Oracle: N × search
        text = "2026-06-13 error id=a3f9c1d8"
        pats = [r"[0-9]{4}-[0-9]{2}-[0-9]{2}", r"error|warn", r"absent_xyz"]
        rs = real.RegexSet(pats)
        self.assertEqual(rs.matches(text),
                         [real.search(p, text) is not None for p in pats])
        with self.assertRaises(real.error):
            real.RegexSet([r"ok", r"(?>a|b)"])  # atomic groups: Tier 1 bodies only; a compound/alternating body is not

    def test_regex_set_compile_failure_carries_usable_attributes(self):
        """A set's compile failure must say the same things a member's own failure says.

        Nothing read `e.pattern` or `e.pos` on a RegexSet failure before, which is why they could be
        wrong for as long as they were: the existing test asserted only that SOMETHING was raised.
        A caller writing `except real.error as e: ... e.pos` got None, and `e.pattern` was an int —
        the position, landed in the pattern slot, because `error(msg, pattern=None, pos=None)` takes
        the pattern second and the call passed two positionals.

        The oracle is the member compiled alone: a set is a container, so failing inside one must
        not degrade what the failure reports.
        """
        for member in ["(?i*)", "[z-a]", "a{2,1}"]:
            with self.subTest(member=member):
                with self.assertRaises(real.error) as alone:
                    real.compile(member)
                with self.assertRaises(real.error) as inside:
                    real.RegexSet(["a+", member, "b+"])
                # Everything the member's own failure says, PLUS which member it was: the set is
                # the only place that knows the index, and a position inside an unnamed member is
                # an offset into a string the caller has to guess at.
                self.assertTrue(inside.exception.msg.startswith(alone.exception.msg),
                                "%r does not begin with %r"
                                % (inside.exception.msg, alone.exception.msg))
                self.assertIn(" of 3)", inside.exception.msg)
                # The offending MEMBER, not the set, and not an integer.
                self.assertIsInstance(inside.exception.pattern, str)
                self.assertEqual(inside.exception.pattern, member)
                self.assertEqual(inside.exception.pos, alone.exception.pos)
                # Derived from pattern and pos, so they are the tell that both are really set.
                self.assertIsNotNone(inside.exception.lineno)
                self.assertIsNotNone(inside.exception.colno)

        # The member's INDEX, which the set knows and the message never carried: with three members
        # and no index, a caller holding a generated list has to re-compile them all to find out
        # which one it was.
        with self.assertRaises(real.error) as first:
            real.RegexSet(["(?i*)", "b+", "c+"])
        with self.assertRaises(real.error) as last:
            real.RegexSet(["a+", "b+", "(?i*)"])
        self.assertEqual(first.exception.pattern, "(?i*)")
        self.assertEqual(last.exception.pattern, "(?i*)")
        self.assertIn("2 of 3", last.exception.msg)   # zero-based index, as Python counts
        self.assertIn("0 of 3", first.exception.msg)

    def test_regex_set_fused_tier_credits_nullable_members_on_empty_subject(self):
        """A nullable member was invisible on "" once the set crossed the fusion threshold.

        The oracle is this type's own contract, N x search, and it disagreed: 56 copies of `x*`
        answered 0/56 on "" where searching each answered 56/56. Below the threshold the set
        N-walks and was always right, so the fault appeared only at scale -- which is exactly the
        size at which nobody re-reads a generated pattern list.

        Both directions are pinned. A set with no nullable member is still all-false on "", so this
        is not "the fused tier says yes to everything"; and "bbb" was already right and stays right,
        so the fix is not a second crediting on the byte-consuming path.
        """
        for size in (55, 56, 57):          # 56 is fused_min_eligible
            for pattern in ("x*", "a?", "", "a{0}"):
                with self.subTest(size=size, pattern=pattern):
                    members = [pattern] * size
                    rs = real.RegexSet(members)
                    for subject in ("", "bbb"):
                        oracle = [real.search(p, subject) is not None for p in members]
                        self.assertEqual(rs.matches(subject), oracle)
                        self.assertEqual(rs.is_match(subject), any(oracle))

        # No nullable member: "" matches nothing, at the same size.
        literals = ["ab%d" % i for i in range(56)]
        rs = real.RegexSet(literals)
        self.assertEqual(rs.matches(""), [False] * 56)
        self.assertFalse(rs.is_match(""))

        # Interleaved, which the single-pattern witness does not reach: the fused mask has to carry
        # the nullable bits and only those.
        mixed = ["x*", "ab", "a?", "zz"] * 20
        rs = real.RegexSet(mixed)
        for subject in ("", "bbb", "ab", "zz"):
            with self.subTest(subject=subject):
                self.assertEqual(rs.matches(subject),
                                 [real.search(p, subject) is not None for p in mixed])

    def test_regex_set_native_matches_n_loop_reference(self):
        """R4: RegexSet now wraps real::regex_set directly (Stage-1/Stage-2 fused inside the C++
        engine) instead of looping N individual Pattern.search calls in Python. Differential
        proof that the rewire changed nothing observable: for every (pattern-set, text) pair,
        RegexSet.matches/.which/.is_match must agree EXACTLY (order included) with the N-loop
        reference built from individual real.search calls -- the old implementation's own logic,
        kept here purely as the oracle, not as production code."""
        patterns = [
            r"alpha", r"beta", r"gamma", r"[0-9]+", r"[a-z]+", r"[A-Z]+",
            r"\d{2,4}", r"^start", r"end$", r"a|b|c", r"foo(bar)?", r"[^x]+",
            r"colou?r", r"(?:ab)+", r"x{2,5}", r"[[:digit:]]+", r"q(?=u)",
            r"(?<=a)b", r"\bword\b", r"\W+", r"\s+", r"[^\s]+", r".*",
            r"(cat|dog)s?", r"1[0-9]{3}", r"[A-Za-z0-9_]+", r"--+", r"==",
        ]
        texts = [
            "alpha beta gamma 123 xyz ABC",
            "no matches for most of these ZZZ",
            "start of the line, and the end",
            "foobar foo colour color coloor",
            "abababab xxxxx q qu quack",
            "a cat and a dog, cats and dogs, 1999",
            "word boundaries: word, sword, words",
            "",
            "____----====....",
            "\t\n  \r\n whitespace only  ",
        ]
        rs = real.RegexSet(patterns)
        self.assertEqual(len(rs), len(patterns))
        for text in texts:
            reference = [real.search(p, text) is not None for p in patterns]
            self.assertEqual(rs.matches(text), reference, msg=f"matches() diverged on {text!r}")
            self.assertEqual(rs.which(text), [i for i, hit in enumerate(reference) if hit],
                             msg=f"which() diverged on {text!r}")
            self.assertEqual(rs.is_match(text), any(reference), msg=f"is_match() diverged on {text!r}")
            # Region-aware: pos/endpos must thread through to the same reference shape.
            if len(text) >= 4:
                pos, endpos = 1, len(text) - 1
                # real.compile(p).search(text, pos, endpos) is the reference: region-aware (pos is
                # the VM anchor, not a slice), matching regex_set's own pos/endpos contract exactly.
                region_reference = [real.compile(p).search(text, pos, endpos) is not None
                                    for p in patterns]
                self.assertEqual(rs.matches(text, pos=pos, endpos=endpos), region_reference,
                                 msg=f"region matches() diverged on {text!r}")

    def test_regex_set_native_stage2_fused_parity(self):
        """The fused Stage-2 single-pass DFA (regex_set.hpp's fused_min_eligible = 56) is new
        code the old Python N-loop never exercised at all -- push a set past that threshold with
        plain DFA-eligible patterns (no lookaround, no Unicode \\w/\\d/\\s) and prove the fused
        path still agrees with the N-loop reference, order included."""
        patterns = [f"tok{i:03d}" for i in range(40)] + \
                   [rf"[a-{chr(ord('a') + (i % 20))}]+{i}" for i in range(30)]
        self.assertGreaterEqual(len(patterns), 56)
        rs = real.RegexSet(patterns)
        texts = [
            " ".join(f"tok{i:03d}" for i in range(0, 40, 3)),
            "aaaa5 bbbb12 nothing_here zzzz29",
            "no tokens and no classes match this one at all",
            "tok000tok001tok002 back to back, aaa0aaa1aaa2",
        ]
        for text in texts:
            reference = [real.search(p, text) is not None for p in patterns]
            self.assertEqual(rs.matches(text), reference, msg=f"fused matches() diverged on {text!r}")
            self.assertEqual(rs.which(text), [i for i, hit in enumerate(reference) if hit])
            self.assertEqual(rs.is_match(text), any(reference))

    def test_count_matches(self):
        """count_matches agrees with findall / finditer without materialising Match objects."""
        self.assertEqual(real.count_matches(r"\d+", "a1 b22 c333"), 3)
        self.assertEqual(real.count_matches(r"[a-z]+", "abc def"), 2)
        # Trailing-LA class+: same count as finditer (fast path on count_matches only).
        la = r"[a-z]+(?=[a-z])"
        text = "abc def ghi"
        self.assertEqual(real.count_matches(la, text),
                         sum(1 for _ in real.finditer(la, text)))
        self.assertEqual(real.count_matches(la, "abc def"), 2)  # [0,2) [4,6)
        p = real.compile(r"\d+")
        self.assertEqual(p.count_matches("1 22 333"), 3)
        self.assertEqual(p.count_matches("1 22 333", pos=2), 2)  # from "22 333"
        # endpos=4 → region "1 22"; matches "1" and "22"
        self.assertEqual(p.count_matches("1 22 333", endpos=4), 2)
        self.assertEqual(p.count_matches("1 22 333", endpos=4),
                         len(p.findall("1 22 333", endpos=4)))
        # Module-level and Pattern both exposed.
        self.assertTrue(hasattr(real, "count_matches"))
        self.assertTrue(hasattr(p, "count_matches"))
    def test_finditer_and_split(self):
        """finditer yields Match objects and split respects maxsplit."""
        spans = [m.span() for m in real.finditer(r"x*", "axb")]
        self.assertEqual(spans, [(0, 0), (1, 2), (2, 2), (3, 3)])
        self.assertEqual(real.split(r"(x)|(y)", "axbyc"),
                         ["a", "x", None, "b", None, "y", "c"])
        self.assertEqual(real.split(r",", "a,b,c", maxsplit=1), ["a", "b,c"])

    def test_finditer_is_lazy_and_reentrant(self):
        """finditer returns a real lazy iterator: self-iterating, exhausting with
        StopIteration, reentrant (independent cursors on one Pattern), and scaling
        to many matches without materialising them."""
        p = real.compile(r"\d+")
        it = p.finditer("a1b22c333")
        self.assertIs(iter(it), it)                                # its own iterator
        self.assertEqual(next(it).group(), "1")                    # lazy: first match, no draining
        self.assertEqual([m.group() for m in it], ["22", "333"])  # resumes from the cursor
        with self.assertRaises(StopIteration):
            next(it)
        i1, i2 = p.finditer("1 2 3"), p.finditer("4 5 6")          # independent cursors, same Pattern
        self.assertEqual(
            [next(i1).group(), next(i2).group(), next(i1).group(), next(i2).group()],
            ["1", "4", "2", "5"])
        self.assertEqual(sum(1 for _ in p.finditer("x9 " * 10000)), 10000)  # scale

    def test_finditer_euro_class_empty_alt_matches_re(self):
        """CI finding (macos-3.10 differential, 2026-07-17): finditer must not drop the
        mid-string ``€€`` match for an empty-leading alternation over a quasi-shorthand
        class with an astral-adjacent subject.

        Reported once as REAL ``[(0,0),(7,7)]`` vs re ``[(0,0),(4,6),(7,7)]`` on
        ``pattern='^|[\\w€]{2}|\\137?[é]??$'`` / ``text='€😀é €€x'`` / ``M|S``.
        Deterministic pin (floor): re is the oracle. Non-determinism is investigated
        separately under ASan; this pin makes a *stable* wrong-match fail immediately.
        """
        pattern = r"^|[\w€]{2}|\137?[é]??$"
        text = "€😀é €€x"
        flags = real.M | real.S
        re_flags = re.M | re.S
        xp = real.compile(pattern, flags)
        rp = re.compile(pattern, re_flags)
        self.assertEqual([m.span() for m in xp.finditer(text)],
                         [m.span() for m in rp.finditer(text)])
        self.assertEqual(xp.findall(text), rp.findall(text))
        # Full region matrix: any (pos, endpos) search span must match re.
        for pos in range(len(text) + 1):
            for endpos in range(pos, len(text) + 1):
                mr = xp.search(text, pos, endpos)
                mp = rp.search(text, pos, endpos)
                self.assertEqual(
                    None if mr is None else mr.span(),
                    None if mp is None else mp.span(),
                    f"pos={pos} endpos={endpos}")

    def test_search_is_thread_safe(self):
        """Concurrent search/match on shared and distinct Patterns give correct
        results. match/fullmatch/search release the GIL around the scan for subjects
        >= 512 B (here ~1 KB) and use per-call-local scratch — no shared state to race."""
        import threading
        big = "word " * 200  # ~1 KB (>= the 512 B GIL-release threshold), contains no digits
        subjects = [big + f"#{i}" for i in range(400)]
        expected = [str(i) for i in range(400)]  # search(\d+) finds the trailing number
        results = [None] * len(subjects)
        errors = []
        shared = real.compile(r"\d+")

        def worker(indices, pat):
            try:
                for i in indices:
                    found = pat.search(subjects[i])
                    results[i] = found.group() if found else None
                    if pat.match(subjects[i]) is not None:  # anchored: subject starts with "word"
                        errors.append(f"match unexpectedly matched at {i}")
            except BaseException as exc:  # noqa: BLE001 — record; asserted in the main thread
                errors.append(exc)

        threads = []
        for t in range(4):
            pat = shared if t % 2 == 0 else real.compile(r"\d+")  # mix shared + distinct Patterns
            threads.append(threading.Thread(target=worker, args=(range(t, len(subjects), 4), pat)))
        for th in threads:
            th.start()
        for th in threads:
            th.join()
        self.assertEqual(errors, [])
        self.assertEqual(results, expected)

    def test_escape_roundtrip(self):
        """escape() produces a pattern that matches the original literal."""
        for text in ["a.b*c", "1+1=2?", "[hi]{2}|x^$", "plain"]:
            self.assertTrue(real.fullmatch(real.escape(text), text), text)
        self.assertTrue(real.fullmatch(real.escape(b"a.b"), b"a.b"))

    def test_flags(self):
        """IGNORECASE, MULTILINE and DOTALL work as expected."""
        self.assertTrue(real.search(r"hello", "say HELLO", real.I))
        self.assertTrue(real.search(r"^b", "a\nb", real.M))
        self.assertTrue(real.fullmatch(r"a.b", "a\nb", real.S))
        self.assertTrue(real.search(r"(?i)hello", "HELLO"))


class TestNestingDepth(unittest.TestCase):
    """Tests for the parser recursion limit."""

    def test_deep_nesting_raises_instead_of_crashing(self):
        """Excessive nesting raises real.error instead of crashing."""
        # Used to overflow the C stack and kill the interpreter.
        with self.assertRaises(real.error):
            real.compile("(" * 50000 + "a" + ")" * 50000)
        self.assertTrue(real.compile("(" * 100 + "a" + ")" * 100).match("a"))


class TestRedosSafety(unittest.TestCase):
    """Tests demonstrating linear-time matching."""

    def test_pathological_pattern_is_fast(self):
        """A catastrophic pattern for backtracking engines is fast here."""
        import time
        start = time.perf_counter()
        self.assertIsNone(real.search(r"(a+)+b", "a" * 500))
        self.assertLess(time.perf_counter() - start, 0.1)


class TestWordEdgeAnchors(unittest.TestCase):
    """Tests for REAL's \< and \> word-edge anchors."""
    # \< and \> are word-start / word-end anchors (a REAL extension; Python re
    # has no equivalent), reusing the same ASCII word-character notion as \b.

    def test_word_start_and_end(self):
        """\< and \> anchor at word edges."""
        self.assertEqual(real.findall(r"\<\w+", "foo bar-baz"), ["foo", "bar", "baz"])
        self.assertEqual(real.findall(r"\w+\>", "foo bar-baz"), ["foo", "bar", "baz"])

    def test_whole_word_only(self):
        """\<cat\> matches only the whole word."""
        self.assertTrue(real.search(r"\<cat\>", "a cat here"))
        self.assertIsNone(real.search(r"\<cat\>", "category"))
        self.assertIsNone(real.search(r"\<cat\>", "concat"))

    def test_zero_width_at_edges(self):
        """Word-edge anchors are zero-width and work at string boundaries."""
        self.assertEqual(real.search(r"\<", "abc").span(), (0, 0))
        self.assertEqual(real.search(r"\>", "abc").span(), (3, 3))


class TestUnknownInlineFlagMessage(unittest.TestCase):
    r"""An unknown letter in a flags group is 'unknown flag', matching re.

    REAL's inline flag set is not re's in either direction (it adds U, it has no u/L).
    This list is the unknown-flag cases only — not the whole flag surface — so the
    comparison cannot encode those wanted divergences as failures.
    """

    CASES = [
        r"(?iz)a", r"(?iz:a)", r"(?i-z)a", r"(?i-z:a)",
        r"(?imz)a", r"(?i-mz)a", r"a(?iz)b",
    ]

    def test_unknown_flag_family_matches_re(self):
        for pattern in self.CASES:
            with self.subTest(pattern=pattern):
                with self.assertRaises(re.error) as re_caught:
                    re.compile(pattern)
                with self.assertRaises(real.error) as real_caught:
                    real.compile(pattern)
                self.assertIn("unknown flag", re_caught.exception.msg)
                self.assertIn("unknown flag", real_caught.exception.msg)

    #: A letter that is not ASCII is still a letter, and re's split is str.isalpha(). Each of these
    #: reported `missing -, : or )` here — the terminator's message for a fault the terminator did
    #: not cause — while re reported `unknown flag` at the same position.
    NON_ASCII_LETTER_CASES = [r"(?ié", r"(?ié)", r"(?ié:a)", r"(?i-é)", r"(?i-é:a)",
                              r"(?imé)a", r"(?iα)", r"(?iБ)", r"(?iあ)"]

    #: NOT letters, so the terminator fault is the right answer and must not move. This is the half
    #: that shows the boundary is `isalpha` and not `is ASCII`: `😀` and `€` are non-ASCII and are
    #: not alphabetic, so re calls them terminator faults too.
    NON_LETTER_CASES = [r"(?i😀)", r"(?i€)", r"(?i*)", r"(?i7)", r"(?i-)"]

    def test_non_ascii_letter_is_an_unknown_flag_field_by_field(self):
        for pattern in self.NON_ASCII_LETTER_CASES:
            with self.subTest(pattern=pattern):
                with self.assertRaises(re.error) as theirs:
                    re.compile(pattern)
                with self.assertRaises(real.error) as ours:
                    real.compile(pattern)
                self.assertEqual(ours.exception.msg, theirs.exception.msg)
                self.assertEqual(ours.exception.pos, theirs.exception.pos)
                self.assertEqual(ours.exception.msg, "unknown flag")

    def test_a_non_letter_after_a_flag_run_stays_a_terminator_fault(self):
        for pattern in self.NON_LETTER_CASES:
            with self.subTest(pattern=pattern):
                with self.assertRaises(re.error) as theirs:
                    re.compile(pattern)
                with self.assertRaises(real.error) as ours:
                    real.compile(pattern)
                self.assertEqual(ours.exception.msg, theirs.exception.msg)
                self.assertEqual(ours.exception.pos, theirs.exception.pos)
                self.assertNotIn("unknown flag", ours.exception.msg)

    def test_the_bytes_unit_is_one_byte_read_as_latin_1(self):
        # chr(0xC3) is 'Ã' and alphabetic; chr(0x80) is a control and is not. re asks exactly that.
        for pattern in [b"(?i\xc3\xa9", b"(?i\x80"]:
            with self.subTest(pattern=pattern):
                with self.assertRaises(re.error) as theirs:
                    re.compile(pattern)
                with self.assertRaises(real.error) as ours:
                    real.compile(pattern)
                self.assertEqual(ours.exception.msg, theirs.exception.msg)
                self.assertEqual(ours.exception.pos, theirs.exception.pos)
        self.assertEqual(chr(0xC3).isalpha(), True)   # the oracle's own answer, stated
        self.assertEqual(chr(0x80).isalpha(), False)

    def test_a_flags_group_that_never_started_is_an_unknown_extension(self):
        # fail_if_unknown_flag runs only after a consumed flag letter or a '-', so `?é` is still an
        # unknown EXTENSION. `(?P<n>a)` must keep backtracking rather than reading `P` as a flag.
        for pattern in [r"(?é", r"(?zi)a"]:
            with self.subTest(pattern=pattern):
                with self.assertRaises(real.error) as ours:
                    real.compile(pattern)
                self.assertIn("unknown extension", ours.exception.msg)
                self.assertNotIn("unknown flag", ours.exception.msg)
        self.assertIsNotNone(real.compile(r"(?P<n>a)").fullmatch("a"))


class TestFlagsTerminatorMessage(unittest.TestCase):
    r"""After a flags run, a non-terminator is not a misplaced global.

    github.com/RECHE23/real-regex/issues/6 follow-up: (?i*) at the start of the
    pattern is at the start. re's _parse_flags asks the terminator question after
    reading the letters. Placement stays for a well-formed unscoped group (a(?i)b).
    """

    def _msg_pos(self, pattern):
        with self.assertRaises(real.error) as caught:
            real.compile(pattern)
        return caught.exception.msg, caught.exception.pos

    def test_non_terminator_after_added_flags(self):
        for pattern, pos in (("(?i*)", 3), ("(?i7)", 3), ("(?i@)", 3), ("(?i", 3),
                             ("a(?i*)b", 4)):
            with self.subTest(pattern=pattern):
                msg, got = self._msg_pos(pattern)
                self.assertEqual(got, pos)
                self.assertIn("missing -, : or )", msg)
                self.assertNotIn("global flags not at the start", msg)

    def test_missing_flag_after_dash(self):
        for pattern, pos in (("(?i-*)a", 4), ("(?i-)", 4), ("(?i-7)a", 4)):
            with self.subTest(pattern=pattern):
                msg, got = self._msg_pos(pattern)
                self.assertEqual(got, pos)
                self.assertIn("missing flag", msg)
                self.assertNotIn("missing -, : or )", msg)
                self.assertNotIn("global flags not at the start", msg)
                self.assertNotIn("global flags not at the start", msg)

    def test_missing_colon_after_removal_letter(self):
        for pattern, pos in (("(?i-s*)", 5), ("(?i-s", 5)):
            with self.subTest(pattern=pattern):
                msg, got = self._msg_pos(pattern)
                self.assertEqual(got, pos)
                self.assertIn("missing :", msg)
                self.assertNotIn("missing -, : or )", msg)


    def test_well_formed_unscoped_stays_placement(self):
        # The `(`, which is re's answer and the only one the message supports: it is the GROUP that
        # is misplaced, so pointing after the flag letters named the last byte read instead of the
        # thing that is wrong -- and the drift grew with the flag run.
        msg, pos = self._msg_pos("a(?i)b")
        self.assertEqual(pos, 1)
        self.assertEqual(pos, self._re_pos("a(?i)b"))  # the oracle, asked rather than transcribed
        self.assertIn("global flags not at the start of the expression", msg)
        self.assertNotIn("missing -, : or )", msg)

    @staticmethod
    def _re_pos(pattern):
        """re's own position for the same pattern -- the oracle, asked rather than transcribed."""
        try:
            re.compile(pattern)
        except re.error as exc:
            return exc.pos
        return None

    def test_leading_well_formed_still_compiles(self):
        self.assertIsNotNone(real.compile("(?i)a").fullmatch("A"))
        self.assertIsNotNone(real.compile("(?i-s)A.B").fullmatch("axb"))


class TestUnknownFlagBitIsNamed(unittest.TestCase):
    r"""Refusing a flag bit REAL does not implement is deliberate; not saying which was not.

    `real.compile("a", True)` is the plausible slip -- a boolean read as "switch it on" -- and re
    compiles it, because bit 1 stopped being a flag when re.TEMPLATE was removed in 3.14. The
    message named neither the value nor the bit, so a caller was told a flag was unknown and left
    to work out which of theirs it was.

    re's behaviour is ASKED here rather than transcribed: what it does with these bits has already
    changed once (TEMPLATE's removal), so a hardcoded expectation would be a claim about a version
    rather than about the oracle. The word TEMPLATE is deliberately absent from REAL's message: it
    exists on no version this binding supports, so naming it would trade an unhelpful sentence for
    a false one.
    """

    #: Bits re accepts (ignores) and REAL refuses. Bit 1 is NO LONGER here: re ignores it on every
    #: interpreter this binding supports, so refusing it was the drop-in hole, and TestLegacyBitOneIsAccepted
    #: below owns that case. 1024 stays, and the list is these bits only -- "ignore every unknown bit"
    #: is a different decision and is not taken.
    UNKNOWN_BIT_CASES = [(1024, "0x400")]

    def test_the_offending_bit_is_named_on_both_surfaces(self):
        for flags, wanted in self.UNKNOWN_BIT_CASES:
            with self.subTest(flags=flags):
                # The oracle, asked: re takes these without complaint, which is why the slip is
                # plausible in the first place.
                self.assertIsNotNone(re.compile("a", flags))
                for label, call in (("compile", lambda: real.compile("a", flags)),
                                    ("RegexSet", lambda: real.RegexSet(["a"], flags))):
                    with self.subTest(surface=label), self.assertRaises(real.error) as caught:
                        call()
                    self.assertIn(wanted, caught.exception.msg)
                    self.assertIn("unknown flag", caught.exception.msg)
                    self.assertNotIn("TEMPLATE", caught.exception.msg)

    def test_several_unknown_bits_are_named_together_and_pluralised(self):
        # TWO still-unknown bits. It used to be 0x1|0x200, which stopped being a plural case the
        # moment bit 1 became known -- a pluralisation test whose second bit had joined the mask.
        with self.assertRaises(real.error) as caught:
            real.compile("a", 0x200 | 0x400)
        self.assertIn("0x600", caught.exception.msg)
        self.assertIn("unknown flags", caught.exception.msg)

    def test_the_locale_debug_door_still_comes_first(self):
        # 4 is re.L, 128 is re.DEBUG, 999 carries both plus unknown bits. Their own message wins,
        # so widening the unknown-bit report did not swallow the more specific one.
        for flags in (4, 128, 999):
            with self.subTest(flags=flags), self.assertRaises(real.error) as caught:
                real.compile("a", flags)
            self.assertIn("re.L and re.DEBUG", caught.exception.msg)
            self.assertNotIn("unknown flag", caught.exception.msg)

    def test_a_known_flag_still_compiles(self):
        # The boundary: 2 is re.I and must not be caught by any of the above.
        self.assertTrue(real.compile("a", 2).fullmatch("A"))
        # `matches` answers per member, `which` answers with indices -- the icase flag reached the
        # set's members, which is the point: the door let 2 through rather than merely not raising.
        self.assertEqual(real.RegexSet(["a"], 2).matches("A"), [True])
        self.assertEqual(real.RegexSet(["a"], 2).which("A"), [0])


class TestLegacyBitOneIsAccepted(unittest.TestCase):
    r"""Bit 1 is ignored, not refused: `real.compile("a", True)` is the drop-in hole it closed.

    A boolean read as "switch it on" is the plausible slip, and `re` compiles it on every
    interpreter this binding supports -- it was re.TEMPLATE before 3.12 (a no-op for compilation)
    and is nothing at all since. Refusing it made a pattern that works under `re` an error here.

    re's behaviour is ASKED, never transcribed: what it does with this bit has already changed once,
    so a hardcoded expectation would be a claim about a version rather than about the oracle. The
    only thing hardcoded is what REAL must do, which is the subject of the test.
    """

    def test_bit_one_compiles_and_changes_nothing(self):
        for flags in (True, 1):
            with self.subTest(flags=flags):
                theirs = re.compile("a", flags)
                ours = real.compile("a", flags)
                # The oracle: re takes it, and it is NOT ignore-case -- which is the whole reason
                # accepting it is safe rather than a silent behaviour change.
                self.assertIsNone(theirs.fullmatch("A"))
                self.assertIsNone(ours.fullmatch("A"))
                self.assertIsNotNone(ours.fullmatch("a"))
                # Same answers as flags=0, since the bit means nothing.
                self.assertEqual(ours.fullmatch("a").span(), real.compile("a", 0).fullmatch("a").span())

    def test_bit_one_riding_on_a_real_flag_keeps_that_flag(self):
        # 3 is re.I | 1: the stray bit must not disturb the flag it travels with.
        self.assertIsNotNone(re.compile("a", 3).fullmatch("A"))
        self.assertIsNotNone(real.compile("a", 3).fullmatch("A"))
        self.assertIsNotNone(real.RegexSet(["a"], 3).matches("A")[0] or None)

    def test_the_attribute_echoes_the_argument_and_still_adds_no_unicode(self):
        # `Pattern.flags` reports what was PASSED, so the bit is visible there -- re echoes it too
        # (33 = UNICODE|1). This binding deliberately does not add UNICODE, which is a separate,
        # documented divergence and is unchanged by accepting the bit.
        self.assertEqual(real.compile("a", 1).flags, 1)
        self.assertEqual(int(re.compile("a", 1).flags), 1 | re.UNICODE)
        self.assertEqual(real.compile("a", 3).flags, 3)

    def test_both_doors_accept_it(self):
        # compile_set shares the mask; a one-door fix would be the contract-at-some-doors shape.
        for flags in (True, 1, 3):
            with self.subTest(flags=flags):
                self.assertEqual(real.RegexSet(["a"], flags).matches("a"), [True])

    def test_the_neighbouring_refusals_are_untouched(self):
        # 0x400 is still unknown and still named: this wagon accepted ONE bit, not the principle.
        with self.assertRaises(real.error) as caught:
            real.compile("a", 1024)
        self.assertIn("0x400", caught.exception.msg)
        # And the L/DEBUG door stays first, so a stray bit riding with them does not steal the
        # more specific message.
        for flags in (4 | 1, 128 | 1):
            with self.subTest(flags=flags), self.assertRaises(real.error) as caught:
                real.compile("a", flags)
            self.assertIn("re.L and re.DEBUG", caught.exception.msg)
            self.assertNotIn("unknown flag", caught.exception.msg)

    def test_no_TEMPLATE_is_exported_or_named(self):
        # The constant does not exist on any supported version, so putting the word in front of a
        # user would describe something they cannot have.
        self.assertFalse(hasattr(real, "TEMPLATE"))
        with self.assertRaises(real.error) as caught:
            real.compile("a", 1024)
        self.assertNotIn("TEMPLATE", caught.exception.msg)


class TestIntentionalDivergences(unittest.TestCase):
    r"""Every intentional divergence from Python re, pinned as a real-only assertion.

    These lock REAL's contract independently of the running re version; the rationale
    for each is in the "Differences from Python re" documentation page (docs/divergences.dox).
    """

    # The inline-flag branch was swept exhaustively against re -- every character after a valid
    # flag, global and scoped, with and without `-` -- and 53 of 486 patterns still differ. Each
    # is deliberate (REAL's own flag set, its wider grammar, and the constructs it NAMES where re
    # says "unknown extension"), so the count is a CEILING, not an expectation: it may fall when a
    # divergence is closed and must never rise, which is what a new accidental one would do.
    #
    # A ceiling rather than equality for a second reason: re itself moves -- and not only over
    # time. The supported interpreters disagree with each OTHER right now, so the ceiling is per
    # minor version. 3.11 and 3.12 still have `re.TEMPLATE`, so `(?t)a` compiles there and is an
    # unknown extension from 3.13 on; that one deleted flag accounts for all six of their extra
    # divergences. Calibrating on one interpreter and shipping is what made this test red on the
    # 3.11 CI leg while green locally on 3.14 -- a single ceiling would have to be the maximum,
    # which would leave 3.14 six divergences of slack.
    #
    # WHAT IT CANNOT SEE, measured: it counts divergences, it does not classify them. Rewording a
    # message that was ALREADY divergent -- `callouts are not supported` into anything else --
    # leaves the count untouched, and the first sabotage written for this test did exactly that and
    # stayed green. The wording of each named construct is pinned separately, in the C++ suite and
    # in test_unsupported_names_the_escape_hatch; this guards the SIZE of the divergent set, which
    # is the thing an accidental change grows.
    #: Per (major, minor) of the running interpreter. An unlisted version falls back to the
    #: highest known ceiling: a NEW CPython must not turn this red before anyone has looked at it,
    #: but it must not silently relax either -- so the fallback is the max and the miss is printed.
    _FLAG_BRANCH_DIVERGENCE_CEILING = {(3, 11): 57, (3, 12): 57, (3, 13): 51, (3, 14): 51}

    def test_flag_branch_divergences_do_not_grow(self):
        r"""Sweep the whole flags branch against re and cap the count of differences."""
        import re as stdlib
        import string

        chars = sorted(set(string.ascii_letters + string.digits + "*+?.^$|()[]{}\\-:# \t"))
        templates = ["(?i{c})a", "(?i{c}:a)", "(?i-{c})a", "(?i-{c}:a)", "(?{c})a", "(?{c}:a)"]
        divergences = 0
        swept = 0
        for template in templates:
            for ch in chars:
                pattern = template.format(c=ch)
                swept += 1

                def outcome(module):
                    try:
                        module.compile(pattern)
                        return "ok"
                    except Exception as exc:  # noqa: BLE001 - the message IS the comparison
                        return str(exc).split(" (unsupported")[0]

                if outcome(real) != outcome(stdlib):
                    divergences += 1
        self.assertEqual(swept, 486)  # denominator: the sweep itself must not shrink
        version = sys.version_info[:2]
        ceiling = self._FLAG_BRANCH_DIVERGENCE_CEILING.get(version)
        if ceiling is None:
            ceiling = max(self._FLAG_BRANCH_DIVERGENCE_CEILING.values())
            print("test_flag_branch_divergences_do_not_grow: no ceiling for CPython "
                  "{}.{}; using the highest known ({}). Measure and add a row."
                  .format(version[0], version[1], ceiling))
        self.assertLessEqual(
            divergences, ceiling,
            "flag-branch divergences from re rose to {} (ceiling {} for CPython {}.{}); a new one "
            "is accidental unless it is deliberate and documented, in which case lower the ceiling "
            "with the reason".format(divergences, ceiling, version[0], version[1]))

    def test_lookaround_captures_stay_empty(self):
        r"""A group inside a lookaround is numbered but never filled; re fills it.

        docs/divergences.dox div_lookaround_captures. Pinned in BOTH directions -- REAL's
        None and re's fill -- so wiring capture slots through the sub-program one day, or re
        moving, turns this red and the page must move with it. A negative lookaround is NOT a
        divergence: when (?!...) succeeds, its groups are unset in re too.
        """
        import re as stdlib
        for pattern, text, filled, expected in [
            (r"(?=(a))a", "a", ("a",), (None,)),
            (r"(?=(\d{2}))\w+", "42abc", ("42",), (None,)),
            (r"(?<=(a))b", "ab", ("a",), (None,)),
            (r"(?=(a))(a)", "a", ("a", "a"), (None, "a")),  # a group AFTER keeps number + value
        ]:
            with self.subTest(pattern=pattern, text=text):
                rm, sm = real.search(pattern, text), stdlib.search(pattern, text)
                self.assertIsNotNone(rm)
                self.assertEqual(rm.span(), sm.span())  # the match itself agrees
                self.assertEqual(rm.groups(), expected)
                self.assertEqual(sm.groups(), filled)  # re still fills: the divergence lives
        # Agreement, not divergence: a succeeding negative lookaround fills nothing anywhere.
        for module in (real, stdlib):
            self.assertEqual(module.search(r"(?!(a))b", "b").groups(), (None,))

    def test_lone_surrogates_have_no_utf8_form(self):
        r"""A lone surrogate is refused where re matches it: the engine reads UTF-8, which has no
        encoding for U+D800..U+DFFF.

        docs/divergences.dox div_surrogates. In a pattern, either spelling raises real.error at
        the surrogate's position, so fallback=True delegates it to re; in a subject or a str
        template it raises UnicodeEncodeError, a ValueError. Pinned in BOTH directions.
        """
        import re as stdlib
        for pattern, pos in [("ab\ud800", 2), ("\udc00", 0), (r"ab\ud800", None)]:
            with self.subTest(pattern=pattern):
                with self.assertRaises(real.error) as caught:
                    real.compile(pattern)
                if pos is not None:  # the escaped spelling reports where its parser stood
                    self.assertEqual(caught.exception.pos, pos)
                self.assertEqual(caught.exception.pattern, pattern)
                delegated = real.compile(pattern, fallback=True)
                self.assertEqual(delegated.engine, "re")
                self.assertEqual(delegated.search("xab\ud800\udc00 ").span(),
                                 stdlib.search(pattern, "xab\ud800\udc00 ").span())
        with self.assertRaises(real.error) as caught:
            real.RegexSet(["a", "b\udfff"])
        self.assertEqual(caught.exception.pos, 1)
        for call in (lambda: real.search(".", "\ud800"),
                     lambda: real.sub("a", "\ud800", "a"),
                     lambda: real.compile("a").split("x\udc00")):
            with self.assertRaises(UnicodeEncodeError):
                call()
        self.assertEqual(stdlib.search(".", "\ud800").span(), (0, 1))
        self.assertEqual(stdlib.sub("a", "\ud800", "a"), "\ud800")

    def test_inverted_region_never_matches(self):
        r"""pos past endpos: no match, and no leaked standard-library exception.

        Found by sweeping 11550 region calls against re. The engine handed `pos` to the VM past the
        end of the endpos-truncated subject, and a substr deep inside threw std::out_of_range --
        surfacing as `real.error: string_view::substr`, a standard-library message escaping a
        search on input re accepts. fullmatch additionally reported (0, 0), an empty region
        full-matching a nullable pattern. Guarded in both the C++ run() and the binding's
        run_region, which reach the VM by different paths.

        ONE DEGENERATE CASE IS DOCUMENTED RATHER THAN COPIED. On the EMPTY pattern with an inverted
        region, re's `match` returned (pos, pos) while its own `search` and `fullmatch` returned None,
        and `x*` None from all three -- an inconsistency inside re, not a rule. Aligning would have
        meant reproducing an implementation accident its documentation does not promise, the same
        call as the `sub`-callable-returning-None case. CPython has since made it consistent (3.14.6
        answers (1, 1), 3.14.11 None): re's `match` is held to either, its `search` and `fullmatch`
        to None, and REAL's to None, which every CPython now agrees with or will.
        """
        import re as stdlib

        for pattern in (r"x*", r"a", r"\w+", r"^a", r"$"):
            for pos, end in ((1, 0), (2, 0), (3, 1)):
                with self.subTest(pattern=pattern, pos=pos, endpos=end):
                    for name in ("search", "match", "fullmatch"):
                        self.assertIsNone(getattr(real.compile(pattern), name)("abc", pos, end))
                        self.assertIsNone(getattr(stdlib.compile(pattern), name)("abc", pos, end))
        # pos == endpos is NOT inverted: a zero-width match belongs there, in both.
        for pos in (0, 1, 3):
            with self.subTest(pos=pos, endpos=pos):
                self.assertEqual(real.compile(r"x*").search("abc", pos, pos).span(), (pos, pos))
                self.assertEqual(stdlib.compile(r"x*").search("abc", pos, pos).span(), (pos, pos))
        # The documented exception: re's match by its version, the accident or the consistent None.
        self.assertIsNone(real.compile("").match("abc", 1, 0))
        accident = stdlib.compile("").match("abc", 1, 0)
        self.assertTrue(accident is None or accident.span() == (1, 1), accident)
        self.assertIsNone(stdlib.compile("").search("abc", 1, 0))
        self.assertIsNone(stdlib.compile("").fullmatch("abc", 1, 0))

    def test_patterns_that_compile_on_one_side_only(self):
        r"""div_compiles: three validity divergences, and their DIRECTION.

        The direction is what the assertion has to carry: a pattern REAL accepts and re refuses is
        a portability trap; one re accepts and REAL refuses breaks a drop-in. Both sides are
        asserted so a change on either is a red rather than a page quietly becoming wrong.
        """
        import re as stdlib

        # EXTENSION: a brace quantifier with nothing to repeat is literal here, an error in re —
        # and it is the WHOLE family, not just `{n}`: `{,}a` and `{2,}a` behave like `{2}a`.
        for pattern in (r"{2}a", r"{,}a", r"{,3}a", r"{2,}a"):
            with self.subTest(pattern=pattern):
                self.assertEqual(real.search(pattern, pattern).span(), (0, len(pattern)))
                with self.assertRaises(stdlib.error):
                    stdlib.compile(pattern)
        # ...but an ILL-FORMED `{…}` is literal in BOTH, which is the rule the comment claimed
        # covered everything. These are the cases it was right about — and `a{,}` is NOT one of
        # them: `{,n}` is re's shorthand for `{0,n}`, so `{,}` is `{0,}`, and reading it as literal
        # made `a{,}` match four characters where re matches "aaa". The comma is what distinguishes
        # it from `a{}`, which stays literal in both.
        for pattern in (r"a{", r"a{}", r"a{2,3x"):
            with self.subTest(pattern=pattern):
                self.assertIsNotNone(real.compile(pattern))
                self.assertIsNotNone(stdlib.compile(pattern))
        for subject in ("aaa", "", "a"):
            with self.subTest(subject=subject):
                self.assertEqual(real.fullmatch(r"a{,}", subject) is not None,
                                 stdlib.fullmatch(r"a{,}", subject) is not None)
        self.assertIsNone(real.fullmatch(r"a{,}", "a{,}"))  # no longer literal text

        # EXTENSION: the .NET named-group spelling.
        self.assertEqual(real.search(r"(?<n>a)", "a").group("n"), "a")
        with self.assertRaises(stdlib.error):
            stdlib.compile(r"(?<n>a)")

        # LIMITATION: a counted repeat above the 1000 cap. re has no ceiling.
        self.assertIsNotNone(real.compile(r"a{1000}"))          # the boundary, still accepted
        with self.assertRaises(real.error):
            real.compile(r"a{1001}")
        self.assertIsNotNone(stdlib.compile(r"a{1001}"))        # and re takes it

    def test_inline_flag_set_and_grammar(self):
        r"""div_inline_flags: a different letter set, and a wider flags grammar.

        Both directions are pinned, and re's side with them: the day CPython adds `U` or drops
        its combination checks, this test says so rather than the page quietly becoming wrong.
        """
        import re as stdlib

        # The SET. `U` is REAL-only (RE2's ungreedy); `u` is re-only and reports unknown flag here.
        self.assertEqual(real.compile(r"(?U)a+").search("aaa").group(), "a")  # ungreedy: one, not three
        self.assertEqual(real.compile(r"a+").search("aaa").group(), "aaa")    # the control
        with self.assertRaises(stdlib.error):
            stdlib.compile(r"(?U)a+")
        with self.assertRaises(real.error):
            real.compile(r"(?iu)a")
        stdlib.compile(r"(?iu)a")  # valid there, a no-op

        # The GRAMMAR. re validates combinations; REAL parses them, removal applied last.
        self.assertIsNone(real.compile(r"(?i-i:a)").search("A"))              # i on then off -> off
        self.assertEqual(real.compile(r"(?i-a)a").search("A").group(), "A")   # i still on
        for pattern in (r"(?i-i:a)", r"(?i-a)a"):
            with self.subTest(pattern=pattern), self.assertRaises(stdlib.error):
                stdlib.compile(pattern)

    def test_character_class_non_ascii_members(self):
        # A str-mode class carries specific non-ASCII code points.
        # The broad differential-vs-re lives in test_parity; here we pin the behaviour.
        self.assertIsNotNone(real.compile(r"[é]").fullmatch("é"))
        self.assertIsNone(real.compile(r"[é]").fullmatch("à"))      # a specific code point, not "any non-ASCII"
        self.assertIsNotNone(real.compile(r"[\u00e9]").fullmatch("é"))
        self.assertIsNotNone(real.compile(r"[à-ÿ]").fullmatch("ê")) # a code-point range
        self.assertIsNone(real.compile(r"[^é]").fullmatch("é"))     # negation excludes é ...
        self.assertIsNotNone(real.compile(r"[^é]").fullmatch("à"))  # ... but matches other code points

    def test_named_scalar_escape_is_a_superset(self):
        r"""\N{U+XXXX} (the scalar form) is a REAL extension: the engine accepts it on both the C++
        and Python surfaces, while re knows \N{...} only as a *name* and rejects U+XXXX. \N{NAME}
        itself is exact re-parity (see the parity suite); this pins the intentional superset."""
        self.assertIsNotNone(real.compile(r"\N{U+0041}").fullmatch("A"))   # REAL accepts the scalar form
        self.assertIsNotNone(real.compile(r"\N{U+1F600}").fullmatch("😀"))  # incl. astral
        with self.assertRaises(re.error):
            re.compile(r"\N{U+0041}")                                       # re rejects it (name only)

    def test_braced_u_escape_is_a_superset(self):
        r"""\u{...} (the ECMAScript / regex-crate braced form) is a REAL extension: the engine
        accepts it as a synonym of \x{...} / \u00e9, while re wants four hex digits and rejects
        the braces (`incomplete escape \u`). Python and Go therefore accept a spelling re refuses
        — the same family as \N{U+XXXX} / \p{...}. \U{...} is not this form."""
        self.assertIsNotNone(real.compile(r"\u{e9}").fullmatch("é"))
        self.assertIsNotNone(real.compile(r"\u{1F600}").fullmatch("😀"))
        self.assertIsNotNone(real.compile(r"[\u{e9}]").fullmatch("é"))
        with self.assertRaises(re.error):
            re.compile(r"\u{e9}")
        with self.assertRaises(real.error):
            real.compile(r"\U{1F600}")

    def test_nullable_loop_final_iteration_capture(self):
        r"""A */+ loop over a nullable body: re runs one final EMPTY iteration and captures it, while
        REAL keeps the last CONSUMING iteration (the RE2 / Rust / Go convention). The overall match span
        agrees; only the inner group differs. Double-pinned — both the re value and the REAL value, so a
        change on either side is caught. See the div_empty_iteration_capture divergences section."""
        # Still diverges — the body CONSUMES on its last iteration, so REAL keeps that span while re
        # takes an extra empty step. Double-pinned (both values).
        diverging = [
            (r"(a*)*", "a", (1, 1), (0, 1)),
            (r"(a*)+", "a", (1, 1), (0, 1)),
            (r"(a|)*", "a", (1, 1), (0, 1)),
        ]
        for pattern, subject, re_group, real_group in diverging:
            with self.subTest(pattern=pattern, kind="diverges"):
                rm = re.search(pattern, subject)
                lm = real.search(pattern, subject)
                self.assertEqual(rm.span(), lm.span())    # the whole-match span is identical
                self.assertEqual(rm.span(1), re_group)    # re captures the final empty iteration
                self.assertEqual(lm.span(1), real_group)  # REAL keeps the last consuming one
        # Now AGREES with re — a body that can only match empty: the greedy-loop empty-exit fix applies
        # the empty iteration's capture, exactly like re.
        for pattern, subject in [(r"()*", ""), (r"($)*", "")]:
            with self.subTest(pattern=pattern, kind="now-parity"):
                self.assertEqual(real.search(pattern, subject).span(1),
                                 re.search(pattern, subject).span(1))

    def test_empty_first_branch_loop_span_forced_non_empty(self):
        r"""An unbounded */+ loop whose body can match the empty string: re ends the loop on every empty
        iteration; REAL drops an empty iteration that comes back to an instruction already reached at that
        position, so a later alternative of the body may still consume. search can differ as well as the
        forced-non-empty step of finditer/sub; the empty-LAST and bounded forms are in parity. Double-pinned
        (both answers). See the div_empty_first_branch_loop divergences section; the regex crate does a
        third thing, so re is the arbiter, never the crate."""
        diverging = [
            (r"(|a)*", "aa", [(0, 0), (0, 1), (1, 1), (1, 2), (2, 2)], [(0, 0), (0, 2), (2, 2)]),
            (r"(|a)+", "aa", [(0, 0), (0, 1), (1, 1), (1, 2), (2, 2)], [(0, 0), (0, 2), (2, 2)]),
            (r"(a||b)*", "ab", [(0, 1), (1, 1), (1, 2), (2, 2)], [(0, 2), (2, 2)]),
            (r"(?:a?|b)+", "ab", [(0, 1), (1, 1), (1, 2), (2, 2)], [(0, 2), (2, 2)]),
        ]
        for pattern, subject, re_spans, real_spans in diverging:
            with self.subTest(pattern=pattern, kind="diverges"):
                self.assertEqual([m.span() for m in re.finditer(pattern, subject)], re_spans)
                self.assertEqual([m.span() for m in real.finditer(pattern, subject)], real_spans)
        # search too, where the empty iteration follows one that consumed.
        for pattern, subject, re_span, real_span in [(r"(?:a?|b)+", "ab", (0, 1), (0, 2)),
                                                     (r"(?:\s*|,)+", "  ,  ,x", (0, 2), (0, 6))]:
            with self.subTest(pattern=pattern, kind="search-diverges"):
                self.assertEqual(re.search(pattern, subject).span(), re_span)
                self.assertEqual(real.search(pattern, subject).span(), real_span)
        # Green witnesses: an empty first iteration ends the loop in both, and the empty-LAST, bounded and
        # never-empty forms agree fully.
        for pattern, subject in [(r"(|a)*", "aa"), (r"(|a)+", "aa"), (r"(?:a?|b)*", "b")]:
            with self.subTest(pattern=pattern, kind="single-match-parity"):
                self.assertEqual(real.search(pattern, subject).span(), re.search(pattern, subject).span())
        for pattern, subject in [(r"(a|)*", "aa"), (r"(|a){2}", "aa"), (r"(|a){1,3}", "aa"), (r"(?:a|b)*", "ab")]:
            with self.subTest(pattern=pattern, kind="parity"):
                self.assertEqual([m.span() for m in real.finditer(pattern, subject)],
                                 [m.span() for m in re.finditer(pattern, subject)])

    def test_icase_folds_unicode(self):
        # Text-mode icase does full Unicode simple case folding, like re.IGNORECASE: ASCII letters,
        # and non-ASCII code points, fold -- é matches É, and k matches Kelvin (U+212A).
        self.assertIsNotNone(real.compile("a", real.I).fullmatch("A"))
        self.assertIsNotNone(real.compile(r"é", real.I).fullmatch("é"))
        self.assertIsNotNone(real.compile(r"é", real.I).fullmatch("É"))
        self.assertIsNotNone(real.compile("k", real.I).fullmatch("K"))  # k <-> Kelvin
        # \w \d \s are Unicode in str mode (like re) — see test_shorthands_d_s_are_unicode.

    def test_shorthands_d_s_are_unicode(self):
        # \d \s \w are Unicode in str mode (like re); real.A keeps them ASCII.
        self.assertEqual(real.findall(r"\d", "a٣b5"), ["٣", "5"])  # Arabic-Indic digit + ASCII
        self.assertIsNone(real.compile(r"\d").fullmatch("½"))       # No is not a \d digit
        self.assertIsNotNone(real.compile(r"\s").fullmatch("\u00a0"))  # NBSP
        self.assertIsNotNone(real.compile(r"\D").fullmatch("é"))
        self.assertEqual(real.findall(r"[\d]+", "٣5.9"), ["٣5", "9"])
        self.assertEqual(real.findall(r"\w+", "café"), ["café"])  # \w is Unicode (code-point-predicate match)
        self.assertEqual(real.findall(r"\w", "٣"), ["٣"])           # ٣ is a Unicode word char

    def test_ascii_flag_reverts_shorthands(self):
        # re.A keeps \d \s and folding ASCII in str mode; re.U is a no-op (Unicode is the default).
        self.assertEqual(real.findall(r"\d", "a٣b5", real.A), ["5"])
        self.assertIsNone(real.compile(r"\s", real.A).fullmatch("\u00a0"))  # NBSP not ASCII space
        self.assertIsNotNone(real.compile("k", real.A | real.I).fullmatch("k"))  # ASCII fold still works
        self.assertEqual(real.findall(r"\d", "٣5", real.U), ["٣", "5"])

    def test_scoped_ascii_negated_shorthand_leading_bug(self):
        r"""Not a REAL divergence from re's CONTRACT -- a known CPython 3.14 oracle BUG, filtered
        out of the differential fuzzer (test_differential_fuzz.py's
        _hits_cpython_leading_scoped_ascii_bug) rather than compared against, and pinned here
        instead. When a scoped ascii group -- (?a:...), 'a' among the ADDED letters -- is the
        PATTERN'S OWN FIRST CONSTRUCT with nothing preceding it at all, CPython's negated
        shorthand \S/\D/\W inside it wrongly fails to match U+001C-U+001F (the 4 separators whose
        ascii-vs-Unicode \s classification differs -- see Bug B / div_ascii in divergences.dox):
        `re.search(r"(?a:\S)", "\x1c")` is None even though \x1c is NOT ascii whitespace, so \S
        should match it -- re's own (?a:\s) on the same input agrees it is not whitespace ([]) yet
        (?a:\S) ALSO returns [] on the SAME codepoint, an outright partition violation ('\x1c'
        matches neither \s nor \S). Prepending literally anything -- \B, ^, a lookahead, or a
        single literal byte -- "fixes" it on re's side; re.search(text, pos, endpos) does NOT (a
        compile-time artifact of re's own opcode order, not a runtime one). REAL has no such
        inconsistency: bare and \B-prefixed agree, and \s/\S partition every one of these
        codepoints correctly, with or without a leading construct.
        """
        for sep in "\x1c\x1d\x1e\x1f":
            with self.subTest(sep=hex(ord(sep))):
                # re's own bug, pinned as ground truth so a re upgrade that fixes it is caught
                # (this subTest would then fail loudly, telling us to drop the filter/pin).
                self.assertIsNone(re.search(r"(?a:\S)", sep))
                self.assertIsNotNone(re.search(r"\B(?a:\S)", sep))
                # REAL: consistent, correct, and unaffected by a leading \B either way.
                self.assertIsNotNone(real.search(r"(?a:\S)", sep))
                self.assertIsNotNone(real.search(r"\B(?a:\S)", sep))
                self.assertIsNone(real.search(r"(?a:\s)", sep))
        # Control: an ordinary ascii whitespace byte is unaffected (not part of the bug's scope).
        self.assertIsNone(re.search(r"(?a:\S)", " "))
        self.assertIsNone(real.search(r"(?a:\S)", " "))

    def test_hex_escape_is_byte_level(self):
        # \xHH for HH >= 0x80 matches the raw byte, not chr(HH): re str \xe9 matches U+00E9 (é),
        # REAL \xe9 matches the single byte 0xE9 (which a well-formed str's UTF-8 of é never is).
        self.assertIsNotNone(real.compile(rb"\xe9").fullmatch(b"\xe9"))
        self.assertIsNone(real.compile(r"\xe9").search("é"))

    def test_word_boundary_on_empty_is_modern(self):
        # \B matches the empty string/region (no boundary to negate); \b does not. REAL's
        # by-definition behaviour == re >= 3.14 (re < 3.14 had the opposite quirk for \B).
        self.assertEqual(real.search(r"\B", "").span(), (0, 0))
        self.assertEqual(real.compile(r"\B").search("abc", 0, 0).span(), (0, 0))
        self.assertEqual(real.compile(r"2*C*\B").search("c20", 0, 0).span(), (0, 0))
        self.assertIsNone(real.search(r"\b", ""))
        self.assertIsNone(real.compile(r"\b").search("abc", 0, 0))

    def test_nullable_loop_keeps_last_nonempty_iteration(self):
        # (a*)* on "aa": REAL (like Perl/PCRE, which forbid repeating an empty match) reports
        # the last NON-empty iteration for group 1 ("aa"); re reports the final empty one ("").
        # Group 0 is identical in both.
        m = real.fullmatch(r"(a*)*", "aa")
        self.assertEqual(m.group(0), "aa")
        self.assertEqual(m.group(1), "aa")

    def test_rejected_by_design(self):
        # Each rejected for a documented reason (see the divergences page): backreferences and conditional
        # groups are non-regular (they would break linearity). \p{Gc}, \p{sc=...} and the standard binary
        # properties are now supported (see test_unicode_property_classes / test_unicode_binary_properties);
        # Bidi_Class (a real UAX44 property, enumerated not binary) is not tabulated, so it stays rejected.
        # (\N{NAME} is now supported — see the parity suite.)
        for pattern in [r"(a)\1", r"(?P=name)", r"(?(1)a|b)", r"\p{Bidi_Class=L}"]:
            with self.subTest(pattern=pattern):
                with self.assertRaises(real.error):
                    real.compile(pattern)

    def test_unicode_property_classes(self):
        # \p{General_Category} and \p{sc=Script} are a documented SUPERSET of stdlib re (which rejects \p
        # entirely with "bad escape \p"). GC and Script only in this version; (?a) does not restrict them.
        self.assertTrue(real.compile(r"\p{L}").fullmatch("é"))
        self.assertIsNone(real.compile(r"\p{L}").fullmatch("3"))
        self.assertTrue(real.compile(r"\p{Lu}").fullmatch("A"))
        self.assertIsNone(real.compile(r"\p{Lu}").fullmatch("a"))
        self.assertTrue(real.compile(r"\P{L}").fullmatch("3"))
        self.assertTrue(real.compile(r"\p{sc=Greek}").fullmatch("α"))
        self.assertTrue(real.compile(r"\p{Letter}").fullmatch("Z"))  # long alias
        self.assertTrue(real.compile(r"\pN").fullmatch("7"))          # single-letter form
        self.assertTrue(real.compile(r"(?a)\p{L}").fullmatch("é"))    # (?a) does not restrict \p{}
        self.assertEqual([m.group() for m in real.compile(r"\p{L}+").finditer("ab cd")], ["ab", "cd"])
        # inside a class, with negation and an enclosing [^...] on top
        self.assertTrue(real.compile(r"[\p{L}\d_]").fullmatch("5"))
        self.assertTrue(real.compile(r"[\P{L}]").fullmatch("3"))
        self.assertIsNone(real.compile(r"[\P{L}]").fullmatch("A"))
        self.assertTrue(real.compile(r"[^\P{L}]").fullmatch("A"))    # double negation == [\p{L}]
        # icase membership-then-fold — \p{Lu} folds to include lowercase; \P{Lu} folds then negates (P2)
        self.assertTrue(real.compile(r"(?i)\p{Lu}").fullmatch("a"))
        self.assertTrue(real.compile(r"(?i)\p{Lu}").fullmatch("K"))  # KELVIN folds to k
        self.assertTrue(real.compile(r"(?i)\p{Lu}").fullmatch("ı"))  # Turkish dotless-i folds with I, like re
        self.assertIsNone(real.compile(r"(?i)\P{Lu}").fullmatch("a"))

    def test_unicode_binary_properties(self):
        # The standard UCD binary properties (\p{Alphabetic}, \p{White_Space}, ...) are ALSO a documented
        # SUPERSET of stdlib re (which rejects \p entirely). No namespace of its own, same as PCRE2; a bare
        # name tries General_Category, then Script, then a binary property.
        self.assertTrue(real.compile(r"\p{White_Space}").fullmatch(" "))
        self.assertIsNone(real.compile(r"\p{White_Space}").fullmatch("x"))
        self.assertTrue(real.compile(r"\p{Alphabetic}").fullmatch("a"))
        self.assertIsNone(real.compile(r"\p{Alphabetic}").fullmatch("3"))
        self.assertTrue(real.compile(r"\p{Emoji}").fullmatch("\U0001F600"))  # GRINNING FACE, astral
        self.assertTrue(real.compile(r"\p{ WHITE-space }").fullmatch(" "))   # loose matching, same as GC/Script
        self.assertTrue(real.compile(r"\P{White_Space}").fullmatch("x"))    # negation
        self.assertIsNone(real.compile(r"\P{White_Space}").fullmatch(" "))
        self.assertTrue(real.compile(r"[\p{White_Space}x]").fullmatch("x")) # in-class
        self.assertTrue(real.compile(r"[\p{White_Space}x]").fullmatch(" "))
        # an explicit gc=/sc= namespace does NOT fall through to a binary property on a miss -- only a bare
        # name does (a misspelled explicit namespace should fail, not silently resolve elsewhere)
        with self.assertRaises(real.error):
            real.compile(r"\p{gc=White_Space}")

    def test_unicode_script_extensions(self):
        # \p{scx=...} (Script_Extensions, NOT a partition unlike Script) -- sc=/scx= share one name
        # resolver that accepts both the long name (Latin) and the short UAX24/ISO 15924 code (Latn).
        self.assertTrue(real.compile(r"\p{sc=Latn}").fullmatch("A"))          # short code, sc=
        digit = "٠"  # ARABIC-INDIC DIGIT ZERO: scx={Arab, Thaa, Yezi}
        self.assertTrue(real.compile(r"\p{scx=Arab}").fullmatch(digit))
        self.assertTrue(real.compile(r"\p{scx=Thaa}").fullmatch(digit))       # same cp, a different script's scx
        self.assertIsNone(real.compile(r"\p{scx=Latin}").fullmatch(digit))
        # scx has no bare-name form (PCRE2): the difference shows up in the RESULT, since sc=/scx= share
        # names now -- U+0300 is Inherited in the Script partition (excluded from bare \p{Grek}) but IS
        # in Greek's scx.
        combining_grave = "̀"
        self.assertIsNone(real.compile(r"\p{Grek}").fullmatch(combining_grave))
        self.assertTrue(real.compile(r"\p{scx=Grek}").fullmatch(combining_grave))

    def test_lookbehind_variable_width_accepted(self):
        # A bounded variable-width lookbehind is ACCEPTED -- beyond re/PCRE, which require a
        # fixed width.
        import re as _re
        with self.assertRaises(_re.error):
            _re.compile(r"(?<=a|bb)c")
        self.assertEqual(real.compile(r"(?<=a|bb)c").search("xbbc").group(), "c")

    def test_module_surface_divergences(self):
        # div_module_surface: the four differences a drop-in meets without writing a pattern.
        import re as _re
        self.assertIs(type(real.I), int)                 # plain int, no RegexFlag enum
        self.assertFalse(hasattr(real, "RegexFlag"))
        self.assertFalse(hasattr(real, "Scanner"))
        self.assertEqual(real.I | real.M, _re.I | _re.M)  # the VALUES are re's
        # flags echoes only the compile() argument; re adds UNICODE for a str pattern, and neither
        # for bytes. Inline flags in the pattern text apply at match time but are NOT folded into
        # Pattern.flags — re.compile('(?i)a').flags is 34, REAL's is 0.
        self.assertEqual(real.compile("a", real.I).flags, real.I)
        self.assertEqual(int(_re.compile("a", _re.I).flags), _re.I | _re.UNICODE)
        self.assertEqual(real.compile(b"a", real.I).flags, int(_re.compile(b"a", _re.I).flags))
        self.assertEqual(real.compile("(?i)a").flags, 0)
        self.assertEqual(int(_re.compile("(?i)a").flags), _re.I | _re.UNICODE)
        self.assertTrue(real.compile("(?i)a").fullmatch("A"))
        # re.L (4), re.DEBUG (128) and an unrecognised bit are refused, never ignored.
        for bit in (4, 128, 1024):
            with self.subTest(bit=bit), self.assertRaises(real.error):
                real.compile("a", bit)


class TestCppIntegration(unittest.TestCase):
    """Tests for the C++ embedding helpers."""

    def test_get_include_resolves_to_the_headers(self):
        """get_include() points to the shipped C++ headers."""
        import os
        inc = real.get_include()
        self.assertTrue(os.path.isdir(inc))
        self.assertTrue(os.path.isfile(os.path.join(inc, "real", "real.hpp")))

    def test_get_config(self):
        """get_config() returns version, include path and C++ standard."""
        cfg = real.get_config()
        self.assertEqual(cfg["version"], real.__version__)
        self.assertEqual(cfg["include"], real.get_include())
        self.assertEqual(cfg["cxx_standard"], "c++20")


class TestUnicodeGroupNames(unittest.TestCase):
    """Text-mode group names follow str.isidentifier(); lookup uses the same octets.

    Compilation alone is not the witness: a name accepted but missing from group() /
    groupindex would be a silent drop-in break the other way.
    """

    def test_group_and_groupindex_resolve_unicode_names(self):
        import re as stdlib
        for pattern, text, name in (
            ("(?P<é>a)", "a", "é"),
            ("(?P<café>x)", "x", "café"),
            ("(?P<日本>y)", "y", "日本"),
            ("(?<é>z)", "z", "é"),
            ("(?P<a·b>q)", "q", "a·b"),
        ):
            with self.subTest(pattern=pattern):
                p = real.compile(pattern)
                m = p.fullmatch(text)
                self.assertEqual(m.group(name), text)
                self.assertEqual(dict(p.groupindex), {name: 1})
                self.assertEqual(p.sub(rf"[\g<{name}>]", text), f"[{text}]")
                if pattern.startswith("(?P<"):
                    r = stdlib.compile(pattern)
                    self.assertEqual(r.fullmatch(text).group(name), text)
                    self.assertEqual(dict(p.groupindex), dict(r.groupindex))

    def test_bytes_mode_still_rejects_non_ascii_names(self):
        import re as stdlib
        pat = "(?P<é>a)".encode()
        with self.assertRaises(real.error) as caught:
            real.compile(pat)
        self.assertIn("bad character in group name", caught.exception.msg)
        with self.assertRaises(stdlib.error):
            stdlib.compile(pat)

    def test_duplicate_unicode_name_is_redefinition(self):
        with self.assertRaises(real.error) as caught:
            real.compile("(?P<é>a)(?P<é>b)")
        self.assertIn("redefinition of group name", caught.exception.msg)


class TestPatternIntrospection(unittest.TestCase):
    """Pattern.groupindex and Pattern.flags expose the compiled pattern's metadata."""

    def test_groupindex(self):
        import re
        p = real.compile(r"(?P<year>\d{4})-(?P<month>\d{2})-(\d{2})")
        self.assertEqual(dict(p.groupindex), {"year": 1, "month": 2})  # group 3 is unnamed
        r = re.compile(r"(?P<year>\d{4})-(?P<month>\d{2})-(\d{2})", re.ASCII)
        self.assertEqual(dict(p.groupindex), dict(r.groupindex))       # parity with re
        self.assertEqual(dict(real.compile("abc").groupindex), {})

    def test_flags_reflect_compile_arguments(self):
        self.assertEqual(real.compile("x", real.I).flags & real.I, real.I)
        both = real.M | real.S
        self.assertEqual(real.compile("x", both).flags & both, both)
        self.assertEqual(real.compile("x").flags & real.I, 0)


class TestBackreferencesRejected(unittest.TestCase):
    """Backreferences are a documented limitation; the digit decoder must reject them with a
    clear error rather than silently mis-parsing (and never confuse them with octal escapes)."""

    def test_backref_rejected(self):
        for pattern in [r"(a)\1", r"(a)(b)\2", r"\1", r"\8", r"\12"]:
            with self.subTest(pattern=pattern):
                with self.assertRaises(real.error):
                    real.compile(pattern)

    def test_octal_still_compiles(self):
        # The twin of \1: octal escapes must NOT be rejected.
        for pattern in [r"\012", r"\101", r"\0", r"\000"]:
            with self.subTest(pattern=pattern):
                self.assertIsNotNone(real.compile(pattern))


class TestUnsupportedNamesTheEscapeHatch(unittest.TestCase):
    """An unsupported pattern must say how to proceed, not only that it stopped: the message
    carries the compatibility contract and ``fallback=True``. Syntax errors must not — a
    malformed pattern is malformed for ``re`` too, so the hint would be a wrong turn."""

    UNSUPPORTED = r"\b(\w+)\s+\1\b"  # a backreference: well-formed, beyond a linear engine

    def test_unsupported_message_names_fallback_and_the_contract(self):
        with self.assertRaises(real.error) as caught:
            real.compile(self.UNSUPPORTED)
        message = str(caught.exception)
        self.assertIn("backreferences are not supported", message)  # the cause survives in front
        self.assertIn("fallback=True", message)
        self.assertIn("COMPATIBILITY.md", message)

    def test_syntax_error_carries_no_fallback_hint(self):
        with self.assertRaises(real.error) as caught:
            real.compile(r"(unclosed")
        self.assertNotIn("fallback", str(caught.exception))

    def test_the_advertised_remedy_actually_works(self):
        """The hint has to be true, not encouraging: the message says fallback=True, so
        fallback=True must compile this very pattern and report the delegating engine."""
        pattern = real.compile(self.UNSUPPORTED, fallback=True)
        self.assertEqual(pattern.engine, "re")
        self.assertEqual(pattern.findall("le le chat est parti parti"), ["le", "parti"])

    def test_regex_set_does_not_advertise_a_policy_it_lacks(self):
        """RegexSet has no fallback parameter, so its rejection must not name one."""
        with self.assertRaises(real.error) as caught:
            real.RegexSet([self.UNSUPPORTED])
        self.assertNotIn("fallback", str(caught.exception))

    # Every construct the divergences page lists as excluded by design, the two lookaround
    # refusals, and the four "not supported YET" possessive/atomic forms -- all `unsupported`,
    # because the classification asks whether the pattern is well formed and beyond this engine,
    # not whether the gap is permanent. The fallback delegates to re verbatim, so re -- not this list -- decides which of
    # them the remedy is true for; the test asks re the same question the binding does.
    EXCLUDED_BY_DESIGN = [
        r"(a)\1",             # backreference, by number
        r"(?P<n>a)(?P=n)",    # backreference, by name
        r"(a)(?(1)b|c)",      # conditional group
        r"a(?C1)b",           # callout
        r"a(?R)b",            # recursion, whole pattern
        r"(a)(?1)",           # recursion, absolute
        r"(a)(?-1)",          # recursion, relative
        r"(?P<n>a)(?&n)",     # subroutine call, PCRE spelling
        r"(?P<n>a)(?P>n)",    # subroutine call, Python spelling
        r"(?=(?=a))",         # nested lookaround
        r"(?<=a*)b",          # unbounded lookaround
        # Rejected "not supported YET" rather than by design. Same classification, for the same
        # reason -- well formed, beyond this engine -- and here the remedy is not just offered but
        # true: re compiles all four, so the loop below asserts fallback=True actually runs them.
        r"(?:ab)*+",          # possessive over a compound body
        r"(?:ab)++",
        r"(?>ab|a)",          # atomic group over an alternating body
        # Bounded on purpose: an unbounded possessive in a lookaround is stopped earlier, by
        # the unbounded-lookaround check, and never reaches this refusal. The pair also
        # exercises BOTH arms of the oracle -- re takes the lookahead, refuses the lookbehind.
        r"(?=a{1,3}+)b",
        r"(?<=a{1,2}+)b",
    ]

    def test_every_excluded_construct_is_named_and_classified(self):
        """Each must be REFUSED, and refused with its own name -- "unknown extension" reads as a
        typo and taught the reader nothing about why the wall is there."""
        named = {
            r"(a)(?(1)b|c)": "conditional groups are not supported",
            r"a(?C1)b": "callouts are not supported",
            r"a(?R)b": "pattern recursion is not supported",
            r"(a)(?1)": "pattern recursion is not supported",
            r"(a)(?-1)": "pattern recursion is not supported",
            r"(?P<n>a)(?&n)": "subroutine calls are not supported",
            r"(?P<n>a)(?P>n)": "subroutine calls are not supported",
        }
        for pattern in self.EXCLUDED_BY_DESIGN:
            with self.subTest(pattern=pattern):
                with self.assertRaises(real.error) as caught:
                    real.compile(pattern)
                message = str(caught.exception)
                self.assertNotIn("unknown extension", message)
                self.assertIn("COMPATIBILITY.md", message)  # classified `unsupported`, not `syntax`
                if pattern in named:
                    self.assertIn(named[pattern], message)
        self.assertEqual(len(self.EXCLUDED_BY_DESIGN), 16)  # denominator

    def test_the_remedy_is_offered_exactly_where_re_can_take_the_pattern(self):
        """The advice is only worth giving where both halves hold. re is the oracle because the
        fallback IS re: whatever it compiles, fallback=True will run, and whatever it refuses
        would send the reader through a door that is not there."""
        import re as stdlib
        delegable = 0
        for pattern in self.EXCLUDED_BY_DESIGN:
            try:
                stdlib.compile(pattern)
                re_takes_it = True
            except stdlib.error:
                re_takes_it = False
            with self.subTest(pattern=pattern, re_takes_it=re_takes_it):
                with self.assertRaises(real.error) as caught:
                    real.compile(pattern)
                message = str(caught.exception)
                if re_takes_it:
                    delegable += 1
                    self.assertIn("pass fallback=True", message)
                    # and the promise must hold, not merely be printed
                    self.assertEqual(real.compile(pattern, fallback=True).engine, "re")
                else:
                    self.assertNotIn("pass fallback=True", message)
                    self.assertIn("does not help here", message)
                    # re's own class, not real.error: fallback delegates, so the delegate's
                    # refusal is what surfaces. Both are re.error, which is what a caller
                    # writing `except re.error` around a fallback compile relies on.
                    with self.assertRaises(stdlib.error):
                        real.compile(pattern, fallback=True)
        # Both arms must be exercised, or the test proves only one of them.
        self.assertGreater(delegable, 0)
        self.assertLess(delegable, len(self.EXCLUDED_BY_DESIGN))

    def test_the_oracle_is_asked_with_the_flags_the_fallback_would_use(self):
        """Same pattern, opposite advice, decided by the flag alone. real.U is a no-op here
        (Unicode is already the str default) so REAL refuses the backreference either way, but
        re rejects the UNICODE flag outright on a bytes pattern -- so the delegation that works
        without it raises with it. An oracle asked without the flags would promise both."""
        pattern = rb"(a)\1"

        with self.assertRaises(real.error) as caught:
            real.compile(pattern)
        self.assertIn("pass fallback=True", str(caught.exception))
        self.assertEqual(real.compile(pattern, fallback=True).engine, "re")

        with self.assertRaises(real.error) as caught:
            real.compile(pattern, real.U)
        self.assertIn("does not help here", str(caught.exception))
        with self.assertRaises(ValueError):  # re's own refusal of U on bytes, not a re.error
            real.compile(pattern, real.U, fallback=True)

    def test_a_syntax_error_is_offered_no_remedy_at_all(self):
        """Malformed is malformed for re too: neither arm of the advice applies."""
        for pattern in (r"(unclosed", r"a)", r"(?Z)", r"a{3,1}"):
            with self.subTest(pattern=pattern):
                with self.assertRaises(real.error) as caught:
                    real.compile(pattern)
                message = str(caught.exception)
                self.assertNotIn("fallback", message)
                self.assertNotIn("does not help here", message)


class TestErrorHierarchy(unittest.TestCase):
    """real.error must subclass re.error so ``except re.error:`` catches REAL's errors."""

    def test_real_error_subclasses_re_error(self):
        import re
        self.assertTrue(issubclass(real.error, re.error))
        self.assertTrue(issubclass(real.error, Exception))

    def test_error_caught_at_every_level(self):
        """A compile error is catchable as real.error (native), re.error (the
        re-compatibility point) and Exception (the common base)."""
        import re
        with self.assertRaises(real.error):
            real.compile("(")
        with self.assertRaises(re.error):     # <- the re-compatibility guarantee
            real.compile("(")
        with self.assertRaises(Exception):
            real.compile("(")


class TestBindingCleanup(unittest.TestCase):
    """Anti-regression smoke for the binding's exception/cleanup surface: match
    construction and the scan paths must build correct objects (no leak, no UB) across
    search / finditer / findall / split / sub. The real oracle for the OOM paths is a
    clean ``make sanitize``; these pin the happy paths the new guards wrap."""

    def test_search_groups_intact(self):
        p = real.compile(r"(\d+)-(\d+)")
        m = p.search("a 12-34 b")
        self.assertIsNotNone(m)
        self.assertEqual(m.span(1), (2, 4))
        self.assertEqual(m.span(2), (5, 7))
        self.assertEqual(m.group(1), "12")

    def test_finditer_and_findall(self):
        p = real.compile(r"(\d+)-(\d+)")
        self.assertEqual([m.span() for m in p.finditer("1-2 3-4")], [(0, 3), (4, 7)])
        self.assertEqual(p.findall("1-2 3-4"), [("1", "2"), ("3", "4")])

    def test_split_and_sub(self):
        self.assertEqual(real.compile(r"\s+").split("a b  c"), ["a", "b", "c"])
        self.assertEqual(real.compile(r"(\d+)").sub(r"<\1>", "a1b22"), "a<1>b<22>")
        self.assertEqual(real.compile(r"\d+").sub(lambda m: f"[{m.group()}]", "a1b22"),
                         "a[1]b[22]")


class TestReferenceCycles(unittest.TestCase):
    """A Match, a finditer iterator or a Pattern held by the subject or pattern it was made from is
    collected with it, as re's are: the binding's objects report their references to the cycle
    collector. Only a subject or pattern that is not an exact str or bytes can close such a cycle,
    so only those Matches are tracked; the rest stay off the collector, at no cost per match."""

    class Text(str):
        pass

    class Buffer(bytearray):
        pass

    def assert_collected(self, make):
        import gc
        import weakref
        holder = make()
        ref = weakref.ref(holder)
        del holder
        gc.collect()
        self.assertIsNone(ref(), "the cycle through %s was not collected" % make.__name__)

    def test_each_cycle_is_collected(self):
        def match_in_subject():
            s = self.Text("xa")
            s.held = real.search("a", s)
            return s

        def iterator_in_subject():
            s = self.Text("aaa")
            s.held = real.finditer("a", s)
            next(s.held)
            return s

        def pattern_in_pattern():
            s = self.Text("a+q")
            s.held = real.compile(s)
            real.purge()
            return s

        def match_of_pattern_in_pattern():
            s = self.Text("a+r")
            s.held = real.compile(s).search("xaar")
            real.purge()
            return s

        def iterator_in_buffer():
            b = self.Buffer(b"aa")
            b.held = real.compile(b"a").finditer(b)
            next(b.held)
            return b

        def match_in_buffer():
            b = self.Buffer(b"aa")
            b.held = real.compile(b"a").search(b)
            return b

        cases = [match_in_subject, iterator_in_subject, pattern_in_pattern,
                 match_of_pattern_in_pattern, iterator_in_buffer, match_in_buffer]
        for make in cases:
            with self.subTest(case=make.__name__):
                self.assert_collected(make)
        self.assertEqual(len(cases), 6)  # denominator

    def test_only_a_match_that_can_cycle_is_tracked(self):
        import gc
        self.assertFalse(gc.is_tracked(real.search("a", "xa")))
        self.assertFalse(gc.is_tracked(real.compile(b"a").search(b"xa")))
        cyclic = real.search("a", self.Text("xa"))
        self.assertTrue(gc.is_tracked(cyclic))
        self.assertIsInstance(cyclic, real.Match)
        self.assertEqual((cyclic.span(), cyclic.group(), cyclic[0]), ((1, 2), "a", "a"))
        self.assertEqual(repr(cyclic), "<real.Match object; span=(1, 2), match='a'>")

    def test_match_takes_no_subclass(self):
        for module in (real, re):
            with self.subTest(module=module.__name__), self.assertRaises(TypeError) as caught:
                type("Sub", (module.Match,), {})
            self.assertEqual(str(caught.exception),
                             "type '%s.Match' is not an acceptable base type" % module.__name__)


class TestMatchRepr(unittest.TestCase):
    """Match.__repr__ mirrors re's format (only the module prefix differs)."""

    def test_repr_mirrors_re(self):
        import re
        for pattern, text in [(r"(\d+)", "abc 123 def"), (r".+", "x" * 100),
                              (r".+", "café crème")]:
            with self.subTest(pattern=pattern):
                pm = real.compile(pattern).search(text)
                rm = re.compile(pattern, re.ASCII).search(text)
                self.assertEqual(repr(pm).replace("real.Match", "re.Match"), repr(rm))

    def test_repr_bytes(self):
        import re
        pm = real.compile(rb"\w+").search(b"hello")
        rm = re.compile(rb"\w+").search(b"hello")
        self.assertEqual(repr(pm).replace("real.Match", "re.Match"), repr(rm))


class TestPatternValueSemantics(unittest.TestCase):
    """re.Pattern is a value type: equal text + flags compare equal and hash equal."""

    def test_equality_and_hash(self):
        a = real.compile("ab+", real.I)
        real.purge()
        b = real.compile("ab+", real.I)             # distinct object, same text + flags
        self.assertIsNot(a, b)
        self.assertEqual(a, b)
        self.assertEqual(hash(a), hash(b))
        self.assertEqual(len({a, b, real.compile("ab+", real.I)}), 1)  # usable as set/dict keys

    def test_inequality(self):
        a = real.compile("ab+", real.I)
        self.assertNotEqual(a, real.compile("ab+"))            # different flags
        self.assertNotEqual(a, real.compile("ab*", real.I))   # different text
        self.assertNotEqual(a, real.compile(b"ab+", real.I))  # str vs bytes

    def test_compare_to_non_pattern(self):
        a = real.compile("x")
        self.assertFalse(a == 42)   # NotImplemented -> Python falls back, no crash
        self.assertTrue(a != 42)
        self.assertNotEqual(a, "x")


class TestUnicodeAndConstructs(unittest.TestCase):
    r"""\u / \U code-point escapes, (?#...) comments, and clean rejections."""

    def test_unicode_escape_rejections(self):
        # str-mode \u / \U / \N{U+XXXX} work (see parity tests); these malformed forms are rejected
        # with clear errors — a surrogate, out of range, or incomplete hex.
        for pattern in [r"\uD800", r"\U00110000", r"\u00e", r"\U0001F60",
                        r"\N{U+D800}", r"\N{U+110000}", r"\N{U+}", r"\N{0041}"]:
            with self.subTest(pattern=pattern):
                with self.assertRaises(real.error):
                    real.compile(pattern)

    def test_unicode_escape_rejected_in_bytes(self):
        for pattern in [rb"\u0041", rb"\U0001F600", rb"[\u0041]"]:
            with self.subTest(pattern=pattern):
                with self.assertRaises(real.error):
                    real.compile(pattern)

    def test_non_ascii_class_member_reads_as_the_mode_s_unit(self):
        # str mode: the member is a code point, so `[é]` is the character é.
        self.assertIsNotNone(real.compile(r"[\u00e9]").search("é"))
        self.assertIsNotNone(real.compile(r"[é]").search("a café"))
        # bytes mode: the member is a BYTE, so the same class is the two bytes é is written with
        # and each matches on its own -- `re`'s reading, which this used to reject outright.
        self.assertEqual(real.compile(b"[\xc3\xa9]").findall(b"\xc3\xa9x"),
                         re.compile(b"[\xc3\xa9]").findall(b"\xc3\xa9x"))
        self.assertIsNone(real.compile(b"[\xc3\xa9]").fullmatch(b"\xc3\xa9"))

    def test_icase_unicode_escape_folds(self):
        # \u00e9 (é) is a code-point literal, so under icase it folds like the raw é -- it matches É
        # (Unicode case folding). A \xHH escape keeps byte provenance and does NOT fold.
        self.assertIsNotNone(real.compile(r"\u00e9", real.I).search("é"))
        self.assertIsNotNone(real.compile(r"\u00e9", real.I).search("É"))
        self.assertIsNone(real.compile(rb"\xe9", real.I).search(b"\xc9"))  # \xHH byte provenance: no fold

    def test_group_construct_rejections(self):
        for pattern in [r"(?P=name)", r"(?(1)a|b)", r"(a)(?(1)b)"]:
            with self.subTest(pattern=pattern):
                with self.assertRaises(real.error):
                    real.compile(pattern)


if __name__ == "__main__":
    unittest.main()
