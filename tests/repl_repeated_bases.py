"""Automatic capture of records that hold a base more than once (issue #179).

The descriptor and the generated codec both number the fields of a record by walking its base
subobjects. A non-virtual base is a subobject each time it occurs; a virtual base is one shared
subobject. The two used to disagree, so values landed on the wrong fields while the snapshot was
reported complete (direct route) or the install failed (prepared route).

One function takes every fixture record. It is probed once on each capture route:

  direct    %probe inject "rb::f_all" --callback ... --include rb.hpp
  prepared  %probe prepare "rb::f_all(const rb::Diamond3 &, ...)" --include rb.hpp --output DIR
            %probe inject ... --prepared DIR --prepared-mode require

and the decoded value of every field is checked by its name. A member of a base the record holds
more than once is named by its inheritance path (`rb::DLeft::DBase::b`); the others keep their
plain names. The number of fields of each snapshot is the number of fields of the descriptor.

The fixture is built by the compiler given with --compiler. With --require-gcc the test is skipped
(exit 77) unless it is a GCC, the toolchain the issue was reported on.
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
namespace rb {
struct DBase { int b = 0; };
struct DLeft : DBase { DLeft() { b = 11; } };
struct DRight : DBase { DRight() { b = 22; } };
struct Diamond3 : DLeft, DRight { int own = 33; };
struct VBase { int v = 7; };
struct VLeft : virtual VBase { int l = 11; };
struct VRight : virtual VBase { int r = 22; };
struct VDiamond : VLeft, VRight { int own = 33; };
struct MLeft : virtual DBase { MLeft() { b = 44; } };
struct Mixed : MLeft, DLeft { int own = 55; };
struct DMid : DLeft { DMid() { b = 99; } int m = 5; };
struct Deep4 : DMid, Diamond3 { int own2 = 77; };
struct HoldsDiamond { int pre = 1; Diamond3 d; int post = 2; };
int f_all(const Diamond3 &, const VDiamond &, const Mixed &, const Deep4 &, const HoldsDiamond &);
}
"""

LIBRARY = r"""#include "rb.hpp"
namespace rb {
__attribute__((noinline)) int f_all(const Diamond3 &a, const VDiamond &b, const Mixed &c,
                                    const Deep4 &d, const HoldsDiamond &e) {
  return a.own + b.own + c.own + d.own2 + e.pre;
}
}
"""

PROGRAM = r"""#include "rb.hpp"
#include <iostream>
#include <unistd.h>
int main() {
  std::cout << "ready" << std::endl;
  for (;;) {
    rb::Diamond3 a; rb::VDiamond b; rb::Mixed c; rb::Deep4 d; rb::HoldsDiamond e;
    if (rb::f_all(a, b, c, d, e) == 0) return 1;
    usleep(100000);
  }
}
"""

CALLBACK = "struct Interceptor {\n  void pre(const Call &) {}\n  void post(const Call &) {}\n};\n"

SELECTOR = ("rb::f_all(const rb::Diamond3 &, const rb::VDiamond &, const rb::Mixed &, "
            "const rb::Deep4 &, const rb::HoldsDiamond &)")

# Helpers the checks share, one statement per line for the REPL.
PRELUDE = r"""#include <stdexcept>
#include <string>
auto need = [](bool ok, const char* what) { if (!ok) throw std::runtime_error(what); };
auto fields = [](const tracer_repl::EventValue& value, std::size_t count, const char* what) { need(value.size() == count, what); };
"""

# Statements over `e`, the POST event, as one block. They throw on a wrong value, a missing field
# or a field the descriptor does not have.
CHECKS = r"""{ auto got = tracer.batch("got");
  if (got.size() < 1) throw std::runtime_error("no event");
  const auto& e = got.at(0);
  const auto diamond = e.argument_snapshot(0);
  need(!diamond.is_partial(), "diamond complete");
  fields(diamond, 3, "diamond fields");
  need(diamond.field("rb::DLeft::DBase::b").as<int>() == 11, "diamond left");
  need(diamond.field("rb::DRight::DBase::b").as<int>() == 22, "diamond right");
  need(diamond.field("own").as<int>() == 33, "diamond own");
  const auto virtual_diamond = e.argument_snapshot(1);
  need(!virtual_diamond.is_partial(), "virtual diamond complete");
  fields(virtual_diamond, 4, "virtual diamond fields");
  need(virtual_diamond.field("v").as<int>() == 7, "virtual base");
  need(virtual_diamond.field("l").as<int>() == 11, "virtual left");
  need(virtual_diamond.field("r").as<int>() == 22, "virtual right");
  need(virtual_diamond.field("own").as<int>() == 33, "virtual diamond own");
  const auto mixed = e.argument_snapshot(2);
  need(!mixed.is_partial(), "mixed complete");
  fields(mixed, 3, "mixed fields");
  need(mixed.field("rb::MLeft::DBase::b").as<int>() == 44, "mixed virtual");
  need(mixed.field("rb::DLeft::DBase::b").as<int>() == 11, "mixed non-virtual");
  need(mixed.field("own").as<int>() == 55, "mixed own");
  const auto deep = e.argument_snapshot(3);
  need(!deep.is_partial(), "deep complete");
  fields(deep, 6, "deep fields");
  need(deep.field("rb::DMid::DLeft::DBase::b").as<int>() == 99, "deep first");
  need(deep.field("m").as<int>() == 5, "deep middle");
  need(deep.field("rb::Diamond3::DLeft::DBase::b").as<int>() == 11, "deep left");
  need(deep.field("rb::Diamond3::DRight::DBase::b").as<int>() == 22, "deep right");
  need(deep.field("own").as<int>() == 33, "deep diamond own");
  need(deep.field("own2").as<int>() == 77, "deep own");
  const auto holder = e.argument_snapshot(4);
  need(!holder.is_partial(), "holder complete");
  fields(holder, 3, "holder fields");
  need(holder.field("pre").as<int>() == 1 && holder.field("post").as<int>() == 2, "holder members");
  const auto held = holder.field("d");
  fields(held, 3, "held fields");
  need(held.field("rb::DLeft::DBase::b").as<int>() == 11, "held left");
  need(held.field("rb::DRight::DBase::b").as<int>() == 22, "held right");
  need(held.field("own").as<int>() == 33, "held own");
  std::cout << "REPEATED_BASES VALUES_OK\n"; }
""".replace("\n  ", " ")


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

    with tempfile.TemporaryDirectory(prefix="tracer-repeated-bases-") as path:
        root = Path(args.keep) if args.keep else Path(path)
        root.mkdir(parents=True, exist_ok=True)
        # The REPL keeps its history and caches in HOME.
        env["HOME"] = str(root / "home")
        (root / "home").mkdir(exist_ok=True)
        (root / "rb.hpp").write_text(HEADER)
        (root / "library.cpp").write_text(LIBRARY)
        (root / "program.cpp").write_text(PROGRAM)
        (root / "interceptor.cpp").write_text(CALLBACK)
        flags = ["-std=gnu++17", "-g", "-O0", "-Wno-pedantic"]
        for command in (
                [args.compiler, *flags, "-fPIC", "-shared", "library.cpp", "-o", "librb.so"],
                [args.compiler, *flags, "program.cpp", "-L.", "-lrb", "-Wl,-rpath,$ORIGIN",
                 "-o", "program"]):
            built = subprocess.run(command, cwd=root, capture_output=True, text=True)
            assert built.returncode == 0, built.stdout + built.stderr
        # %probe prepare reads the flags of the library from the directory it runs in.
        (root / "compile_commands.json").write_text(json.dumps([{
            "directory": str(root), "file": "library.cpp",
            "arguments": [args.compiler, *flags, "-fPIC", "-c", "library.cpp", "-o",
                          "library.o"]}]))

        header, callback, package = root / "rb.hpp", root / "interceptor.cpp", root / "package"
        for route in ("direct", "prepared"):
            if route == "prepared":
                script = (f'%probe prepare "{SELECTOR}" --include {header} --output {package}\n'
                          f'%probe inject "{SELECTOR}" --callback {callback} '
                          f"--prepared {package} --prepared-mode require\n")
            else:
                script = f'%probe inject "rb::f_all" --callback {callback} --include {header}\n'
            script = (PRELUDE + script + "%collect --phase POST --count 1 --timeout 40 --as got\n" +
                      CHECKS)
            with subprocess.Popen([root / "program"], cwd=root, stdout=subprocess.PIPE,
                                  text=True) as target:
                try:
                    assert target.stdout and target.stdout.readline().strip() == "ready"
                    result = subprocess.run(
                        [args.repl, "--fail-fast", "--server", args.server, "--agent", args.agent,
                         "--attach", str(target.pid), "--timeout", "120"],
                        input=script + "%detach\n%quit\n", cwd=root, env=env,
                        capture_output=True, text=True, timeout=900)
                    transcript = result.stdout + result.stderr
                    (root / f"{route}.script").write_text(script)
                    (root / f"{route}.log").write_text(transcript)
                    assert result.returncode == 0, f"{route} route:\n{transcript[-6000:]}"
                    assert "REPEATED_BASES VALUES_OK" in transcript, (route, transcript[-6000:])
                    assert target.poll() is None, f"the program stopped on the {route} route"
                finally:
                    if target.poll() is None:
                        target.terminate()
                        target.wait(timeout=20)
    return 0


if __name__ == "__main__":
    sys.exit(main())
