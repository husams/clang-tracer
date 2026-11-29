"""Automatic capture of records with many fields, deep nesting and long names (issue #172).

A record with 128 or more fields used to make the whole argument UNSUPPORTED ("schema field
limit exceeded"), counted over the value and its members together: a record of three members of
64, 64 and 4 fields was refused although no record is large. A generated descriptor over 4096
bytes (64 ordinary long field names) was refused on the prepared route, and nesting over 16
levels everywhere. None of that was an option. A snapshot now has no limit on the number of
fields; what does not fit is cut by an option that says which one to raise:

  fields   f_fields(Wide127, Wide128, Wide129, Wide300, Sum135, LongNames64), default options.
           Every argument is COMPLETE with exactly its declared number of fields, every field
           equal to the value computed from its index (the fields around the former limit are
           bool, short, unsigned long long and double, not only int). Sum135 holds members of
           64 + 64 + 4 fields. Wide300 also converts to the C++ type (`%cpp import`).
  big      f_big(Wide1024, Wide4096, Wide5000). With the default 4096-byte payload slice a record
           that does not fit is LIMIT_EXCEEDED and says `--snapshot-slice`; nothing is COMPLETE
           with fields missing. Installed again with --snapshot-slice 65536 --snapshot-arena
           262144, all three are COMPLETE and every one of their fields is checked.
  deep     f_deep(D15, D18, D40, D70), records nested by value 15, 18, 40 and 70 levels deep.
           With the default depth budget D15 and D18 are COMPLETE, D40 is LIMIT_EXCEEDED and
           says `--snapshot-depth`, D70 is UNSUPPORTED (a snapshot carries at most 64 levels).
           Installed again with --snapshot-depth 64, D40 is COMPLETE; D70 still is not.

The program overwrites every record after the call, so a value read later is the event's own
copy. Each case is checked on both capture routes. `big` and `deep` have a twin function of the
same signature (`f_big_raised`, `f_deep_raised`) that is probed with the raised limits, after
the probes with the default limits were checked:

  direct    %probe inject "wr::f_<case>" --callback ... --include wr.hpp
  prepared  %probe prepare "wr::f_<case>(...)" --include wr.hpp --output DIR
            %probe inject ... --prepared DIR --prepared-mode require

and once more after `%detach` on the direct route: the batches collected before keep their
schema in the event and decode completely. A printed COMPLETE is not a pass: every status,
detail, field count and field value is asserted, and a failure names the route, the case, the
argument, the field, the expected and the actual value.

The fixture is built by the compiler given with --compiler. With --require-gcc the test is
skipped (exit 77) unless it is a GCC, the toolchain the issue was reported on.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

SKIP = 77

# Values are computed from the index of a field and the tag of its record; the checks in the REPL
# (CHECKS below) compute them again, independently.
SPECIAL = {126: "bool", 127: "short", 128: "ull", 129: "double",
           2047: "short", 2048: "double", 4095: "bool", 4096: "ull"}
TYPES = {"int": "int", "bool": "bool", "short": "short", "ull": "unsigned long long",
         "double": "double"}
LONG_STEMS = ("settlement_instruction_reference_number", "customer_account_available_balance_minor",
              "counterparty_legal_entity_identifier_code",
              "regulatory_reporting_jurisdiction_country")
# The record type, its tag, its number of fields, the prefix of its field names.
WIDE = {"Wide127": (1, 127), "Wide128": (2, 128), "Wide129": (3, 129), "Wide300": (4, 300),
        "Wide1024": (9, 1024), "Wide4096": (10, 4096), "Wide5000": (11, 5000)}
PARTS = {"PartA": (5, 64, "a"), "PartB": (6, 64, "b"), "PartC": (7, 4, "c")}
LONG_TAG = 8
DEEP = (15, 18, 40, 70)
DEEP_VALUE = 9100000  # the innermost value of D<N> is DEEP_VALUE + N


def base(tag, i):
    return (tag * 100003 + i * 7919 + 17) % 1000003


def literal(tag, i):
    b = base(tag, i)
    kind = SPECIAL.get(i, "int")
    if kind == "bool":
        return "true" if i % 2 == 0 else "false"
    if kind == "short":
        return str(b % 30000 - 15000)
    if kind == "ull":
        return str(5000000000 + b * 4294967311 + tag) + "ULL"
    if kind == "double":
        return repr((b - 500000) / 8.0)
    return str(-b if i % 97 == 0 else b)


def record(name, tag, count, field_name):
    lines = [f"struct {name} {{"]
    for i in range(count):
        lines.append(f"  {TYPES[SPECIAL.get(i, 'int')]} {field_name(i)} = {literal(tag, i)};")
    lines.append("};")
    return "\n".join(lines)


def header():
    out = ["#pragma once", "namespace wr {"]
    for name, (tag, count) in WIDE.items():
        out.append(record(name, tag, count, lambda i: f"f{i}"))
    for name, (tag, count, prefix) in PARTS.items():
        out.append(record(name, tag, count, lambda i, prefix=prefix: f"{prefix}{i}"))
    out.append("struct Sum135 { PartA a; PartB b; PartC c; };")
    out.append(record("LongNames64", LONG_TAG, 64,
                      lambda i: f"{LONG_STEMS[i % 4]}_{i}"))
    for n in DEEP:
        for level in range(n + 1):
            name = f"D{n}" if level == n else f"D{n}_{level}"
            inner = f"D{n}_{level - 1}"
            out.append(f"struct {name} {{ int v = {DEEP_VALUE + n}; }};" if level == 0
                       else f"struct {name} {{ {inner} d; }};")
    out += [
        "void scrub(void *record, unsigned long size);",
        "int f_fields(const Wide127 &, const Wide128 &, const Wide129 &, const Wide300 &,"
        " const Sum135 &, const LongNames64 &);",
        "int f_big(const Wide1024 &, const Wide4096 &, const Wide5000 &);",
        "int f_big_raised(const Wide1024 &, const Wide4096 &, const Wide5000 &);",
        "int f_deep(const D15 &, const D18 &, const D40 &, const D70 &);",
        "int f_deep_raised(const D15 &, const D18 &, const D40 &, const D70 &);",
        "}", ""]
    return "\n".join(out)


LIBRARY = r"""#include "wr.hpp"
#include <cstring>
namespace wr {
void scrub(void *record, unsigned long size) { std::memset(record, 0x5a, size); }
__attribute__((noinline)) int f_fields(const Wide127 &a, const Wide128 &b, const Wide129 &c,
                                       const Wide300 &d, const Sum135 &e, const LongNames64 &f) {
  return (&a != nullptr) + (&b != nullptr) + (&c != nullptr) + (&d != nullptr) + (&e != nullptr) +
         (&f != nullptr) - 5;
}
__attribute__((noinline)) int f_big(const Wide1024 &a, const Wide4096 &b, const Wide5000 &c) {
  return (&a != nullptr) + (&b != nullptr) + (&c != nullptr) - 2;
}
// The same functions again: the probes of these two have raised limits.
__attribute__((noinline)) int f_big_raised(const Wide1024 &a, const Wide4096 &b,
                                           const Wide5000 &c) {
  return (&a != nullptr) + (&b != nullptr) + (&c != nullptr) - 2;
}
__attribute__((noinline)) int f_deep(const D15 &a, const D18 &b, const D40 &c, const D70 &d) {
  return (&a != nullptr) + (&b != nullptr) + (&c != nullptr) + (&d != nullptr) - 3;
}
__attribute__((noinline)) int f_deep_raised(const D15 &a, const D18 &b, const D40 &c,
                                            const D70 &d) {
  return (&a != nullptr) + (&b != nullptr) + (&c != nullptr) + (&d != nullptr) - 3;
}
}
"""

PROGRAM = r"""#include "wr.hpp"
#include <iostream>
#include <unistd.h>
#define SCRUB(x) wr::scrub(&(x), sizeof(x))
int main() {
  std::cout << "ready" << std::endl;
  for (;;) {
    {
      wr::Wide127 a; wr::Wide128 b; wr::Wide129 c; wr::Wide300 d; wr::Sum135 e; wr::LongNames64 f;
      if (wr::f_fields(a, b, c, d, e, f) != 1) return 1;
      SCRUB(a); SCRUB(b); SCRUB(c); SCRUB(d); SCRUB(e); SCRUB(f);
    }
    {
      wr::Wide1024 a; wr::Wide4096 b; wr::Wide5000 c;
      if (wr::f_big(a, b, c) != 1 || wr::f_big_raised(a, b, c) != 1) return 1;
      SCRUB(a); SCRUB(b); SCRUB(c);
    }
    {
      wr::D15 a; wr::D18 b; wr::D40 c; wr::D70 d;
      if (wr::f_deep(a, b, c, d) != 1 || wr::f_deep_raised(a, b, c, d) != 1) return 1;
      SCRUB(a); SCRUB(b); SCRUB(c); SCRUB(d);
    }
    usleep(100000);
  }
}
"""

CALLBACK = "struct Interceptor {\n  void pre(const Call &) {}\n  void post(const Call &) {}\n};\n"

# Loaded into the REPL once (%cpp load): the expected values and the checks the cases share.
CHECKS = r"""#include <cstddef>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
namespace wr_check {
using tracer_repl::EventValue;
inline bool has(const std::string &text, const std::string &part) {
  return text.find(part) != std::string::npos;
}
inline void need(bool ok, const std::string &what) {
  if (!ok) throw std::runtime_error("CHECK FAILED: " + what);
}
template <class T>
void eq(const std::string &ctx, const std::string &what, const T &actual, const T &expected) {
  if (actual == expected) return;
  std::ostringstream out;
  out << "CHECK FAILED: " << ctx << what << ": expected " << +expected << ", actual " << +actual;
  throw std::runtime_error(out.str());
}
// The expected values: the same formulas as the fixture generator.
inline long long base(int tag, std::size_t i) {
  return ((long long)tag * 100003 + (long long)i * 7919 + 17) % 1000003;
}
inline int kind(std::size_t i) {
  switch (i) {
  case 126: case 4095: return 1;
  case 127: case 2047: return 2;
  case 128: case 4096: return 3;
  case 129: case 2048: return 4;
  }
  return 0;
}
inline int ex_int(int tag, std::size_t i) { return (int)(i % 97 == 0 ? -base(tag, i) : base(tag, i)); }
inline bool ex_bool(int, std::size_t i) { return i % 2 == 0; }
inline short ex_short(int tag, std::size_t i) { return (short)(base(tag, i) % 30000 - 15000); }
inline unsigned long long ex_ull(int tag, std::size_t i) {
  return 5000000000ULL + (unsigned long long)base(tag, i) * 4294967311ULL + (unsigned long long)tag;
}
inline double ex_double(int tag, std::size_t i) { return (double)(base(tag, i) - 500000) / 8.0; }
inline std::string name_of(const std::string &prefix, std::size_t i) {
  if (prefix != "@long") return prefix + std::to_string(i);
  const char *stems[] = {"settlement_instruction_reference_number",
                         "customer_account_available_balance_minor",
                         "counterparty_legal_entity_identifier_code",
                         "regulatory_reporting_jurisdiction_country"};
  return std::string(stems[i % 4]) + "_" + std::to_string(i);
}
// A record of `count` fields named by `prefix` (or the long names): the number of fields and the
// value of every one of them.
inline void record(const std::string &ctx, const EventValue &s, int tag, std::size_t count,
                   const std::string &prefix) {
  need(!s.is_partial(), ctx + "the record is partial");
  eq<std::size_t>(ctx, "number of fields", s.fields().size(), count);
  for (std::size_t i = 0; i < count; ++i) {
    const std::string name = name_of(prefix, i);
    try {
      const auto &v = s.field(name);
      switch (kind(i)) {
      case 1: eq<bool>(ctx, name, v.as<bool>(), ex_bool(tag, i)); break;
      case 2: eq<short>(ctx, name, v.as<short>(), ex_short(tag, i)); break;
      case 3: eq<unsigned long long>(ctx, name, v.as<unsigned long long>(), ex_ull(tag, i)); break;
      case 4: eq<double>(ctx, name, v.as<double>(), ex_double(tag, i)); break;
      default: eq<int>(ctx, name, v.as<int>(), ex_int(tag, i));
      }
    } catch (const std::exception &error) {
      const std::string what = error.what();
      if (what.rfind("CHECK FAILED", 0) == 0) throw;
      throw std::runtime_error("CHECK FAILED: " + ctx + name + " (kind " + std::to_string(kind(i)) + "): " + what);
    }
  }
}
// One of the arguments of the event, as the event text shows it.
inline std::string block(const std::string &text, std::size_t index) {
  std::size_t at = 0;
  for (std::size_t n = 0; n <= index; ++n) {
    at = text.find("arguments {", n == 0 ? 0 : at + 1);
    if (at == std::string::npos) return "";
  }
  const auto end = text.find("arguments {", at + 1);
  return text.substr(at, end == std::string::npos ? std::string::npos : end - at);
}
inline std::string status(const std::string &text, std::size_t index) {
  const auto b = block(text, index);
  const auto at = b.find("status: ");
  if (at == std::string::npos) return "(no status)";
  return b.substr(at + 8, b.find_first_of("\n ", at + 8) - at - 8);
}
// What reading the snapshot of an argument that is not whole says.
template <class E> std::string refused(const std::string &ctx, const E &e, std::size_t index) {
  try {
    (void)e.argument_snapshot(index);
  } catch (const std::runtime_error &error) {
    return error.what();
  }
  throw std::runtime_error("CHECK FAILED: " + ctx + "argument_snapshot did not refuse a snapshot that is not complete");
}
template <class E>
void complete(const std::string &ctx, const E &e, const std::string &text, std::size_t index) {
  const auto s = status(text, index);
  if (s == "COMPLETE") return;
  std::string detail = "(none)";
  try { (void)e.argument_snapshot(index); } catch (const std::runtime_error &error) { detail = error.what(); }
  need(false, ctx + "status: expected COMPLETE, actual " + s + ", detail: " + detail);
}
// `status` with the detail the event gives: LIMIT_EXCEEDED or UNSUPPORTED, naming `part` (an
// option to raise, or a limit), and no snapshot to read.
template <class E>
void cut(const std::string &ctx, const E &e, const std::string &text, std::size_t index,
         const std::string &expected, const std::vector<std::string> &parts) {
  const auto s = status(text, index);
  need(s == expected, ctx + "status: expected " + expected + ", actual " + s);
  const auto detail = refused(ctx, e, index);
  for (const auto &part : parts)
    need(has(detail, part), ctx + "detail: expected to contain '" + part + "', actual '" + detail + "'");
}
// A chain of `levels` records nested by value, `d` in `d`, ending in `v`.
inline void deep(const std::string &ctx, const EventValue &s, int levels, int value) {
  const EventValue *p = &s;
  for (int k = 0; k < levels; ++k) {
    try {
      eq<std::size_t>(ctx, "fields of level " + std::to_string(k), p->fields().size(), 1);
      p = &p->field("d");
    } catch (const std::logic_error &error) {
      throw std::runtime_error("CHECK FAILED: " + ctx + "level " + std::to_string(k) + ": " + error.what());
    }
  }
  eq<int>(ctx, "innermost v", p->field("v").as<int>(), value);
}
}
"""


def block(name, ctx, body):
    """A statement of the REPL script over the first event of the batch `got_<name>`."""
    return (f'{{ auto got = tracer.batch("got_{name}"); '
            f'if (got.size() < 1) throw std::runtime_error("no event: {ctx}"); '
            f'const auto& e = got.at(0); const std::string text = e.describe(); '
            f'const std::string ctx = "{ctx}: "; {body} '
            f'std::cout << "CASE {ctx} VALUES_OK\\n"; }}\n')


def fields_checks(typed_route=True):
    parts = []
    for index, (name, (tag, count)) in enumerate(list(WIDE.items())[:4]):
        parts.append(f'{{ const std::string c = ctx + "arg {index} {name}: "; '
                     f'wr_check::complete(c, e, text, {index}); const auto s = e.argument_snapshot({index}); '
                     f'wr_check::record(c, s, {tag}, {count}, "f"); }}')
    parts.append('{ const std::string c = ctx + "arg 4 Sum135: "; wr_check::complete(c, e, text, 4); '
                 'const auto s = e.argument_snapshot(4); wr_check::need(!s.is_partial(), c + "partial"); '
                 'wr_check::eq<std::size_t>(c, "number of members", s.fields().size(), 3); '
                 + " ".join(f'wr_check::record(c + "member {m}: ", s.field("{m}"), {tag}, {count}, "{m}");'
                            for m, (tag, count, _) in zip("abc", PARTS.values()))
                 + ' }')
    parts.append(f'{{ const std::string c = ctx + "arg 5 LongNames64: "; wr_check::complete(c, e, text, 5); '
                 f'const auto s = e.argument_snapshot(5); wr_check::record(c, s, {LONG_TAG}, 64, "@long"); '
                 f'for (const auto& item : s.fields()) wr_check::need(item.first.size() >= 40 && '
                 f'item.first.size() <= 50, c + "the fixture name is not 40 to 50 characters: " + item.first); }}')
    # Wide300 through the typed route.
    typed = []
    tag = WIDE["Wide300"][0]
    for i in (0, 126, 127, 128, 129, 150, 299):
        kind = SPECIAL.get(i, "int")
        cpp = {"int": "int", "bool": "bool", "short": "short", "ull": "unsigned long long",
               "double": "double"}[kind]
        fn = {"int": "ex_int", "bool": "ex_bool", "short": "ex_short", "ull": "ex_ull",
              "double": "ex_double"}[kind]
        typed.append(f'wr_check::eq<{cpp}>(c, "f{i}", w.f{i}, wr_check::{fn}({tag}, {i}));')
    if typed_route:
        parts.append('{ const std::string c = ctx + "arg 3 Wide300 typed: "; '
                     'const auto w = e.argument_as<wr::Wide300>(3); ' + " ".join(typed) + ' }')
    return " ".join(parts)


def big_checks(raised):
    parts = []
    for index, (name, (tag, count)) in enumerate(list(WIDE.items())[4:]):
        c = f'const std::string c = ctx + "arg {index} {name}: "; '
        if raised:
            parts.append(f'{{ {c}wr_check::complete(c, e, text, {index}); '
                         f'const auto s = e.argument_snapshot({index}); '
                         f'wr_check::record(c, s, {tag}, {count}, "f"); }}')
        else:
            parts.append(f'{{ {c}wr_check::cut(c, e, text, {index}, "LIMIT_EXCEEDED", '
                         f'{{"--snapshot-slice", "byte budget"}}); }}')
    if raised:
        # The fields around the limits, read by name once more, so a failure says where.
        for index, (name, (tag, count)) in enumerate(list(WIDE.items())[4:]):
            for i in (0, 126, 127, 128, 129, 2047, 2048, 4095, 4096, count - 1):
                if i >= count:
                    continue
                kind = SPECIAL.get(i, "int")
                cpp = TYPES[kind]
                fn = {"int": "ex_int", "bool": "ex_bool", "short": "ex_short", "ull": "ex_ull",
                      "double": "ex_double"}[kind]
                parts.append(f'wr_check::eq<{cpp}>(ctx + "{name} ", "f{i}", '
                             f'e.argument_snapshot({index}).field("f{i}").as<{cpp}>(), '
                             f'wr_check::{fn}({tag}, {i}));')
    return " ".join(parts)


def deep_checks(raised):
    parts = []
    for index, n in enumerate(DEEP):
        c = f'const std::string c = ctx + "arg {index} D{n}: "; '
        if n == 70:
            parts.append(f'{{ {c}wr_check::cut(c, e, text, {index}, "UNSUPPORTED", '
                         f'{{"nesting limit", "64"}}); }}')
        elif n == 40 and not raised:
            parts.append(f'{{ {c}wr_check::cut(c, e, text, {index}, "LIMIT_EXCEEDED", '
                         f'{{"--snapshot-depth", "depth budget"}}); }}')
        else:
            parts.append(f'{{ {c}wr_check::complete(c, e, text, {index}); '
                         f'const auto s = e.argument_snapshot({index}); '
                         f'wr_check::deep(c, s, {n}, {DEEP_VALUE + n}); }}')
    return " ".join(parts)


TYPED = [True]  # False with --skip-typed

FIELDS = ("(const wr::Wide127 &, const wr::Wide128 &, const wr::Wide129 &, "
          "const wr::Wide300 &, const wr::Sum135 &, const wr::LongNames64 &)")
BIG = "(const wr::Wide1024 &, const wr::Wide4096 &, const wr::Wide5000 &)"
DEEPS = "(const wr::D15 &, const wr::D18 &, const wr::D40 &, const wr::D70 &)"
# case: (function, parameters, the limit options of the installation, the checks). The `_raised`
# functions have the signature of the function they are named after and are probed with the
# raised limits, after the default installations were checked.
CASES = {
    "fields": ("f_fields", FIELDS, "", lambda: fields_checks(TYPED[0])),
    "big": ("f_big", BIG, "", lambda: big_checks(False)),
    "deep": ("f_deep", DEEPS, "", lambda: deep_checks(False)),
    "big_raised": ("f_big_raised", BIG, "--snapshot-slice 65536 --snapshot-arena 262144",
                   lambda: big_checks(True)),
    "deep_raised": ("f_deep_raised", DEEPS, "--snapshot-depth 64", lambda: deep_checks(True)),
}


def main():
    parser = argparse.ArgumentParser()
    for name in ("repl", "server", "agent", "compiler"):
        parser.add_argument("--" + name, required=True)
    parser.add_argument("--require-gcc", action="store_true")
    parser.add_argument("--keep", help="directory to keep the fixture and the transcripts in")
    parser.add_argument("--routes", default="direct,prepared",
                        help="comma separated routes to run (default: both)")
    parser.add_argument("--cases", default=",".join(CASES),
                        help="comma separated cases to run (default: all)")
    parser.add_argument("--keep-going", action="store_true",
                        help="debugging aid: do not stop the REPL script at the first failure")
    parser.add_argument("--skip-typed", action="store_true",
                        help="debugging aid: leave out the conversion to the C++ type")
    args = parser.parse_args()
    if args.require_gcc:
        if not args.compiler or not os.access(args.compiler, os.X_OK):
            return SKIP
        version = subprocess.run([args.compiler, "--version"], capture_output=True, text=True)
        if "Free Software Foundation" not in version.stdout:
            return SKIP
    TYPED[0] = not args.skip_typed
    routes = args.routes.split(",")
    selected = [name for name in CASES if name in args.cases.split(",")]
    env = dict(os.environ)
    env.pop("CLANG_TRACER_ENDPOINT", None)
    env["TRACER_PREPARE_EXECUTABLE"] = str(
        Path(args.repl).with_name("clang-tracer-prepare-injectors-native"))

    with tempfile.TemporaryDirectory(prefix="tracer-wide-records-") as path:
        root = Path(args.keep) if args.keep else Path(path)
        root.mkdir(parents=True, exist_ok=True)
        # The REPL keeps its history and caches in HOME.
        env["HOME"] = str(root / "home")
        (root / "home").mkdir(exist_ok=True)
        (root / "wr.hpp").write_text(header())
        (root / "library.cpp").write_text(LIBRARY)
        (root / "program.cpp").write_text(PROGRAM)
        (root / "interceptor.cpp").write_text(CALLBACK)
        (root / "checks.hpp").write_text(CHECKS)
        flags = ["-std=gnu++17", "-g", "-O0", "-Wno-pedantic"]
        for command in (
                [args.compiler, *flags, "-fPIC", "-shared", "library.cpp", "-o", "libwr.so"],
                [args.compiler, *flags, "program.cpp", "-L.", "-lwr", "-pthread",
                 "-Wl,-rpath,$ORIGIN", "-o", "program"]):
            built = subprocess.run(command, cwd=root, capture_output=True, text=True)
            assert built.returncode == 0, built.stdout + built.stderr
        # %probe prepare reads the flags of the library from the directory it runs in.
        (root / "compile_commands.json").write_text(json.dumps([{
            "directory": str(root), "file": "library.cpp",
            "arguments": [args.compiler, *flags, "-fPIC", "-c", "library.cpp", "-o",
                          "library.o"]}]))

        hpp, callback = root / "wr.hpp", root / "interceptor.cpp"
        (root / "packages").mkdir(exist_ok=True)
        for route in routes:
            def install(case):
                function, parameters, options, _ = CASES[case]
                selector = f"wr::{function}"
                if route == "prepared":
                    return (f'%probe inject "{selector}{parameters}" --callback {callback} '
                            f"--prepared {root / 'packages' / case} --prepared-mode require "
                            f"{options}\n")
                return f'%probe inject "{selector}" --callback {callback} --include {hpp} {options}\n'

            def collect(case):
                function, parameters = CASES[case][:2]
                # An event carries the demangled name on the direct route and the selector of
                # the package on the prepared one.
                names = (f'--name "wr::{function}{parameters.replace(" &", "&")}" '
                         f'--name "wr::{function}{parameters}"')
                return f"%collect {names} --phase POST --count 1 --timeout 60 --as got_{case}\n"

            script = (f"%cpp load {root / 'checks.hpp'}\n" if args.skip_typed else
                      f'%cpp import "{hpp}" --type wr::Wide300\n'
                      f"%cpp load {root / 'checks.hpp'}\n")
            if route == "prepared":
                for case in selected:
                    function, parameters = CASES[case][:2]
                    script += (f'%probe prepare "wr::{function}{parameters}" --include {hpp} '
                               f"--output {root / 'packages' / case}\n")
            for case in selected:
                options = CASES[case][2]
                script += (install(case) + collect(case) +
                           block(case, f"{route}/{case}" + (f" with {options}" if options else ""),
                                 CASES[case][3]()))
            # The collected batches keep their schema: they decode completely after the detach.
            script += "%detach\n"
            if route == "direct":
                for case in selected:
                    script += block(case, f"{route}/{case} after detach", CASES[case][3]())
            script += "%quit\n"

            with subprocess.Popen([root / "program"], cwd=root, stdout=subprocess.PIPE,
                                  text=True) as target:
                try:
                    assert target.stdout and target.stdout.readline().strip() == "ready"
                    started = time.monotonic()
                    result = subprocess.run(
                        [args.repl, *([] if args.keep_going else ["--fail-fast"]), "--server", args.server, "--agent", args.agent,
                         "--attach", str(target.pid), "--timeout", "300"],
                        input=script, cwd=root, env=env,
                        capture_output=True, text=True, timeout=2400)
                    elapsed = time.monotonic() - started
                    transcript = result.stdout + result.stderr
                    (root / f"{route}.script").write_text(script)
                    (root / f"{route}.log").write_text(transcript)
                    print(f"{route} route: {elapsed:.0f} s", flush=True)
                    assert result.returncode == 0, f"{route} route:\n{transcript[-6000:]}"
                    done = transcript.count(" VALUES_OK")
                    wanted = script.count(" VALUES_OK")
                    assert done == wanted, (f"{route} route: {done} of {wanted} case blocks "
                                            f"ran to the end:\n{transcript[-6000:]}")
                    assert target.poll() is None, f"the program stopped on the {route} route"
                finally:
                    if target.poll() is None:
                        target.terminate()
                        target.wait(timeout=20)
    return 0


if __name__ == "__main__":
    sys.exit(main())
