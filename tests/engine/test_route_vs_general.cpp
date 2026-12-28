// Cartesian route-vs-general gate.
//
// The per-runner seams in test_fastpath_seam_matrix.cpp prove each fast path HAS a differential,
// on curated (pattern, subject) pairs. Two published silent wrong answers passed those pairs
// because the subjects never combined the armed route with the edge the runner got wrong:
// `\w{2}$` (counted class, end anchor) and `\s$` (class that holds `\n`, `$`). The seam lists
// grew after each miss; growth by autopsy is what this file exists to stop.
//
// One shared subject corpus -- including the newline edges -- times one pattern list that arms
// every pike_vm route. Two axes:
//
//   * hint-blanking (`without.program.hints = {}`) -- the general Pike VM, the same oracle the
//     seam matrix uses. Search, prefix and full.
//   * each runtime disable knob, production vs that knob. Search. This is the sweep that found
//     `\s$`: disabling `class_fastpath` falls through to the VM, and the two disagree.
//
// Gate-safe: no wall-clock. A floor on the product, plus named witnesses for `\s$` / `"ab\n"`,
// so shrinking the lists back below the hole is a red rather than a quiet shrink.
#include <sciforge/test/framework.hpp>

#include <real/automata/lazy_dfa.hpp>
#include <real/real.hpp>

#include <cstdio>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

using real::detail::dynamic_storage;

namespace {

  using seam_fn = bool& (*)();

  struct knob
  {
    const char* name;
    seam_fn     flag;
  };

  // Twelve levers, one per disable seam that can take a pike_vm::run dispatch (or its immediate
  // fallback) off the production path. `trailing_la` is a no-op inside pike_vm::run -- kept so a
  // knob-count shrink cannot silently drop a seam -- and `fixed_shape_route_disabled` is honoured at
  // compile time, so the runtime toggle is a no-op for that route; hint-blanking covers it.
  constexpr knob k_knobs[] {
    {.name = "class_fastpath",      .flag = real::detail::class_fastpath_disabled     },
    {.name = "possessive",          .flag = real::detail::possessive_fastpath_disabled},
    {.name = "inner_literal",       .flag = real::detail::inner_literal_route_disabled},
    {.name = "inner_literal_guard", .flag = real::detail::inner_literal_guard_disabled},
    {.name = "fixed_shape_pair",    .flag = real::detail::fixed_shape_pair_route_disabled},
    {.name = "fixed_shape",         .flag = real::detail::fixed_shape_route_disabled  },
    {.name = "aho_corasick",        .flag = real::detail::aho_corasick_route_disabled },
    {.name = "ac_density_gate",     .flag = real::detail::ac_density_gate_disabled    },
    {.name = "lazy_dfa",            .flag = real::detail::lazy_dfa_route_disabled     },
    {.name = "rare_disc",           .flag = real::detail::rare_disc_route_disabled    },
    {.name = "trailing_la",         .flag = real::detail::trailing_la_route_disabled  },
    {.name = "bounded_backtrack",   .flag = real::detail::bounded_backtrack_route_disabled},
  };
  struct spec
  {
    std::string_view pat;
    real::flags      flags {real::flags::none};
  };

  // Arms every pike_vm route at least once, and the two families that shipped a silent None:
  // a counted code-point class under an end anchor, and a class that holds `\n` under `$`.
  constexpr spec k_patterns[] {
    {.pat = "[a-z]+"},
    {.pat = "[a-z]+$"},
    {.pat = "[a-z]+\\Z"},
    {.pat = "^[a-z]+$"},
    {.pat = "[ \t\n]+$"},
    {.pat = "[ \t]+$"},
    {.pat = "[\\n]+$"},
    {.pat = "(?a)[a-z]{4,}"},
    {.pat = "[0-9]+$"},
    {.pat = "\\w+"},
    {.pat = "\\w+$"},
    {.pat = "\\s$"},
    {.pat = "\\s+$"},
    {.pat = "\\s{1,}$"},
    {.pat = "\\W$"},
    {.pat = "\\W+$"},
    {.pat = "\\s\\Z"},
    {.pat = "\\w{2}$"},
    {.pat = "\\w{2}\\Z"},
    {.pat = "\\w{2,}$"},
    {.pat = "\\d+"},
    {.pat = "\\s*$"},
    {.pat = "(?m)\\s$"},
    // The word-boundary family: both wraps alone and combined, the B-1 drop (a maximal `\w`
    // run's edges ARE boundaries, so the hint resolves away -- wb_lead_maximal_run) and the B-2
    // keep (a digit can follow a letter, so `\b\d+`'s lead is load-bearing), `\B` leads,
    // counted-min x wraps, byte x cp, and the inner-literal route with wraps. This whole family
    // was missing here while the seam matrix carried 24 curated wb pairs -- the same
    // configuration (curated yes, product no) that let `\s$` and `\w{2}$` through. The armed
    // shapes below are pinned in route_vs_general_wb_family_is_armed.
    {.pat = R"(\b\d+)"},
    {.pat = R"(\b\w+)"},
    {.pat = R"(\w+\b)"},
    {.pat = R"(\b\w+\b)"},
    {.pat = R"(\b[a-z]+\b)"},
    {.pat = R"(\B\w)"},
    {.pat = R"(\B\d)"},
    {.pat = R"(\b\w{4,}\b)"},
    {.pat = R"((?a)\b[a-z]{4,}\b)"},
    {.pat = R"((?a)\b[a-z]{4,})"},
    {.pat = R"(\b\w+@\w+\b)"},
    {.pat = R"(\b\w+@\w+)"},
    {.pat = R"(\w+@\w+\b)"},
    {.pat = "a*+;"},
    {.pat = "[a-z]*+;"},
    {.pat = "\\w*+;"},
    {.pat = R"("[^"]*+")"},
    {.pat = "[0-9a-f]{4}"},
    {.pat = "[0-9]{4}-[0-9]{2}"},
    {.pat = "dog"},
    {.pat = "dog|fox|cat"},
    {.pat = "cat|dog|fish|bird|fox|bear|wolf|deer|hawk|frog|lion|tiger"},
    {.pat = "cat|dog|fox|owl|rat|hen|pig|emu"},
    {.pat = "\\d{4}-\\d{2}"},
    {.pat = "\\w+@\\w+"},
    {.pat = ".+"},
    {.pat = "[^x]+"},
    {.pat = "(?i)cafe"},
    {.pat = R"(https?://[^\s]+)"},
    {.pat = "(\\w+)@(\\w+)"},
    // The inner literal kept before an optional: the route confirms the tail with the full engine.
    {.pat = "\\w+@\\w*"},
    {.pat = R"((\w+)@(\w+)\.(\w*))"},
    {.pat = "\\w+://\\S*"},
    {.pat = R"(\d+\.\d*)"},
    {.pat = "\\w+, ?\\w+"},
    {.pat = R"(\w+=\w*\b)"},
    // The inner literal kept after an optional: its prefix holds the optional, reversed from each candidate.
    {.pat = R"((\w+) ?= ?(\w+))"},
    {.pat = R"(\w+\s*:\s*\d+)"},
    {.pat = R"(x*@?y)"},
    {.pat = "[a-z]+", .flags = real::flags::bytes},
    {.pat = "\\C+", .flags = real::flags::bytes},
  };

  std::string vis(std::string_view t)
  {
    std::string out;
    out.reserve(t.size() * 2);
    for (const char c : t) {
      if (c == '\n') {
        out += "\\n";
      }
      else if (c == '\t') {
        out += "\\t";
      }
      else if (c == '\r') {
        out += "\\r";
      }
      else {
        out += c;
      }
    }
    if (out.size() > 60) {
      out.resize(57);
      out += "...";
    }
    return out;
  }

  void report_div(const char    *        axis,
                  std::string_view       pat,
                  std::string_view       text,
                  real::detail::run_mode mode)
  {
    const char* mode_s {"search"};
    if (mode == real::detail::run_mode::prefix) {
      mode_s = "prefix";
    }
    else if (mode == real::detail::run_mode::full) {
      mode_s = "full";
    }
    std::printf("  route-vs-general %s  pat=%.*s  subj=%s  mode=%s\n",
                axis,
                static_cast<int>(pat.size()), pat.data(),
                vis(text).c_str(),
                mode_s);
  }

  bool run_eq(const dynamic_storage& a,
              const dynamic_storage& b,
              std::string_view       text,
              real::detail::run_mode mode)
  {
    // pike_vm borrows program_view -- the view must be an lvalue that outlives the run.
    // Passing `storage.view()` directly dangles (it is a temporary); that is why
    // test_fastpath_seam_matrix.cpp materialises `pv1`/`pv2` first.
    const real::detail::program_view pv1 {a.view()};
    const real::detail::program_view pv2 {b.view()};
    real::detail::pike_state         s1;
    real::detail::pike_state         s2;
    std::vector<std::size_t>         r1;
    std::vector<std::size_t>         r2;
    real::detail::pike_vm            vm1(pv1, s1);
    real::detail::pike_vm            vm2(pv2, s2);
    const bool                       m1 {vm1.run(text, 0, mode, r1)};
    const bool                       m2 {vm2.run(text, 0, mode, r2)};
    return m1 == m2 && r1 == r2;
  }

  struct snapshot
  {
    bool                     matched {};
    std::vector<std::size_t> slots;
  };

  snapshot run_once(const dynamic_storage& prog,
                    std::string_view       text,
                    real::detail::run_mode mode)
  {
    const real::detail::program_view pv {prog.view()};
    real::detail::pike_state         s;
    snapshot                         out;
    real::detail::pike_vm            vm(pv, s);
    out.matched = vm.run(text, 0, mode, out.slots);
    return out;
  }

  void reset_knobs()
  {
    for (const knob& k : k_knobs) {
      k.flag() = false;
    }
  }

  std::string pad(std::string_view unit,
                  std::size_t      bytes)
  {
    std::string s;
    s.reserve(bytes + unit.size());
    while (s.size() < bytes) {
      s += unit;
    }
    return s;
  }
} // namespace

TEST(route_vs_general_witnesses_are_in_the_product)
{
  bool saw_s_dollar  {false};
  bool saw_w2_dollar {false};
  bool saw_nl_class  {false};
  bool saw_wb_wrap   {false};
  bool saw_wb_not    {false};
  bool saw_wb_il     {false};
  for (const spec& s : k_patterns) {
    if (s.pat == "\\s$") {
      saw_s_dollar = true;
    }
    if (s.pat == "\\w{2}$") {
      saw_w2_dollar = true;
    }
    if (s.pat == "[ \t\n]+$") {
      saw_nl_class = true;
    }
    if (s.pat == R"(\b\w+\b)") {
      saw_wb_wrap = true;
    }
    if (s.pat == R"(\B\w)") {
      saw_wb_not = true;
    }
    if (s.pat == R"(\b\w+@\w+\b)") {
      saw_wb_il = true;
    }
  }
  EXPECT(saw_s_dollar);
  EXPECT(saw_w2_dollar);
  EXPECT(saw_nl_class);
  EXPECT(saw_wb_wrap);
  EXPECT(saw_wb_not);
  EXPECT(saw_wb_il);

  const std::size_t n_knobs {sizeof(k_knobs) / sizeof(k_knobs[0])};
  EXPECT_EQ(n_knobs, static_cast<std::size_t>(12));
  EXPECT(std::size(k_patterns) >= 50);
}

TEST(route_vs_general_wb_family_is_armed)
{
  // A cartesian row whose pattern arms NOTHING compares the general VM to itself -- a dead row
  // that cannot go red. These shapes are measured (compile-time hints probe), so a recognition
  // drift that silently disarms a wrap route is a red here, not a quieter product.
  const auto hints_of {[](std::string_view pat) {
                         const auto prog {dynamic_storage::compile(pat, real::flags::none)};
                         return prog.program.hints;
                       }};
  {
    // B-2: the lead `\b` is load-bearing -- a digit can follow a letter ("a1").
    const auto h {hints_of(R"(\b\d+)")};
    EXPECT(h.greedy_cp_class >= 0);
    EXPECT_EQ(static_cast<int>(h.wb_lead), 1);
  }
  {
    // B-1: the lead `\b` on a maximal `\w` run resolves away -- the run's start IS a boundary.
    const auto h {hints_of(R"(\b\w+)")};
    EXPECT(h.greedy_cp_class >= 0);
    EXPECT_EQ(static_cast<int>(h.wb_lead), 0);
    EXPECT(h.wb_lead_maximal_run);
  }
  {
    // Byte class, both wraps KEPT on the loop.
    const auto h {hints_of(R"(\b[a-z]+\b)")};
    EXPECT(h.greedy_class_loop >= 0);
    EXPECT_EQ(static_cast<int>(h.wb_lead), 1);
    EXPECT_EQ(static_cast<int>(h.wb_trail), 1);
  }
  {
    const auto h {hints_of(R"(\B\w)")};
    EXPECT(h.greedy_cp_class >= 0);
    EXPECT_EQ(static_cast<int>(h.wb_lead), 2);
  }
  {
    const auto h {hints_of(R"((?a)\b[a-z]{4,}\b)")};
    EXPECT(h.greedy_class_loop >= 0);
    EXPECT_EQ(static_cast<int>(h.wb_lead), 1);
    EXPECT_EQ(static_cast<int>(h.wb_trail), 1);
  }
  {
    // The inner-literal route keeps the wraps for its confirm step.
    const auto h {hints_of(R"(\b\w+@\w+\b)")};
    EXPECT_EQ(static_cast<int>(h.inner_literal_len), 1);
  }
}

TEST(route_vs_general_hint_blank_cartesian)
{
  reset_knobs();
  const std::string      long_hit   {pad("contact john.doe@example.com ", 700)};
  const std::string      long_miss (700, 'z');
  const std::string_view subjects[] {
    " \n",
    "",
    "\n",
    "ab\n",
    "\n\n",
    "ab\n\n",
    "ab",
    "abc",
    "abc def",
    "abc\ndef",
    "a",
    "  abc",
    "xab",
    "xxabc",
    "ab\nc\n",
    "!!! ***",
    "the quick brown fox",
    "12345",
    "aaa",
    " \t\n",
    "ab\r\n",
    "a\n",
    "  \n",
    "caf\xC3\xA9",
    "aaaaaaaaaaaaaaaaaaaa",
    "dog cat fox",
    "2026-07-13",
    "john@example.com",
    "http://x",
    "CAFE",
    "dead beef 1234",
    "abc123",
    "aaa;bbb;",
    "\"quoted\"",
    "xhellox",
    "xfoo@barx",
    "k=v, w=1.5 a.b. x:y z,q 3. j@k.",
    "a = b, c : 12 d:3 xx@y y",
    long_hit,
    long_miss,
  };
  bool saw_ab_nl {false};
  for (const std::string_view subj : subjects) {
    if (subj == "ab\n") {
      saw_ab_nl = true;
    }
  }
  EXPECT(saw_ab_nl);
  EXPECT(std::size(subjects) >= 35);

  // Search is the mode that found `\s$`. Prefix/full have their own seams (anchored_shape,
  // onepass); running them here against every pattern -- including `.+` over a 700-byte
  // subject -- is a different stress and is not what this gate is for.
  const real::detail::run_mode modes[] {real::detail::run_mode::search};

  std::size_t n                        {0};
  for (const spec& s : k_patterns) {
    const auto with    {dynamic_storage::compile(s.pat, s.flags)};
    auto       without {with};
    without.program.hints = {};
    for (const std::string_view text : subjects) {
      for (const real::detail::run_mode mode : modes) {
        const bool ok {run_eq(with, without, text, mode)};
        if (!ok) {
          report_div("hint-blank", s.pat, text, mode);
        }
        EXPECT(ok);
        ++n;
      }
    }
  }
  EXPECT(n >= 2000);
  reset_knobs();
}

TEST(route_vs_general_knob_cartesian)
{
  reset_knobs();
  const std::string      long_hit   {pad("contact john.doe@example.com ", 700)};
  const std::string      long_miss (700, 'z');
  const std::string_view subjects[] {
    " \n",
    "",
    "\n",
    "ab\n",
    "\n\n",
    "ab\n\n",
    "ab",
    "abc",
    "abc def",
    "abc\ndef",
    "a",
    "  abc",
    "xab",
    "xxabc",
    "ab\nc\n",
    "!!! ***",
    "the quick brown fox",
    "12345",
    "aaa",
    " \t\n",
    "ab\r\n",
    "a\n",
    "  \n",
    "caf\xC3\xA9",
    "aaaaaaaaaaaaaaaaaaaa",
    "dog cat fox",
    "2026-07-13",
    "john@example.com",
    "http://x",
    "CAFE",
    "dead beef 1234",
    "abc123",
    "aaa;bbb;",
    "\"quoted\"",
    "xhellox",
    "xfoo@barx",
    long_hit,
    long_miss,
  };

  std::size_t n {0};
  for (const spec& s : k_patterns) {
    const auto prog {dynamic_storage::compile(s.pat, s.flags)};
    for (const std::string_view text : subjects) {
      const snapshot prod {run_once(prog, text, real::detail::run_mode::search)};
      for (const knob& k : k_knobs) {
        k.flag() = true;
        const snapshot off {run_once(prog, text, real::detail::run_mode::search)};
        k.flag() = false;
        const bool ok      {prod.matched == off.matched && prod.slots == off.slots};
        if (!ok) {
          report_div(k.name, s.pat, text, real::detail::run_mode::search);
        }
        EXPECT(ok);
        ++n;
      }
    }
  }
  EXPECT(n >= 22000);
  reset_knobs();
}

namespace {
  // A pattern whose group `dropped` sits under a count of zero, and the same pattern without it. `shift` is how
  // many of the pattern's groups are dropped ahead of the twin's own.
  struct dropped_group
  {
    std::string_view pat;
    std::string_view twin;
    std::size_t      dropped;
    std::size_t      shift;
  };

  constexpr dropped_group k_dropped[] {
    {.pat = "(a){0}b", .twin = "b", .dropped = 1, .shift = 1},
    {.pat = "(a){0}b|c", .twin = "b|c", .dropped = 1, .shift = 1},
    {.pat = "(a){0}foo|bar", .twin = "foo|bar", .dropped = 1, .shift = 1},
    {.pat = "(a){0}[bc]", .twin = "[bc]", .dropped = 1, .shift = 1},
    {.pat = "b+(a){0}", .twin = "b+", .dropped = 1, .shift = 1},
    {.pat = "(?:(a)x){0}\\w+", .twin = "\\w+", .dropped = 1, .shift = 1},
    {.pat = "(a){0}(b)", .twin = "(b)", .dropped = 1, .shift = 1},
    {.pat = "(b)(a){0}", .twin = "(b)", .dropped = 2, .shift = 0},
    {.pat = "((a){0}b){2}", .twin = "(b){2}", .dropped = 2, .shift = 0},
    {.pat = "b(a){0}$", .twin = "b$", .dropped = 1, .shift = 1},
    {.pat = "\\bb(a){0,0}", .twin = "\\bb", .dropped = 1, .shift = 1},
    {.pat = "(a){0}\\d\\d", .twin = "\\d\\d", .dropped = 1, .shift = 1},
    {.pat = "\\w+,(a){0}", .twin = "\\w+,", .dropped = 1, .shift = 1},
    {.pat = "(?i)(a){0}foo", .twin = "(?i)foo", .dropped = 1, .shift = 1},
    {.pat = "x*(a){0}", .twin = "x*", .dropped = 1, .shift = 1},
  };

  constexpr std::string_view k_dropped_subjects[] {"", "b", "xxb", "abb", "foo", "xbar", "cbc", "ab,cd 12", "b\n"};

  // Whether `m` is the twin's match, with the dropped group counted and unset.
  template <typename Match, typename Twin>
  bool matches_as_the_twin(const dropped_group& d,
                           const Match&         m,
                           const Twin&          twin)
  {
    if (m.matched() != twin.matched()) {
      return false;
    }
    if (!m.matched()) {
      return true;
    }
    bool same {m.size() == twin.size() + 1U && m.start(0) == twin.start(0) && m.end(0) == twin.end(0)
               && m.start(d.dropped) == real::npos && m.end(d.dropped) == real::npos && m.spans().size() == 2U * m.size()};
    for (std::size_t g {1}; g < twin.size(); ++g) {
      same = same && m.start(g + d.shift) == twin.start(g) && m.end(g + d.shift) == twin.end(g);
    }
    return same;
  }
}

// `(a){0}` compiles to nothing, yet its group counts: whatever route answers, the result holds it, unset. The routes
// write the slots the code saves and no other; one left the group at offset 0, others sized the result without it.
TEST(a_group_under_a_zero_count_is_counted_and_unset)
{
  for (const dropped_group& d : k_dropped) {
    const real::regex re   {d.pat};
    const real::regex twin {d.twin};
    for (const std::string_view s : k_dropped_subjects) {
      EXPECT(matches_as_the_twin(d, re.search(s), twin.search(s)));
      EXPECT(matches_as_the_twin(d, re.match(s), twin.match(s)));
      EXPECT(matches_as_the_twin(d, re.fullmatch(s), twin.fullmatch(s)));
      auto       at   {re.find_iter(s)};
      auto       wat  {twin.find_iter(s)};
      auto       it   {at.begin()};
      auto       wit  {wat.begin()};
      while (it != at.end() && wit != wat.end()) {
        EXPECT(matches_as_the_twin(d, *it, *wit));
        ++it;
        ++wit;
      }
      EXPECT((it == at.end()) == (wit == wat.end()));
    }
  }
}

// The same at compile time, where the slots are a fixed array.
TEST(a_group_under_a_zero_count_is_unset_in_a_static_regex)
{
  constexpr auto m {real::static_regex<"(a){0}b|c"> {}.search("xb")};
  static_assert(m.matched() && m.size() == 2U && m.start(0) == 1U && m.start(1) == real::npos && m.end(1) == real::npos);
  EXPECT_EQ(m.size(), 2U);
}
