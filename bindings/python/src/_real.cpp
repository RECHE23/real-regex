// REAL — Python extension module (CPython Limited API, abi3).
//
// Exposes the C++ engine with an `re`-compatible surface:
//   _real.compile(pattern, flags) -> Pattern
//   Pattern.match/fullmatch/search/findall/finditer/split/sub/subn
//   Match.group/groups/groupdict/start/end/span/__getitem__
//
// Both str and bytes patterns are supported, never mixed (like re).
// Matching runs on UTF-8 bytes; REAL guarantees codepoint-aligned match
// boundaries, so group texts are decoded straight from byte slices, and
// byte offsets are converted to character indices only for start/end/span
// (free when the subject is pure ASCII: byte == character).

#define PY_SSIZE_T_CLEAN
// The floor that actually governs this translation unit: it redefines setup.py's -D right before
// Python.h, so the two must agree — `make check-abi3-floor` asserts it, against requires-python,
// the cibuildwheel selector and the wheel tag as well. 3.11 is where the buffer protocol
// (Py_buffer, PyObject_GetBuffer, PyBuffer_Release) entered the stable ABI.
// A free-threaded CPython has no limited API: setup.py defines REAL_FREE_THREADED there, and the module is built
// against that interpreter's own version.
#ifndef REAL_FREE_THREADED
#define Py_LIMITED_API 0x030B0000
#endif
#include <Python.h>

#include <real/real.hpp>
#include <real/regex_set.hpp>
#include <sciforge/binding/error.hpp>
#include <sciforge/binding/gil.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Module state (single-phase init: simple globals)
// ---------------------------------------------------------------------------

// Where Python threads run at once (a free-threaded CPython), what an object fills on first use is filled under a
// critical section on it: the GIL's guarantee, for that object alone, suspended where the thread would block. The
// code inside reads the state again after each call that can suspend it, as it did after each call that could
// release the GIL. Elsewhere the GIL serialises it, and these are plain blocks.
#ifdef Py_GIL_DISABLED
#define REAL_LOCKED_BEGIN(object) Py_BEGIN_CRITICAL_SECTION(reinterpret_cast<PyObject*>(object));
#define REAL_LOCKED_END Py_END_CRITICAL_SECTION();
#else
#define REAL_LOCKED_BEGIN(object) {
#define REAL_LOCKED_END }
#endif

PyObject* error_type = nullptr;    // real.error
PyObject* pattern_type = nullptr;  // real.Pattern
PyObject* match_type = nullptr;    // real.Match
// real.Match again, as a cycle-collected subtype: the Match of a subject or pattern that is not an
// exact str or bytes, which is the only Match a cycle can pass through (see may_cycle).
PyObject* cyclic_match_type = nullptr;
PyObject* match_iterator_type = nullptr;  // real.MatchIterator (internal: created, not exposed)
PyObject* regex_set_type = nullptr;  // real._RegexSet (internal: wrapped by real.RegexSet)

// RAII GIL release (restores on every exit, including a throw): the shared
// sciforge::binding::gil_release, kept under the local name the call sites use.
using GilRelease = sciforge::binding::gil_release;

// Releasing the GIL costs a thread-state save/restore (plus re-acquire contention)
// that only pays off once the pure-C++ work outlasts it; subject size is the a-priori
// proxy for that work, so below a threshold the GIL is simply kept. Two thresholds,
// because the two paths have different serial tails (measured — see BENCHMARKS.md):
//
//  - Single-shot match/fullmatch/search returns ONE match, so essentially all the
//    work is the parallelisable scan. 512 B is where the scan first outlasts the
//    toggle.
//  - findall/split then BUILD O(matches) Python objects under the GIL. That serial
//    tail both caps scaling (~2x for fast-scanning patterns) and, on small
//    match-dense subjects, makes the frequent toggling *regress* multi-thread
//    throughput (the per-call toggle/contention dwarfs a sub-millisecond call). The
//    no-regression point sits near 2 KB for the fastest-scanning patterns; 4 KB keeps
//    a margin and a gain across thread counts.
constexpr Py_ssize_t gil_release_min_bytes         = 512;   //!< single-shot scan (run_single)
constexpr Py_ssize_t gil_release_collect_min_bytes = 4096;  //!< findall/split collect-spans phase

// Python re flag values.
//
// Bit 1 has no name here on purpose. `re` ignores it on every interpreter this binding supports:
// it was re.TEMPLATE before 3.12 (itself a no-op for compilation), and since 3.12 it is nothing at
// all -- `re.compile("a", 1)` compiles, does not fold case, and echoes 33 in `Pattern.flags`.
// Refusing it made `real.compile("a", True)` an error, and a boolean read as "switch it on" is the
// plausible slip rather than a contrived one. So it is ACCEPTED and translates to nothing, exactly
// as re.U does a few lines below. No `real.TEMPLATE` is exported and no message names it: the
// constant does not exist on any supported version, so putting the word in front of a user would
// describe something they cannot have.
constexpr unsigned long PYFLAG_IGNORED_BIT_1 = 1;
constexpr unsigned long PYFLAG_IGNORECASE = 2;
constexpr unsigned long PYFLAG_LOCALE = 4;
constexpr unsigned long PYFLAG_MULTILINE = 8;
constexpr unsigned long PYFLAG_DOTALL = 16;
constexpr unsigned long PYFLAG_UNICODE = 32;
constexpr unsigned long PYFLAG_VERBOSE = 64;
constexpr unsigned long PYFLAG_DEBUG = 128;
constexpr unsigned long PYFLAG_ASCII = 256;

// ---------------------------------------------------------------------------
// Objects
// ---------------------------------------------------------------------------

struct repl_segment;

struct PatternObject {
    PyObject_HEAD
    PyObject* pattern_obj;  // original str or bytes
    real::regex* rx;
    unsigned long py_flags;
    int is_bytes;
    bool cyclic;  // pattern_obj is not an exact str or bytes, so its Matches may sit on a cycle
    // sub's last template, parsed: keyed by the repl object itself (held, so its identity is not reused) and only
    // an exact str or bytes (immutable); shared so a scan that released the GIL keeps its segments when another
    // thread replaces them. Reparsing per call cost a rich template ~220 ns over a ~300 ns sub.
    PyObject* repl_key;
    std::shared_ptr<const std::vector<repl_segment>>* repl_segments;
    // The named groups as Python objects, built on first use: a tuple of (name, index) pairs for groupdict, and
    // the dict groupindex copies. Rebuilding each name per call cost groupdict twice re's time.
    PyObject* group_names;
    PyObject* group_index;
};

// A UTF-8 walk position shared by every Match one scan yields, so converting byte offsets to
// character offsets is O(subject) across the WHOLE iteration instead of O(offset) per match.
// Without it, `for m in finditer(...): m.start()` on a non-ASCII subject is quadratic: measured
// 11.3 / 41.4 / 192.6 / 633.2 ms as the subject doubles, against 1.6 / 1.6 / 3.3 / 7.0 for the same
// loop reading only .group(). Held by the iterator and by every Match it produced, refcounted
// because a Match legitimately outlives its iterator.
struct char_cursor {
    Py_ssize_t byte_at;  //!< How far into the subject the walk has advanced.
    Py_ssize_t chars;    //!< Characters counted in [0, byte_at).
#ifdef Py_GIL_DISABLED
    std::atomic<Py_ssize_t> refs;  //!< Owners: the iterator plus every live Match from it, released on any thread.
    std::mutex lock;               //!< Held to read or move the walk, never across a call into Python.
#else
    Py_ssize_t refs;     //!< Owners: the iterator plus every live Match from it.
#endif
};

// The cursor's lock where Python threads run at once; the GIL serialises them elsewhere. Held only around reads and
// writes of the walk, which call nothing in Python, so a thread waiting for it never holds up a collection.
class cursor_lock {
public:
#ifdef Py_GIL_DISABLED
    explicit cursor_lock(char_cursor* cursor) : cursor_(cursor) {
        if (cursor_ != nullptr) { cursor_->lock.lock(); }
    }
    ~cursor_lock() {
        if (cursor_ != nullptr) { cursor_->lock.unlock(); }
    }
#else
    explicit cursor_lock(char_cursor* /*cursor*/) noexcept {}
    ~cursor_lock() = default;
#endif
    cursor_lock(const cursor_lock&) = delete;
    cursor_lock& operator=(const cursor_lock&) = delete;
    cursor_lock(cursor_lock&&) = delete;
    cursor_lock& operator=(cursor_lock&&) = delete;

#ifdef Py_GIL_DISABLED
private:
    char_cursor* cursor_;
#endif
};

char_cursor* cursor_new() {
    auto* c = new (std::nothrow) char_cursor {0, 0, 1};
    return c;  // nullptr is a valid "no acceleration" answer; the walk then starts from 0
}
char_cursor* cursor_incref(char_cursor* c) {
    if (c != nullptr) { ++c->refs; }
    return c;
}
void cursor_decref(char_cursor* c) {
    if (c != nullptr && --c->refs == 0) { delete c; }
}

// A variable-size object: its spans follow it in the one allocation Python makes (tp_itemsize), where two
// heap vectors cost two allocations each per match.
struct MatchObject {
    PyObject_VAR_HEAD
    PyObject* subject;  // str or bytes searched
    PyObject* pattern;  // owning PatternObject
    char_cursor* cursor;  // shared monotone UTF-8 walk, or nullptr (then every conversion starts at 0)
    // Effective (clamped) pos/endpos of the matching call, as re exposes them: character
    // offsets for a str subject, byte offsets for bytes.
    Py_ssize_t pos;
    Py_ssize_t endpos;
    // Span slots: 2*(groups+1), -1 for unset. The byte spans (indexing the UTF-8 data) come first,
    // then the char spans Python sees (equal for bytes and ASCII subjects), filled on first use.
    Py_ssize_t nslots;
    bool char_ready;
};

// The byte spans, right after the object; the char spans follow them.
Py_ssize_t* byte_spans(MatchObject* match) {
    return reinterpret_cast<Py_ssize_t*>(reinterpret_cast<char*>(match) + sizeof(MatchObject));
}
Py_ssize_t* char_spans(MatchObject* match) { return byte_spans(match) + match->nslots; }

PatternObject* as_pattern(PyObject* obj) { return reinterpret_cast<PatternObject*>(obj); }
MatchObject* as_match(PyObject* obj) { return reinterpret_cast<MatchObject*>(obj); }

// Pattern and MatchIterator are cycle-collected, as re's are: each holds an object the caller
// chose, and a str subclass as pattern or subject can hold what was made from it. A Match is, too,
// only when it can sit on a cycle -- see cyclic_match_type: an exact str or bytes refers to nothing,
// and a Pattern's other references are built here and never handed out. A cycle-collected Match
// cost a finditer step 5 ns in allocation alone, tracked or not. None defines tp_clear: their
// references never change after construction, so, as for a tuple, the user object on any such
// cycle is the one the collector clears.
bool may_cycle(PyObject* held) { return PyUnicode_CheckExact(held) == 0 && PyBytes_CheckExact(held) == 0; }

void Pattern_dealloc(PyObject* self) {
    PyTypeObject* tp = Py_TYPE(self);
    PatternObject* pattern = as_pattern(self);
    PyObject_GC_UnTrack(self);
    delete pattern->rx;
    delete pattern->repl_segments;
    Py_XDECREF(pattern->repl_key);
    Py_XDECREF(pattern->group_names);
    Py_XDECREF(pattern->group_index);
    Py_XDECREF(pattern->pattern_obj);
    PyObject_GC_Del(self);
    Py_DECREF(reinterpret_cast<PyObject*>(tp));
}

int Pattern_traverse(PyObject* self, visitproc visit, void* arg) {
    PatternObject* pattern = as_pattern(self);
    Py_VISIT(Py_TYPE(self));
    Py_VISIT(pattern->pattern_obj);
    Py_VISIT(pattern->repl_key);
    Py_VISIT(pattern->group_names);
    Py_VISIT(pattern->group_index);
    return 0;
}

void Match_release(MatchObject* match) {
    cursor_decref(match->cursor);
    Py_XDECREF(match->subject);
    Py_XDECREF(match->pattern);
}

void Match_dealloc(PyObject* self) {
    PyTypeObject* tp = Py_TYPE(self);
    Match_release(as_match(self));
    PyObject_Free(self);
    Py_DECREF(reinterpret_cast<PyObject*>(tp));
}

void CyclicMatch_dealloc(PyObject* self) {
    PyTypeObject* tp = Py_TYPE(self);
    PyObject_GC_UnTrack(self);
    Match_release(as_match(self));
    PyObject_GC_Del(self);
    Py_DECREF(reinterpret_cast<PyObject*>(tp));
}

int Match_traverse(PyObject* self, visitproc visit, void* arg) {
    MatchObject* match = as_match(self);
    Py_VISIT(Py_TYPE(self));
    Py_VISIT(match->subject);
    Py_VISIT(match->pattern);
    return 0;
}

// ---------------------------------------------------------------------------
// Subject handling
// ---------------------------------------------------------------------------

struct subject_view {
    const char* data;
    Py_ssize_t len;
    bool char_is_byte;  // bytes subject, or pure-ASCII str

    [[nodiscard]] std::string_view view() const {
        return {data, static_cast<std::size_t>(len)};
    }
};

// The C++ lazy match cursor for the dynamic-storage regex: exactly what
// find_iter().begin() yields. basic_match_iterator owns its VM scratch (state_)
// and cursor (pos_/done_/current_) and reads only an immutable program view, so
// operator++ touches NO shared Pattern state (scratch_slots) — independent
// iterators over the same Pattern are reentrant by construction (see real.hpp).
using match_iter_t =
    decltype(std::declval<const real::regex&>().find_iter(std::string_view {}).begin());

// PyObject_New gives raw storage and runs no constructor, so every field here is a plain C type
// set by hand at construction — including the buffer export, which is carried as the Py_buffer
// itself rather than as a subject_ref for exactly that reason. The scoped RAII form serves the
// call sites; this one is released by dealloc, the same discipline as `cur` and the refs.
struct MatchIteratorObject {
    PyObject_HEAD
    PyObject* pattern;   // owning PatternObject: keeps the regex program + pattern text alive
    PyObject* subject;   // str, bytes or a bytes-like object: keeps the scanned bytes alive
    subject_view sv;     // by value: a non-owning view into `subject`'s bytes
    Py_buffer buf;       // the subject's buffer export, held for the whole scan (see buf_owned)
    bool buf_owned;      // an export is outstanding: `sv` borrows it and dealloc must release it
    Py_ssize_t pos;      // the iterator's pos/endpos (char for str, byte for bytes), copied
    Py_ssize_t endpos;   // onto each yielded Match's .pos/.endpos
    match_iter_t* cur;   // heap cursor; its text_/prog_ borrow `subject` and the regex
    char_cursor* chars;  // shared UTF-8 walk position handed to every Match this scan yields
    std::uint64_t steps; // matches yielded, so a step that another thread overtook is told apart
};

void MatchIterator_dealloc(PyObject* self) {
    PyTypeObject* tp = Py_TYPE(self);
    auto* it = reinterpret_cast<MatchIteratorObject*>(self);
    PyObject_GC_UnTrack(self);
    delete it->cur;  // delete the cursor BEFORE releasing the bytes and refs it borrows from
    if (it->buf_owned) {
        PyBuffer_Release(&it->buf);
    }
    cursor_decref(it->chars);
    Py_XDECREF(it->subject);
    Py_XDECREF(it->pattern);
    PyObject_GC_Del(self);
    Py_DECREF(reinterpret_cast<PyObject*>(tp));
}

int MatchIterator_traverse(PyObject* self, visitproc visit, void* arg) {
    auto* it = reinterpret_cast<MatchIteratorObject*>(self);
    Py_VISIT(Py_TYPE(self));
    Py_VISIT(it->subject);
    Py_VISIT(it->pattern);
    if (it->buf_owned) {
        Py_VISIT(it->buf.obj);  // the export holds its own reference to the exporter
    }
    return 0;
}

// Holds a subject's bytes for as long as the caller needs them. `str` and `bytes` need nothing
// beyond the caller's reference — their storage is immutable and already materialised — so those
// take the no-export path and this is a plain view. Any OTHER bytes-like object (bytearray,
// memoryview, array, mmap) is borrowed through the buffer protocol: the export pins the exporter's
// memory, and a resizable exporter such as bytearray refuses to resize while one is outstanding,
// so neither the pointer nor the length can move under the view. The export must be released, and
// only with the GIL held — which is why this is RAII and not a bare Py_buffer: a mid-function
// error return is the common case at these call sites, and each one would otherwise have to
// remember.
struct subject_ref {
    subject_view sv {nullptr, 0, true};
    Py_buffer    buf {};
    bool         owned = false;  // `buf` holds an export that is still ours to release

    subject_ref()                              = default;
    subject_ref(const subject_ref&)            = delete;
    subject_ref& operator=(const subject_ref&) = delete;

    ~subject_ref() { reset(); }

    void reset() {
        if (owned) {
            owned = false;
            PyBuffer_Release(&buf);
        }
    }

    // Hands the export, if any, to a caller that will release it itself — finditer's iterator,
    // which must keep the bytes pinned across __next__ calls and frees them in its dealloc. A
    // PyBUF_SIMPLE export is a flat block (shape/strides/suboffsets all null), so copying the
    // struct moves the whole thing and the source simply stops owning it.
    void transfer(Py_buffer* dst, bool* dst_owned) {
        *dst = buf;
        *dst_owned = owned;
        owned = false;
    }
};

// The type name re prints in its subject TypeErrors, rebuilt from attributes. re reads tp_name,
// which the stable ABI hides and for which PyType_GetName is NOT a substitute: that returns
// __name__, so a type whose tp_name is module-qualified (re.Pattern, decimal.Decimal, _io.StringIO
// — anything static, or heap-allocated from a dotted spec name) would lose its module. tp_name is
// the bare __name__ only for a class written in Python — a heap type that is still MUTABLE — and
// for anything under builtins; everything else is module-qualified. __name__ rather than
// __qualname__ on both arms: a spec name is split at its LAST dot, so the tail is never itself
// dotted, and a class nested inside a function has a __qualname__ tp_name knows nothing about
// ("Outer.<locals>.Local"). Returns a new reference, or nullptr with an error set for a caller
// that must fall back to a nameless message.
PyObject* subject_type_name(PyObject* obj) {
    PyObject* type = reinterpret_cast<PyObject*>(Py_TYPE(obj));
    PyObject* name = PyObject_GetAttrString(type, "__name__");
    if (name == nullptr) {
        return nullptr;
    }
    const unsigned long flags = PyType_GetFlags(Py_TYPE(obj));
    if ((flags & Py_TPFLAGS_HEAPTYPE) != 0 && (flags & Py_TPFLAGS_IMMUTABLETYPE) == 0) {
        return name;  // written in Python: tp_name is the bare name
    }
    PyObject* module = PyObject_GetAttrString(type, "__module__");
    if (module == nullptr) {
        PyErr_Clear();  // no __module__ to qualify with; the bare name is the best answer
        return name;
    }
    PyObject* out = name;
    if (PyUnicode_Check(module) && PyUnicode_CompareWithASCIIString(module, "builtins") != 0) {
        out = PyUnicode_FromFormat("%U.%U", module, name);
        Py_DECREF(name);
    }
    Py_DECREF(module);
    return out;
}

// re's wording for a subject that is neither a string nor bytes-like at all.
void set_not_string_like(PyObject* obj) {
    PyObject* name = subject_type_name(obj);
    if (name == nullptr) {
        PyErr_Clear();  // an error message must never mask the error it reports
        PyErr_SetString(PyExc_TypeError, "expected string or bytes-like object");
        return;
    }
    PyErr_Format(PyExc_TypeError, "expected string or bytes-like object, got '%U'", name);
    Py_DECREF(name);
}

// `is_bytes` rather than a PatternObject*: shared by Pattern (pat->is_bytes) and RegexSet
// (rs->is_bytes) — both just need to know which of str/bytes the subject must be.
//
// The dispatch is re's, in re's order: str first, then bytes, then whatever exports a flat
// contiguous buffer is "bytes-like", and only what does none of the three gets the "expected
// string or bytes-like object" form. Ordering by the subject rather than by the pattern is what
// makes the last arms reachable at all — asking `is_bytes` first answers every non-matching
// subject with the mismatch sentence, which tells a caller who passed None that they used a
// string pattern on a bytes-like object.
//
// PyBUF_SIMPLE is re's own request, and it carries the contiguity requirement: a strided or
// released memoryview fails it and lands in the last arm, exactly as in re. `bytes` is checked
// before the buffer arm rather than folded into it because an export would cost a slot call and
// a release for storage that cannot move anyway.
int acquire_subject(int is_bytes, PyObject* obj, subject_ref* out) {
    if (PyUnicode_Check(obj)) {
        if (is_bytes != 0) {
            PyErr_SetString(PyExc_TypeError,
                            "cannot use a bytes pattern on a string-like object");
            return -1;
        }
        Py_ssize_t len = 0;
        const char* data = PyUnicode_AsUTF8AndSize(obj, &len);
        if (data == nullptr) {
            return -1;
        }
        out->sv = {data, len, PyUnicode_GetLength(obj) == len};
        return 0;
    }
    if (PyBytes_Check(obj)) {
        if (is_bytes == 0) {
            PyErr_SetString(PyExc_TypeError,
                            "cannot use a string pattern on a bytes-like object");
            return -1;
        }
        char* data = nullptr;
        Py_ssize_t len = 0;
        if (PyBytes_AsStringAndSize(obj, &data, &len) < 0) {
            return -1;
        }
        out->sv = {data, len, true};
        return 0;
    }
    if (PyObject_GetBuffer(obj, &out->buf, PyBUF_SIMPLE) < 0) {
        PyErr_Clear();  // the exporter's own complaint; re reports the type it could not read
        set_not_string_like(obj);
        return -1;
    }
    out->owned = true;  // set before any further failure: from here the export must be released
    if (is_bytes == 0) {
        out->reset();
        PyErr_SetString(PyExc_TypeError,
                        "cannot use a string pattern on a bytes-like object");
        return -1;
    }
    out->sv = {static_cast<const char*>(out->buf.buf), out->buf.len, true};
    return 0;
}

// Builds Python-visible spans from byte spans: identity when chars are
// bytes, otherwise one pass over the subject counting codepoints.
void compute_char_spans(const subject_view& sv, const Py_ssize_t* bytes, Py_ssize_t* out,
                        std::size_t nslots, char_cursor* cursor = nullptr) {
    std::copy(bytes, bytes + nslots, out);
    if (sv.char_is_byte) {
        return;
    }
    // The slots to convert, in byte order. Inline up to 16 groups: a first span read on a non-ASCII subject paid
    // a heap vector per match.
    real::detail::small_vec<std::size_t, 32> order;
    for (std::size_t i = 0; i < nslots; ++i) {
        if (bytes[i] >= 0) {
            order.push_back(i);
        }
    }
    const std::size_t count = order.size();
    for (std::size_t a = 1; a < count; ++a) {  // insertion sort: tiny n
        const std::size_t key = order[a];
        std::size_t b = a;
        while (b > 0 && bytes[order[b - 1]] > bytes[key]) {
            order[b] = order[b - 1];
            --b;
        }
        order[b] = key;
    }
    // Resume from the shared walk when it has not passed the first offset we need. finditer yields
    // matches in increasing order, so this is the ordinary case and it makes the whole iteration one
    // pass over the subject. Reading matches out of order (a saved list walked backwards) simply
    // finds the cursor ahead of the target and restarts at 0 -- correct, just not accelerated.
    Py_ssize_t byte_at = 0;
    Py_ssize_t chars = 0;
    if (cursor != nullptr && count != 0) {
        const cursor_lock held {cursor};
        if (cursor->byte_at <= bytes[order[0]]) {
            byte_at = cursor->byte_at;
            chars = cursor->chars;
        }
    }
    for (std::size_t k = 0; k < count; ++k) {
        const std::size_t slot   = order[k];
        const Py_ssize_t  target = bytes[slot];
        while (byte_at < target) {
            chars += (static_cast<unsigned char>(sv.data[byte_at]) & 0xC0) != 0x80 ? 1 : 0;
            ++byte_at;
        }
        out[slot] = chars;
    }
    // Publish only a forward move: a restart-from-0 conversion must not rewind the shared walk for
    // the matches that still have it ahead of them.
    if (cursor != nullptr) {
        const cursor_lock held {cursor};
        if (byte_at > cursor->byte_at) {
            cursor->byte_at = byte_at;
            cursor->chars = chars;
        }
    }
}

// Decodes subject bytes [s, e) as the right Python type (str or bytes), against the CURRENT
// length. A Match holds a reference to its subject but no buffer export, so a mutable subject can
// have been shortened between the scan and the read; re answers the clamped slice there rather
// than raising (a span of (0,10) over a bytearray since cut to 2 bytes gives its 2 bytes, one
// starting past the end gives b""), and without the clamp the same span would read past the
// buffer. str and bytes subjects cannot shrink, so for them this is arithmetic that never fires.
PyObject* slice_subject(PatternObject* pat, const subject_view& sv, Py_ssize_t start,
                        Py_ssize_t end) {
    start = std::clamp(start, Py_ssize_t {0}, sv.len);
    end = std::clamp(end, start, sv.len);
    if (pat->is_bytes != 0) {
        return PyBytes_FromStringAndSize(sv.data + start, end - start);
    }
    return PyUnicode_DecodeUTF8(sv.data + start, end - start, nullptr);
}

PyObject* empty_like(PatternObject* pat) {
    return pat->is_bytes != 0 ? PyBytes_FromStringAndSize("", 0)
                              : PyUnicode_FromStringAndSize("", 0);
}

// ---------------------------------------------------------------------------
// Match construction
// ---------------------------------------------------------------------------

// Convert the C++ exception currently being handled into a Python error and return nullptr.
// Call ONLY from inside a catch block; it keeps any C++ exception from crossing a CPython
// frame (undefined behaviour): bad_alloc -> MemoryError, anything else -> real.error with its
// message. The int-returning call sites ignore the nullptr and return their own -1.
PyObject* set_cpp_error() { return sciforge::binding::set_cpp_error(error_type); }

// The cycle-collected Match, kept out of make_match: allocating one costs more than the rest of the
// Match, and only a subject or pattern that is not an exact str or bytes takes it.
REAL_COLD MatchObject* new_cyclic_match(Py_ssize_t nitems) {
    return PyObject_GC_NewVar(MatchObject, reinterpret_cast<PyTypeObject*>(cyclic_match_type), nitems);
}

PyObject* make_match(PatternObject* pat, PyObject* subject, const auto& match,
                     Py_ssize_t pos, Py_ssize_t endpos, char_cursor* cursor = nullptr) {
    // Every group the pattern counts, whatever the engine sized: resolve_group admits an index up to it.
    const std::size_t groups = pat->rx->group_count() + 1;
    const auto        nslots = static_cast<Py_ssize_t>(2 * groups);
    const bool cyclic = pat->cyclic || may_cycle(subject);
    auto*      obj    = cyclic ? new_cyclic_match(2 * nslots)
                               : PyObject_NewVar(MatchObject, reinterpret_cast<PyTypeObject*>(match_type), 2 * nslots);
    if (obj == nullptr) {
        return nullptr;
    }
    obj->nslots = nslots;
    // The char spans are computed lazily (char_ready false until the first .start()/.end()/.span()).
    // .group()/__getitem__ read the byte spans, so a finditer that reads only .group() pays nothing
    // at all; a scan that DOES read spans shares one monotone walk through `cursor`, so the whole
    // iteration is O(subject) rather than O(offset) per match. See ensure_char_spans.
    obj->char_ready = false;
    obj->cursor = cursor_incref(cursor);  // null for a one-shot match: it has nothing to share with
    obj->pos = pos;
    obj->endpos = endpos;
    obj->subject = Py_NewRef(subject);
    obj->pattern = Py_NewRef(reinterpret_cast<PyObject*>(pat));
    Py_ssize_t* const bytes = byte_spans(obj);
    for (std::size_t group = 0; group < groups; ++group) {
        const std::size_t start = match.start(group);  // npos past match.size()
        bytes[2 * group] = start == real::npos ? -1 : static_cast<Py_ssize_t>(start);
        bytes[(2 * group) + 1] = start == real::npos ? -1 : static_cast<Py_ssize_t>(match.end(group));
    }
    if (cyclic) {
        PyObject_GC_Track(obj);
    }
    return reinterpret_cast<PyObject*>(obj);
}

// ---------------------------------------------------------------------------
// Match methods
// ---------------------------------------------------------------------------

// Group argument -> group number, or -1 with an exception set. As re reads it: any __index__ object
// is a number, clipped so that one out of range is "no such group" rather than OverflowError; any
// other argument is a key looked up among the names, so an unhashable one is TypeError.
Py_ssize_t resolve_group(MatchObject* match, PyObject* arg) {
    PatternObject* pat   = as_pattern(match->pattern);
    Py_ssize_t     group = -1;
    if (PyLong_Check(arg)) {
        group = PyLong_AsSsize_t(arg);
        if (group == -1 && PyErr_Occurred() != nullptr) {
            PyErr_Clear();  // out of the ssize_t range, so out of the group range too
        }
    } else if (PyIndex_Check(arg) != 0) {
        group = PyNumber_AsSsize_t(arg, nullptr);
        if (group == -1 && PyErr_Occurred() != nullptr) {
            return -1;  // raised by __index__ itself
        }
    } else if (PyUnicode_Check(arg)) {
        Py_ssize_t len = 0;
        const char* name = PyUnicode_AsUTF8AndSize(arg, &len);
        if (name == nullptr) {
            PyErr_Clear();  // a name with no UTF-8 form (a lone surrogate) names no group
        } else {
            const std::size_t found =
                pat->rx->group_index(std::string_view(name, static_cast<std::size_t>(len)));
            group = (found == real::npos) ? -1 : static_cast<Py_ssize_t>(found);
        }
    } else if (PyObject_Hash(arg) == -1) {
        return -1;
    }
    if (group < 0 || static_cast<std::size_t>(group) > pat->rx->group_count()) {
        PyErr_SetString(PyExc_IndexError, "no such group");
        return -1;
    }
    return group;
}

PyObject* group_value(MatchObject* match, Py_ssize_t group, PyObject* default_value) {
    PatternObject* pat = as_pattern(match->pattern);
    const Py_ssize_t start = byte_spans(match)[2 * group];
    if (start < 0) {
        return Py_NewRef(default_value);
    }
    const Py_ssize_t end = byte_spans(match)[(2 * group) + 1];
    subject_ref subject;  // re-acquired per read: a Match pins its subject's OBJECT, not its bytes
    if (acquire_subject(pat->is_bytes, match->subject, &subject) < 0) {
        return nullptr;
    }
    return slice_subject(pat, subject.sv, start, end);
}

PyObject* Match_group(PyObject* self, PyObject* const* args, Py_ssize_t nargs) {
    MatchObject* match = as_match(self);
    if (nargs == 0) {
        return group_value(match, 0, Py_None);
    }
    if (nargs == 1) {
        const Py_ssize_t group = resolve_group(match, args[0]);
        return group < 0 ? nullptr : group_value(match, group, Py_None);
    }
    PyObject* out = PyTuple_New(nargs);
    if (out == nullptr) {
        return nullptr;
    }
    for (Py_ssize_t i = 0; i < nargs; ++i) {
        const Py_ssize_t group = resolve_group(match, args[i]);
        PyObject* value = group < 0 ? nullptr : group_value(match, group, Py_None);
        if (value == nullptr) {
            Py_DECREF(out);
            return nullptr;
        }
        PyTuple_SetItem(out, i, value);
    }
    return out;
}

PyObject* Match_subscript(PyObject* self, PyObject* key) {
    MatchObject* match = as_match(self);
    const Py_ssize_t group = resolve_group(match, key);
    return group < 0 ? nullptr : group_value(match, group, Py_None);
}

PyObject* Match_groups(PyObject* self, PyObject* args, PyObject* kwargs) {
    MatchObject* match = as_match(self);
    PyObject* default_value = Py_None;
    static const char* const keywords[] = {"default", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O",
                                     const_cast<char**>(keywords), &default_value)) {
        return nullptr;
    }
    const auto group_count = static_cast<Py_ssize_t>(as_pattern(match->pattern)->rx->group_count());
    PyObject* out = PyTuple_New(group_count);
    if (out == nullptr) {
        return nullptr;
    }
    for (Py_ssize_t group = 1; group <= group_count; ++group) {
        PyObject* value = group_value(match, group, default_value);
        if (value == nullptr) {
            Py_DECREF(out);
            return nullptr;
        }
        PyTuple_SetItem(out, group - 1, value);
    }
    return out;
}

// The pattern's (name, index) pairs, built on first use (borrowed; null with an exception set). Under the
// Pattern's lock: an allocation can suspend it, so the slot is read again before it is filled.
PyObject* pattern_group_names_locked(PatternObject* pat) {
    if (pat->group_names != nullptr) {
        return pat->group_names;
    }
    std::vector<std::pair<std::string_view, std::size_t>> names;
    try {  // a throw must not cross the lock
        names = pat->rx->named_groups();
    } catch (...) {
        return set_cpp_error();
    }
    PyObject* const pairs = PyTuple_New(static_cast<Py_ssize_t>(names.size()));
    if (pairs == nullptr) {
        return nullptr;
    }
    Py_ssize_t i = 0;
    for (const auto& [name, index] : names) {
        // Not Py_BuildValue: before 3.13 its '#' formats need PY_SSIZE_T_CLEAN, and a SystemError otherwise.
        PyObject* const key   = PyUnicode_FromStringAndSize(name.data(), static_cast<Py_ssize_t>(name.size()));
        PyObject* const value = key == nullptr ? nullptr : PyLong_FromSsize_t(static_cast<Py_ssize_t>(index));
        PyObject* const pair  = value == nullptr ? nullptr : PyTuple_Pack(2, key, value);
        Py_XDECREF(key);
        Py_XDECREF(value);
        if (pair == nullptr) {
            Py_DECREF(pairs);
            return nullptr;
        }
        PyTuple_SetItem(pairs, i++, pair);
    }
    if (pat->group_names != nullptr) {  // an allocation above can run a finalizer that let another thread fill it
        Py_DECREF(pairs);
        return pat->group_names;
    }
    pat->group_names = pairs;
    return pairs;
}

PyObject* pattern_group_names(PatternObject* pat) {
    PyObject* pairs = nullptr;
    REAL_LOCKED_BEGIN(pat)
    pairs = pattern_group_names_locked(pat);
    REAL_LOCKED_END
    return pairs;
}

PyObject* Match_groupdict(PyObject* self, PyObject* args, PyObject* kwargs) {
    MatchObject* match = as_match(self);
    PyObject* default_value = Py_None;
    static const char* const keywords[] = {"default", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|O",
                                     const_cast<char**>(keywords), &default_value)) {
        return nullptr;
    }
    PyObject* const pairs = pattern_group_names(as_pattern(match->pattern));
    if (pairs == nullptr) {
        return nullptr;
    }
    PyObject* out = PyDict_New();
    if (out == nullptr) {
        return nullptr;
    }
    for (Py_ssize_t i = 0; i < PyTuple_Size(pairs); ++i) {
        PyObject* const pair  = PyTuple_GetItem(pairs, i);
        PyObject* const value = group_value(match, PyLong_AsSsize_t(PyTuple_GetItem(pair, 1)), default_value);
        if (value == nullptr || PyDict_SetItem(out, PyTuple_GetItem(pair, 0), value) < 0) {
            Py_XDECREF(value);
            Py_DECREF(out);
            return nullptr;
        }
        Py_DECREF(value);
    }
    return out;
}

// Computes and caches the char spans on first use (lazy). make_match leaves char_ready false; only
// .start()/.end()/.span() need them, so a finditer reading only .group() (which uses the byte spans)
// pays nothing here. When spans ARE read, the walk resumes from the scan's shared cursor instead
// of restarting at byte 0 -- that restart was O(match offset) per match, i.e. quadratic over a
// non-ASCII scan (measured 11.3 -> 633.2 ms as the subject grew 8x, against 1.6 -> 7.0 for the
// same loop reading only .group()). Under the Match's lock (REAL_LOCKED_BEGIN), so the check-compute-cache is
// serialized and idempotent; sv is re-derived like group_value.
int ensure_char_spans_locked(MatchObject* match) {
    if (match->char_ready) {
        return 0;
    }
    // A bytes-like subject has char == byte, so the char spans ARE the byte spans and the subject
    // is not needed at all. Not merely cheaper: it is what keeps .span()/.start()/.regs answering
    // after a memoryview subject has been released, as they do in re — those offsets were captured
    // at match time and reading them back should not require the bytes again.
    subject_ref subject;
    if (as_pattern(match->pattern)->is_bytes == 0
        && acquire_subject(0, match->subject, &subject) < 0) {
        return -1;
    }
    if (match->char_ready) {  // acquiring the subject can suspend the lock, and another thread fill the spans
        return 0;
    }
    try {
        compute_char_spans(subject.sv, byte_spans(match), char_spans(match),
                           static_cast<std::size_t>(match->nslots), match->cursor);
    } catch (...) {
        set_cpp_error();  // char_ready stays false: recomputable
        return -1;
    }
    match->char_ready = true;
    return 0;
}

int ensure_char_spans(MatchObject* match) {
    int status = 0;
    REAL_LOCKED_BEGIN(match)
    status = ensure_char_spans_locked(match);
    REAL_LOCKED_END
    return status;
}

// (start, end) as a tuple of two ints. Py_BuildValue parsed its format string on every call; Match.span and
// regs build one per call or per group.
PyObject* span_pair(Py_ssize_t start, Py_ssize_t end) {
    PyObject* const a = PyLong_FromSsize_t(start);
    PyObject* const b = a == nullptr ? nullptr : PyLong_FromSsize_t(end);
    PyObject* const pair = b == nullptr ? nullptr : PyTuple_Pack(2, a, b);
    Py_XDECREF(a);
    Py_XDECREF(b);
    return pair;
}

enum class span_part : std::uint8_t { start, end, both };

PyObject* match_position(PyObject* self, PyObject* const* args, Py_ssize_t nargs, span_part part) {
    static constexpr std::array<const char*, 3> names {"start", "end", "span"};
    MatchObject* match = as_match(self);
    if (nargs > 1) {
        PyErr_Format(PyExc_TypeError, "%s expected at most 1 argument, got %zd",
                     names[static_cast<std::size_t>(part)], nargs);
        return nullptr;
    }
    Py_ssize_t group = 0;
    if (nargs == 1) {
        group = resolve_group(match, args[0]);
        if (group < 0) {
            return nullptr;
        }
    }
    if (ensure_char_spans(match) < 0) {
        return nullptr;
    }
    const Py_ssize_t start = char_spans(match)[2 * group];
    const Py_ssize_t end = char_spans(match)[(2 * group) + 1];
    switch (part) {
        case span_part::start:
            return PyLong_FromSsize_t(start);
        case span_part::end:
            return PyLong_FromSsize_t(end);
        case span_part::both:
            return span_pair(start, end);
    }
    return nullptr;  // unreachable
}

PyObject* Match_start(PyObject* self, PyObject* const* args, Py_ssize_t nargs) {
    return match_position(self, args, nargs, span_part::start);
}
PyObject* Match_end(PyObject* self, PyObject* const* args, Py_ssize_t nargs) {
    return match_position(self, args, nargs, span_part::end);
}
PyObject* Match_span(PyObject* self, PyObject* const* args, Py_ssize_t nargs) {
    return match_position(self, args, nargs, span_part::both);
}

PyObject* Match_get_re(PyObject* self, void*) { return Py_NewRef(as_match(self)->pattern); }
PyObject* Match_get_string(PyObject* self, void*) {
    return Py_NewRef(as_match(self)->subject);
}
PyObject* Match_get_pos(PyObject* self, void*) { return PyLong_FromSsize_t(as_match(self)->pos); }
PyObject* Match_get_endpos(PyObject* self, void*) { return PyLong_FromSsize_t(as_match(self)->endpos); }

// Defined after the replacement-template machinery (apply_template / parse_template).
PyObject* Match_expand(PyObject* self, PyObject* template_arg);
PyObject* identity_copy(PyObject* self, PyObject* unused);
PyObject* type_class_getitem(PyObject* type, PyObject* item);

// re.Match takes no subclass. real.Match is a base type only for its cycle-collected twin, which is
// made from a spec and so never runs this hook: a class statement is refused here, in re's words.
PyObject* Match_init_subclass(PyObject* /*cls*/, PyObject* /*args*/, PyObject* /*kwargs*/) {
    PyErr_SetString(PyExc_TypeError, "type 'real.Match' is not an acceptable base type");
    return nullptr;
}

PyMethodDef match_methods[] = {
    {"group", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Match_group)), METH_FASTCALL,
     "group($self, /, *groups)\n--\n\n"
     "Return the matched substring or subgroups.\n\n"
     "Args:\n"
     "    group (int or str, optional): Group number or name. Defaults to 0\n"
     "        (the whole match).\n\n"
     "Returns:\n"
     "    str or bytes or None: The matched text, or None if the group did\n"
     "        not participate. Multiple arguments return a tuple."},
    {"groups", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Match_groups)),
     METH_VARARGS | METH_KEYWORDS,
     "groups($self, default=None)\n--\n\n"
     "Return a tuple of all subgroup strings.\n\n"
     "Args:\n"
     "    default: Value for groups that did not participate.\n\n"
     "Returns:\n"
     "    tuple: One entry per capturing group (group 1 onwards)."},
    {"groupdict", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Match_groupdict)),
     METH_VARARGS | METH_KEYWORDS,
     "groupdict($self, default=None)\n--\n\n"
     "Return a dictionary mapping group names to matched strings.\n\n"
     "Args:\n"
     "    default: Value for groups that did not participate.\n\n"
     "Returns:\n"
     "    dict: {name: matched_text} for all named groups."},
    {"start", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Match_start)), METH_FASTCALL,
     "start($self, group=0, /)\n--\n\n"
     "Return the start index of a group in the original string.\n\n"
     "Args:\n"
     "    group (int or str, optional): Group number or name. Defaults to 0.\n\n"
     "Returns:\n"
     "    int: Character index where the group starts."},
    {"end", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Match_end)), METH_FASTCALL,
     "end($self, group=0, /)\n--\n\n"
     "Return the end index of a group in the original string.\n\n"
     "Args:\n"
     "    group (int or str, optional): Group number or name. Defaults to 0.\n\n"
     "Returns:\n"
     "    int: Character index where the group ends."},
    {"span", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Match_span)), METH_FASTCALL,
     "span($self, group=0, /)\n--\n\n"
     "Return the (start, end) indices of a group.\n\n"
     "Args:\n"
     "    group (int or str, optional): Group number or name. Defaults to 0.\n\n"
     "Returns:\n"
     "    tuple: (start, end) character indices."},
    {"expand", Match_expand, METH_O,
     "expand($self, template, /)\n--\n\n"
     "Return the string obtained by backslash-substituting the template, exactly\n"
     "as sub() would for this match.\n\n"
     "Args:\n"
     "    template (str or bytes): A template with \\1, \\g<name>, \\g<1>, \\g<0>\n"
     "        (the whole match) and escapes. Must match the pattern's str/bytes\n"
     "        type.\n\n"
     "Returns:\n"
     "    str or bytes: The expanded template. A group that did not participate\n"
     "        contributes nothing."},
    {"__copy__", identity_copy, METH_NOARGS,
     "__copy__($self, /)\n--\n\n"
     "Return self. Matches are immutable, like re.Match."},
    {"__deepcopy__", identity_copy, METH_O,
     "__deepcopy__($self, memo, /)\n--\n\n"
     "Return self. Matches are immutable, like re.Match."},
    {"__class_getitem__", type_class_getitem, METH_O | METH_CLASS,
     "__class_getitem__($cls, item, /)\n--\n\n"
     "Return a GenericAlias, so Match[str] works like re.Match[str]."},
    {"__init_subclass__", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Match_init_subclass)),
     METH_VARARGS | METH_KEYWORDS | METH_CLASS,
     "__init_subclass__($cls, /, **kwargs)\n--\n\n"
     "Refuse a subclass, as re.Match does."},
    {nullptr, nullptr, 0, nullptr},
};

// re.Match.lastindex: index of the last capturing group to CLOSE in this match -- the re
// semantics are "last marked", NOT the highest index (((a)(b)) -> 1, not 3). A forward match
// closes its groups in nondecreasing end order, so the group with the greatest end closed last;
// a loop can close a lower group after a higher one ((?:(a)|(b))+ over "ba" -> 1). Groups that
// end at the same offset closed in the order of their close-saves in the program (nesting:
// ((a)()) -> 1; sequence: (a)() -> 2), which spans alone cannot tell apart. -1 means no group
// matched (Python None).
Py_ssize_t match_lastindex_value(MatchObject* match) {
    PatternObject*                   pat   = as_pattern(match->pattern);
    const real::detail::program_view prog  = pat->rx->raw_program();
    const Py_ssize_t* const          spans = byte_spans(match);
    const auto                       count = static_cast<std::size_t>(match->nslots);
    Py_ssize_t                       last  = -1;
    Py_ssize_t                       end   = -1;
    for (const real::detail::instr& in : prog.code) {
        if (in.op != real::detail::opcode::save) {
            continue;
        }
        const unsigned slot = in.arg16;
        if ((slot & 1U) == 0U || slot == 1U) {
            continue;  // an opening save, or group 0's closing save
        }
        const std::size_t group = (slot - 1U) / 2U;
        if ((2U * group) < count && spans[2U * group] >= 0 && spans[(2U * group) + 1U] >= end) {
            last = static_cast<Py_ssize_t>(group);  // a later close-save at the same end overrides
            end  = spans[(2U * group) + 1U];
        }
    }
    return last;
}

PyObject* Match_get_lastindex(PyObject* self, void* /*closure*/) {
    const Py_ssize_t index = match_lastindex_value(as_match(self));
    if (index < 0) {
        Py_RETURN_NONE;
    }
    return PyLong_FromSsize_t(index);
}

PyObject* Match_get_lastgroup(PyObject* self, void* /*closure*/) {
    MatchObject*     match = as_match(self);
    const Py_ssize_t index = match_lastindex_value(match);
    if (index < 0) {
        Py_RETURN_NONE;
    }
    for (const auto& [name, group] : as_pattern(match->pattern)->rx->named_groups()) {
        if (static_cast<Py_ssize_t>(group) == index) {
            return PyUnicode_FromStringAndSize(name.data(), static_cast<Py_ssize_t>(name.size()));
        }
    }
    Py_RETURN_NONE;  // the last group is unnamed
}

// re.Match.regs: ((start0, end0), (start1, end1), ...) over group 0 and every group, in the
// character offsets Python sees; a group that did not participate is (-1, -1).
PyObject* Match_get_regs(PyObject* self, void* /*closure*/) {
    MatchObject* match = as_match(self);
    if (ensure_char_spans(match) < 0) {
        return nullptr;
    }
    const Py_ssize_t* const spans = char_spans(match);
    const Py_ssize_t        count = match->nslots / 2;
    PyObject*                      regs  = PyTuple_New(count);
    if (regs == nullptr) {
        return nullptr;
    }
    for (Py_ssize_t group = 0; group < count; ++group) {
        PyObject* pair = span_pair(spans[2 * group], spans[(2 * group) + 1]);
        if (pair == nullptr || PyTuple_SetItem(regs, group, pair) < 0) {
            Py_DECREF(regs);
            return nullptr;
        }
    }
    return regs;
}

// re.Match repr: <real.Match object; span=(s, e), match=REPR> with the match repr truncated
// to 50 characters, like re (which uses "%.50R").
// re.Pattern / re.Match are immutable: copy and deepcopy return self.
PyObject* identity_copy(PyObject* self, PyObject* /*unused*/)
{
  return Py_NewRef(self);
}

PyObject* type_class_getitem(PyObject* type, PyObject* item)
{
  return Py_GenericAlias(type, item);
}

PyObject* Pattern_reduce(PyObject* self, PyObject* unused);

PyObject* Match_repr(PyObject* self) {
    MatchObject* match = as_match(self);
    if (ensure_char_spans(match) < 0) {
        return nullptr;
    }
    PyObject* whole = group_value(match, 0, Py_None);  // group 0 always participates
    if (whole == nullptr) {
        return nullptr;
    }
    PyObject* result = PyUnicode_FromFormat("<real.Match object; span=(%zd, %zd), match=%.50R>",
                                            char_spans(match)[0], char_spans(match)[1], whole);
    Py_DECREF(whole);
    return result;
}

PyGetSetDef match_getset[] = {
    {"re", Match_get_re, nullptr, "The Pattern object that produced this match.", nullptr},
    {"string", Match_get_string, nullptr, "The string or bytes that was searched.", nullptr},
    {"pos", Match_get_pos, nullptr, "Effective pos passed to the matching call (clamped; default 0).", nullptr},
    {"endpos", Match_get_endpos, nullptr, "Effective endpos passed to the matching call (clamped; default len).", nullptr},
    {"lastindex", Match_get_lastindex, nullptr, "Index of the last matched capturing group, or None.", nullptr},
    {"lastgroup", Match_get_lastgroup, nullptr, "Name of the last matched capturing group, or None.", nullptr},
    {"regs", Match_get_regs, nullptr, "Tuple of (start, end) spans for the whole match and each group.", nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

PyType_Slot match_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void*>(Match_dealloc)},
    {Py_tp_repr, reinterpret_cast<void*>(Match_repr)},
    {Py_tp_methods, static_cast<void*>(match_methods)},
    {Py_tp_getset, static_cast<void*>(match_getset)},
    {Py_mp_subscript, reinterpret_cast<void*>(Match_subscript)},
    {Py_tp_doc,
     const_cast<char*>("The result of a successful match, with the re.Match API.\n\n"
                       "Returned by Pattern match/fullmatch/search/finditer -- not instantiable\n"
                       "directly. Supports m[group] subscripting; always truthy.")},
    {0, nullptr},
};

PyType_Spec match_spec = {
    "real.Match",
    sizeof(MatchObject),
    sizeof(Py_ssize_t),  // the spans, after the object (see byte_spans)
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION | Py_TPFLAGS_BASETYPE,  // see Match_init_subclass
    match_slots,
};

PyType_Slot cyclic_match_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void*>(CyclicMatch_dealloc)},
    {Py_tp_traverse, reinterpret_cast<void*>(Match_traverse)},
    {0, nullptr},
};

PyType_Spec cyclic_match_spec = {
    "real.Match",
    sizeof(MatchObject),
    sizeof(Py_ssize_t),
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION | Py_TPFLAGS_HAVE_GC,
    cyclic_match_slots,
};

// ---------------------------------------------------------------------------
// Pattern: simple run methods
// ---------------------------------------------------------------------------

// char offset -> byte offset within sv. For a bytes subject or a pure-ASCII str
// (char_is_byte), char == byte; otherwise walk the UTF-8 the way compute_char_spans
// counts codepoints. `char_idx` must already be clamped to [0, char_len]; a char offset
// always lands on a codepoint boundary, so the byte offset is exact.
std::size_t chars_past(const subject_view& sv, std::size_t from, Py_ssize_t chars);

std::size_t char_to_byte(const subject_view& sv, Py_ssize_t char_idx) {
    return chars_past(sv, 0, char_idx);
}

// The byte offset `chars` code points past byte `from`, a code point boundary of sv (the walk
// char_to_byte starts at 0). For a bytes subject or a pure-ASCII str, chars == bytes.
std::size_t chars_past(const subject_view& sv, std::size_t from, Py_ssize_t chars) {
    if (sv.char_is_byte) {
        return from + static_cast<std::size_t>(chars);
    }
    std::size_t byte = from;
    const auto len = static_cast<std::size_t>(sv.len);
    for (Py_ssize_t n = 0; n < chars && byte < len; ++n) {
        ++byte;  // the lead byte
        while (byte < len && (static_cast<unsigned char>(sv.data[byte]) & 0xC0U) == 0x80U) {
            ++byte;  // skip UTF-8 continuation bytes
        }
    }
    return byte;
}

// Byte offsets of a clamped [pos, endpos) region. The default endpos is the subject's end and needs
// no walk; any other end walks on from pos, never again from byte 0 -- a walk from 0 on every call
// made a non-ASCII match() O(n) even when it failed at its first character.
std::pair<std::size_t, std::size_t> region_to_bytes(const subject_view& sv, Py_ssize_t pos,
                                                    Py_ssize_t endpos, Py_ssize_t char_len) {
    const std::size_t pos_byte = char_to_byte(sv, pos);
    if (endpos == char_len) {
        return {pos_byte, static_cast<std::size_t>(sv.len)};
    }
    return {pos_byte, endpos >= pos ? chars_past(sv, pos_byte, endpos - pos) : char_to_byte(sv, endpos)};
}

// byte offset -> char offset, the inverse of char_to_byte and the one an ERROR needs.
//
// The engine reports a byte offset, and that is the right contract for it: C++, the C ABI, Go and
// Rust are byte APIs, and `regex_error::position()` means the same thing in all four. `re.error`
// counts CHARACTERS on a str, so handing the byte offset straight through drifted every position by
// the UTF-8 width of whatever preceded the fault -- `é(` reported 2 where re reports 1, `😀(` 4.
// `lineno` did not drift, because a newline is one byte either way, which is exactly what made this
// easy to miss: only `colno`, derived from `pos`, moved with it.
//
// Counts lead bytes, i.e. every byte that is not a UTF-8 continuation. Only the str path calls it:
// on bytes a byte offset IS the character offset, and re agrees -- converting there would BREAK a
// position that is already right.
Py_ssize_t byte_to_char(std::string_view utf8, std::size_t byte_pos) {
    Py_ssize_t chars = 0;
    const std::size_t stop = byte_pos < utf8.size() ? byte_pos : utf8.size();
    for (std::size_t i = 0; i < stop; ++i) {
        if ((static_cast<unsigned char>(utf8[i]) & 0xC0U) != 0x80U) {
            ++chars;
        }
    }
    return chars;
}

// Backs Pattern.match/search/fullmatch with the re signature (string, pos=0,
// endpos=sys.maxsize). pos/endpos are PER-CALL (no stored state); they are CHARACTER
// offsets for a str subject, BYTE offsets for bytes. The attempt runs over text[0:endpos]
// starting at pos: pos is the VM start, NOT a slice (so \A and ^ without MULTILINE fail
// at pos>0); endpos truncates the subject to a view. Capture offsets are absolute.
// A vectorcall frame's arguments matched to their keywords: slot[j] is the argument for keywords[j], or null.
// The leading `required` keywords must be given. Each refusal is the TypeError, worded as re words it. The limited
// API has no stack-based argument parser, and the tuple-and-dict one builds an argument tuple on every call.
template <std::size_t N>
int bind_args(const char* fname, const std::array<const char*, N>& keywords, std::size_t required,
              PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames, std::array<PyObject*, N>& slot) {
    const Py_ssize_t nkw = kwnames == nullptr ? 0 : PyTuple_Size(kwnames);
    if (nargs > static_cast<Py_ssize_t>(N)) {
        PyErr_Format(PyExc_TypeError, "%s() takes at most %zu arguments (%zd given)", fname, N, nargs + nkw);
        return -1;
    }
    std::copy(args, args + nargs, slot.begin());
    for (Py_ssize_t k = 0; k < nkw; ++k) {
        PyObject* const key = PyTuple_GetItem(kwnames, k);
        std::size_t j = 0;
        while (j < N && PyUnicode_CompareWithASCIIString(key, keywords[j]) != 0) {
            ++j;
        }
        if (j == N) {
            PyErr_Format(PyExc_TypeError, "%s() got an unexpected keyword argument '%U'", fname, key);
            return -1;
        }
        if (slot[j] != nullptr) {
            PyErr_Format(PyExc_TypeError, "argument for %s() given by name ('%s') and position (%zu)", fname,
                         keywords[j], j + 1);
            return -1;
        }
        slot[j] = args[nargs + k];
    }
    for (std::size_t j = 0; j < required; ++j) {
        if (slot[j] == nullptr) {
            PyErr_Format(PyExc_TypeError, "%s() missing required argument '%s' (pos %zu)", fname, keywords[j], j + 1);
            return -1;
        }
    }
    return 0;
}

// An optional integer argument into *out (left as is when absent), converted as the "n" format converts it.
int as_ssize(PyObject* arg, Py_ssize_t* out) {
    if (arg == nullptr) {
        return 0;
    }
    PyObject* const index = PyNumber_Index(arg);
    if (index == nullptr) {
        return -1;
    }
    const Py_ssize_t value = PyLong_AsSsize_t(index);
    Py_DECREF(index);
    if (value == -1 && PyErr_Occurred() != nullptr) {
        return -1;
    }
    *out = value;
    return 0;
}

// The re signature (string, pos=0, endpos=sys.maxsize).
int parse_region_args(const char* fname, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames,
                      PyObject** string, Py_ssize_t* pos, Py_ssize_t* endpos) {
    static constexpr std::array<const char*, 3> keywords {"string", "pos", "endpos"};
    std::array<PyObject*, 3>                    slot {};
    if (bind_args(fname, keywords, 1, args, nargs, kwnames, slot) < 0 || as_ssize(slot[1], pos) < 0
        || as_ssize(slot[2], endpos) < 0) {
        return -1;
    }
    *string = slot[0];
    return 0;
}

PyObject* run_region(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames,
                     real::detail::run_mode mode, const char* fname) {
    PatternObject* pat = as_pattern(self);
    PyObject* string = nullptr;
    Py_ssize_t pos = 0;
    Py_ssize_t endpos = PY_SSIZE_T_MAX;
    if (parse_region_args(fname, args, nargs, kwnames, &string, &pos, &endpos) < 0) {
        return nullptr;
    }
    subject_ref subject;
    if (acquire_subject(pat->is_bytes, string, &subject) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;
    // Clamp char offsets to [0, char_len] (re clamps silently — out of range never errors),
    // then convert to byte offsets.
    const Py_ssize_t char_len = sv.char_is_byte ? sv.len : PyUnicode_GetLength(string);
    pos = std::clamp(pos, Py_ssize_t {0}, char_len);
    endpos = std::clamp(endpos, Py_ssize_t {0}, char_len);
    const auto [pos_byte, end_byte] = region_to_bytes(sv, pos, endpos, char_len);
    // pos and endpos are clamped INDEPENDENTLY above, so `pos > endpos` survives clamping and an
    // inverted region reaches here. It cannot hold a match -- not even an empty one -- and `re`
    // agrees: search("abc", 1, 0) on `x*` is None, while pos == endpos still yields the zero-width
    // match. Returning early is not an optimisation: `pos_byte` would otherwise be handed to the VM
    // past the end of the truncated region, and a substr deep inside throws std::out_of_range,
    // which surfaced through this binding as `real.error: string_view::substr` -- a standard-library
    // exception escaping a search on input re accepts. It also fixed fullmatch reporting (0, 0)
    // there, since an empty region full-matched a nullable pattern.
    if (pos > endpos) {
        Py_RETURN_NONE;
    }
    const std::string_view region = sv.view().substr(0, end_byte);  // endpos truncation (a view)

    // The attempt takes the routes a C++ search takes (detail::run_attempt: the memchr-cascade variant, the
    // trailing-lookaround walk), over a lighter scratch than the regex's own SBO state, which a call would pay
    // to build even on a miss at the first byte.
    // Per-call VM scratch (no shared Pattern state) → reentrant; the scan may run with the
    // GIL released. A reused (thread-local) state is NOT safe: pike_vm caches the class
    // lookup table inside the state keyed by the per-PROGRAM class index, so reuse across
    // patterns would serve a stale table. Subject bytes stay valid while released: immutable
    // str/bytes with the ref held and the UTF-8 already materialised, or a buffer export, which
    // pins the exporter's memory and forbids it to resize for as long as it is outstanding.
    // Pinned is not frozen — another thread may still overwrite the bytes IN PLACE through its
    // own handle on the object, which is the caller's race to avoid and not one re can have,
    // since re does not release the GIL here. The length and the address cannot move either way,
    // so the scan stays in bounds. Released only above the size threshold (below it the toggle
    // would dominate a sub-microsecond scan).
    const real::detail::program_view prog = pat->rx->raw_program();
    real::detail::pike_state         state;
    // The dynamic policy's own slot container, so `real::match_result` -- which names that policy's
    // result type -- constructs straight from it. SBO, so a typical group count costs no allocation.
    real::detail::dynamic_storage::slot_storage slots;
    real::detail::pike_vm            vm(prog, state);
    const std::size_t scan_len = pos_byte < end_byte ? end_byte - pos_byte : 0;
    try {
        bool matched = false;
        if (scan_len >= static_cast<std::size_t>(gil_release_min_bytes)) {
            const GilRelease unlocked;  // released ONLY around the pure-C++ scan
            matched = real::detail::run_attempt(vm, prog, region, pos_byte, mode, slots);
        }
        else {
            matched = real::detail::run_attempt(vm, prog, region, pos_byte, mode, slots);  // small: toggle would cost more
        }
        if (!matched) {
            Py_RETURN_NONE;
        }
        // Built over the FULL subject so capture offsets are absolute (slots are in [0, endpos)).
        // `std::move`: the result constructor takes its slot storage by RVALUE REFERENCE, which is
        // what removed one of two bulk copies per call on the C++ side. `slots` is a local this
        // function is done with -- nothing below reads it.
        const real::match_result match(sv.view(), std::move(slots), true, pat->rx->pattern(),
                                       prog.names);
        return make_match(pat, string, match, pos, endpos);  // .pos/.endpos = the clamped offsets
    } catch (...) {
        return set_cpp_error();  // e.g. bad_alloc growing the scratch -> Python error, never UB
    }
}

PyObject* Pattern_match(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
    return run_region(self, args, nargs, kwnames, real::detail::run_mode::prefix, "match");
}
PyObject* Pattern_fullmatch(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
    return run_region(self, args, nargs, kwnames, real::detail::run_mode::full, "fullmatch");
}
PyObject* Pattern_search(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
    return run_region(self, args, nargs, kwnames, real::detail::run_mode::search, "search");
}

// ---------------------------------------------------------------------------
// Pattern: findall / finditer / split
// ---------------------------------------------------------------------------

// Phase one of the two-phase findall / split on large subjects: walk the matches
// with the GIL released and record each match's group byte spans into a flat buffer
// with stride 2*(ngroups+1) — [start0,end0, start1,end1, ...] (group 0 is the whole
// match; an unmatched optional group stores real::npos). This is pure C++ and
// reentrant: the iterator owns its VM scratch and only reads an immutable program
// view, so threads collect concurrently on a shared Pattern. The subject bytes stay
// valid while released: immutable str/bytes with the ref held, or a buffer export whose
// address and length the exporter may not move while it is outstanding (see run_region).
// `max_matches == 0` means no limit (findall); split passes its maxsplit. Returns
// false only on a C++ allocation failure — the GIL is already re-acquired by then.
bool collect_match_spans(PatternObject* pat, const subject_view& sv, std::size_t ngroups,
                         std::size_t max_matches, std::vector<std::size_t>& spans,
                         std::size_t pos_byte, std::size_t endpos_byte) {
    try {
        const GilRelease unlocked;
        std::size_t count = 0;
        for (auto walk {pat->rx->find_iter(sv.view(), pos_byte, endpos_byte).begin()}; !walk.exhausted(); ++walk) {
          const auto& match {*walk};
            for (std::size_t group = 0; group <= ngroups; ++group) {
                spans.push_back(match.start(group));
                spans.push_back(match.end(group));
            }
            // The cap after a match, not before the next: tested first, the walk had already searched one
            // match past it, maybe the whole rest of the subject.
            if (++count == max_matches) {
                break;
            }
        }
    } catch (...) {
        return false;  // ~GilRelease re-acquired the GIL during unwinding
    }
    return true;
}

PyObject* Pattern_findall(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
    PatternObject* pat = as_pattern(self);
    PyObject* string = nullptr;
    Py_ssize_t pos = 0;
    Py_ssize_t endpos = PY_SSIZE_T_MAX;
    if (parse_region_args("findall", args, nargs, kwnames, &string, &pos, &endpos) < 0) {
        return nullptr;
    }
    subject_ref subject;
    if (acquire_subject(pat->is_bytes, string, &subject) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;
    const Py_ssize_t char_len = sv.char_is_byte ? sv.len : PyUnicode_GetLength(string);
    pos = std::clamp(pos, Py_ssize_t {0}, char_len);
    endpos = std::clamp(endpos, Py_ssize_t {0}, char_len);
    const auto [pos_byte, end_byte] = region_to_bytes(sv, pos, endpos, char_len);
    PyObject* out = PyList_New(0);
    if (out == nullptr) {
        return nullptr;
    }
    const std::size_t ngroups = pat->rx->group_count();
    // Builds one findall item from a match's group spans (g == 0 is the whole match;
    // an unmatched optional group has start == npos). `span(g)` returns {start, end}.
    const auto build_item = [&](auto span) -> PyObject* {
        if (ngroups == 0) {
            const auto [s, e] = span(0);
            return slice_subject(pat, sv, static_cast<Py_ssize_t>(s), static_cast<Py_ssize_t>(e));
        }
        if (ngroups == 1) {
            const auto [s, e] = span(1);
            return s == real::npos
                       ? empty_like(pat)
                       : slice_subject(pat, sv, static_cast<Py_ssize_t>(s), static_cast<Py_ssize_t>(e));
        }
        PyObject* item = PyTuple_New(static_cast<Py_ssize_t>(ngroups));
        if (item == nullptr) {
            return nullptr;
        }
        for (std::size_t group = 1; group <= ngroups; ++group) {
            const auto [s, e] = span(group);
            PyObject* part = s == real::npos
                                 ? empty_like(pat)
                                 : slice_subject(pat, sv, static_cast<Py_ssize_t>(s),
                                                 static_cast<Py_ssize_t>(e));
            if (part == nullptr) {
                Py_DECREF(item);
                return nullptr;
            }
            PyTuple_SetItem(item, static_cast<Py_ssize_t>(group) - 1, part);
        }
        return item;
    };
    const auto append_item = [&](PyObject* item) -> bool {
        if (item == nullptr || PyList_Append(out, item) < 0) {
            Py_XDECREF(item);
            return false;
        }
        Py_DECREF(item);
        return true;
    };

    const std::size_t scan_len = pos_byte < end_byte ? end_byte - pos_byte : 0;
    if (scan_len >= static_cast<std::size_t>(gil_release_collect_min_bytes)) {
        // Large region: collect spans with the GIL released, then build under the GIL.
        std::vector<std::size_t> spans;
        if (!collect_match_spans(pat, sv, ngroups, 0, spans, pos_byte, end_byte)) {
            Py_DECREF(out);
            return PyErr_NoMemory();
        }
        const std::size_t stride = 2 * (ngroups + 1);
        for (std::size_t base = 0; base < spans.size(); base += stride) {
            if (!append_item(build_item([&](std::size_t group) {
                return std::pair {spans[base + (2 * group)], spans[base + (2 * group) + 1]};
            }))) {
                Py_DECREF(out);
                return nullptr;
            }
        }
        return out;
    }

    // Small region: interleaved scan under the held GIL (releasing it would cost more
    // than the sub-microsecond walk).
    try {
        for (auto walk {pat->rx->find_iter(sv.view(), pos_byte, end_byte).begin()}; !walk.exhausted(); ++walk) {
          const auto& match {*walk};
            if (!append_item(build_item([&](std::size_t group) {
                return std::pair {match.start(group), match.end(group)};
            }))) {
                Py_DECREF(out);
                return nullptr;
            }
        }
    } catch (...) {
        Py_DECREF(out);
        return set_cpp_error();
    }
    return out;
}

// Matching-only count: once-per-walk TrailingLA dispatch when eligible (see
// real::regex::count_matches). No Match / Python objects are materialised — the
// path Python callers need for trailing-LA class+ throughput (finditer stays pure).
PyObject* Pattern_count_matches(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
    PatternObject* pat = as_pattern(self);
    PyObject* string = nullptr;
    Py_ssize_t pos = 0;
    Py_ssize_t endpos = PY_SSIZE_T_MAX;
    if (parse_region_args("count_matches", args, nargs, kwnames, &string, &pos, &endpos) < 0) {
        return nullptr;
    }
    subject_ref subject;
    if (acquire_subject(pat->is_bytes, string, &subject) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;
    const Py_ssize_t char_len = sv.char_is_byte ? sv.len : PyUnicode_GetLength(string);
    pos = std::clamp(pos, Py_ssize_t {0}, char_len);
    endpos = std::clamp(endpos, Py_ssize_t {0}, char_len);
    const auto [pos_byte, end_byte] = region_to_bytes(sv, pos, endpos, char_len);
    const std::size_t scan_len = pos_byte < end_byte ? end_byte - pos_byte : 0;
    try {
        std::size_t n = 0;
        if (scan_len >= static_cast<std::size_t>(gil_release_min_bytes)) {
            const GilRelease unlocked;
            n = pat->rx->count_matches(sv.view(), pos_byte, end_byte);
        } else {
            n = pat->rx->count_matches(sv.view(), pos_byte, end_byte);
        }
        return PyLong_FromSize_t(n);
    } catch (...) {
        return set_cpp_error();
    }
}

PyObject* MatchIterator_iter(PyObject* self) {
    return Py_NewRef(self);
}

// Under the iterator's lock. Making the Match allocates, which can suspend the lock (or, with the GIL, run a
// finalizer that switches threads): another thread may then yield this match and advance the scan. The Match made
// is kept only when the scan has not moved meanwhile; otherwise the step starts over from where the scan stands.
PyObject* match_iterator_next_locked(MatchIteratorObject* it) {
    for (;;) {
        if (it->cur->exhausted()) {  // not `== match_iter_t {}`: that builds a whole iterator, state and all, per step
            return nullptr;          // NULL with no exception set => StopIteration
        }
        const std::uint64_t step = it->steps;
        PyObject* obj = nullptr;
        try {
            obj = make_match(as_pattern(it->pattern), it->subject, **it->cur, it->pos, it->endpos,
                             it->chars);
            if (obj == nullptr) {
                return nullptr;
            }
            if (it->steps != step) {
                Py_DECREF(obj);
                continue;
            }
            ++(*it->cur);  // advances the lazy scan; may grow the scratch (bad_alloc)
            ++it->steps;
        } catch (...) {
            Py_XDECREF(obj);
            return set_cpp_error();
        }
        return obj;
    }
}

PyObject* MatchIterator_iternext(PyObject* self) {
    auto* it = reinterpret_cast<MatchIteratorObject*>(self);
    PyObject* obj = nullptr;
    REAL_LOCKED_BEGIN(it)
    obj = match_iterator_next_locked(it);
    REAL_LOCKED_END
    return obj;
}

PyType_Slot match_iterator_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void*>(MatchIterator_dealloc)},
    {Py_tp_traverse, reinterpret_cast<void*>(MatchIterator_traverse)},
    {Py_tp_iter, reinterpret_cast<void*>(MatchIterator_iter)},
    {Py_tp_iternext, reinterpret_cast<void*>(MatchIterator_iternext)},
    {Py_tp_doc,
     const_cast<char*>("Lazy iterator over the non-overlapping matches of a region.\n\n"
                       "Returned by Pattern.finditer() -- not instantiable directly. Yields\n"
                       "Match objects left to right.")},
    {0, nullptr},
};

PyType_Spec match_iterator_spec = {
    "real.MatchIterator",
    sizeof(MatchIteratorObject),
    0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION | Py_TPFLAGS_HAVE_GC,
    match_iterator_slots,
};

// Lazy: holds the C++ match cursor and yields one Match per __next__, so peak
// memory is O(1) in the number of matches (findall stays eager — a list is correct
// there). The cursor borrows the regex program and the subject bytes; both are
// pinned by the pattern/subject refs and the stored subject_view — and, for a
// bytes-like subject, by a buffer export the ITERATOR owns for its whole life,
// since the cursor keeps reading between __next__ calls. That export is why
// mutating a bytearray mid-iteration raises BufferError here as it does in re:
// an exporter with an outstanding view refuses to be resized.
PyObject* Pattern_finditer(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
    PatternObject* pat = as_pattern(self);
    PyObject* string = nullptr;
    Py_ssize_t pos = 0;
    Py_ssize_t endpos = PY_SSIZE_T_MAX;
    if (parse_region_args("finditer", args, nargs, kwnames, &string, &pos, &endpos) < 0) {
        return nullptr;
    }
    subject_ref subject;
    if (acquire_subject(pat->is_bytes, string, &subject) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;
    const Py_ssize_t char_len = sv.char_is_byte ? sv.len : PyUnicode_GetLength(string);
    pos = std::clamp(pos, Py_ssize_t {0}, char_len);
    endpos = std::clamp(endpos, Py_ssize_t {0}, char_len);
    auto* it = PyObject_GC_New(MatchIteratorObject, reinterpret_cast<PyTypeObject*>(match_iterator_type));
    if (it == nullptr) {
        return nullptr;
    }
    it->pattern = Py_NewRef(self);
    it->subject = Py_NewRef(string);
    it->sv = sv;
    it->buf_owned = false;         // set before transfer(): dealloc may run on any path below
    subject.transfer(&it->buf, &it->buf_owned);  // the export outlives this call, with the iterator
    it->pos = pos;        // char/byte offsets, copied onto each yielded Match's .pos/.endpos
    it->endpos = endpos;
    it->cur = nullptr;
    it->steps = 0;
    // One shared walk for the whole scan. A null allocation is not an error: every conversion then
    // starts from byte 0, which is exactly the previous behaviour.
    it->chars = sv.char_is_byte ? nullptr : cursor_new();
    const auto region = region_to_bytes(sv, pos, endpos, char_len);
    try {
        it->cur = new match_iter_t(
            pat->rx->find_iter(it->sv.view(), region.first, region.second).begin());
    } catch (...) {
        Py_DECREF(reinterpret_cast<PyObject*>(it));  // dealloc frees the refs; cur is null
        return set_cpp_error();  // bad_alloc -> MemoryError, otherwise real.error
    }
    PyObject_GC_Track(it);
    return reinterpret_cast<PyObject*>(it);
}

PyObject* Pattern_split(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
    PatternObject* pat = as_pattern(self);
    Py_ssize_t maxsplit = 0;
    static constexpr std::array<const char*, 2> keywords {"string", "maxsplit"};
    std::array<PyObject*, 2>                    slot {};
    if (bind_args("split", keywords, 1, args, nargs, kwnames, slot) < 0 || as_ssize(slot[1], &maxsplit) < 0) {
        return nullptr;
    }
    PyObject* const string = slot[0];
    subject_ref subject;
    if (acquire_subject(pat->is_bytes, string, &subject) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;
    PyObject* out = PyList_New(0);
    if (out == nullptr) {
        return nullptr;
    }
    const auto append = [&](PyObject* item) {
        if (item == nullptr || PyList_Append(out, item) < 0) {
            Py_XDECREF(item);
            return false;
        }
        Py_DECREF(item);
        return true;
    };
    // Same rule as sub's negative count, and the same trap: CPython reads a negative maxsplit as
    // "no splits at all" and returns [string], while the loop below spells "unlimited" as
    // `maxsplit != 0`. Emitted through the shared helpers so the piece is built exactly as every
    // other segment is.
    if (maxsplit < 0) {
        if (!append(slice_subject(pat, sv, 0, static_cast<Py_ssize_t>(sv.len)))) {
            Py_DECREF(out);
            return nullptr;
        }
        return out;
    }
    const std::size_t ngroups = pat->rx->group_count();
    Py_ssize_t        last    = 0;
    // Emits the segment before one match followed by its captured-group pieces, then
    // advances `last` past the match. `span(g)` returns {start, end} byte offsets
    // (g == 0 is the whole match; an unmatched optional group has start == npos).
    const auto emit_match = [&](auto span) -> bool {
        const auto [ms, me] = span(0);
        if (!append(slice_subject(pat, sv, last, static_cast<Py_ssize_t>(ms)))) {
            return false;
        }
        for (std::size_t group = 1; group <= ngroups; ++group) {
            const auto [gs, ge] = span(group);
            PyObject* piece = gs == real::npos
                                  ? Py_NewRef(Py_None)
                                  : slice_subject(pat, sv, static_cast<Py_ssize_t>(gs),
                                                  static_cast<Py_ssize_t>(ge));
            if (!append(piece)) {
                return false;
            }
        }
        last = static_cast<Py_ssize_t>(me);
        return true;
    };

    if (sv.len >= gil_release_collect_min_bytes) {
        // Large subject: collect spans with the GIL released, then build under the GIL.
        std::vector<std::size_t> spans;
        const std::size_t max_matches = maxsplit > 0 ? static_cast<std::size_t>(maxsplit) : 0;
        if (!collect_match_spans(pat, sv, ngroups, max_matches, spans, 0, static_cast<std::size_t>(sv.len))) {
            Py_DECREF(out);
            return PyErr_NoMemory();
        }
        const std::size_t stride = 2 * (ngroups + 1);
        for (std::size_t base = 0; base < spans.size(); base += stride) {
            if (!emit_match([&](std::size_t group) {
                return std::pair {spans[base + (2 * group)], spans[base + (2 * group) + 1]};
            })) {
                Py_DECREF(out);
                return nullptr;
            }
        }
    }
    else {
        // Small subject: interleaved scan under the held GIL. Byte-identical behaviour.
        try {
            Py_ssize_t done = 0;
            for (auto walk {pat->rx->find_iter(sv.view()).begin()}; !walk.exhausted(); ++walk) {
              const auto& match {*walk};
                if (!emit_match([&](std::size_t group) {
                    return std::pair {match.start(group), match.end(group)};
                })) {
                    Py_DECREF(out);
                    return nullptr;
                }
                if (++done == maxsplit) {  // the cap after a split: see collect_match_spans
                    break;
                }
            }
        } catch (...) {
            Py_DECREF(out);
            return set_cpp_error();
        }
    }
    // Trailing segment after the last match (common to both paths).
    if (!append(slice_subject(pat, sv, last, sv.len))) {
        Py_DECREF(out);
        return nullptr;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Pattern: sub / subn
// ---------------------------------------------------------------------------

// One parsed piece of a replacement template: literal bytes, or a group.
struct repl_segment {
    std::string literal;
    Py_ssize_t group = -1;
};

void set_error(const char* message) { PyErr_SetString(error_type, message); }

//! A str pattern's UTF-8, or nullptr with an error set. A lone surrogate has no UTF-8 form: it
//! raises `real.error` at its position, as its escaped spelling `\\ud800` does, so that the
//! fallback policy can delegate the pattern to `re`.
const char* pattern_utf8(PyObject* pattern, Py_ssize_t* len) {
    const char* data = PyUnicode_AsUTF8AndSize(pattern, len);
    if (data != nullptr || PyErr_ExceptionMatches(PyExc_UnicodeEncodeError) == 0) {
        return data;
    }
    PyErr_Clear();
    const Py_ssize_t count = PyUnicode_GetLength(pattern);
    Py_ssize_t       pos   = 0;
    while (pos < count) {
        const Py_UCS4 ch = PyUnicode_ReadChar(pattern, pos);
        if (ch >= 0xD800U && ch <= 0xDFFFU) {
            break;
        }
        ++pos;
    }
    PyObject* exc = PyObject_CallFunction(error_type, "sOn", "surrogate code point", pattern, pos);
    if (exc != nullptr) {
        PyErr_SetObject(error_type, exc);
        Py_DECREF(exc);
    }
    return nullptr;
}

//! The inline-flag bits this binding implements. `re.L` and `re.DEBUG` have their own door, and it
//! precedes every use of this one, so neither can reach the unknown-bit report below.
constexpr unsigned long PYFLAG_KNOWN = PYFLAG_IGNORED_BIT_1 | PYFLAG_IGNORECASE | PYFLAG_MULTILINE |
                                       PYFLAG_DOTALL | PYFLAG_UNICODE | PYFLAG_ASCII |
                                       PYFLAG_VERBOSE;

//! Lowercase `0x…`, so a reader can compare it against `re`'s own constants bit for bit.
std::string as_hex(unsigned long value)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string    out;
    do {
        out.insert(out.begin(), digits[value & 0xFUL]);
        value >>= 4U;
    } while (value != 0UL);
    return "0x" + out;
}

// Refusing a bit this binding does not implement is deliberate and documented. Saying WHICH bit was
// not: the message named neither the value nor the position of the offending bit, so a caller was
// told a flag was unknown and left to work out which of theirs it was.
//
// `real.compile("a", True)` is the plausible slip -- a boolean read as "switch it on" -- and `re`
// compiles it, because bit 1 stopped being a flag when `re.TEMPLATE` was removed in 3.14. The word
// TEMPLATE is deliberately NOT printed: it does not exist on any version this binding supports, so
// naming it would trade an unhelpful sentence for a false one.
//
// One helper for both doors. The known-mask was written out twice, identically, at the two sites
// that consume it -- which is how two sentences about one rule start to drift apart.
void set_unknown_flag_error(unsigned long py_flags, const char* site)
{
    const unsigned long unknown = py_flags & ~PYFLAG_KNOWN;
    const bool          several = (unknown & (unknown - 1UL)) != 0UL;
    set_error(("unknown flag" + std::string(several ? "s " : " ") + as_hex(unknown)
               + " passed to " + site).c_str());
}

// A template error the way `re` raises it: the message quotes what was read, and the exception
// carries the TEMPLATE as its `pattern` with the offset inside it -- so `e.pos`, `e.lineno` and
// `e.colno` mean something, which `PyErr_SetString` alone can never provide. re does exactly this:
// `re.sub(r"(a)", r"\x", "a")` raises with msg='bad escape \x', pattern='\x', pos=0.
//
// The pattern-side errors already had this channel (set_regex_error builds real.error(msg, pattern,
// pos) from the engine's own offset); the template parser had eight sites and none of them could
// report a position at all, because `set_error` takes only a message. That is the whole gap: not a
// missing wording, a missing channel.
void set_template_error(const std::string& message, std::string_view repl, std::size_t pos,
                        int is_bytes)
{
  // A str template's offsets are characters to `re`; a bytes template's are already bytes.
  const Py_ssize_t reported = (is_bytes != 0) ? static_cast<Py_ssize_t>(pos)
                                              : byte_to_char(repl, pos);
  PyObject* tmpl = PyUnicode_DecodeUTF8(repl.data(), static_cast<Py_ssize_t>(repl.size()), "replace");
  if (tmpl == nullptr) {
    PyErr_Clear();  // an error message must never mask the error it reports
    PyErr_SetString(error_type, message.c_str());
    return;
  }
  PyObject* exc = PyObject_CallFunction(error_type, "sOn", message.c_str(), tmpl, reported);
  Py_DECREF(tmpl);
  if (exc == nullptr) {
    return;
  }
  PyErr_SetObject(error_type, exc);
  Py_DECREF(exc);
}

// A template group name re refuses, quoted as re quotes it: by the repr of the name, which re reads
// from a bytes template as Latin-1 and quotes there with ascii() -- so a name holding ' takes double
// quotes, and a bytes name's é reads \xe9.
void set_bad_group_name(std::string_view name, std::string_view repl, std::size_t pos, int is_bytes) {
  PyObject* const text   = (is_bytes != 0)
                             ? PyUnicode_DecodeLatin1(name.data(), static_cast<Py_ssize_t>(name.size()), nullptr)
                             : PyUnicode_DecodeUTF8(name.data(), static_cast<Py_ssize_t>(name.size()), "replace");
  PyObject* const quoted = (text == nullptr) ? nullptr : (is_bytes != 0) ? PyObject_ASCII(text) : PyObject_Repr(text);
  Py_XDECREF(text);
  Py_ssize_t      size   = 0;
  const char*     utf8   = (quoted != nullptr) ? PyUnicode_AsUTF8AndSize(quoted, &size) : nullptr;
  if (utf8 != nullptr) {
    set_template_error("bad character in group name " + std::string(utf8, static_cast<std::size_t>(size)),
                       repl, pos, is_bytes);
  }
  Py_XDECREF(quoted);
}

// The escape hatch, named where the user meets the wall -- and where the wall has no door, the
// absence named just as plainly rather than left to be discovered by trying. Same three parts as
// the Rust binding's hint -- what it is, where the contract lives, how to proceed -- so the two
// read alike. A call site with no fallback AT ALL (RegexSet) still says nothing: naming a policy
// that surface does not have is the one thing worse than saying too little.
constexpr const char* UNSUPPORTED_PREFIX {
  " (unsupported by REAL — see "
  "https://github.com/RECHE23/real-regex/blob/main/docs/COMPATIBILITY.md ; "};
constexpr const char* REMEDY_DELEGABLE {
  "pass fallback=True to delegate this pattern to the standard library re, forfeiting the "
  "linear-time guarantee for it)"};
constexpr const char* REMEDY_REFUSED {
  "fallback=True does not help here: re refuses this pattern too)"};

// Whether `re` would compile this pattern -- the ONLY thing that makes the fallback advice true,
// since fallback delegates to re verbatim. Asked of re itself rather than kept as a list of
// constructs here, the way the Rust binding asks `regex::Regex::new`: a hand-written list drifts
// against the interpreter it ships beside, and `re` has grown constructs (atomic groups and
// possessive quantifiers in 3.11) between versions this wheel supports. Error path only.
//
// A pattern REAL rejects as `unsupported` is well formed by construction, so a `re` refusal here
// means re lacks the construct, not that the pattern is malformed.
bool stdlib_re_accepts(PyObject* pattern, unsigned long py_flags)
{
  if (pattern == nullptr) {
    return false;
  }
  PyObject* module = PyImport_ImportModule("re");
  if (module == nullptr) {
    PyErr_Clear();
    return false;  // no oracle, no promise
  }
  // The SAME flags the fallback would pass: re.compile(pattern, flags) is literally what
  // real.compile(..., fallback=True) runs, and a flag can decide the answer (re.A, re.X).
  PyObject* compiled = PyObject_CallMethod(module, "compile", "Ok", pattern, py_flags);
  Py_DECREF(module);
  if (compiled == nullptr) {
    PyErr_Clear();  // re's own refusal is the ANSWER here, not an error to propagate
    return false;
  }
  Py_DECREF(compiled);
  return true;
}

// Raise real.error(msg, pattern, pos) so re.error fills lineno/colno. `msg` is
// the engine's cause, not the "regex_error at N: " wrapper what() prints.
//
// `fallback_available` is whether this CALL SITE has a fallback at all (compile does, RegexSet does
// not); whether the fallback would actually take THIS pattern is a second question, and both must
// hold before the remedy is offered. Advertising a delegation that then fails with re's own error
// is worse than saying nothing: it sends the reader through a door that is not there.
void set_regex_error(const real::regex_error& ex, PyObject* pattern,
                     bool fallback_available = true, unsigned long py_flags = 0)
{
  const std::string prefix = "regex_error at " + std::to_string(ex.position()) + ": ";
  const char*       what   {ex.what()};
  const char*       cause  {(std::strncmp(what, prefix.c_str(), prefix.size()) == 0)
                              ? what + prefix.size()
                              : what};
  std::string       owned  {cause};
  if (fallback_available && ex.kind() == real::error_kind::unsupported) {
    owned += std::string(UNSUPPORTED_PREFIX)
             + (stdlib_re_accepts(pattern, py_flags) ? REMEDY_DELEGABLE : REMEDY_REFUSED);
  }
  const char*       msg    {owned.c_str()};
  // Same conversion as the template path, and gated the same way: only a str pattern's offsets are
  // characters to `re`. A bytes pattern already agrees, and a null one has nothing to count.
  Py_ssize_t        pos    {static_cast<Py_ssize_t>(ex.position())};
  if (pattern != nullptr && PyUnicode_Check(pattern) != 0) {
    Py_ssize_t  utf8_len {};
    const char* utf8     {PyUnicode_AsUTF8AndSize(pattern, &utf8_len)};
    if (utf8 != nullptr) {
      pos = byte_to_char(std::string_view(utf8, static_cast<std::size_t>(utf8_len)),
                         ex.position());
    }
    else {
      PyErr_Clear(); // an error message must never mask the error it reports
    }
  }
  // `error(msg, pattern=None, pos=None)` takes the pattern SECOND, so two positionals landed the
  // position in the pattern slot and left `pos` unset: a caller reading `e.pos` on a pattern-less
  // failure got None, and `e.pattern` was an integer. Py_None is passed explicitly rather than
  // omitted, so both slots are always filled by position and neither can shift again.
  PyObject*         exc    {PyObject_CallFunction(error_type, "sOn", msg,
                                                  pattern != nullptr ? pattern : Py_None, pos)};
  if (exc == nullptr) {
    return;
  }
  // `kind` says why, as real::error_kind does: malformed, beyond the linear engine, or past a limit.
  const char* kind {ex.kind() == real::error_kind::unsupported ? "unsupported"
                    : ex.kind() == real::error_kind::limit     ? "limit"
                                                                : "syntax"};
  PyObject* kind_obj {PyUnicode_FromString(kind)};
  if (kind_obj == nullptr || PyObject_SetAttrString(exc, "kind", kind_obj) < 0) {
    Py_XDECREF(kind_obj);
    Py_DECREF(exc);
    return;
  }
  Py_DECREF(kind_obj);
  PyErr_SetObject(error_type, exc);
  Py_DECREF(exc);
}

// Parses Python's replacement template syntax (\1, \group<name>, escapes).
int parse_template(PatternObject* pat, std::string_view repl,
                   std::vector<repl_segment>& out) {
    std::string literal;
    const auto flush_group = [&](Py_ssize_t group) {
        out.push_back({.literal = literal, .group = -1});
        literal.clear();
        out.push_back({.literal = std::string(), .group = group});
    };
    std::size_t i = 0;
    while (i < repl.size()) {
        const char ch = repl[i];
        if (ch != '\\') {
            literal.push_back(ch);
            ++i;
            continue;
        }
        ++i;
        if (i >= repl.size()) {
            set_template_error("bad escape (end of pattern)", repl, i - 1, pat->is_bytes);
            return -1;
        }
        const char next_ch = repl[i];
        if (next_ch >= '0' && next_ch <= '9') {
            // Octal-vs-group-reference decoding is shared with the pattern parser
            // (real::detail::decode_digit_escape, ast.hpp) so the two never drift. Here a group
            // reference resolves to the matched group's text; in a pattern it is a back-reference.
            // For str the octal byte becomes chr(value) in UTF-8 (values >= 128 round-trip);
            // for bytes it is one raw byte.
            const auto push_char_code = [&](unsigned value) {
                if (pat->is_bytes != 0 || value < 0x80U) {
                    literal.push_back(static_cast<char>(value));  // one byte (bytes, or ASCII str)
                }
                else {
                    literal.push_back(static_cast<char>(0xC0U | (value >> 6U)));  // chr(value) as UTF-8
                    literal.push_back(static_cast<char>(0x80U | (value & 0x3FU)));
                }
            };
            const real::detail::digit_escape_result decoded {real::detail::decode_digit_escape(repl, i)};
            i += decoded.length;
            if (decoded.kind == real::detail::digit_escape_kind::octal_overflow) {
                // `i` is already past the digits, so the sequence began at i - length and its
                // backslash one byte before that -- which is where re reports.
                const std::size_t seq {i - decoded.length};
                set_template_error("octal escape value \\"
                                       + std::string(repl.substr(seq, decoded.length))
                                       + " outside of range 0-0o377",
                                   repl, seq - 1, pat->is_bytes);
                return -1;
            }
            if (decoded.kind == real::detail::digit_escape_kind::octal) {
                push_char_code(decoded.value);
                continue;
            }
            const Py_ssize_t group {static_cast<Py_ssize_t>(decoded.value)};  // decimal group reference
            if (static_cast<std::size_t>(group) > pat->rx->group_count()) {
                set_template_error("invalid group reference " + std::to_string(group),
                                   repl, i - decoded.length, pat->is_bytes);
                return -1;
            }
            flush_group(group);
            continue;
        }
        if (next_ch == 'g') {
            ++i;
            if (i >= repl.size() || repl[i] != '<') {
                set_template_error("missing <", repl, i, pat->is_bytes);
                return -1;
            }
            const std::size_t name_begin = ++i;
            while (i < repl.size() && repl[i] != '>') {
                ++i;
            }
            if (i == repl.size() || i == name_begin) {
                set_template_error("missing group name", repl, i, pat->is_bytes);
                return -1;
            }
            const std::string_view name = repl.substr(name_begin, i - name_begin);
            ++i;  // consume '>'
            Py_ssize_t group = -1;
            if (name[0] >= '0' && name[0] <= '9') {
                group = 0;
                for (const char digit : name) {
                    if (digit < '0' || digit > '9') {
                        set_bad_group_name(name, repl, name_begin, pat->is_bytes);
                        return -1;
                    }
                    group = (group * 10) + (digit - '0');
                }
            } else {
                const std::size_t named_group_index = pat->rx->group_index(name);
                if (named_group_index == real::npos) {
                    // re refuses a name that is not an identifier before looking it up: `\g<a-b>`
                    // is re.error, not IndexError. A bytes name must also be ASCII.
                    const bool ascii = std::all_of(name.begin(), name.end(), [](char ch) {
                        return static_cast<unsigned char>(ch) < 0x80U;
                    });
                    PyObject* const text = (pat->is_bytes != 0 && !ascii) ? nullptr
                                           : (pat->is_bytes != 0)
                                               ? PyUnicode_DecodeLatin1(name.data(),
                                                                        static_cast<Py_ssize_t>(name.size()), nullptr)
                                               : PyUnicode_DecodeUTF8(name.data(),
                                                                      static_cast<Py_ssize_t>(name.size()), nullptr);
                    PyObject* const verdict    = (text != nullptr) ? PyObject_CallMethod(text, "isidentifier", nullptr)
                                                                   : nullptr;
                    const int       identifier = (pat->is_bytes != 0 && !ascii) ? 0
                                                 : (verdict != nullptr)         ? PyObject_IsTrue(verdict)
                                                                                : -1;
                    Py_XDECREF(verdict);
                    Py_XDECREF(text);
                    if (identifier == 0) {
                        set_bad_group_name(name, repl, name_begin, pat->is_bytes);
                    }
                    if (identifier != 1) {
                        return -1;
                    }
                    // IndexError, NOT real.error. re raises IndexError for an unknown group NAME in
                    // a template (re/_parser.py's parse_template does it explicitly) while keeping
                    // re.error for an out-of-range NUMBER -- two exception types for the same class
                    // of mistake in the same call. Inconsistent, and deliberate there; a drop-in has
                    // to copy it rather than tidy it, because `except IndexError` is what code
                    // written against re actually has around expand/sub. real.error DERIVES from
                    // re.error, so raising it here left no single except able to catch both
                    // libraries: `except re.error` missed re, `except IndexError` missed us.
                    // The name is quoted in the message because re quotes it.
                    // Built here rather than by PyErr_Format: its %.*s arrived in Python 3.12.
                    PyErr_SetString(PyExc_IndexError,
                                    ("unknown group name '" + std::string(name) + "'").c_str());
                    return -1;
                }
                group = static_cast<Py_ssize_t>(named_group_index);
            }
            if (static_cast<std::size_t>(group) > pat->rx->group_count()) {
                set_template_error("invalid group reference " + std::to_string(group),
                                   repl, name_begin, pat->is_bytes);
                return -1;
            }
            flush_group(group);
            continue;
        }
        ++i;
        switch (next_ch) {
            case 'n': literal.push_back('\n'); break;
            case 't': literal.push_back('\t'); break;
            case 'r': literal.push_back('\r'); break;
            case 'f': literal.push_back('\f'); break;
            case 'v': literal.push_back('\v'); break;
            case 'a': literal.push_back('\a'); break;
            case 'b': literal.push_back('\b'); break;
            case '\\': literal.push_back('\\'); break;
            default:
                // Like Python: unknown letter escapes are errors, escaped
                // punctuation keeps the backslash.
                if ((next_ch >= 'A' && next_ch <= 'Z') || (next_ch >= 'a' && next_ch <= 'z')) {
                    // `i` was advanced past next_ch before the switch, so the backslash is two bytes back.
                    set_template_error(std::string("bad escape \\") + next_ch, repl, i - 2, pat->is_bytes);
                    return -1;
                }
                literal.push_back('\\');
                literal.push_back(next_ch);
                break;
        }
    }
    out.push_back({.literal = literal, .group = -1});
    return 0;
}

// repl text (str or bytes, matching the pattern type) -> UTF-8 view.
// A replacement's text: a str for a str pattern; for a bytes pattern any bytes-like object, as re takes. bytes is
// read in place; another buffer (bytearray, memoryview) is copied into `storage`, which must outlive *out, since
// its exporter may change or release it once the view is released.
int get_repl_text(PatternObject* pat, PyObject* repl, std::string_view* out, std::string& storage) {
    if (pat->is_bytes != 0) {
        if (PyBytes_Check(repl)) {
            char* data = nullptr;
            Py_ssize_t len = 0;
            if (PyBytes_AsStringAndSize(repl, &data, &len) < 0) {
                return -1;
            }
            *out = {data, static_cast<std::size_t>(len)};
            return 0;
        }
        Py_buffer view;
        // FULL_RO, not SIMPLE: a strided view (memoryview(b)[::2]) is a bytes-like object re takes too.
        if (PyUnicode_Check(repl) || PyObject_GetBuffer(repl, &view, PyBUF_FULL_RO) < 0) {
            PyErr_Clear();
            PyErr_SetString(PyExc_TypeError, "expected bytes replacement");
            return -1;
        }
        int copied = -1;
        try {
            storage.resize(static_cast<std::size_t>(view.len));
            copied = PyBuffer_ToContiguous(storage.data(), &view, view.len, 'C');
        } catch (...) {
            PyBuffer_Release(&view);
            set_cpp_error();
            return -1;
        }
        PyBuffer_Release(&view);
        if (copied < 0) {
            return -1;
        }
        *out = storage;
        return 0;
    }
    if (!PyUnicode_Check(repl)) {
        PyErr_SetString(PyExc_TypeError, "expected str replacement");
        return -1;
    }
    Py_ssize_t len = 0;
    const char* data = PyUnicode_AsUTF8AndSize(repl, &len);
    if (data == nullptr) {
        return -1;
    }
    *out = {data, static_cast<std::size_t>(len)};
    return 0;
}

// Applies parsed replacement segments to `out` — the single non-callable template
// application path, shared by sub and Match.expand so the two cannot diverge. `span(g)`
// gives group g's [begin, end) byte range in `subject_data`, or nullopt when the group
// did not participate (it then contributes nothing — REAL's sub/expand semantics).
template <typename SpanFn>
void apply_template(const std::vector<repl_segment>& segs, const char* subject_data,
                    SpanFn span, std::string& out) {
    for (const repl_segment& seg : segs) {
        if (seg.group < 0) {
            out.append(seg.literal);
        } else if (const auto range = span(static_cast<std::size_t>(seg.group))) {
            out.append(subject_data + range->first, range->second - range->first);
        }
    }
}

// Pure C++ (no Python C-API): applies a parsed non-callable sub template across the
// whole subject -- find_iter + append + apply_template, exactly sub_impl's non-callable
// loop. Safe to run with the GIL released (callable subs never reach here; the subject bytes are
// pinned by the caller's subject_ref -- its str/bytes reference or its buffer export, which the
// exporter may not move while it is outstanding). `done` receives the replacement count.
void run_template_sub(const real::regex& rx, const subject_view& sv,
                      const std::vector<repl_segment>& segments, Py_ssize_t count,
                      std::string& result, Py_ssize_t& done) {
    Py_ssize_t last = 0;
    done = 0;
    for (auto walk {rx.find_iter(sv.view()).begin()}; !walk.exhausted(); ++walk) {
      const auto& match {*walk};
        result.append(sv.data + last, static_cast<std::size_t>(match.start()) - last);
        apply_template(segments, sv.data,
                       [&](std::size_t g) -> std::optional<std::pair<std::size_t, std::size_t>> {
                           const std::size_t s = match.start(g);
                           return s == real::npos
                                      ? std::nullopt
                                      : std::optional {std::pair {s, match.end(g)}};
                       },
                       result);
        last = static_cast<Py_ssize_t>(match.end());
        if (++done == count) {  // the cap after a replacement: see collect_match_spans
            break;
        }
    }
    if (done != 0) {  // nothing replaced: the caller hands back the subject, so no copy of it
        result.append(sv.data + last, static_cast<std::size_t>(sv.len - last));
    }
}

PyObject* sub_impl(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames, bool with_count) {
    PatternObject* pat = as_pattern(self);
    Py_ssize_t count = 0;
    static constexpr std::array<const char*, 3> keywords {"repl", "string", "count"};
    std::array<PyObject*, 3>                    slot {};
    if (bind_args(with_count ? "subn" : "sub", keywords, 2, args, nargs, kwnames, slot) < 0
        || as_ssize(slot[2], &count) < 0) {
        return nullptr;
    }
    PyObject* const repl   = slot[0];
    PyObject* const string = slot[1];
    subject_ref subject;
    if (acquire_subject(pat->is_bytes, string, &subject) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;

    const bool callable = PyCallable_Check(repl) != 0;
    std::shared_ptr<const std::vector<repl_segment>> segments;
    if (!callable) {
        REAL_LOCKED_BEGIN(pat)
        if (repl == pat->repl_key) {
            segments = *pat->repl_segments;
        }
        REAL_LOCKED_END
        if (segments == nullptr) {
            try {
                auto             parsed {std::make_shared<std::vector<repl_segment>>()};
                std::string_view repl_text;
                std::string      repl_storage;
                if (get_repl_text(pat, repl, &repl_text, repl_storage) < 0
                    || parse_template(pat, repl_text, *parsed) < 0) {
                    return nullptr;  // an invalid template is never cached: it raises on every call
                }
                segments = parsed;
                if (PyUnicode_CheckExact(repl) || PyBytes_CheckExact(repl)) {
                    // Allocated before the lock, which a throw must not leave held. The previous key is an exact str
                    // or bytes: releasing it runs no finalizer.
                    auto fresh {std::make_unique<std::shared_ptr<const std::vector<repl_segment>>>()};
                    REAL_LOCKED_BEGIN(pat)
                    if (pat->repl_segments == nullptr) {
                        pat->repl_segments = fresh.release();
                    }
                    *pat->repl_segments = segments;
                    PyObject* const previous = pat->repl_key;
                    pat->repl_key = Py_NewRef(repl);
                    Py_XDECREF(previous);
                    REAL_LOCKED_END
                }
            } catch (...) {
                return set_cpp_error();
            }
        }
    }

    std::string result;
    Py_ssize_t done = 0;
    // CPython treats a NEGATIVE count as "no replacements", not "unlimited": re.sub(count=-1)
    // returns the subject untouched. The loops below spell "unlimited" as `count != 0`, which a
    // negative value satisfies forever -- so they replaced everything, silently, and -1 is the
    // spelling a caller arriving from Go's `n` or Rust reaches for to mean "all". The template is
    // still parsed above, so an invalid one still raises here exactly as it does in re.
    if (count < 0) {
        // done stays 0: the subject itself is the result
    } else if (!callable) {
        // Non-callable: the scan is pure C++ (run_template_sub). On a large subject release
        // the GIL so threads scan in parallel -- the only Python object is the final string,
        // built below under the GIL (no O(matches) build under the GIL, unlike findall/split).
        try {
            if (sv.len >= gil_release_collect_min_bytes) {
                const GilRelease unlocked;
                run_template_sub(*pat->rx, sv, *segments, count, result, done);
            } else {
                run_template_sub(*pat->rx, sv, *segments, count, result, done);  // small: keep the GIL
            }
        } catch (...) {
            return set_cpp_error();  // ~GilRelease re-acquired the GIL during unwinding
        }
    } else {
        // Callable: each replacement re-enters Python, so the GIL is held throughout.
        // sub has no pos/endpos, so each Match spans the whole subject (.pos=0, .endpos=len).
        // A C++ throw here (scratch/string growth under OOM) is converted, never propagated.
        try {
            const Py_ssize_t full_len = sv.char_is_byte ? sv.len : PyUnicode_GetLength(string);
            Py_ssize_t       last     = 0;
            for (auto walk {pat->rx->find_iter(sv.view()).begin()}; !walk.exhausted(); ++walk) {
              const auto& match {*walk};
                result.append(sv.data + last, static_cast<std::size_t>(match.start()) - last);
                PyObject* match_obj = make_match(pat, string, match, 0, full_len);
                if (match_obj == nullptr) {
                    return nullptr;
                }
                PyObject* value = PyObject_CallFunctionObjArgs(repl, match_obj, nullptr);
                Py_DECREF(match_obj);
                if (value == nullptr) {
                    return nullptr;
                }
                std::string_view text;
                std::string text_storage;
                if (get_repl_text(pat, value, &text, text_storage) < 0) {
                    Py_DECREF(value);
                    return nullptr;
                }
                result.append(text);
                Py_DECREF(value);
                last = static_cast<Py_ssize_t>(match.end());
                if (++done == count) {  // the cap after a replacement: see collect_match_spans
                    break;
                }
            }
            if (done != 0) {
                result.append(sv.data + last, static_cast<std::size_t>(sv.len - last));
            }
        } catch (...) {
            return set_cpp_error();
        }
    }

    // Nothing replaced: re hands back the very str or bytes object (a bytes-like subject still gets bytes, built
    // from the subject: the scans copy nothing then), and skipping the decode keeps a no-match sub O(1) past its
    // scan.
    const char* const      out_data {done == 0 ? sv.data : result.data()};
    const Py_ssize_t       out_len  {done == 0 ? sv.len : static_cast<Py_ssize_t>(result.size())};
    PyObject* out = done == 0 && (PyUnicode_CheckExact(string) || PyBytes_CheckExact(string))
                        ? Py_NewRef(string)
                        : pat->is_bytes != 0 ? PyBytes_FromStringAndSize(out_data, out_len)
                                             : PyUnicode_DecodeUTF8(out_data, out_len, nullptr);
    if (out == nullptr || !with_count) {
        return out;
    }
    PyObject* pair = Py_BuildValue("(Nn)", out, done);
    return pair;
}

// Match.expand(template): the string sub() would produce for THIS match. Shares the
// segment machinery (parse_template + apply_template) with sub, so they never diverge.
PyObject* Match_expand(PyObject* self, PyObject* template_arg) {
    MatchObject* match = as_match(self);
    PatternObject* pat = as_pattern(match->pattern);

    std::string_view repl_text;
    std::string repl_storage;
    if (get_repl_text(pat, template_arg, &repl_text, repl_storage) < 0) {  // imposes str / bytes-like, like sub
        return nullptr;
    }
    std::vector<repl_segment> segments;
    if (parse_template(pat, repl_text, segments) < 0) {
        return nullptr;
    }
    // Only a template that actually references a group needs the subject's bytes, and asking for
    // them when it does not is observable: a purely literal template still expands in re after the
    // subject's memoryview has been released, so it must here too. Re-acquired per call, like
    // group_value: a Match pins its subject's OBJECT, not its bytes.
    const bool needs_subject = std::any_of(segments.begin(), segments.end(),
                                           [](const repl_segment& seg) { return seg.group >= 0; });
    subject_ref subject;
    if (needs_subject && acquire_subject(pat->is_bytes, match->subject, &subject) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;

    std::string result;
    apply_template(segments, sv.data,
                   [&](std::size_t g) -> std::optional<std::pair<std::size_t, std::size_t>> {
                       const Py_ssize_t start = byte_spans(match)[2 * g];
                       if (start < 0) {
                           return std::nullopt;
                       }
                       // Clamped to the CURRENT length for the same reason slice_subject is: a
                       // mutable subject may have shrunk since the scan, and these offsets index
                       // straight into its bytes.
                       const Py_ssize_t from = std::clamp(start, Py_ssize_t {0}, sv.len);
                       const Py_ssize_t to =
                           std::clamp(byte_spans(match)[(2 * g) + 1], from, sv.len);
                       return std::optional {
                           std::pair {static_cast<std::size_t>(from), static_cast<std::size_t>(to)}};
                   },
                   result);

    return pat->is_bytes != 0
               ? PyBytes_FromStringAndSize(result.data(), static_cast<Py_ssize_t>(result.size()))
               : PyUnicode_DecodeUTF8(result.data(), static_cast<Py_ssize_t>(result.size()), nullptr);
}

PyObject* Pattern_sub(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
    return sub_impl(self, args, nargs, kwnames, false);
}
PyObject* Pattern_subn(PyObject* self, PyObject* const* args, Py_ssize_t nargs, PyObject* kwnames) {
    return sub_impl(self, args, nargs, kwnames, true);
}

// ---------------------------------------------------------------------------
// Pattern properties
// ---------------------------------------------------------------------------

PyObject* Pattern_get_pattern(PyObject* self, void*) {
    return Py_NewRef(as_pattern(self)->pattern_obj);
}
PyObject* Pattern_get_engine(PyObject* /*self*/, void*) {
    // A natively compiled pattern always runs on the linear real engine. The fallback proxy (Python side,
    // policy=fallback) reports "re" instead — so pattern.engine tells the backend in either policy.
    return PyUnicode_FromString("real");
}
PyObject* Pattern_get_flags(PyObject* self, void*) {
    return PyLong_FromUnsignedLong(as_pattern(self)->py_flags);
}
PyObject* Pattern_get_groups(PyObject* self, void*) {
    return PyLong_FromSize_t(as_pattern(self)->rx->group_count());
}
// A fresh dict per access, as before (a caller may mutate it), copied from one built on first use.
PyObject* pattern_group_index_locked(PatternObject* pat) {
    if (pat->group_index == nullptr) {
        PyObject* const pairs = pattern_group_names_locked(pat);
        if (pairs == nullptr) {
            return nullptr;
        }
        PyObject* const index = PyDict_New();
        if (index == nullptr) {
            return nullptr;
        }
        for (Py_ssize_t i = 0; i < PyTuple_Size(pairs); ++i) {
            PyObject* const pair = PyTuple_GetItem(pairs, i);
            if (PyDict_SetItem(index, PyTuple_GetItem(pair, 0), PyTuple_GetItem(pair, 1)) < 0) {
                Py_DECREF(index);
                return nullptr;
            }
        }
        if (pat->group_index == nullptr) {  // as in pattern_group_names: another thread may have filled it
            pat->group_index = index;
        } else {
            Py_DECREF(index);
        }
    }
    return PyDict_Copy(pat->group_index);
}

PyObject* Pattern_get_groupindex(PyObject* self, void*) {
    PatternObject* const pat = as_pattern(self);
    PyObject* index = nullptr;
    REAL_LOCKED_BEGIN(pat)
    index = pattern_group_index_locked(pat);
    REAL_LOCKED_END
    return index;
}

PyMethodDef pattern_methods[] = {
    {"match", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Pattern_match)),
     METH_FASTCALL | METH_KEYWORDS,
     "match($self, string, pos=0, endpos=sys.maxsize)\n--\n\n"
     "Try to match at position pos in the string.\n\n"
     "Args:\n"
     "    string (str or bytes): Text to match.\n"
     "    pos (int): Where to start. Character offset for str, byte offset for bytes.\n"
     "        Not a slice: \\A and ^ (without MULTILINE) still fail at pos > 0.\n"
     "    endpos (int): Where the string is treated as ending ($ and \\Z see it).\n\n"
     "Returns:\n"
     "    Match or None: Match object on success, None otherwise.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) -- guaranteed linear; never backtracks (ReDoS-safe)."},
    {"fullmatch", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Pattern_fullmatch)),
     METH_FASTCALL | METH_KEYWORDS,
     "fullmatch($self, string, pos=0, endpos=sys.maxsize)\n--\n\n"
     "Try to match the whole region [pos, endpos) of the string.\n\n"
     "Args:\n"
     "    string (str or bytes): Text to match.\n"
     "    pos (int): Start. Character offset for str, byte offset for bytes.\n"
     "    endpos (int): End of the region the match must span ($ and \\Z see it).\n\n"
     "Returns:\n"
     "    Match or None: Match object on success, None otherwise.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) -- guaranteed linear; never backtracks (ReDoS-safe)."},
    {"search", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Pattern_search)),
     METH_FASTCALL | METH_KEYWORDS,
     "search($self, string, pos=0, endpos=sys.maxsize)\n--\n\n"
     "Scan the region [pos, endpos) for the leftmost match.\n\n"
     "Args:\n"
     "    string (str or bytes): Text to search.\n"
     "    pos (int): Where to start. Character offset for str, byte offset for bytes.\n"
     "        Not a slice: \\A and ^ (without MULTILINE) still fail at pos > 0.\n"
     "    endpos (int): Where the string is treated as ending ($ and \\Z see it).\n\n"
     "Returns:\n"
     "    Match or None: Match object on success, None otherwise.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) -- guaranteed linear; never backtracks (ReDoS-safe)."},
    {"findall", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Pattern_findall)),
     METH_FASTCALL | METH_KEYWORDS,
     "findall($self, string, pos=0, endpos=sys.maxsize)\n--\n\n"
     "Return all non-overlapping matches in the region [pos, endpos).\n\n"
     "Args:\n"
     "    string (str or bytes): Text to search.\n"
     "    pos (int): Where to start. Character offset for str, byte offset for bytes.\n"
     "        Not a slice: \\A and ^ (without MULTILINE) still fail at pos > 0.\n"
     "    endpos (int): Where the string is treated as ending; matches stop there.\n\n"
     "Returns:\n"
     "    list: List of strings, bytes, or tuples depending on groups.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) -- guaranteed linear; never backtracks (ReDoS-safe)."},
    {"count_matches", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Pattern_count_matches)),
     METH_FASTCALL | METH_KEYWORDS,
     "count_matches($self, string, pos=0, endpos=sys.maxsize)\n--\n\n"
     "Count non-overlapping matches in [pos, endpos) without building Match objects.\n\n"
     "Extension beyond re. Prefer this over len(findall(...)) or\n"
     "sum(1 for _ in finditer(...)) when only the count matters.\n\n"
     "Args:\n"
     "    string (str or bytes): Text to search.\n"
     "    pos (int): Where to start. Character offset for str, byte offset for bytes.\n"
     "        Not a slice: \\A and ^ (without MULTILINE) still fail at pos > 0.\n"
     "    endpos (int): Where the string is treated as ending; counting stops there.\n\n"
     "Returns:\n"
     "    int: Number of non-overlapping matches.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) -- guaranteed linear; never backtracks (ReDoS-safe)."},
    {"finditer", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Pattern_finditer)),
     METH_FASTCALL | METH_KEYWORDS,
     "finditer($self, string, pos=0, endpos=sys.maxsize)\n--\n\n"
     "Return an iterator yielding Match objects for the region [pos, endpos).\n\n"
     "Args:\n"
     "    string (str or bytes): Text to search.\n"
     "    pos (int): Where to start. Character offset for str, byte offset for bytes.\n"
     "        Not a slice: \\A and ^ (without MULTILINE) still fail at pos > 0.\n"
     "    endpos (int): Where the string is treated as ending; iteration stops there.\n\n"
     "Returns:\n"
     "    iterator: Iterator over all matches (each carries the region's .pos/.endpos).\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) -- guaranteed linear; never backtracks (ReDoS-safe)."},
    {"split", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Pattern_split)),
     METH_FASTCALL | METH_KEYWORDS,
     "split($self, string, maxsplit=0)\n--\n\n"
     "Split the string by occurrences of the pattern.\n\n"
     "Args:\n"
     "    string (str or bytes): Text to split.\n"
     "    maxsplit (int, optional): Maximum number of splits. 0 means no limit.\n\n"
     "Returns:\n"
     "    list: Substrings with captured groups interleaved.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) -- guaranteed linear; never backtracks (ReDoS-safe)."},
    {"sub", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Pattern_sub)),
     METH_FASTCALL | METH_KEYWORDS,
     "sub($self, repl, string, count=0)\n--\n\n"
     "Replace occurrences of the pattern in the string.\n\n"
     "Args:\n"
     "    repl (str, bytes, or callable): Replacement template or callable\n"
     "        accepting a Match object.\n"
     "    string (str or bytes): Text to modify.\n"
     "    count (int, optional): Maximum replacements. 0 means all.\n\n"
     "Returns:\n"
     "    str or bytes: Result after replacements.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) -- guaranteed linear; never backtracks (ReDoS-safe)."},
    {"__copy__", identity_copy, METH_NOARGS,
     "__copy__($self, /)\n--\n\n"
     "Return self. Patterns are immutable, like re.Pattern."},
    {"__deepcopy__", identity_copy, METH_O,
     "__deepcopy__($self, memo, /)\n--\n\n"
     "Return self. Patterns are immutable, like re.Pattern."},
    {"__reduce__", Pattern_reduce, METH_NOARGS,
     "__reduce__($self, /)\n--\n\n"
     "Pickle support: recompile from (pattern, flags)."},
    {"__class_getitem__", type_class_getitem, METH_O | METH_CLASS,
     "__class_getitem__($cls, item, /)\n--\n\n"
     "Return a GenericAlias, so Pattern[str] works like re.Pattern[str]."},
    {"subn", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(Pattern_subn)),
     METH_FASTCALL | METH_KEYWORDS,
     "subn($self, repl, string, count=0)\n--\n\n"
     "Replace occurrences and return the result plus the count.\n\n"
     "Args:\n"
     "    repl (str, bytes, or callable): Replacement template or callable.\n"
     "    string (str or bytes): Text to modify.\n"
     "    count (int, optional): Maximum replacements. 0 means all.\n\n"
     "Returns:\n"
     "    tuple: (result, number_of_substitutions).\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) -- guaranteed linear; never backtracks (ReDoS-safe)."},
    {nullptr, nullptr, 0, nullptr},
};

PyGetSetDef pattern_getset[] = {
    {"pattern", Pattern_get_pattern, nullptr, "The pattern string or bytes used for compilation.", nullptr},
    {"engine", Pattern_get_engine, nullptr,
     "The backend -- \"real\" (linear, ReDoS-safe) or \"re\" (fallback). Extension beyond re.",
     nullptr},
    {"flags", Pattern_get_flags, nullptr, "The compilation flags as passed to compile().", nullptr},
    {"groups", Pattern_get_groups, nullptr, "Number of capturing groups (excluding group 0).", nullptr},
    {"groupindex", Pattern_get_groupindex, nullptr, "Mapping from group name to group number.",
     nullptr},
    {nullptr, nullptr, nullptr, nullptr, nullptr},
};

std::string pattern_flags_suffix(unsigned long flags)
{
  flags &= ~PYFLAG_UNICODE;
  std::string out;
  static const struct
  {
    const char*   name;
    unsigned long bit;
  } names[] = {
    {"IGNORECASE", PYFLAG_IGNORECASE},
    {"MULTILINE",  PYFLAG_MULTILINE},
    {"DOTALL",     PYFLAG_DOTALL},
    {"VERBOSE",    PYFLAG_VERBOSE},
    {"ASCII",      PYFLAG_ASCII},
  };
  for (const auto& n : names) {
    if ((flags & n.bit) == 0) {
      continue;
    }
    if (!out.empty()) {
      out += "|";
    }
    // "real.", not "re.": the constructor half of this repr already says real.compile, and a repr
    // naming two different modules evaluates in NEITHER namespace -- `import real` leaves `re`
    // undefined, `import real as re` leaves `real` undefined.
    out += "real.";
    out += n.name;
  }
  return out;
}

// re.compile('pat'[, flags]) with the pattern repr truncated at 200 characters.
PyObject* Pattern_repr(PyObject* self)
{
  PatternObject*  pat {as_pattern(self)};
  const std::string fl {pattern_flags_suffix(pat->py_flags)};
  if (fl.empty()) {
    return PyUnicode_FromFormat("real.compile(%.200R)", pat->pattern_obj);
  }
  return PyUnicode_FromFormat("real.compile(%.200R, %s)", pat->pattern_obj, fl.c_str());
}

PyObject* Pattern_reduce(PyObject* self, PyObject* /*unused*/)
{
  PatternObject* pat     {as_pattern(self)};
  PyObject*      mod     {PyImport_ImportModule("real")};
  if (mod == nullptr) {
    return nullptr;
  }
  PyObject* compile {PyObject_GetAttrString(mod, "compile")};
  Py_DECREF(mod);
  if (compile == nullptr) {
    return nullptr;
  }
  PyObject* args {Py_BuildValue("(Ok)", pat->pattern_obj, pat->py_flags)};
  if (args == nullptr) {
    Py_DECREF(compile);
    return nullptr;
  }
  PyObject* pair {Py_BuildValue("(NN)", compile, args)};
  return pair;
}

// re.Pattern is a value type: two patterns compiled from the same text with the same flags
// compare equal even when they are distinct objects. Equality keys on (pattern text, flags);
// the str/bytes type difference falls out of the pattern comparison. Comparing to a non-Pattern
// yields NotImplemented (no crash).
PyObject* Pattern_richcompare(PyObject* self, PyObject* other, int op) {
    if ((op != Py_EQ && op != Py_NE) ||
        PyObject_TypeCheck(other, reinterpret_cast<PyTypeObject*>(pattern_type)) == 0) {
        Py_RETURN_NOTIMPLEMENTED;
    }
    PatternObject* lhs       = as_pattern(self);
    PatternObject* rhs       = as_pattern(other);
    const int      same_text = PyObject_RichCompareBool(lhs->pattern_obj, rhs->pattern_obj, Py_EQ);
    if (same_text < 0) {
        return nullptr;
    }
    const bool equal = (same_text == 1) && (lhs->py_flags == rhs->py_flags);
    return PyBool_FromLong(static_cast<long>(equal == (op == Py_EQ)));
}

// Consistent with Pattern_richcompare: hash((pattern, flags)).
Py_hash_t Pattern_hash(PyObject* self) {
    PatternObject* pat = as_pattern(self);
    PyObject*      key = Py_BuildValue("(Ok)", pat->pattern_obj, pat->py_flags);
    if (key == nullptr) {
        return -1;
    }
    const Py_hash_t hash = PyObject_Hash(key);
    Py_DECREF(key);
    return hash;
}

PyType_Slot pattern_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void*>(Pattern_dealloc)},
    {Py_tp_traverse, reinterpret_cast<void*>(Pattern_traverse)},
    {Py_tp_repr, reinterpret_cast<void*>(Pattern_repr)},
    {Py_tp_richcompare, reinterpret_cast<void*>(Pattern_richcompare)},
    {Py_tp_hash, reinterpret_cast<void*>(Pattern_hash)},
    {Py_tp_methods, static_cast<void*>(pattern_methods)},
    {Py_tp_getset, static_cast<void*>(pattern_getset)},
    {Py_tp_doc,
     const_cast<char*>("A compiled REAL pattern, with the re.Pattern API.\n\n"
                       "Created by real.compile() -- not instantiable directly. Matching is\n"
                       "O(len(string)): guaranteed linear, never backtracks (ReDoS-safe).")},
    {0, nullptr},
};

PyType_Spec pattern_spec = {
    "real.Pattern",
    sizeof(PatternObject),
    0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION | Py_TPFLAGS_HAVE_GC,
    pattern_slots,
};

// ---------------------------------------------------------------------------
// RegexSet: real::regex_set (Stage-2 fused which-matched) wired in directly, not through the
// C ABI (bindings/c) -- that ABI is byte-oriented and would force a str/bytes round-trip this
// binding does not need. real.RegexSet (real/__init__.py) is a thin Python wrapper around this
// internal type: it exists only so RegexSet keeps its historical public constructor shape
// (RegexSet(patterns, flags=0), directly instantiable) while Pattern/Match's convention --
// DISALLOW_INSTANTIATION plus a module-level factory -- still holds for the type this file
// owns. No span/group reporting: same scope as real::regex_set itself (rerun the individual
// Pattern if group data is needed).
// ---------------------------------------------------------------------------

struct RegexSetObject {
    PyObject_HEAD
    real::regex_set* set;
    int is_bytes;
};

RegexSetObject* as_regex_set(PyObject* obj) { return reinterpret_cast<RegexSetObject*>(obj); }

void RegexSet_dealloc(PyObject* self) {
    PyTypeObject* tp = Py_TYPE(self);
    RegexSetObject* rs = as_regex_set(self);
    delete rs->set;
    PyObject_Free(self);
    Py_DECREF(reinterpret_cast<PyObject*>(tp));
}

Py_ssize_t RegexSet_len(PyObject* self) {
    return static_cast<Py_ssize_t>(as_regex_set(self)->set->size());
}

// Parses (string, pos=0, endpos=None) -- same region convention as Pattern's run_region -- and
// converts to a byte region against `rs`'s own is_bytes (RegexSet has no per-pattern PatternObject
// to key off; is_bytes is a set-wide property, fixed at construction).
int regex_set_parse_region(RegexSetObject* rs, PyObject* args, PyObject* kwargs,
                           subject_ref* subject, std::size_t* pos_byte, std::size_t* end_byte) {
    PyObject* string = nullptr;
    Py_ssize_t pos = 0;
    Py_ssize_t endpos = PY_SSIZE_T_MAX;
    static const char* const keywords[] = {"string", "pos", "endpos", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|nn", const_cast<char**>(keywords),
                                     &string, &pos, &endpos)) {
        return -1;
    }
    // Whether the CALLER passed endpos at all, checked before it gets clamped down to char_len
    // below (which would otherwise erase the distinction): real::regex_set::matches/is_match only
    // take the fused single-pass DFA route when endpos == real::npos EXACTLY (its own "no region"
    // sentinel) -- resolving an unspecified endpos to the concrete text length here would silently
    // force every call onto the slower N-walks path, whether or not the caller asked for a region.
    const bool endpos_given = (endpos != PY_SSIZE_T_MAX);
    // The subject_ref is the CALLER's, so any buffer export outlives this function and the scan
    // it feeds -- the region offsets computed below index into exactly those bytes.
    if (acquire_subject(rs->is_bytes, string, subject) < 0) {
        return -1;
    }
    const subject_view& sv = subject->sv;
    const Py_ssize_t char_len = sv.char_is_byte ? sv.len : PyUnicode_GetLength(string);
    pos = std::clamp(pos, Py_ssize_t {0}, char_len);
    *pos_byte = char_to_byte(sv, pos);
    if (endpos_given) {
        endpos = std::clamp(endpos, Py_ssize_t {0}, char_len);
        *end_byte = region_to_bytes(sv, pos, endpos, char_len).second;
    } else {
        *end_byte = real::npos;
    }
    return 0;
}

PyObject* RegexSet_is_match(PyObject* self, PyObject* args, PyObject* kwargs) {
    RegexSetObject* rs = as_regex_set(self);
    subject_ref subject;
    std::size_t pos_byte = 0;
    std::size_t end_byte = 0;
    if (regex_set_parse_region(rs, args, kwargs, &subject, &pos_byte, &end_byte) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;
    try {
        const bool hit = rs->set->is_match(sv.view(), pos_byte, end_byte);
        if (hit) {
            Py_RETURN_TRUE;
        }
        Py_RETURN_FALSE;
    } catch (...) {
        return set_cpp_error();
    }
}

PyObject* RegexSet_matches(PyObject* self, PyObject* args, PyObject* kwargs) {
    RegexSetObject* rs = as_regex_set(self);
    subject_ref subject;
    std::size_t pos_byte = 0;
    std::size_t end_byte = 0;
    if (regex_set_parse_region(rs, args, kwargs, &subject, &pos_byte, &end_byte) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;
    std::vector<bool> hit;
    try {
        hit = rs->set->matches(sv.view(), pos_byte, end_byte);
    } catch (...) {
        return set_cpp_error();
    }
    PyObject* list = PyList_New(static_cast<Py_ssize_t>(hit.size()));
    if (list == nullptr) {
        return nullptr;
    }
    for (std::size_t i = 0; i < hit.size(); ++i) {
        PyObject* b = hit[i] ? Py_True : Py_False;
        Py_INCREF(b);  // PyList_SetItem steals the reference (limited-API safe; no _SET_ITEM macro)
        if (PyList_SetItem(list, static_cast<Py_ssize_t>(i), b) < 0) {
            Py_DECREF(list);
            return nullptr;
        }
    }
    return list;
}

PyObject* RegexSet_which(PyObject* self, PyObject* args, PyObject* kwargs) {
    RegexSetObject* rs = as_regex_set(self);
    subject_ref subject;
    std::size_t pos_byte = 0;
    std::size_t end_byte = 0;
    if (regex_set_parse_region(rs, args, kwargs, &subject, &pos_byte, &end_byte) < 0) {
        return nullptr;
    }
    const subject_view& sv = subject.sv;
    std::vector<std::size_t> ids;
    try {
        ids = rs->set->which(sv.view(), pos_byte, end_byte);
    } catch (...) {
        return set_cpp_error();
    }
    PyObject* list = PyList_New(static_cast<Py_ssize_t>(ids.size()));
    if (list == nullptr) {
        return nullptr;
    }
    for (std::size_t i = 0; i < ids.size(); ++i) {
        PyObject* n = PyLong_FromSize_t(ids[i]);
        if (n == nullptr) {
            Py_DECREF(list);
            return nullptr;
        }
        // PyList_SetItem always consumes the `n` reference, success or failure -- never decref
        // it separately (i stays within [0, size), so failure is not expected in practice).
        if (PyList_SetItem(list, static_cast<Py_ssize_t>(i), n) < 0) {
            Py_DECREF(list);
            return nullptr;
        }
    }
    return list;
}

PyMethodDef regex_set_methods[] = {
    {"is_match", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(RegexSet_is_match)),
     METH_VARARGS | METH_KEYWORDS,
     "is_match($self, string, pos=0, endpos=sys.maxsize)\n--\n\n"
     "True if any pattern matches (stops at the first hit).\n\n"
     "Args:\n"
     "    string (str or bytes): Text to search (the set's own str/bytes type).\n"
     "    pos (int): Where to start. Character offset for str, byte offset for bytes.\n"
     "    endpos (int): Where the string is treated as ending.\n\n"
     "Returns:\n"
     "    bool: True if at least one pattern matches.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) per pattern -- guaranteed linear; never backtracks\n"
     "    (ReDoS-safe)."},
    {"matches", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(RegexSet_matches)),
     METH_VARARGS | METH_KEYWORDS,
     "matches($self, string, pos=0, endpos=sys.maxsize)\n--\n\n"
     "Which patterns match at least once (construction-order list of bool).\n\n"
     "Args:\n"
     "    string (str or bytes): Text to search (the set's own str/bytes type).\n"
     "    pos (int): Where to start. Character offset for str, byte offset for bytes.\n"
     "    endpos (int): Where the string is treated as ending.\n\n"
     "Returns:\n"
     "    list: One bool per pattern, in construction order.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) per pattern -- guaranteed linear; never backtracks\n"
     "    (ReDoS-safe)."},
    {"which", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(RegexSet_which)),
     METH_VARARGS | METH_KEYWORDS,
     "which($self, string, pos=0, endpos=sys.maxsize)\n--\n\n"
     "Indices of matching patterns (ascending, construction order).\n\n"
     "Args:\n"
     "    string (str or bytes): Text to search (the set's own str/bytes type).\n"
     "    pos (int): Where to start. Character offset for str, byte offset for bytes.\n"
     "    endpos (int): Where the string is treated as ending.\n\n"
     "Returns:\n"
     "    list: Indices of the matching patterns, ascending.\n\n"
     "Complexity:\n"
     "    Matching is O(len(string)) per pattern -- guaranteed linear; never backtracks\n"
     "    (ReDoS-safe)."},
    {nullptr, nullptr, 0, nullptr},
};

PyType_Slot regex_set_slots[] = {
    {Py_tp_dealloc, reinterpret_cast<void*>(RegexSet_dealloc)},
    {Py_sq_length, reinterpret_cast<void*>(RegexSet_len)},
    {Py_tp_methods, static_cast<void*>(regex_set_methods)},
    {Py_tp_doc,
     const_cast<char*>("Native multi-pattern which-matched set (backs real.RegexSet).\n\n"
                       "Created by real._compile_set() -- not instantiable directly. Extension\n"
                       "beyond re.")},
    {0, nullptr},
};

PyType_Spec regex_set_spec = {
    "real._RegexSet",
    sizeof(RegexSetObject),
    0,
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_DISALLOW_INSTANTIATION,
    regex_set_slots,
};

// real._compile_set(patterns, flags=0) -> _RegexSet -- the factory real.RegexSet.__init__ calls.
// Every pattern must share the same str-vs-bytes-ness (mixed raises, like mixing them across
// separate real.compile calls would eventually surface anyway) -- checked once here rather than
// per-member, so the error names the whole set, not an arbitrary first divergent index.
PyObject* real_compile_set(PyObject*, PyObject* args, PyObject* kwargs) {
    PyObject* patterns_obj = nullptr;
    unsigned long py_flags = 0;
    static const char* const keywords[] = {"patterns", "flags", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|k", const_cast<char**>(keywords),
                                     &patterns_obj, &py_flags)) {
        return nullptr;
    }
    // Iterator protocol, not PySequence_Fast + its _GET_ITEM/_GET_SIZE macros: those macros reach
    // into the object's internals directly and are excluded from the limited API (Py_LIMITED_API
    // above) -- and the iterator protocol also preserves the original pure-Python RegexSet's
    // "any iterable of patterns" contract (a generator included), not just a sequence.
    PyObject* iterator = PyObject_GetIter(patterns_obj);
    if (iterator == nullptr) {
        return nullptr;
    }
    std::vector<std::string> owned;
    int is_bytes = -1;
    PyObject* p = nullptr;
    while ((p = PyIter_Next(iterator)) != nullptr) {
        const char* data = nullptr;
        Py_ssize_t len = 0;
        int this_is_bytes = 0;
        if (PyUnicode_Check(p)) {
            data = pattern_utf8(p, &len);
            if (data == nullptr) {
                Py_DECREF(p);
                Py_DECREF(iterator);
                return nullptr;
            }
            owned.emplace_back(data, static_cast<std::size_t>(len));
        } else if (PyBytes_Check(p)) {
            char* raw = nullptr;
            if (PyBytes_AsStringAndSize(p, &raw, &len) < 0) {
                Py_DECREF(p);
                Py_DECREF(iterator);
                return nullptr;
            }
            this_is_bytes = 1;
            owned.emplace_back(raw, static_cast<std::size_t>(len));
        } else {
            Py_DECREF(p);
            Py_DECREF(iterator);
            PyErr_SetString(PyExc_TypeError, "patterns must be str or bytes");
            return nullptr;
        }
        Py_DECREF(p);
        if (is_bytes == -1) {
            is_bytes = this_is_bytes;
        } else if (is_bytes != this_is_bytes) {
            Py_DECREF(iterator);
            PyErr_SetString(PyExc_TypeError, "cannot mix str and bytes patterns in a RegexSet");
            return nullptr;
        }
    }
    Py_DECREF(iterator);
    if (PyErr_Occurred() != 0) {
        return nullptr;  // the iterator itself raised mid-iteration
    }

    if ((py_flags & (PYFLAG_LOCALE | PYFLAG_DEBUG)) != 0) {
        set_error("re.L and re.DEBUG are not supported by real");
        return nullptr;
    }
    if ((py_flags & ~PYFLAG_KNOWN) != 0) {
        set_unknown_flag_error(py_flags, "real.compile_set");
        return nullptr;
    }
    real::flags compile_flags = real::flags::none;
    if (is_bytes == 1) {
        compile_flags = compile_flags | real::flags::bytes;
    }
    if ((py_flags & PYFLAG_IGNORECASE) != 0) {
        compile_flags = compile_flags | real::flags::icase;
    }
    if ((py_flags & PYFLAG_MULTILINE) != 0) {
        compile_flags = compile_flags | real::flags::multiline;
    }
    if ((py_flags & PYFLAG_DOTALL) != 0) {
        compile_flags = compile_flags | real::flags::dotall;
    }
    if ((py_flags & PYFLAG_VERBOSE) != 0) {
        compile_flags = compile_flags | real::flags::verbose;
    }
    if ((py_flags & PYFLAG_ASCII) != 0) {
        compile_flags = compile_flags | real::flags::ascii;
    }

    std::vector<std::string_view> views;
    views.reserve(owned.size());
    for (const std::string& s : owned) {
        views.emplace_back(s);
    }

    real::regex_set* set = nullptr;
    try {
        set = new real::regex_set(std::span<const std::string_view> {views}, compile_flags);
    } catch (const real::regex_error& ex) {
        // WHICH member, as a Python object, so `e.pattern` names the offending pattern instead of
        // being empty. The set's exception carries the index in its message and not the member's
        // text, so the text is recovered by re-compiling members one at a time -- bounded, and paid
        // only on the error path. A failure that reproduces on no single member (a fused-stage
        // fault rather than a parse one) leaves the pattern unset rather than blaming a member.
        PyObject* culprit = nullptr;
        for (const std::string& member : owned) {
            try {
                const real::regex probe {member, compile_flags};
                (void) probe;
            } catch (const real::regex_error&) {
                culprit = (is_bytes == 1)
                            ? PyBytes_FromStringAndSize(member.data(),
                                                        static_cast<Py_ssize_t>(member.size()))
                            : PyUnicode_DecodeUTF8(member.data(),
                                                   static_cast<Py_ssize_t>(member.size()), "replace");
                if (culprit == nullptr) {
                    PyErr_Clear();  // an error message must never mask the error it reports
                }
                break;
            } catch (const std::exception&) {
                break;
            }
        }
        set_regex_error(ex, culprit, /*fallback_available=*/false);  // RegexSet has no fallback policy
        Py_XDECREF(culprit);
        return nullptr;
    } catch (const std::bad_alloc&) {
        return PyErr_NoMemory();
    } catch (const std::exception& ex) {
        PyErr_SetString(PyExc_RuntimeError, ex.what());
        return nullptr;
    }

    auto* obj = PyObject_New(RegexSetObject, reinterpret_cast<PyTypeObject*>(regex_set_type));
    if (obj == nullptr) {
        delete set;
        return nullptr;
    }
    obj->set = set;
    obj->is_bytes = (is_bytes == 1) ? 1 : 0;
    return reinterpret_cast<PyObject*>(obj);
}

// ---------------------------------------------------------------------------
// compile()
// ---------------------------------------------------------------------------

// The real::limits a `limits` argument asks for: None, or a tuple of six non-negative ints (program_size,
// repeat_count, group_count, nesting_depth, lookaround_length, dfa_memory), 0 standing for the build's value.
// Returns false with an exception set on anything else.
bool limits_from(PyObject* given, std::optional<real::limits>* out)
{
    if (given == nullptr || given == Py_None) {
        return true;
    }
    if (PyTuple_Check(given) == 0 || PyTuple_Size(given) != 6) {
        PyErr_SetString(PyExc_TypeError, "limits must be None or a tuple of six ints");
        return false;
    }
    unsigned long long values[6] {};
    for (Py_ssize_t i = 0; i < 6; ++i) {
        values[i] = PyLong_AsUnsignedLongLong(PyTuple_GetItem(given, i));
        if (values[i] == static_cast<unsigned long long>(-1) && PyErr_Occurred() != nullptr) {
            return false;
        }
    }
    real::limits bound {};
    // Past what the field holds, the most it holds: past every ceiling, so refused, and the DFA's memory, which has
    // none, as much as an address reaches. Cut to the field's width instead, a 32-bit build read 1 << 40 as 0, the
    // build's own value.
    const auto narrow = [](unsigned long long value, std::int32_t fallback) {
        return value == 0 ? fallback : value > 0x7FFFFFFFU ? std::int32_t {0x7FFFFFFF} : static_cast<std::int32_t>(value);
    };
    const auto size = [](unsigned long long value, std::size_t fallback) {
        return value == 0 ? fallback
                          : value > std::numeric_limits<std::size_t>::max() ? std::numeric_limits<std::size_t>::max()
                                                                           : static_cast<std::size_t>(value);
    };
    bound.program_size      = size(values[0], bound.program_size);
    bound.repeat_count      = narrow(values[1], bound.repeat_count);
    bound.group_count       = narrow(values[2], bound.group_count);
    bound.nesting_depth     = narrow(values[3], bound.nesting_depth);
    bound.lookaround_length = narrow(values[4], bound.lookaround_length);
    bound.dfa_memory        = size(values[5], bound.dfa_memory);
    *out = bound;
    return true;
}

PyObject* real_compile(PyObject*, PyObject* args, PyObject* kwargs) {
    PyObject* pattern = nullptr;
    unsigned long py_flags = 0;
    PyObject* limits_obj = nullptr;
    static const char* const keywords[] = {"pattern", "flags", "limits", nullptr};
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "O|kO", const_cast<char**>(keywords),
                                     &pattern, &py_flags, &limits_obj)) {
        return nullptr;
    }
    std::optional<real::limits> bound;
    if (!limits_from(limits_obj, &bound)) {
        return nullptr;
    }

    const char* data = nullptr;
    Py_ssize_t len = 0;
    int is_bytes = 0;
    if (PyUnicode_Check(pattern)) {
        data = pattern_utf8(pattern, &len);
        if (data == nullptr) {
            return nullptr;
        }
    } else if (PyBytes_Check(pattern)) {
        char* raw = nullptr;
        if (PyBytes_AsStringAndSize(pattern, &raw, &len) < 0) {
            return nullptr;
        }
        data = raw;
        is_bytes = 1;
    } else {
        PyErr_SetString(PyExc_TypeError, "pattern must be a str or bytes");
        return nullptr;
    }

    if ((py_flags & (PYFLAG_LOCALE | PYFLAG_DEBUG)) != 0) {
        set_error("re.L and re.DEBUG are not supported by real");
        return nullptr;
    }
    if ((py_flags & ~PYFLAG_KNOWN) != 0) {
        set_unknown_flag_error(py_flags, "real.compile");
        return nullptr;
    }
    real::flags compile_flags = real::flags::none;
    if (is_bytes != 0) {
        compile_flags = compile_flags | real::flags::bytes;  // raw-byte semantics, like re on bytes
    }
    if ((py_flags & PYFLAG_IGNORECASE) != 0) {
        compile_flags = compile_flags | real::flags::icase;
    }
    if ((py_flags & PYFLAG_MULTILINE) != 0) {
        compile_flags = compile_flags | real::flags::multiline;
    }
    if ((py_flags & PYFLAG_DOTALL) != 0) {
        compile_flags = compile_flags | real::flags::dotall;
    }
    if ((py_flags & PYFLAG_VERBOSE) != 0) {
        compile_flags = compile_flags | real::flags::verbose;
    }
    if ((py_flags & PYFLAG_ASCII) != 0) {
        compile_flags = compile_flags | real::flags::ascii;  // re.A: keep \d \w \s and icase ASCII
    }
    // PYFLAG_UNICODE (re.U) stays a no-op: Unicode is already the str-mode default. PYFLAG_IGNORED_BIT_1
    // is a no-op too, and for a different reason: it is not a flag on any supported interpreter, so
    // there is nothing for it to mean. `Pattern.flags` still echoes it, because that attribute
    // reports the ARGUMENT and re echoes it as well (33 for flags=1, since re adds UNICODE and this
    // binding deliberately does not).

    real::regex* rx = nullptr;
    try {
        rx = bound ? new real::regex(std::string_view(data, static_cast<std::size_t>(len)), compile_flags, *bound)
                   : new real::regex(std::string_view(data, static_cast<std::size_t>(len)), compile_flags);
    } catch (const real::regex_error& ex) {
        set_regex_error(ex, pattern, /*fallback_available=*/true, py_flags);
        return nullptr;
    } catch (const std::bad_alloc&) {
        return PyErr_NoMemory();
    } catch (const std::exception& ex) {
        PyErr_SetString(PyExc_RuntimeError, ex.what());
        return nullptr;
    }

    auto* obj = PyObject_GC_New(PatternObject, reinterpret_cast<PyTypeObject*>(pattern_type));
    if (obj == nullptr) {
        delete rx;
        return nullptr;
    }
    obj->pattern_obj = Py_NewRef(pattern);
    obj->rx = rx;
    obj->py_flags = py_flags;
    obj->is_bytes = is_bytes;
    obj->repl_key = nullptr;
    obj->repl_segments = nullptr;
    obj->group_names = nullptr;
    obj->group_index = nullptr;
    obj->cyclic = may_cycle(pattern);
    PyObject_GC_Track(obj);
    return reinterpret_cast<PyObject*>(obj);
}

// ---------------------------------------------------------------------------
// Module
// ---------------------------------------------------------------------------

PyMethodDef module_methods[] = {
    {"compile", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(real_compile)),
     METH_VARARGS | METH_KEYWORDS,
     "compile(pattern, flags=0)\n--\n\n"
     "Compile a regular expression pattern into a real.Pattern object.\n\n"
     "Args:\n"
     "    pattern (str or bytes): The regular expression pattern.\n"
     "    flags (int, optional): Bitwise OR of re-compatible flags. Defaults to 0.\n\n"
     "Returns:\n"
     "    Pattern: Compiled pattern object.\n\n"
     "Raises:\n"
     "    error: If the pattern is invalid or unsupported."},
    {"_compile_set", reinterpret_cast<PyCFunction>(reinterpret_cast<void*>(real_compile_set)),
     METH_VARARGS | METH_KEYWORDS,
     "_compile_set(patterns, flags=0)\n--\n\n"
     "Compile patterns into an internal native set object (RegexSet's own factory --\n"
     "not public API; use real.RegexSet)."},
    {nullptr, nullptr, 0, nullptr},
};

PyModuleDef module_def = {
    PyModuleDef_HEAD_INIT, "_real",
    "REAL regex engine C++ core (linear-time Thompson NFA simulation).", -1,
    module_methods,        nullptr, nullptr,                         nullptr, nullptr,
};

}  // namespace

PyMODINIT_FUNC PyInit__real() {  // PyMODINIT_FUNC already says extern "C"
    PyObject* module = PyModule_Create(&module_def);
    if (module == nullptr) {
        return nullptr;
    }
    // Safe without the GIL: what the module's objects fill after construction is filled under REAL_LOCKED_BEGIN or
    // a cursor_lock, and the engine's own caches are synchronized. Called here, not through SciForge's
    // SCIFORGE_BINDING_NO_GIL, which the sdist's floor (sciforge-build 2026.10.3) lacks.
#ifdef Py_GIL_DISABLED
    if (PyUnstable_Module_SetGIL(module, Py_MOD_GIL_NOT_USED) < 0) {
        Py_DECREF(module);
        return nullptr;
    }
#endif
    // Subclass re.error so `except re.error:` catches REAL's errors too (re-compatibility).
    // PyErr_NewException does not steal the base reference. If re is unavailable, fall back
    // to a standalone exception (base = Exception).
    PyObject* re_mod = PyImport_ImportModule("re");
    PyObject* re_err = re_mod != nullptr ? PyObject_GetAttrString(re_mod, "error") : nullptr;
    if (re_err == nullptr) {
        PyErr_Clear();
    }
    error_type = PyErr_NewExceptionWithDoc(
        "real.error",
        "Exception raised when a pattern is invalid or unsupported.\n\n"
        "Subclasses re.error when re is available, so `except re.error:` also\n"
        "catches REAL's errors.",
        re_err, nullptr);
    Py_XDECREF(re_err);
    Py_XDECREF(re_mod);
    if (error_type != nullptr && PyObject_SetAttrString(error_type, "kind", Py_None) < 0) { // set per error raised
        return nullptr;
    }
    pattern_type = PyType_FromSpec(&pattern_spec);
    match_type = PyType_FromSpec(&match_spec);
    cyclic_match_type = (match_type != nullptr) ? PyType_FromSpecWithBases(&cyclic_match_spec, match_type) : nullptr;
    match_iterator_type = PyType_FromSpec(&match_iterator_spec);  // internal: created, not exposed
    regex_set_type = PyType_FromSpec(&regex_set_spec);            // internal: created, not exposed
    if (error_type == nullptr || pattern_type == nullptr || match_type == nullptr || cyclic_match_type == nullptr ||
        match_iterator_type == nullptr || regex_set_type == nullptr ||
        PyModule_AddObject(module, "error", Py_NewRef(error_type)) < 0 ||
        PyModule_AddObject(module, "Pattern", Py_NewRef(pattern_type)) < 0 ||
        PyModule_AddObject(module, "Match", Py_NewRef(match_type)) < 0 ||
        PyModule_AddStringConstant(module, "version", REAL_VERSION_STRING) < 0) {  // the headers it was built from
        Py_DECREF(module);
        return nullptr;
    }
    return module;
}
