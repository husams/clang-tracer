"""The direct and the prepared capture route decode the same values (issue #178).

One shared library declares the records of `parity.hpp` and four functions that take them by
const reference (`par::use_values`, `par::use_pointers`, `par::use_layout`) or as a method
argument (`par::Counter::copy`); a small program calls them in a loop. Each route installs
exactly those four probes, in one REPL session, and every record is read back from the POST
event through the generic reader (EventValue fields):

  direct    %probe inject "par::use_values" --callback ... --include parity.hpp
  prepared  %probe prepare "par::use_values(const par::Priv &, ...)" --include parity.hpp --output DIR
            %probe inject ... --prepared DIR --prepared-mode require

Covered: public, private and protected members, a private base, std::pair, std::tuple,
std::variant, std::optional, built-in arrays and arrays of records, bit-fields (also of a bool
and of an enumeration), std::shared_ptr, std::weak_ptr, std::unique_ptr (also of an array),
std::any, raw pointers and references as addresses, std::string_view, a member that cannot be
captured beside one that can, types only their class can name, a method's argument, result and
(prepared only) receiver.

A last run installs `par::use_layout` on the direct route with a header that declares two of the
records with another layout than the program was built with: the probe installs, and the two
values are reported as unsupported with the difference instead of being read at wrong offsets.

The fixture is built by the compiler given with --compiler. With a GCC it is the toolchain the
issue was reported on; the test is skipped (exit 77) when --require-gcc is given and it is not one.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

SKIP = 77

HEADER = r"""#pragma once
#include <any>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace par {
struct Impl;  // Never defined: a pointer to it is only an address.
enum class Color : unsigned char { red, green, blue };

class Priv {
public:
  int visible = 1;
private:
  int hidden = 2;
protected:
  int guarded = 3;
};
class Base {
  int base_secret = 7;
public:
  int base_open = 8;
};
class Derived : private Base {
  int own = 9;
};
struct PairMember { std::pair<int, std::string> p{1, "x"}; };
struct TupleMember { std::tuple<int, std::string> t{1, "x"}; };
struct VariantMember {
  std::variant<int, std::string> text{std::string("x")};
  std::variant<int, std::string> number{7};
};
struct OptionalMember { std::optional<int> o{1}; std::optional<int> none; };
struct CharArray {
  char name[8] = "abc";
  int grid[2][3] = {{1, 2, 3}, {4, 5, 6}};
  Priv items[2];
};
struct BitField {
  unsigned a : 3;
  unsigned b : 5;
  int c : 4;
  bool flag : 1;
  Color color : 2;
  unsigned : 3;
  unsigned long wide : 40;
  BitField() : a(1), b(2), c(-3), flag(true), color(Color::blue), wide(0x123456789AUL) {}
};
struct SharedPtrMember {
  std::shared_ptr<int> p{std::make_shared<int>(5)};
  std::shared_ptr<int> null;
  std::weak_ptr<int> weak{p};
};
struct UniquePtrMember { std::unique_ptr<int> p{new int(5)}; std::unique_ptr<int> null; };
struct UniqueArray { std::unique_ptr<int[]> p{new int[2]{1, 2}}; };
struct AnyPayload { int a = 1; };
struct AnyMember {
  std::any number{5};
  std::any text{std::string("x")};
  std::any flag{true};
  std::any empty;
  std::any other{AnyPayload{}};
};
struct RawNode {
  int v = 1;
  RawNode *next = nullptr;
  unsigned long next_address = 0;  // What `next` holds, as a number the test can compare.
};
struct Pointers {
  int target = 4;
  int *to_int = &target;
  int &reference = target;
  const char *text = "abc";
  void *opaque = nullptr;
  Impl *impl = nullptr;
  int (*function)(int) = nullptr;
  unsigned long target_address = reinterpret_cast<unsigned long>(&target);
};
struct ViewMember { std::string owner = "hello"; std::string_view view{owner}; };
class Guarded {  // One member that cannot be captured, beside a private one that can.
  std::mutex lock_;
  int value_ = 5;
};
class Parser {  // Types only the class itself can name.
  struct State { int depth = 3; };
  enum Mode { off, on };
  State state_;
  std::vector<State> stack_{State{}, State{}};
  Mode mode_ = on;
  Mode packed_ : 2;
  std::atomic<Mode> level_{on};
  int count_ = 2;
public:
  int open = 1;
  Parser() : packed_(on) {}
};
class Counter {
  int total_ = 40;
  std::pair<int, std::string> last_{7, "seven"};
  unsigned flags_ : 3;
public:
  Counter() : flags_(5) {}
  PairMember copy(const Parser &parser) const;  // A method whose result is a record by value.
};
// Layout controls: a second header declares these two differently.
struct Swapped { char tag[4] = "abc"; int a = 1; int b = 2; };
struct Bits { unsigned a : 3; unsigned b : 5; Bits() : a(1), b(2) {} };

// Returns `bits`: the result is a record by reference.
const BitField &use_values(const Priv &, const Derived &, const PairMember &, const TupleMember &,
                           const VariantMember &, const OptionalMember &, const CharArray &,
                           const BitField &bits);
int use_pointers(const SharedPtrMember &, const UniquePtrMember &, const UniqueArray &,
                 const AnyMember &, const RawNode &, const Pointers &, const ViewMember &,
                 const Guarded &);
int use_layout(const Swapped &, const Bits &);
}
"""

# The header a probe is given for the layout control: Swapped and Bits keep their sizes and
# change their members.
SWAPPED = 'struct Swapped { char tag[4] = "abc"; int a = 1; int b = 2; };'
SWAPPED_ALT = 'struct Swapped { char tag[4] = "abc"; int b = 2; int a = 1; };'
BITS = "struct Bits { unsigned a : 3; unsigned b : 5; Bits() : a(1), b(2) {} };"
BITS_ALT = "struct Bits { unsigned a : 5; unsigned b : 3; Bits() : a(1), b(2) {} };"
assert SWAPPED in HEADER and BITS in HEADER
ALT_HEADER = HEADER.replace(SWAPPED, SWAPPED_ALT).replace(BITS, BITS_ALT)

LIBRARY = r"""#include "parity.hpp"
namespace par {
__attribute__((noinline)) int touch(const void *p) { return p != nullptr; }
__attribute__((noinline)) PairMember Counter::copy(const Parser &parser) const {
  touch(this);
  touch(&parser);
  return PairMember{};
}
__attribute__((noinline)) const BitField &use_values(
    const Priv &a, const Derived &b, const PairMember &c, const TupleMember &d,
    const VariantMember &e, const OptionalMember &f, const CharArray &g, const BitField &bits) {
  touch(&a); touch(&b); touch(&c); touch(&d); touch(&e); touch(&f); touch(&g);
  touch(&bits);
  return bits;
}
__attribute__((noinline)) int use_pointers(
    const SharedPtrMember &a, const UniquePtrMember &b, const UniqueArray &c, const AnyMember &d,
    const RawNode &e, const Pointers &f, const ViewMember &g, const Guarded &h) {
  return touch(&a) + touch(&b) + touch(&c) + touch(&d) + touch(&e) + touch(&f) + touch(&g) +
         touch(&h);
}
__attribute__((noinline)) int use_layout(const Swapped &a, const Bits &b) {
  // Objects of both, so that Clang describes both records in full in the debug data (it emits
  // a class with a constructor where the constructor is).
  const Swapped copy_a = a;
  const Bits copy_b;
  return touch(&a) + touch(&b) + touch(&copy_a) + touch(&copy_b) - 3;
}
}
"""

PROGRAM = r"""#include "parity.hpp"
#include <iostream>
#include <unistd.h>
int main() {
  std::cout << "ready" << std::endl;
  for (;;) {
    {
      par::Priv priv; par::Derived derived; par::PairMember pair; par::TupleMember tuple;
      par::VariantMember variant; par::OptionalMember optional; par::CharArray chars;
      par::BitField bits;
      par::use_values(priv, derived, pair, tuple, variant, optional, chars, bits);
    }
    {
      par::SharedPtrMember shared; par::UniquePtrMember unique; par::UniqueArray array;
      par::AnyMember any; par::RawNode tail, head; par::Pointers pointers; par::ViewMember view;
      par::Guarded guarded;
      tail.v = 2;
      head.next = &tail;
      head.next_address = reinterpret_cast<unsigned long>(&tail);
      par::use_pointers(shared, unique, array, any, head, pointers, view, guarded);
    }
    { par::Swapped swapped; par::Bits bits; par::use_layout(swapped, bits); }
    { par::Counter counter; par::Parser parser; counter.copy(parser); }
    usleep(100000);
  }
}
"""

CALLBACK = "struct Interceptor {\n  void pre(const Call &) {}\n  void post(const Call &) {}\n};\n"

# Helpers the checks share. `num` and `str` read a captured scalar; `absent` is true for a member
# that is null or not in the record at all.
PRELUDE = r"""#include <stdexcept>
#include <string>
auto need = [](bool ok, const char* what) { if (!ok) throw std::runtime_error(what); };
auto num = [](const tracer_repl::EventValue& value) { return value.as<unsigned long long>(); };
auto str = [](const tracer_repl::EventValue& value) { return value.as<std::string>(); };
auto absent = [](const tracer_repl::EventValue& value, const char* name) { try { return value.field(name).is_null(); } catch (const std::out_of_range&) { return true; } };
auto bits_ok = [](const tracer_repl::EventValue& b) { need(b.field("a").as<int>() == 1 && b.field("b").as<int>() == 2 && b.field("c").as<int>() == -3 && b.field("flag").as<bool>() && b.field("color").as<int>() == 2 && num(b.field("wide")) == 0x123456789AULL, "bit-fields"); };
auto mismatch = [](const tracer_repl::Event& event, std::size_t index, const char* what) { try { (void)event.argument_snapshot(index); } catch (const std::exception& error) { const std::string message = error.what(); need(message.find("does not match the target's debug data") != std::string::npos && message.find(what) != std::string::npos, ("unexpected detail: " + message).c_str()); return; } need(false, "the snapshot was read through a layout the target does not have"); };
"""

# The probed functions: name, argument types, and for a method the const qualifier.
FUNCTIONS = {
    "values": ("par::use_values", ("Priv", "Derived", "PairMember", "TupleMember", "VariantMember",
                                   "OptionalMember", "CharArray", "BitField"), ""),
    "pointers": ("par::use_pointers", ("SharedPtrMember", "UniquePtrMember", "UniqueArray",
                                       "AnyMember", "RawNode", "Pointers", "ViewMember",
                                       "Guarded"), ""),
    "layout": ("par::use_layout", ("Swapped", "Bits"), ""),
    "copy": ("par::Counter::copy", ("Parser",), " const"),
}


def signature(name, spaced):
    """The selector of the prepared route and the names an event carries: Clang spells the
    demangled reference `const T&`, the package `const T &`."""
    function, types, qualifier = FUNCTIONS[name]
    amp = " &" if spaced else "&"
    return f"{function}({', '.join(f'const par::{t}{amp}' for t in types)}){qualifier}"


def checks(prepared):
    """{probe: C++ statements over `e`, the POST event}. Statements throw on a wrong value."""
    receiver = (
        'const auto r = e.receiver_snapshot(); need(r.field("total_").as<int>() == 40 && '
        'str(r.field("last_").field("second")) == "seven" && r.field("flags_").as<int>() == 5, '
        '"receiver"); ' if prepared else "")
    return {
        "values":
            'const auto priv = e.argument_snapshot(0); need(!priv.is_partial() && '
            'priv.field("visible").as<int>() == 1 && priv.field("hidden").as<int>() == 2 && '
            'priv.field("guarded").as<int>() == 3, "private and protected members"); '
            'const auto derived = e.argument_snapshot(1); '
            'need(derived.field("base_secret").as<int>() == 7 && '
            'derived.field("base_open").as<int>() == 8 && derived.field("own").as<int>() == 9, '
            '"private base"); '
            'const auto pair = e.argument_snapshot(2).field("p"); '
            'need(pair.field("first").as<int>() == 1 && str(pair.field("second")) == "x", "pair"); '
            'const auto tuple = e.argument_snapshot(3).field("t"); '
            'need(tuple.field("item_0").as<int>() == 1 && str(tuple.field("item_1")) == "x", '
            '"tuple"); '
            'const auto variant = e.argument_snapshot(4); const auto text = variant.field("text"); '
            'const auto number = variant.field("number"); '
            'need(text.field("index").as<int>() == 1 && '
            'str(text.field("alternative_1")) == "x" && text.field("alternative_0").is_null(), '
            '"variant holding a string"); '
            'need(number.field("index").as<int>() == 0 && '
            'number.field("alternative_0").as<int>() == 7, "variant holding an int"); '
            'const auto optional = e.argument_snapshot(5); '
            'need(optional.field("o").as<int>() == 1 && optional.field("none").is_null(), '
            '"optional"); '
            'const auto chars = e.argument_snapshot(6); const auto name = chars.field("name"); '
            'need(name.size() == 8 && name.at(0).as<int>() == 97 && name.at(1).as<int>() == 98 && '
            'name.at(2).as<int>() == 99 && name.at(3).as<int>() == 0 && '
            'name.at(7).as<int>() == 0, "char array"); '
            'need(chars.field("grid").size() == 2 && '
            'chars.field("grid").at(1).at(2).as<int>() == 6, "two-dimensional array"); '
            'need(chars.field("items").size() == 2 && '
            'chars.field("items").at(1).field("hidden").as<int>() == 2, "array of records"); '
            'bits_ok(e.argument_snapshot(7)); bits_ok(e.result_snapshot());',
        "pointers":
            'const auto shared = e.argument_snapshot(0); const auto sp = shared.field("p"); '
            'need(num(sp.field("address")) != 0 && sp.field("value").as<int>() == 5 && '
            'str(sp.field("omitted")).empty(), "shared_ptr"); '
            'need(num(shared.field("null").field("address")) == 0 && '
            'absent(shared.field("null"), "value"), "null shared_ptr"); '
            'need(!shared.field("weak").field("expired").as<bool>(), "weak_ptr"); '
            'const auto unique = e.argument_snapshot(1); '
            'need(unique.field("p").field("value").as<int>() == 5 && '
            'num(unique.field("null").field("address")) == 0, "unique_ptr"); '
            'const auto array = e.argument_snapshot(2).field("p"); '
            'need(num(array.field("address")) != 0 && absent(array, "value"), '
            '"unique_ptr of an array"); '
            'const auto any = e.argument_snapshot(3); '
            'need(str(any.field("number").field("kind")) == "int" && '
            'any.field("number").field("int_value").as<int>() == 5, "any holding an int"); '
            'need(str(any.field("text").field("kind")) == "string" && '
            'str(any.field("text").field("string_value")) == "x", "any holding a string"); '
            'need(str(any.field("flag").field("kind")) == "bool" && '
            'any.field("flag").field("bool_value").as<bool>(), "any holding a bool"); '
            'need(str(any.field("empty").field("kind")) == "empty", "empty any"); '
            'need(str(any.field("other").field("kind")) == "opaque" && '
            '!str(any.field("other").field("type_name")).empty(), "any holding a record"); '
            'const auto node = e.argument_snapshot(4); '
            'need(node.field("v").as<int>() == 1 && num(node.field("next")) != 0 && '
            'num(node.field("next")) == num(node.field("next_address")), "raw pointer"); '
            'const auto p = e.argument_snapshot(5); const auto target = num(p.field("target_address")); '
            'need(p.field("target").as<int>() == 4 && num(p.field("to_int")) == target && '
            'num(p.field("reference")) == target, "pointer and reference to the member"); '
            'need(num(p.field("text")) != 0 && num(p.field("opaque")) == 0 && '
            'num(p.field("impl")) == 0 && num(p.field("function")) == 0, "other pointers"); '
            'const auto view = e.argument_snapshot(6); '
            'need(str(view.field("owner")) == "hello" && str(view.field("view")) == "hello", '
            '"string_view"); '
            'const auto guarded = e.argument_snapshot(7); const auto left = guarded.unavailable().find("lock_"); '
            'need(guarded.is_partial() && left != guarded.unavailable().end() && '
            'left->second.find("unsupported standard type: std::mutex") != std::string::npos, '
            '"member left out"); '
            'need(guarded.field("value_").as<int>() == 5, "member beside the one left out");',
        "layout":
            'const auto swapped = e.argument_snapshot(0); '
            'need(swapped.field("a").as<int>() == 1 && swapped.field("b").as<int>() == 2 && '
            'swapped.field("tag").at(0).as<int>() == 97, "reordered members"); '
            'const auto bits = e.argument_snapshot(1); '
            'need(bits.field("a").as<int>() == 1 && bits.field("b").as<int>() == 2, '
            '"bit-fields of a layout control");',
        "copy":
            'const auto parser = e.argument_snapshot(0); '
            'need(parser.field("state_").field("depth").as<int>() == 3 && '
            'parser.field("stack_").size() == 2 && '
            'parser.field("stack_").at(1).field("depth").as<int>() == 3, "private nested type"); '
            'need(parser.field("mode_").as<int>() == 1 && parser.field("packed_").as<int>() == 1 && '
            'parser.field("count_").as<int>() == 2 && parser.field("open").as<int>() == 1 && '
            'parser.field("level_").as<int>() == 1, '
            '"private enumeration, bit-field and atomic"); '
            'need(str(e.result_snapshot().field("p").field("second")) == "x", "result by value"); '
            + receiver,
    }


def collect(name, selectors, statements):
    """Waits for one POST event of the function and checks it."""
    names = " ".join(f'--name "{selector}"' for selector in selectors)
    return (f'%collect {names} --phase POST --count 1 --timeout 40 --as got_{name}\n'
            f'{{ auto got = tracer.batch("got_{name}"); '
            f'if (got.size() < 1) throw std::runtime_error("no event: {name}"); '
            f"const auto& e = got.at(0); {statements} "
            f'std::cout << "CASE {name} VALUES_OK\\n"; }}\n')


def run_repl(args, root, env, script, label):
    """One REPL session attached to a fresh program; returns the transcript."""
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
            (root / f"{label}.script").write_text(script)
            (root / f"{label}.log").write_text(transcript)
            assert result.returncode == 0, f"{label}:\n{transcript[-6000:]}"
            assert target.poll() is None, f"the program stopped during {label}"
            return transcript
        finally:
            if target.poll() is None:
                target.terminate()
                target.wait(timeout=20)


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

    with tempfile.TemporaryDirectory(prefix="tracer-route-parity-") as path:
        root = Path(args.keep) if args.keep else Path(path)
        root.mkdir(parents=True, exist_ok=True)
        # The REPL keeps its history and caches in HOME.
        env["HOME"] = str(root / "home")
        (root / "home").mkdir(exist_ok=True)
        (root / "alt").mkdir(exist_ok=True)
        (root / "parity.hpp").write_text(HEADER)
        (root / "alt" / "parity.hpp").write_text(ALT_HEADER)
        (root / "library.cpp").write_text(LIBRARY)
        (root / "program.cpp").write_text(PROGRAM)
        (root / "interceptor.cpp").write_text(CALLBACK)
        flags = ["-std=gnu++17", "-g", "-O0", "-Wno-pedantic"]
        for command in (
                [args.compiler, *flags, "-fPIC", "-shared", "library.cpp", "-o", "libpar.so"],
                [args.compiler, *flags, "program.cpp", "-L.", "-lpar", "-pthread",
                 "-Wl,-rpath,$ORIGIN", "-o", "program"]):
            built = subprocess.run(command, cwd=root, capture_output=True, text=True)
            assert built.returncode == 0, built.stdout + built.stderr
        # %probe prepare reads the flags of the library from the directory it runs in.
        (root / "compile_commands.json").write_text(json.dumps([{
            "directory": str(root), "file": "library.cpp",
            "arguments": [args.compiler, *flags, "-fPIC", "-c", "library.cpp", "-o",
                          "library.o"]}]))

        header, callback = root / "parity.hpp", root / "interceptor.cpp"
        (root / "packages").mkdir(exist_ok=True)
        for route in ("direct", "prepared"):
            expected = checks(route == "prepared")
            script = PRELUDE
            for name, (function, _, _) in FUNCTIONS.items():
                if route == "prepared":
                    package = root / "packages" / name
                    shutil.rmtree(package, ignore_errors=True)
                    script += (f'%probe prepare "{signature(name, True)}" --include {header} '
                               f"--output {package}\n"
                               f'%probe inject "{signature(name, True)}" --callback {callback} '
                               f"--prepared {package} --prepared-mode require\n")
                else:
                    script += (f'%probe inject "{function}" --callback {callback} '
                               f"--include {header}\n")
            for name in FUNCTIONS:
                script += collect(name, (signature(name, False), signature(name, True)),
                                  expected[name])
            transcript = run_repl(args, root, env, script, route)
            for name in FUNCTIONS:
                assert f"CASE {name} VALUES_OK" in transcript, (route, name, transcript[-6000:])
            # Only the member that cannot be captured is reported as left out.
            notes = [line for line in transcript.splitlines() if "capture note:" in line]
            assert all("par::Guarded::lock_" in line for line in notes), (route, notes)

        # A header that lays two records out differently from the program: the probe installs,
        # and neither value is read.
        name = "layout"
        script = (PRELUDE +
                  f'%probe inject "par::use_layout" --callback {callback} '
                  f"--include {root / 'alt' / 'parity.hpp'}\n" +
                  collect(name, (signature(name, False), signature(name, True)),
                          'need(std::visit([](auto v) { return static_cast<long long>(v); }, '
                          'e.result_value()) == 1, "the function result"); '
                          'mismatch(e, 0, "member par::Swapped::a"); '
                          'mismatch(e, 1, "bits wide");'))
        transcript = run_repl(args, root, env, script, "layout-control")
        assert f"CASE {name} VALUES_OK" in transcript, transcript[-6000:]
    return 0


if __name__ == "__main__":
    sys.exit(main())
