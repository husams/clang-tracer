"""Automatic capture of the value types of the standard library (issue #176): std::chrono
durations and time points, std::complex, std::bitset, std::atomic, std::reference_wrapper,
std::function, std::error_code and std::error_condition, std::exception_ptr, std::thread::id,
std::filesystem::path and the arithmetic payloads of std::any.

Each case is one record passed by const reference to `int sv::f_<case>(const T&)` of a shared
library, which a small program calls in a loop. Every case runs on both capture routes:

  direct    %probe inject "sv::f_<case>" --callback ... --include sv.hpp
  prepared  %probe prepare "sv::f_<case>(const sv::T &)" --include sv.hpp --output DIR
            %probe inject ... --prepared DIR --prepared-mode require

A record holds many members, so that one probe checks many values. Checked for each: the probe
installs, the snapshot is complete, and the decoded values are the ones the program wrote,
through the generic reader (EventValue fields), through the typed conversions
(as<std::chrono::milliseconds>(), as<std::complex<double>>(), as<std::bitset<130>>()) and
through the record conversions `%cpp import` generates (argument_as<sv::Times>()).

  * A duration keeps its count, its sign, its representation and its period; a time point
    names its clock.
  * A bitset keeps every bit: leading zeroes, and bits above the 64th.
  * An atomic is loaded where the load is lock-free; one that is not is left out by name and
    the members beside it are captured.
  * A function wrapper and an error category are never called: the program counts the calls
    and stops if there is one. A mutex is never locked: the program holds it during the call.
  * A thread id compares equal to itself in two events and differs from another thread's.
  * A path keeps its bytes, which are not always UTF-8.
  * A mutex, a condition variable, a stream, a thread and a future have no value: they are left
    out by name, the record is PARTIAL and the members beside them are captured.
  * A value that is itself one of these types (an argument that is a duration, an error code or
    a path) is captured too.

The fixture is built by the compiler given with --compiler. With a GCC it is the toolchain the
issue was reported on; the test is skipped (exit 77) when --require-gcc is given and it is not one.
"""
import argparse
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile

SKIP = 77

HEADER = r"""#pragma once
#include <any>
#include <atomic>
#include <bitset>
#include <chrono>
#include <complex>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace sv {
struct Key { int a = 1; int b = 2; };
struct Wide { long a = 1, b = 2, c = 3; };
enum class Kind { off, on };

// Counts every call capture must never make: of a stored callable, of a virtual function of an
// error category. The program stops when it is not zero.
extern std::atomic<int> forbidden_calls;
const std::error_category &own_category();
extern const Key shared_key;
extern std::thread::id helper_thread;

struct Times {
  std::chrono::milliseconds d{1500};
  std::chrono::milliseconds negative{-1500};
  std::chrono::duration<double, std::ratio<60>> minutes{2.5};
  std::chrono::hours hours{3};
  std::chrono::duration<int, std::ratio<1, 30>> frames{-9};
  std::chrono::system_clock::time_point t{std::chrono::seconds(100)};
  std::chrono::steady_clock::time_point steady{std::chrono::nanoseconds(7)};
  std::chrono::time_point<std::chrono::system_clock, std::chrono::seconds> coarse{
      std::chrono::seconds(-5)};
  std::optional<std::chrono::seconds> timeout{std::chrono::seconds(30)};
  std::vector<std::chrono::milliseconds> laps{std::chrono::milliseconds(1),
                                              std::chrono::milliseconds(-2)};
};
struct Numbers {
  std::complex<double> c{1.0, 2.0};
  std::complex<float> cf{-0.5f, 0.25f};
  std::complex<long double> cl{1.5L, -1.5L};
  std::bitset<16> b{5};
  std::bitset<1> one{1};
  std::bitset<64> full{~0ULL};
  std::bitset<130> many;
  Numbers() { many.set(0); many.set(64); many.set(129); }
};
struct Atomics {
  std::atomic<int> a{5};
  std::atomic<bool> flag{true};
  std::atomic<long long> wide{-7};
  std::atomic<unsigned char> small{200};
  std::atomic<Kind> kind{Kind::on};
  std::atomic<double> real{2.5};
  int after = 9;
};
// An atomic of three words is not lock-free: loading it would take a lock of the target.
struct AtomicControl {
  std::atomic<Wide> blocked{Wide{}};
  int after = 9;
};
struct Handles {
  int target = 5;
  std::atomic<int *> watched{&target};
  std::reference_wrapper<int> r{target};
  std::reference_wrapper<const Key> key_ref{shared_key};
  std::function<int(int)> f{[](int v) { ++forbidden_calls; return v; }};
  std::function<void(const Key &)> none;
  std::error_code e{std::make_error_code(std::errc::invalid_argument)};
  std::error_code sys{5, std::system_category()};
  std::error_code own{7, own_category()};
  std::error_code own_again{8, own_category()};
  std::error_condition cond{std::errc::timed_out};
  std::exception_ptr ex;
  std::exception_ptr thrown{std::make_exception_ptr(std::runtime_error("boom"))};
  std::thread::id none_id;
  std::thread::id id{std::this_thread::get_id()};
  std::thread::id same{std::this_thread::get_id()};
  std::thread::id other{helper_thread};
  std::filesystem::path p{"/tmp/x"};
  std::filesystem::path raw{"/tmp/\xff\xfe"};
  std::filesystem::path empty;
};
struct Anys {
  std::any i{5};
  std::any d{1.5};
  std::any f{2.5f};
  std::any l{-7L};
  std::any u{~0ULL};
  std::any c{'x'};
  std::any flag{true};
  std::any s{std::string("text")};
  std::any none;
  std::any rec{Key{}};
};
// Members with no value to copy. The program holds `m` while the function runs.
struct Opaque {
  int guarded = 5;
  mutable std::mutex m;
  std::condition_variable cv;
  int id = 5;
  std::ostringstream out;
  std::thread worker;
  std::future<int> result;
  int after = 9;
};

#define SV_CASES(X)                                                                        \
  X(times, Times) X(numbers, Numbers) X(atomics, Atomics) X(atomic_control, AtomicControl) \
  X(handles, Handles) X(anys, Anys) X(opaque, Opaque)
#define SV_DECLARE(name, Type) int f_##name(const Type &value);
SV_CASES(SV_DECLARE)
#undef SV_DECLARE
// Values that are themselves standard value types.
int f_root_duration(const std::chrono::milliseconds &value);
int f_root_error(const std::error_code &value);
int f_root_path(const std::filesystem::path &value);
}
"""

LIBRARY = r"""#include "sv.hpp"
namespace sv {
std::atomic<int> forbidden_calls{0};
const Key shared_key{};
std::thread::id helper_thread;
namespace {
struct OwnCategory final : std::error_category {
  const char *name() const noexcept override { ++forbidden_calls; return "own"; }
  std::string message(int) const override { ++forbidden_calls; return "own"; }
};
}
const std::error_category &own_category() {
  static const OwnCategory category;
  return category;
}
__attribute__((noinline)) int touch(const void *p) { return p != nullptr; }
#define SV_DEFINE(name, Type) \
  __attribute__((noinline)) int f_##name(const Type &value) { return touch(&value); }
SV_CASES(SV_DEFINE)
__attribute__((noinline)) int f_root_duration(const std::chrono::milliseconds &value) {
  return touch(&value);
}
__attribute__((noinline)) int f_root_error(const std::error_code &value) { return touch(&value); }
__attribute__((noinline)) int f_root_path(const std::filesystem::path &value) {
  return touch(&value);
}
}
"""

PROGRAM = r"""#include "sv.hpp"
#include <iostream>
#include <unistd.h>
int main() {
  std::atomic<bool> stop{false};
  std::thread helper([&] { while (!stop) usleep(10000); });
  sv::helper_thread = helper.get_id();
  std::cout << "ready" << std::endl;
  int status = 0;
  while (!status) {
    { sv::Times value; if (sv::f_times(value) != 1) status = 1; }
    { sv::Numbers value; if (sv::f_numbers(value) != 1) status = 1; }
    { sv::Atomics value; if (sv::f_atomics(value) != 1) status = 1; }
    { sv::AtomicControl value; if (sv::f_atomic_control(value) != 1) status = 1; }
    { sv::Handles value; if (sv::f_handles(value) != 1) status = 1; }
    { sv::Anys value; if (sv::f_anys(value) != 1) status = 1; }
    {
      // Capture runs while the mutex is held: it must not try to lock it.
      sv::Opaque value;
      std::lock_guard<std::mutex> hold(value.m);
      if (sv::f_opaque(value) != 1) status = 1;
    }
    { std::chrono::milliseconds value{-250}; if (sv::f_root_duration(value) != 1) status = 1; }
    { std::error_code value{7, sv::own_category()}; if (sv::f_root_error(value) != 1) status = 1; }
    { std::filesystem::path value{"/var/log/x"}; if (sv::f_root_path(value) != 1) status = 1; }
    if (sv::forbidden_calls.load() != 0) status = 2;
    usleep(100000);
  }
  stop = true;
  helper.join();
  return status;
}
"""

CALLBACK = "struct Interceptor {\n  void pre(const Call &) {}\n  void post(const Call &) {}\n};\n"

# Helpers the checks share. `le` reads a little-endian integer out of captured bytes.
PRELUDE = r"""#include <cmath>
#include <stdexcept>
#include <string>
auto need = [](bool ok, const char* what) { if (!ok) throw std::runtime_error(what); };
auto le = [](const std::string& bytes, std::size_t offset, std::size_t count) { unsigned long long value = 0; for (std::size_t i = 0; i < count; ++i) value |= static_cast<unsigned long long>(static_cast<unsigned char>(bytes.at(offset + i))) << (8 * i); return value; };
auto text = [](const tracer_repl::EventValue& value) { return value.as<std::string>(); };
auto num = [](const tracer_repl::EventValue& value, const char* name) { return value.field(name).as<long long>(); };
auto address = [](const tracer_repl::EventValue& value, const char* name) { return value.field(name).as<unsigned long long>(); };
auto complete = [](const tracer_repl::EventValue& value) { need(!value.is_partial(), "the record was expected to be captured whole"); };
auto left_out = [](const tracer_repl::EventValue& a, const char* member, const char* reason) { const auto found = a.unavailable().find(member); need(a.is_partial() && found != a.unavailable().end(), "the member was expected to be left out"); if (found->second.find(reason) == std::string::npos) throw std::runtime_error(std::string("unexpected reason for ") + member + ": " + found->second); };
auto root_event = [](const auto& events, const char* prefix) { for (std::size_t i = events.size(); i-- > 0;) if (events.at(i).function_name().rfind(prefix, 0) == 0) return events.at(i); throw std::runtime_error(std::string("no event of ") + prefix); };
"""


def checks(machine):
    """{case: C++ statements over `e`, the POST event, and `got`, the events collected}.
    Statements throw on a wrong value."""
    x86 = machine in ("x86_64", "AMD64")
    char_field = "signed_value" if x86 else "unsigned_value"
    return {
        "times":
            'const auto a = e.argument_snapshot(0); complete(a); const auto d = a.field("d"); '
            'need(d.cpp_type().rfind("std::chrono::duration<", 0) == 0, "duration type"); '
            'need(num(d, "count") == 1500 && num(d, "period_num") == 1 && '
            'num(d, "period_den") == 1000, "duration"); '
            'need(d.as<std::chrono::milliseconds>() == std::chrono::milliseconds(1500), '
            '"typed duration"); '
            'bool refused = false; try { (void)d.as<std::chrono::seconds>(); } '
            'catch (const std::invalid_argument&) { refused = true; } need(refused, "period"); '
            'need(num(a.field("negative"), "count") == -1500 && '
            'a.field("negative").as<std::chrono::milliseconds>().count() == -1500, "negative"); '
            'const auto m = a.field("minutes"); '
            'need(m.field("count").as<double>() == 2.5 && num(m, "period_num") == 60 && '
            'num(m, "period_den") == 1, "floating-point count and a period of a minute"); '
            'need(num(a.field("hours"), "period_num") == 3600 && '
            'a.field("hours").as<std::chrono::hours>().count() == 3, "hours"); '
            'need(a.field("frames").field("count").as<int>() == -9 && '
            'num(a.field("frames"), "period_num") == 1 && '
            'num(a.field("frames"), "period_den") == 30, "non-default period"); '
            'const auto t = a.field("t"); using Clock = std::chrono::system_clock; '
            'need(t.cpp_type().rfind("std::chrono::time_point<", 0) == 0 && '
            'text(t.field("clock")) == "std::chrono::system_clock", "clock"); '
            'need(t.as<Clock::time_point>() == Clock::time_point(std::chrono::seconds(100)) && '
            'std::chrono::duration_cast<std::chrono::seconds>('
            't.as<Clock::time_point>().time_since_epoch()).count() == 100, "100 s"); '
            'const auto steady = a.field("steady"); '
            'need(text(steady.field("clock")) == "std::chrono::steady_clock" && '
            'num(steady.field("time_since_epoch"), "count") == 7, "steady clock"); '
            'const auto coarse = a.field("coarse").field("time_since_epoch"); '
            'need(num(coarse, "count") == -5 && num(coarse, "period_den") == 1, "coarse"); '
            'need(a.field("timeout").as<std::optional<std::chrono::seconds>>() == '
            'std::chrono::seconds(30), "optional duration"); '
            'need(a.field("laps").size() == 2 && num(a.field("laps").at(1), "count") == -2, '
            '"durations in a vector"); '
            'const auto v = e.argument_as<sv::Times>(0); '
            'need(v.d == std::chrono::milliseconds(1500) && '
            'v.negative == std::chrono::milliseconds(-1500) && v.minutes.count() == 2.5 && '
            'v.hours == std::chrono::hours(3) && v.frames.count() == -9 && '
            'v.t == Clock::time_point(std::chrono::seconds(100)) && '
            'v.steady.time_since_epoch() == std::chrono::nanoseconds(7) && '
            'v.coarse.time_since_epoch() == std::chrono::seconds(-5) && v.timeout && '
            '*v.timeout == std::chrono::seconds(30) && v.laps.size() == 2 && '
            'v.laps[1] == std::chrono::milliseconds(-2), "typed times");',
        "numbers":
            'const auto a = e.argument_snapshot(0); complete(a); const auto c = a.field("c"); '
            'need(c.cpp_type() == "std::complex<double>" && c.field("real").as<double>() == 1.0 '
            '&& c.field("imag").as<double>() == 2.0 && '
            'c.as<std::complex<double>>() == std::complex<double>(1.0, 2.0), "complex"); '
            'need(a.field("cf").as<std::complex<float>>() == std::complex<float>(-0.5f, 0.25f), '
            '"complex float"); '
            'need(a.field("cl").as<std::complex<long double>>() == '
            'std::complex<long double>(1.5L, -1.5L), "complex long double"); '
            'const auto b = a.field("b"); '
            'need(b.cpp_type() == "std::bitset<16>" && num(b, "size") == 16 && '
            'text(b.field("bytes")).size() == 2 && le(text(b.field("bytes")), 0, 2) == 5 && '
            'num(b, "value") == 5, "bitset"); '
            'need(b.as<std::bitset<16>>() == std::bitset<16>(5) && '
            'b.as<std::bitset<16>>().to_string() == "0000000000000101", "leading zeroes"); '
            'need(a.field("one").as<std::bitset<1>>().test(0) && num(a.field("one"), "size") == 1 '
            '&& text(a.field("one").field("bytes")).size() == 1, "one bit"); '
            'need(a.field("full").field("value").as<unsigned long long>() == ~0ULL && '
            'a.field("full").as<std::bitset<64>>().all(), "64 bits"); '
            'const auto many = a.field("many"); const auto bits = many.as<std::bitset<130>>(); '
            'need(num(many, "size") == 130 && text(many.field("bytes")).size() == 17 && '
            'bits.count() == 3 && bits.test(0) && bits.test(64) && bits.test(129), "130 bits"); '
            'need(many.fields().count("value") == 0, "no number above 64 bits"); '
            'const auto v = e.argument_as<sv::Numbers>(0); '
            'need(v.c == std::complex<double>(1.0, 2.0) && '
            'v.cf == std::complex<float>(-0.5f, 0.25f) && '
            'v.cl == std::complex<long double>(1.5L, -1.5L) && v.b == std::bitset<16>(5) && '
            'v.one.test(0) && v.full.all() && v.many.count() == 3 && v.many.test(129), '
            '"typed numbers");',
        "atomics":
            'const auto a = e.argument_snapshot(0); complete(a); '
            'need(a.field("a").as<int>() == 5 && a.field("flag").as<bool>() && '
            'a.field("wide").as<long long>() == -7 && a.field("small").as<int>() == 200 && '
            'a.field("kind").as<int>() == 1 && a.field("real").as<double>() == 2.5 && '
            'a.field("after").as<int>() == 9, "atomics");',
        "atomic_control":
            'const auto a = e.argument_snapshot(0); '
            'left_out(a, "blocked", "std::atomic is loaded only where it holds a lock-free scalar"); '
            'need(a.field("after").as<int>() == 9, "the member after the atomic");',
        "handles":
            'const auto a = e.argument_snapshot(0); complete(a); '
            'need(a.field("target").as<int>() == 5, "target"); '
            'need(address(a, "r") != 0 && address(a, "r") == address(a, "watched"), '
            '"a reference wrapper and an atomic pointer to one object"); '
            'need(address(a, "key_ref") != 0 && address(a, "key_ref") != address(a, "r"), '
            '"another referent"); '
            'const auto f = a.field("f"); '
            'need(f.cpp_type() == "std::function<int (int)>" && !f.field("empty").as<bool>() && '
            'text(f.field("signature")) == "int (int)" && '
            'text(f.field("target_type")) == "unavailable", "function"); '
            'const auto none = a.field("none"); '
            'need(none.field("empty").as<bool>() && '
            'text(none.field("signature")) == "void (const sv::Key &)" && '
            'text(none.field("target_type")).empty(), "empty function"); '
            'const auto ec = a.field("e"); '
            'need(ec.cpp_type() == "std::error_code" && ec.field("value").as<int>() == 22 && '
            'text(ec.field("category")) == "generic" && address(ec, "category_address") != 0, '
            '"error code"); '
            'need(a.field("sys").field("value").as<int>() == 5 && '
            'text(a.field("sys").field("category")) == "system" && '
            'address(a.field("sys"), "category_address") != address(ec, "category_address"), '
            '"system category"); '
            'const auto own = a.field("own"), again = a.field("own_again"); '
            'need(own.field("value").as<int>() == 7 && again.field("value").as<int>() == 8 && '
            'text(own.field("category")) == "unknown" && '
            'address(own, "category_address") == address(again, "category_address") && '
            'address(own, "category_address") != address(ec, "category_address") && '
            'address(own, "category_address") != 0, "category of the program"); '
            'const auto cond = a.field("cond"); '
            'need(cond.cpp_type() == "std::error_condition" && '
            'cond.field("value").as<int>() == 110 && text(cond.field("category")) == "generic", '
            '"error condition"); '
            'need(a.field("ex").cpp_type() == "std::exception_ptr" && '
            'a.field("ex").field("null").as<bool>() && !a.field("thrown").field("null").as<bool>(), '
            '"exception pointers"); '
            'const auto id = a.field("id"); const auto bytes = text(id.field("bytes")); '
            'need(id.cpp_type() == "std::thread::id" && id.field("is_thread").as<bool>() && '
            'bytes.size() == sizeof(std::thread::id), "thread id"); '
            'need(!a.field("none_id").field("is_thread").as<bool>() && '
            'text(a.field("none_id").field("bytes")) != bytes, "no thread"); '
            'need(text(a.field("same").field("bytes")) == bytes, "equal thread ids"); '
            'need(a.field("other").field("is_thread").as<bool>() && '
            'text(a.field("other").field("bytes")) != bytes, "another thread"); '
            'const auto later = got.at(1).argument_snapshot(0); '
            'need(text(later.field("id").field("bytes")) == bytes && '
            'text(later.field("other").field("bytes")) == text(a.field("other").field("bytes")), '
            '"thread ids are stable between events"); '
            'need(text(a.field("p")) == "/tmp/x" && text(a.field("empty")).empty(), "path"); '
            'need(text(a.field("raw")) == std::string("/tmp/") + char(0xff) + char(0xfe), '
            '"path bytes that are not UTF-8");',
        "anys":
            'const auto a = e.argument_snapshot(0); complete(a); '
            'const auto kind = [&](const char* name) { return text(a.field(name).field("kind")); }; '
            'need(kind("i") == "int" && a.field("i").field("int_value").as<int>() == 5, "int"); '
            'need(kind("d") == "double" && a.field("d").field("float_value").as<double>() == 1.5, '
            '"double"); '
            'need(kind("f") == "float" && a.field("f").field("float_value").as<double>() == 2.5, '
            '"float"); '
            'need(kind("l") == "long" && num(a.field("l"), "signed_value") == -7, "long"); '
            'need(kind("u") == "unsigned long long" && '
            'address(a.field("u"), "unsigned_value") == ~0ULL, "unsigned long long"); '
            f'need(kind("c") == "char" && num(a.field("c"), "{char_field}") == \'x\', "char"); '
            'need(kind("flag") == "bool" && a.field("flag").field("bool_value").as<bool>(), '
            '"bool"); '
            'need(kind("s") == "string" && text(a.field("s").field("string_value")) == "text", '
            '"string"); '
            'need(kind("none") == "empty", "empty"); '
            'need(kind("rec") == "opaque" && '
            'text(a.field("rec").field("type_name")).find("Key") != std::string::npos, '
            '"a payload of a record type is opaque and named");',
        "opaque":
            'const auto a = e.argument_snapshot(0); '
            'left_out(a, "m", "unsupported standard type: std::mutex"); '
            'left_out(a, "cv", "unsupported standard type: std::condition_variable"); '
            'left_out(a, "out", "std::basic_ostringstream"); '
            'left_out(a, "worker", "unsupported standard type: std::thread"); '
            'left_out(a, "result", "std::future"); '
            'need(a.field("guarded").as<int>() == 5 && a.field("id").as<int>() == 5 && '
            'a.field("after").as<int>() == 9 && a.unavailable().size() == 5, '
            '"the members beside the ones left out");',
    }


# Values that are themselves standard value types: the function, its parameter and the checks
# over `a`, the snapshot of the argument.
ROOTS = (
    ("f_root_duration", "const std::chrono::milliseconds &",
     'need(num(a, "count") == -250 && num(a, "period_den") == 1000 && '
     'a.as<std::chrono::milliseconds>() == std::chrono::milliseconds(-250), "root duration");'),
    ("f_root_error", "const std::error_code &",
     'need(a.field("value").as<int>() == 7 && text(a.field("category")) == "unknown", '
     '"root error code");'),
    ("f_root_path", "const std::filesystem::path &", 'need(text(a) == "/var/log/x", "root path");'),
)

TYPES = {
    "times": "Times", "numbers": "Numbers", "atomics": "Atomics",
    "atomic_control": "AtomicControl", "handles": "Handles", "anys": "Anys", "opaque": "Opaque",
}
# Records the REPL maps to local values: `%cpp import` writes their conversions, which
# Event::argument_as<T>() then uses.
MAPPED = ("Times", "Numbers")
# The events a check reads: two of `handles`, to compare thread ids between events.
EVENTS = {"handles": 2}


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
    expected = checks(platform.machine())
    assert set(expected) == set(TYPES)

    with tempfile.TemporaryDirectory(prefix="tracer-std-values-") as path:
        root = Path(args.keep) if args.keep else Path(path)
        root.mkdir(parents=True, exist_ok=True)
        # The REPL keeps its history and caches in HOME.
        env["HOME"] = str(root / "home")
        (root / "home").mkdir(exist_ok=True)
        (root / "sv.hpp").write_text(HEADER)
        (root / "library.cpp").write_text(LIBRARY)
        (root / "program.cpp").write_text(PROGRAM)
        (root / "interceptor.cpp").write_text(CALLBACK)
        flags = ["-std=gnu++17", "-g", "-O0", "-Wno-pedantic"]
        # std::filesystem is a separate archive of libstdc++ before GCC 9.
        archive = subprocess.run([args.compiler, "-print-file-name=libstdc++fs.a"],
                                 capture_output=True, text=True).stdout.strip()
        filesystem = ["-lstdc++fs"] if os.path.isabs(archive) and os.path.exists(archive) else []
        for command in (
                [args.compiler, *flags, "-fPIC", "-shared", "library.cpp", "-o", "libsv.so",
                 *filesystem],
                [args.compiler, *flags, "program.cpp", "-L.", "-lsv", "-pthread",
                 "-Wl,-rpath,$ORIGIN", "-o", "program", *filesystem]):
            built = subprocess.run(command, cwd=root, capture_output=True, text=True)
            assert built.returncode == 0, built.stdout + built.stderr
        # %probe prepare reads the flags of the library from the directory it runs in.
        (root / "compile_commands.json").write_text(json.dumps([{
            "directory": str(root), "file": "library.cpp",
            "arguments": [args.compiler, *flags, "-fPIC", "-c", "library.cpp", "-o",
                          "library.o"]}]))

        header, callback = root / "sv.hpp", root / "interceptor.cpp"
        (root / "packages").mkdir(exist_ok=True)
        for route in ("direct", "prepared"):
            script = (f'%cpp import "{header}" '
                      + " ".join(f"--type sv::{name}" for name in MAPPED) + "\n" + PRELUDE)
            # Values that are themselves standard value types come first, while theirs are the
            # only probes of the session. On the direct route the name of such an event spells
            # the type the way the compiler of the fixture does, so the events are found by
            # their prefix in everything the session receives for a few seconds.
            for name, parameter, _ in ROOTS:
                if route == "prepared":
                    selector, package = f"sv::{name}({parameter})", root / "packages" / name
                    script += (f'%probe prepare "{selector}" --include {header} --output {package}\n'
                               f'%probe inject "{selector}" --callback {callback} '
                               f"--prepared {package} --prepared-mode require\n")
                else:
                    script += (f'%probe inject "sv::{name}" --callback {callback} '
                               f"--include {header}\n")
            script += "%collect --phase POST --count 100000 --timeout 6 --as got_roots\n"
            for name, _, statements in ROOTS:
                script += (
                    f'{{ const auto e = root_event(tracer.batch("got_roots"), "sv::{name}("); '
                    f"const auto a = e.argument_snapshot(0); complete(a); {statements} "
                    f'std::cout << "CASE {name} VALUES_OK\\n"; }}\n')
            for name in TYPES:
                selector = f"sv::f_{name}"
                if route == "prepared":
                    selector += f"(const sv::{TYPES[name]} &)"
                    package = root / "packages" / name
                    script += (f'%probe prepare "{selector}" --include {header} --output {package}\n'
                               f'%probe inject "{selector}" --callback {callback} '
                               f"--prepared {package} --prepared-mode require\n")
                else:
                    script += (f'%probe inject "{selector}" --callback {callback} '
                               f"--include {header}\n")
                # An event carries the demangled name on the direct route and the selector of
                # the package on the prepared one.
                count = EVENTS.get(name, 1)
                script += (
                    f'%collect --name "sv::f_{name}(const sv::{TYPES[name]}&)" '
                    f'--name "sv::f_{name}(const sv::{TYPES[name]} &)" --phase POST '
                    f"--count {count} --timeout 40 --as got_{name}\n"
                    f'{{ auto got = tracer.batch("got_{name}"); '
                    f'if (got.size() < {count}) throw std::runtime_error("no event: {name}"); '
                    f"const auto& e = got.at(0); {expected[name]} "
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
                    for name in [*TYPES, *(name for name, _, _ in ROOTS)]:
                        assert f"CASE {name} VALUES_OK" in transcript, (route, name,
                                                                         transcript[-6000:])
                    # The members left out are reported when the probe is installed.
                    assert "member sv::AtomicControl::blocked of type" in transcript, \
                        transcript[-6000:]
                    # A stored callable or a category of the program was called, or a call
                    # returned something else, if the program is gone.
                    assert target.poll() is None, \
                        f"the program stopped on the {route} route: {target.returncode}"
                finally:
                    if target.poll() is None:
                        target.terminate()
                        target.wait(timeout=20)
    return 0


if __name__ == "__main__":
    sys.exit(main())
