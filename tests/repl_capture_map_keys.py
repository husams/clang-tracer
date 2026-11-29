"""Automatic capture of maps whose key is not a scalar (issue #173).

A std::map or std::unordered_map used to make the whole argument UNSUPPORTED unless its key was an
integer, a bool, an enumeration or a std::string, and the reason ("unsupported non-scalar map key")
blamed the key even when it was a plain record or a double. A value snapshot admits any key that can
itself be captured: an entry reads as `key` and `value`, a container key reads as a sequence, and a
disengaged std::optional key reads as null.

The program passes records by const reference to functions of a shared library, in a loop. Each
case is one function (one probe per route); the checks run in the REPL through the C++ event API,
on both capture routes:

  direct    %probe inject "mk::f_<case>" --callback ... --include mk.hpp
  prepared  %probe prepare "mk::f_<case>(...)" --include mk.hpp --output DIR
            %probe inject ... --prepared DIR --prepared-mode require

  all        one record with a map for each kind of key that both routes capture (a record, a
             double, a float, an optional, a vector, a vector of vectors, an array, a wide string,
             an unordered_map with optional keys, a record key with a container value) and the
             scalar keys as controls, beside a second record (a mapping that `%cpp import` makes)
             with a map keyed by a record. Every entry is compared exactly through the generic
             reader and through the typed conversions. The program overwrites everything after the
             call, so a value read later is the event's own copy.
  composite  pair, tuple and variant keys. Captured on the prepared route; the direct route does
             not describe those types yet (issue #178), so there the members must either hold the
             exact values or be listed as left out, which passes before and after that is fixed.
  limit      a container key over the element limit: LIMIT_EXCEEDED, never a snapshot with a cut key.

The fixture is built by the compiler given with --compiler. With a GCC it is the toolchain the
issue was reported on; the test is skipped (exit 77) when --require-gcc is given and it is not one.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

SKIP = 77

HEADER = r"""#pragma once
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <variant>
#include <vector>

namespace mk {
struct Key {
  int a = 0;
  int b = 0;
  bool operator<(const Key &o) const { return a != o.a ? a < o.a : b < o.b; }
  bool operator==(const Key &o) const { return a == o.a && b == o.b; }
};
enum class Color { red, green, blue };

struct All {
  int tag = 42;
  std::map<Key, int> by_record{{{1, 2}, 10}, {{1, 3}, 11}, {{2, 0}, 12}};
  std::map<double, int> by_double{{1.5, 1}, {-0.25, 2}, {0.0, 3}};
  std::map<float, int> by_float{{2.5f, 4}, {-1.0f, 5}};
  std::map<std::optional<int>, int> by_optional{{std::nullopt, 6}, {3, 7}};
  std::map<std::vector<int>, int> by_vector{{{}, 8}, {{1}, 9}, {{1, 2, 3}, 10}};
  std::map<std::vector<std::vector<int>>, int> by_nested{
      {{}, 11}, {{{1, 2}, {}}, 12}, {{{3}}, 13}};
  std::map<std::array<int, 2>, int> by_array{{{1, 2}, 14}, {{3, 4}, 15}};
  std::map<std::u16string, int> by_text{{u"one", 16}, {u"t\U0001F600o", 17}};
  std::unordered_map<std::optional<int>, std::string> hashed{
      {std::nullopt, "none"}, {1, "one"}, {2, "two"}};
  std::map<Key, std::vector<std::string>> record_to_list{{{1, 1}, {"a", "b"}}, {{2, 2}, {}}};
  std::map<std::string, int> by_name{{"x", 18}, {"y", 19}};
  std::map<Color, int> by_color{{Color::red, 20}, {Color::blue, 21}};
  std::map<int, int> by_number{{-1, 22}, {5, 23}};
};
// Replaces every map of the record, so that a snapshot taken later would not match.
void overwrite(All &value);

struct Plain {
  int tag = 5;
  std::map<Key, int> by_record{{{7, 8}, 100}, {{9, 10}, 200}};
};

struct Composite {
  int tag = 7;
  std::map<std::pair<int, int>, int> by_pair{{{1, 2}, 10}, {{3, 4}, 20}};
  std::map<std::tuple<int, std::string>, int> by_tuple{
      {std::make_tuple(1, std::string("a")), 1}, {std::make_tuple(2, std::string("b")), 2}};
  std::map<std::variant<int, std::string>, int> by_variant{
      {std::variant<int, std::string>(3), 1},
      {std::variant<int, std::string>(std::string("s")), 2}};
};

// A record a mapping makes: pair and tuple keys.
struct Tupled {
  int tag = 3;
  std::map<std::pair<int, int>, int> by_pair{{{5, 6}, 1}, {{7, 8}, 2}};
  std::map<std::tuple<int, std::string>, int> by_tuple{{std::make_tuple(9, std::string("n")), 3}};
};

// A container key over the limit of one container.
struct Big {
  int tag = 1;
  std::map<std::vector<int>, int> by_ints{{std::vector<int>(5000, 1), 1}};
};

int f_all(const All &value, const Plain &plain);
int f_composite(const Composite &value, const Tupled &tupled);
int f_limit(const Big &value);
}
"""

LIBRARY = r"""#include "mk.hpp"
namespace mk {
__attribute__((noinline)) int touch(const void *p) { return p != nullptr; }
void overwrite(All &value) {
  value.tag = 0;
  value.by_record = {{{99, 99}, 0}};
  value.by_double = {{9.0, 9}};
  value.by_float = {{9.0f, 9}};
  value.by_optional = {{9, 9}};
  value.by_vector = {{{9, 9}, 9}};
  value.by_nested = {{{{9}}, 9}};
  value.by_array = {{{9, 9}, 9}};
  value.by_text = {{u"overwritten", 9}};
  value.hashed = {{9, "overwritten"}};
  value.record_to_list = {{{9, 9}, {"overwritten"}}};
  value.by_name = {{"overwritten", 9}};
  value.by_color = {{Color::green, 9}};
  value.by_number = {{9, 9}};
}
__attribute__((noinline)) int f_all(const All &value, const Plain &plain) {
  return touch(&value) + touch(&plain) - 1;
}
__attribute__((noinline)) int f_composite(const Composite &value, const Tupled &tupled) {
  return touch(&value) + touch(&tupled) - 1;
}
__attribute__((noinline)) int f_limit(const Big &value) { return touch(&value); }
}
"""

PROGRAM = r"""#include "mk.hpp"
#include <iostream>
#include <unistd.h>
int main() {
  std::cout << "ready" << std::endl;
  for (;;) {
    auto all = std::make_unique<mk::All>();
    mk::Plain plain;
    if (mk::f_all(*all, plain) != 1) return 1;
    mk::overwrite(*all);
    plain.by_record.clear();
    all.reset();
    auto composite = std::make_unique<mk::Composite>();
    mk::Tupled tupled;
    if (mk::f_composite(*composite, tupled) != 1) return 1;
    tupled.by_pair.clear();
    tupled.by_tuple.clear();
    composite->by_pair.clear();
    composite->by_tuple.clear();
    composite->by_variant.clear();
    mk::Big big;
    if (mk::f_limit(big) != 1) return 1;
    usleep(100000);
  }
}
"""

CALLBACK = "struct Interceptor {\n  void pre(const Call &) {}\n  void post(const Call &) {}\n};\n"

# Helpers the checks share, one statement per line of the script.
PRELUDE = r"""#include <stdexcept>
#include <string>
auto need = [](bool ok, const std::string& what) { if (!ok) throw std::runtime_error("CHECK FAILED: " + what); };
auto has = [](const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; };
"""


def all_checks():
    """Statements over `e`, the POST event of f_all."""
    return " ".join([
        'const auto a = e.argument_snapshot(0);',
        'need(!a.is_partial() && a.field("tag").as<int>() == 42, "the record is whole");',
        'need(!has(e.describe(), "PARTIAL") && !has(e.describe(), "UNSUPPORTED"), "status: " + e.describe());',
        # A record key.
        'const auto rec = a.field("by_record");',
        'need(rec.size() == 3, "by_record size");',
        'auto rk = [&](std::size_t i, int x, int y, int v) { const auto& k = rec.at(i).field("key"); '
        'return k.field("a").as<int>() == x && k.field("b").as<int>() == y && rec.at(i).field("value").as<int>() == v; };',
        'need(rk(0, 1, 2, 10) && rk(1, 1, 3, 11) && rk(2, 2, 0, 12), "by_record entries");',
        'need((rec.as<std::map<mk::Key, int>>() == std::map<mk::Key, int>{{{1, 2}, 10}, {{1, 3}, 11}, {{2, 0}, 12}}), "typed by_record");',
        # Floating-point keys.
        'const auto dbl = a.field("by_double");',
        'need(dbl.size() == 3 && dbl.at(0).field("key").as<double>() == -0.25 && dbl.at(0).field("value").as<int>() == 2 && '
        'dbl.at(1).field("key").as<double>() == 0.0 && dbl.at(1).field("value").as<int>() == 3 && '
        'dbl.at(2).field("key").as<double>() == 1.5 && dbl.at(2).field("value").as<int>() == 1, "by_double entries");',
        'need((dbl.as<std::map<double, int>>() == std::map<double, int>{{1.5, 1}, {-0.25, 2}, {0.0, 3}}), "typed by_double");',
        'const auto flt = a.field("by_float");',
        'need(flt.size() == 2 && flt.at(0).field("key").as<float>() == -1.0f && flt.at(0).field("value").as<int>() == 5 && '
        'flt.at(1).field("key").as<float>() == 2.5f && flt.at(1).field("value").as<int>() == 4, "by_float entries");',
        'need((flt.as<std::map<float, int>>() == std::map<float, int>{{2.5f, 4}, {-1.0f, 5}}), "typed by_float");',
        # An optional key: disengaged reads as null.
        'const auto opt = a.field("by_optional");',
        'need(opt.size() == 2 && opt.at(0).field("key").is_null() && opt.at(0).field("value").as<int>() == 6 && '
        '!opt.at(1).field("key").is_null() && opt.at(1).field("key").as<int>() == 3 && opt.at(1).field("value").as<int>() == 7, '
        '"by_optional entries");',
        'need((opt.as<std::map<std::optional<int>, int>>() == std::map<std::optional<int>, int>{{std::nullopt, 6}, {3, 7}}), "typed by_optional");',
        # A container key reads as a sequence, an empty one as an empty sequence.
        'const auto vec = a.field("by_vector");',
        'need(vec.size() == 3 && !vec.at(0).field("key").is_null() && vec.at(0).field("key").size() == 0 && '
        'vec.at(0).field("value").as<int>() == 8, "the empty vector key");',
        'need(vec.at(1).field("key").size() == 1 && vec.at(1).field("key").at(0).as<int>() == 1 && vec.at(1).field("value").as<int>() == 9, "the vector key of one");',
        'need(vec.at(2).field("key").size() == 3 && vec.at(2).field("key").at(0).as<int>() == 1 && '
        'vec.at(2).field("key").at(1).as<int>() == 2 && vec.at(2).field("key").at(2).as<int>() == 3 && '
        'vec.at(2).field("value").as<int>() == 10, "the vector key of three");',
        'need((vec.as<std::map<std::vector<int>, int>>() == std::map<std::vector<int>, int>{{{}, 8}, {{1}, 9}, {{1, 2, 3}, 10}}), "typed by_vector");',
        'const auto nested = a.field("by_nested");',
        'need(nested.size() == 3 && nested.at(0).field("key").size() == 0 && nested.at(0).field("value").as<int>() == 11 && '
        'nested.at(1).field("key").size() == 2 && nested.at(1).field("key").at(0).size() == 2 && '
        'nested.at(1).field("key").at(0).at(1).as<int>() == 2 && nested.at(1).field("key").at(1).size() == 0 && '
        'nested.at(1).field("value").as<int>() == 12 && nested.at(2).field("key").at(0).at(0).as<int>() == 3 && '
        'nested.at(2).field("value").as<int>() == 13, "by_nested entries");',
        'need((nested.as<std::map<std::vector<std::vector<int>>, int>>() == '
        'std::map<std::vector<std::vector<int>>, int>{{{}, 11}, {{{1, 2}, {}}, 12}, {{{3}}, 13}}), "typed by_nested");',
        'const auto arr = a.field("by_array");',
        'need(arr.size() == 2 && arr.at(0).field("key").size() == 2 && arr.at(0).field("key").at(1).as<int>() == 2 && '
        'arr.at(0).field("value").as<int>() == 14 && arr.at(1).field("key").at(0).as<int>() == 3 && '
        'arr.at(1).field("value").as<int>() == 15, "by_array entries");',
        'need((arr.as<std::map<std::array<int, 2>, int>>() == std::map<std::array<int, 2>, int>{{{1, 2}, 14}, {{3, 4}, 15}}), "typed by_array");',
        # A wide string key.
        'const auto text = a.field("by_text");',
        'need(text.size() == 2 && text.at(0).field("key").as<std::u16string>() == std::u16string(u"one") && '
        'text.at(0).field("value").as<int>() == 16 && text.at(1).field("key").as<std::u16string>() == std::u16string(u"t\\U0001F600o") && '
        'text.at(1).field("value").as<int>() == 17, "by_text entries");',
        'need((text.as<std::map<std::u16string, int>>() == std::map<std::u16string, int>{{u"one", 16}, {u"t\\U0001F600o", 17}}), "typed by_text");',
        # An unordered map: no order is assumed.
        'const auto hashed = a.field("hashed");',
        'need(hashed.size() == 3, "hashed size");',
        'unsigned seen = 0; for (const auto& item : hashed.elements()) { const auto& k = item.field("key"); const auto v = item.field("value").as<std::string>(); '
        'if (k.is_null()) { need(v == "none", "the disengaged key has none"); seen |= 1; } '
        'else if (k.as<int>() == 1) { need(v == "one", "key 1 has one"); seen |= 2; } '
        'else if (k.as<int>() == 2) { need(v == "two", "key 2 has two"); seen |= 4; } '
        'else need(false, "an unexpected key"); } need(seen == 7, "every entry of hashed is there once");',
        'const auto typed_hashed = hashed.as<std::unordered_map<std::optional<int>, std::string>>();',
        'need(typed_hashed.size() == 3 && typed_hashed.at(std::nullopt) == "none" && typed_hashed.at(1) == "one" && typed_hashed.at(2) == "two", "typed hashed");',
        # A record key with a container value.
        'const auto lists = a.field("record_to_list");',
        'need(lists.size() == 2 && lists.at(0).field("key").field("a").as<int>() == 1 && lists.at(0).field("value").size() == 2 && '
        'lists.at(0).field("value").at(1).as<std::string>() == "b" && lists.at(1).field("key").field("b").as<int>() == 2 && '
        'lists.at(1).field("value").size() == 0, "record_to_list entries");',
        'need((lists.as<std::map<mk::Key, std::vector<std::string>>>() == std::map<mk::Key, std::vector<std::string>>{{{1, 1}, {"a", "b"}}, {{2, 2}, {}}}), "typed record_to_list");',
        # The controls.
        'const auto name = a.field("by_name");',
        'need(name.size() == 2 && name.at(0).field("key").as<std::string>() == "x" && name.at(0).field("value").as<int>() == 18 && '
        'name.at(1).field("key").as<std::string>() == "y" && name.at(1).field("value").as<int>() == 19, "by_name entries");',
        'const auto color = a.field("by_color");',
        'need(color.size() == 2 && color.at(0).field("key").as<int>() == 0 && color.at(0).field("value").as<int>() == 20 && '
        'color.at(1).field("key").as<int>() == 2 && color.at(1).field("value").as<int>() == 21, "by_color entries");',
        'const auto number = a.field("by_number");',
        'need(number.size() == 2 && number.at(0).field("key").as<int>() == -1 && number.at(0).field("value").as<int>() == 22 && '
        'number.at(1).field("key").as<int>() == 5 && number.at(1).field("value").as<int>() == 23, "by_number entries");',
        # The second argument is a record a mapping makes.
        'const auto plain = e.argument_as<mk::Plain>(1);',
        'need(plain.tag == 5 && plain.by_record == (std::map<mk::Key, int>{{{7, 8}, 100}, {{9, 10}, 200}}), "typed record with a record key");',
    ])


def composite_checks(route):
    """Statements over `e`, the POST event of f_composite."""
    # The direct route does not describe pair, tuple and variant until issue #178: a member is
    # either captured exactly or listed as left out. The prepared route captures them all.
    strict = "true" if route == "prepared" else "false"
    return " ".join([
        'const auto c = e.argument_snapshot(0);',
        'need(c.field("tag").as<int>() == 7, "tag");',
        f'const bool strict = {strict};',
        'auto settled = [&](const char* name) { if (c.fields().count(name)) return true; '
        'need(!strict, std::string(name) + " is missing"); '
        'need(c.unavailable().count(name) == 1, std::string(name) + " is neither captured nor listed as left out"); return false; };',
        'if (settled("by_pair")) { const auto m = c.field("by_pair"); '
        'need(m.size() == 2 && m.at(0).field("key").field("first").as<int>() == 1 && m.at(0).field("key").field("second").as<int>() == 2 && '
        'm.at(0).field("value").as<int>() == 10 && m.at(1).field("key").field("first").as<int>() == 3 && '
        'm.at(1).field("value").as<int>() == 20, "by_pair entries"); '
        'need((m.as<std::map<std::pair<int, int>, int>>() == std::map<std::pair<int, int>, int>{{{1, 2}, 10}, {{3, 4}, 20}}), "typed by_pair"); }',
        'if (settled("by_tuple")) { const auto m = c.field("by_tuple"); '
        'need(m.size() == 2 && m.at(0).field("key").field("item_0").as<int>() == 1 && m.at(0).field("key").field("item_1").as<std::string>() == "a" && '
        'm.at(0).field("value").as<int>() == 1 && m.at(1).field("key").field("item_1").as<std::string>() == "b" && '
        'm.at(1).field("value").as<int>() == 2, "by_tuple entries"); '
        'need((m.as<std::map<std::tuple<int, std::string>, int>>() == std::map<std::tuple<int, std::string>, int>{'
        '{std::make_tuple(1, std::string("a")), 1}, {std::make_tuple(2, std::string("b")), 2}}), "typed by_tuple"); }',
        # Both alternatives of a variant are keys.
        'if (settled("by_variant")) { const auto m = c.field("by_variant"); '
        'need(m.size() == 2 && m.at(0).field("key").field("index").as<int>() == 0 && m.at(0).field("key").field("alternative_0").as<int>() == 3 && '
        'm.at(0).field("value").as<int>() == 1 && m.at(1).field("key").field("index").as<int>() == 1 && '
        'm.at(1).field("key").field("alternative_1").as<std::string>() == "s" && m.at(1).field("value").as<int>() == 2, "by_variant entries"); '
        'using V = std::variant<int, std::string>; '
        'need((m.as<std::map<V, int>>() == std::map<V, int>{{V(3), 1}, {V(std::string("s")), 2}}), "typed by_variant"); }',
        # The second argument is a record a mapping makes, with a pair and a tuple as keys.
        'if (strict) { const auto t = e.argument_as<mk::Tupled>(1); '
        'need(t.tag == 3 && t.by_pair == (std::map<std::pair<int, int>, int>{{{5, 6}, 1}, {{7, 8}, 2}}) && '
        't.by_tuple == (std::map<std::tuple<int, std::string>, int>{{std::make_tuple(9, std::string("n")), 3}}), '
        '"typed record with pair and tuple keys"); }',
    ])


def limit_checks():
    return " ".join([
        'const auto t = e.describe();',
        'need(has(t, "LIMIT_EXCEEDED"), "status: " + t);',
        'bool refused = false; try { (void)e.argument_snapshot(0); } catch (const std::runtime_error& error) { '
        'refused = has(error.what(), "budget"); if (!refused) throw std::runtime_error(std::string("unexpected: ") + error.what()); } '
        'need(refused, "a key over the element limit leaves no snapshot, not one with a cut key");',
    ])


def main():
    parser = argparse.ArgumentParser()
    for name in ("repl", "server", "agent", "compiler"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--require-gcc", action="store_true")
    parser.add_argument("--keep", help="directory to keep the fixture and the transcripts in")
    args = parser.parse_args()
    if args.require_gcc:
        if not args.compiler or not os.access(args.compiler, os.X_OK):
            return SKIP
        version = subprocess.run([args.compiler, "--version"], capture_output=True, text=True)
        if "Free Software Foundation" not in version.stdout:
            return SKIP
    env = dict(os.environ)
    env.pop("CLANG_TRACER_ENDPOINT", None)
    env["TRACER_PREPARE_EXECUTABLE"] = str(
        Path(args.repl).with_name("clang-tracer-prepare-injectors-native"))

    with tempfile.TemporaryDirectory(prefix="tracer-map-keys-") as path:
        root = Path(args.keep) if args.keep else Path(path)
        root.mkdir(parents=True, exist_ok=True)
        # The REPL keeps its history and caches in HOME.
        env["HOME"] = str(root / "home")
        (root / "home").mkdir(exist_ok=True)
        (root / "mk.hpp").write_text(HEADER)
        (root / "library.cpp").write_text(LIBRARY)
        (root / "program.cpp").write_text(PROGRAM)
        (root / "interceptor.cpp").write_text(CALLBACK)
        flags = ["-std=gnu++17", "-g", "-O0", "-Wno-pedantic"]
        for command in (
                [args.compiler, *flags, "-fPIC", "-shared", "library.cpp", "-o", "libmk.so"],
                [args.compiler, *flags, "program.cpp", "-L.", "-lmk", "-pthread",
                 "-Wl,-rpath,$ORIGIN", "-o", "program"]):
            built = subprocess.run(command, cwd=root, capture_output=True, text=True)
            assert built.returncode == 0, built.stdout + built.stderr
        # %probe prepare reads the flags of the library from the directory it runs in.
        (root / "compile_commands.json").write_text(json.dumps([{
            "directory": str(root), "file": "library.cpp",
            "arguments": [args.compiler, *flags, "-fPIC", "-c", "library.cpp", "-o",
                          "library.o"]}]))

        header, callback = root / "mk.hpp", root / "interceptor.cpp"
        (root / "packages").mkdir(exist_ok=True)
        for route in ("direct", "prepared"):
            # case: (parameters of the selector, checks)
            cases = {
                "all": ("(const mk::All &, const mk::Plain &)", all_checks()),
                "composite": ("(const mk::Composite &, const mk::Tupled &)",
                              composite_checks(route)),
                "limit": ("(const mk::Big &)", limit_checks()),
            }
            script = (f'%cpp import "{header}" --type mk::Plain\n'
                      f'%cpp import "{header}" --type mk::Tupled\n' + PRELUDE)
            for name, (parameters, checks) in cases.items():
                selector = f"mk::f_{name}"
                if route == "prepared":
                    selector += parameters
                    package = root / "packages" / name
                    script += (f'%probe prepare "{selector}" --include {header} --output {package}\n'
                               f'%probe inject "{selector}" --callback {callback} '
                               f"--prepared {package} --prepared-mode require\n")
                else:
                    script += (f'%probe inject "{selector}" --callback {callback} '
                               f"--include {header}\n")
                # An event carries the demangled name on the direct route and the selector of
                # the package on the prepared one.
                names = (f'--name "mk::f_{name}{parameters.replace(" &", "&")}" '
                         f'--name "mk::f_{name}{parameters}"')
                script += (
                    f"%collect {names} --phase POST --count 1 --timeout 40 --as got_{name}\n"
                    f'{{ auto got = tracer.batch("got_{name}"); '
                    f'if (got.size() < 1) throw std::runtime_error("no event: {name}"); '
                    f"const auto& e = got.at(0); {checks} "
                    f'std::cout << "CASE {name} VALUES_OK\\n"; }}\n')
            with subprocess.Popen([root / "program"], cwd=root, stdout=subprocess.PIPE,
                                  text=True) as target:
                try:
                    assert target.stdout and target.stdout.readline().strip() == "ready"
                    result = subprocess.run(
                        [args.repl, "--fail-fast", "--server", args.server, "--agent", args.agent,
                         "--attach", str(target.pid), "--timeout", "120"],
                        input=script + "%detach\n%quit\n", cwd=root, env=env,
                        capture_output=True, text=True, timeout=1500)
                    transcript = result.stdout + result.stderr
                    (root / f"{route}.script").write_text(script)
                    (root / f"{route}.log").write_text(transcript)
                    assert result.returncode == 0, f"{route} route:\n{transcript[-6000:]}"
                    for name in cases:
                        assert f"CASE {name} VALUES_OK" in transcript, (route, name,
                                                                         transcript[-6000:])
                    assert target.poll() is None, f"the program stopped on the {route} route"
                finally:
                    if target.poll() is None:
                        target.terminate()
                        target.wait(timeout=20)
    return 0


if __name__ == "__main__":
    sys.exit(main())
