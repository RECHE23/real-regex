"""Python threads sharing patterns, iterators and matches get the answers one thread gets. On a free-threaded CPython
(3.14t) importing real leaves the GIL disabled, and these threads run at once; elsewhere the GIL takes turns, and the
same answers are still owed. CI runs this module alone first, before a module that enables the GIL is imported."""

import os
import subprocess
import sys
import sysconfig
import threading
import unittest

import real

FREE_THREADED = bool(sysconfig.get_config_var("Py_GIL_DISABLED"))
THREADS = 8

# Non-ASCII, so a character offset is not a byte offset and the matches of one scan share its walk of the subject.
SUBJECT = "".join(f"é{i} naïve-{i % 7} ünïcödé {i * 31 % 97} " for i in range(400))
PATTERN = r"(?P<word>\w+)-(?P<digit>\d)"


def run_together(work, threads=THREADS):
    """Runs work(index) on `threads` threads released together; returns their results, in thread order."""
    barrier = threading.Barrier(threads)
    results = [None] * threads
    failures = []

    def body(index):
        barrier.wait()
        try:
            results[index] = work(index)
        except BaseException as caught:  # pylint: disable=broad-exception-caught
            failures.append(caught)

    pool = [threading.Thread(target=body, args=(i,)) for i in range(threads)]
    for thread in pool:
        thread.start()
    for thread in pool:
        thread.join()
    if failures:
        raise failures[0]
    return results


def everything(pattern, subject):
    """What one pattern answers on one subject, through each surface that fills a cache on first use."""
    matches = list(pattern.finditer(subject))
    return (
        [m.span() for m in matches],
        [m.span("digit") for m in matches],
        [m.groupdict() for m in matches],
        pattern.groupindex,
        pattern.findall(subject)[:50],
        pattern.sub(r"\g<digit>:\g<word>", subject),
        pattern.sub(r"<\1>", subject),
        pattern.subn(r"\g<digit>:\g<word>", subject),
        pattern.split(subject)[:50],
    )


class SharedObjects(unittest.TestCase):
    @unittest.skipUnless(FREE_THREADED, "not a free-threaded CPython")
    def test_the_gil_stays_disabled(self):
        # In a process of its own: a module imported before this one (the oracle `regex`) may have enabled it.
        probe = "import sys, real; print(sys._is_gil_enabled())"
        answer = subprocess.run([sys.executable, "-c", probe], capture_output=True, text=True, check=True,
                                env={**os.environ, "PYTHONPATH": os.pathsep.join(sys.path)})
        self.assertEqual(answer.stdout.strip(), "False", answer.stderr)

    def test_one_pattern_shared(self):
        expected = everything(real.compile(PATTERN), SUBJECT)
        for _ in range(5):
            shared = real.compile(PATTERN, real.UNICODE)  # a fresh one each round: its caches are filled at once
            real.purge()
            answers = run_together(lambda _index: everything(shared, SUBJECT))
            for answer in answers:
                self.assertEqual(answer, expected)

    def test_two_templates_in_turn(self):
        # sub caches its last template: threads replacing it with another must each get their own.
        pattern = real.compile(PATTERN)
        templates = [r"\g<digit>:\g<word>", r"[\2|\1]"]
        expected = [pattern.sub(t, SUBJECT[:2000]) for t in templates]

        def work(index):
            out = []
            for k in range(60):
                choice = (index + k) % 2
                out.append(pattern.sub(templates[choice], SUBJECT[:2000]) == expected[choice])
            return all(out)

        self.assertEqual(run_together(work), [True] * THREADS)

    def test_one_iterator_shared(self):
        # Each match is yielded once, to one thread, and none is lost.
        expected = [m.span() for m in real.compile(PATTERN).finditer(SUBJECT)]
        for _ in range(5):
            shared = real.compile(PATTERN).finditer(SUBJECT)
            taken = run_together(lambda _index: [m.span() for m in shared])
            spans = sorted(span for part in taken for span in part)
            self.assertEqual(spans, expected)

    def test_matches_of_one_scan_read_on_several_threads(self):
        # The matches of one scan share its walk of the subject; each fills its character offsets on first read.
        pattern = real.compile(PATTERN)
        expected = [(m.span(), m.span("word"), m.start("digit")) for m in pattern.finditer(SUBJECT)]
        for _ in range(5):
            matches = list(pattern.finditer(SUBJECT))

            def work(index, matches=matches):
                order = matches if index % 2 == 0 else list(reversed(matches))
                seen = {id(m): (m.span(), m.span("word"), m.start("digit")) for m in order}
                return [seen[id(m)] for m in matches]

            for answer in run_together(work):
                self.assertEqual(answer, expected)

    def test_one_match_read_at_once(self):
        pattern = real.compile(PATTERN)
        for _ in range(20):
            match = pattern.search(SUBJECT, 500)
            expected = (match.span(), match.span("digit"), match.groupdict(), match.regs)
            match = pattern.search(SUBJECT, 500)  # fresh: its spans are filled by the threads below
            for answer in run_together(lambda _index, m=match: (m.span(), m.span("digit"), m.groupdict(), m.regs)):
                self.assertEqual(answer, expected)

    def test_one_set_shared(self):
        members = [r"^é", r"naïve-\d", r"\d{3}", r"ünï\w+"] + [f"word{i}" for i in range(60)]
        shared = real.RegexSet(members)
        lines = SUBJECT.split(" ")[:400]
        expected = [shared.which(line) for line in lines]
        for answer in run_together(lambda _index: [shared.which(line) for line in lines]):
            self.assertEqual(answer, expected)


if __name__ == "__main__":
    unittest.main()
