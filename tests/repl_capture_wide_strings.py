"""Automatic capture of wide strings and views (issue #177).

A std::wstring, std::u16string, std::u32string and a std::wstring_view, std::u16string_view or
std::u32string_view member used to make the whole argument UNSUPPORTED, with a reason that was
about something else (the character type of a string, or shared state for a view). They are now
captured as a record of their code units, exactly as stored (`encoding`, `unit_bytes`, `units`,
`size`), and a string that cannot be captured is reported with the real reason and the member.

The program passes records by const reference to functions of a shared library, in a loop. Each
case is one function; the checks run in the REPL through the C++ event API, on both capture
routes:

  direct    %probe inject "ws::f_<case>" --callback ... --include ws.hpp
  prepared  %probe prepare "ws::f_<case>(const ws::T &)" --include ws.hpp --output DIR
            %probe inject ... --prepared DIR --prepared-mode require

  all        one record with every kind of value: the three string types (ASCII, non-ASCII, a
             supplementary character, an embedded NUL, empty, an unpaired surrogate, UTF-32 values
             that are not characters), the three views, and wide strings in a vector, an optional,
             a map value and an unordered_set. Exact code units, text(), cpp_type(), size and
             unit_bytes are compared, and the typed conversions of the containers. The program
             overwrites everything after the call, so a value read later is the event's own copy.
  plain      a record with wide members that `%cpp import` maps: argument_as<ws::Plain>(0).
  long       a wide string above the root string limit: LIMIT_EXCEEDED, with the bytes named.
  allocator  a record with a custom-allocator string beside an int is COMPLETE, the string
             with its exact text (issue #174).
  odd        a record with a custom-traits string beside an int is PARTIAL
             and says why, naming the member; a record with only that member is UNSUPPORTED with
             the same reason.
  follow     (prepared route only) a pointer member to a record with wide strings, followed with
             a small --string-bytes: the copy holds whole code units, `size` is the source's, and
             the note names the option.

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
#include <cstddef>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace ws {
inline std::u16string units16(std::initializer_list<unsigned> units) {
  std::u16string text;
  for (const auto unit : units) text.push_back(static_cast<char16_t>(unit));
  return text;
}
inline std::u32string units32(std::initializer_list<unsigned> units) {
  std::u32string text;
  for (const auto unit : units) text.push_back(static_cast<char32_t>(unit));
  return text;
}

// A string that is not text: units a decoder would refuse, kept as they are.
struct All {
  int tag = 42;
  std::string narrow = "plain";
  std::wstring wide_ascii = L"wide";
  std::wstring wide_text = L"wé \U0001F600";
  std::wstring wide_nul = std::wstring(L"a\0b", 3);
  std::u16string u16_ascii = u"hello";
  std::u16string u16_bmp = u"café 中";
  std::u16string u16_supplementary = u"a\U0001F600b";
  std::u16string u16_nul = std::u16string(u"a\0b", 3);
  std::u16string u16_empty;
  std::u16string u16_high = units16({0xD800, 'x'});
  std::u16string u16_low = units16({'x', 0xDC00});
  std::u32string u32_ascii = U"hello";
  std::u32string u32_supplementary = U"a\U0001F600b";
  std::u32string u32_nul = std::u32string(U"a\0b", 3);
  std::u32string u32_empty;
  std::u32string u32_invalid = units32({0x110000, 0xD800, 'x'});
  std::wstring_view wide_view;
  std::u16string_view u16_view;
  std::u32string_view u32_view;
  std::vector<std::u16string> vec{u"one", u"t\U0001F600o"};
  std::optional<std::wstring> maybe = std::wstring(L"maybe");
  std::map<int, std::u32string> by_number{{1, U"first"}, {2, U"s\U0001F600"}};
  std::unordered_set<std::u16string> hashed{u"only"};
};
// Replaces every string of the record, so that a snapshot taken later would not match.
void overwrite(All &value);

struct Plain {
  std::wstring w = L"plain é";
  std::u16string u = u"a\U0001F600b";
  std::u32string v = U"v\U0001F600";
  std::vector<std::u16string> many{u"x", u"y中"};
  int tag = 5;
};
struct Long { int tag = 1; std::u16string text = std::u16string(3000, u'x'); };

template <class T> struct Arena {
  using value_type = T;
  Arena() = default;
  template <class U> Arena(const Arena<U> &) {}
  T *allocate(std::size_t n) { return std::allocator<T>().allocate(n); }
  void deallocate(T *p, std::size_t n) { std::allocator<T>().deallocate(p, n); }
  bool operator==(const Arena &) const { return true; }
  bool operator!=(const Arena &) const { return false; }
};
using ArenaString = std::basic_string<char, std::char_traits<char>, Arena<char>>;
// An allocator that holds state: the capture reads the string, the typed conversion has no
// allocator to make.
template <class T> struct Pool {
  using value_type = T;
  int id = 0;
  Pool() = default;
  template <class U> Pool(const Pool<U> &other) : id(other.id) {}
  T *allocate(std::size_t n) { return std::allocator<T>().allocate(n); }
  void deallocate(T *p, std::size_t n) { std::allocator<T>().deallocate(p, n); }
  bool operator==(const Pool &) const { return true; }
  bool operator!=(const Pool &) const { return false; }
};
template <class T> struct Traits : std::char_traits<T> {};
using OddString = std::basic_string<char, Traits<char>>;
using ArenaWide = std::basic_string<char16_t, std::char_traits<char16_t>, Arena<char16_t>>;
struct StringAlloc { int keep = 7; ArenaString text{"arena"}; ArenaWide wide{u"w\U0001F600"}; };
struct Partial { int keep = 7; OddString text{"odd"}; };
struct OnlyOdd { OddString s{"odd"}; };
// Records the REPL cannot map to a local value, and why.
struct HoldsView { std::u16string_view view; };
struct HoldsPool { std::basic_string<char, std::char_traits<char>, Pool<char>> s; };
struct HoldsArena { ArenaString s; };

struct Node {
  std::u16string label = u"a\U0001F600b";
  std::u32string wide = U"xyz";
};
struct Holder { int id = 1; const Node *node = nullptr; };

int f_all(const All &value);
int f_plain(const Plain &value);
int f_long(const Long &value);
int f_allocator(const StringAlloc &value);
int f_odd(const Partial &partial, const OnlyOdd &only);
int f_follow(const Holder &value);
}
"""

LIBRARY = r"""#include "ws.hpp"
namespace ws {
__attribute__((noinline)) int touch(const void *p) { return p != nullptr; }
void overwrite(All &value) {
  value.narrow = "overwritten";
  value.wide_ascii = L"overwritten";
  value.wide_text = L"overwritten";
  value.wide_nul = L"overwritten";
  value.u16_ascii = u"overwritten";
  value.u16_bmp = u"overwritten";
  value.u16_supplementary = u"overwritten";
  value.u16_nul = u"overwritten";
  value.u16_empty = u"overwritten";
  value.u16_high = u"overwritten";
  value.u16_low = u"overwritten";
  value.u32_ascii = U"overwritten";
  value.u32_supplementary = U"overwritten";
  value.u32_nul = U"overwritten";
  value.u32_empty = U"overwritten";
  value.u32_invalid = U"overwritten";
  value.vec.assign(5, u"overwritten");
  value.maybe.reset();
  value.by_number.clear();
  value.hashed = {u"overwritten"};
}
__attribute__((noinline)) int f_all(const All &value) { return touch(&value); }
__attribute__((noinline)) int f_plain(const Plain &value) { return touch(&value); }
__attribute__((noinline)) int f_long(const Long &value) { return touch(&value); }
__attribute__((noinline)) int f_allocator(const StringAlloc &value) { return touch(&value); }
__attribute__((noinline)) int f_odd(const Partial &partial, const OnlyOdd &only) {
  return touch(&partial) + touch(&only) - 1;
}
__attribute__((noinline)) int f_follow(const Holder &value) { return touch(&value); }
}
"""

PROGRAM = r"""#include "ws.hpp"
#include <iostream>
#include <unistd.h>
int main() {
  std::cout << "ready" << std::endl;
  for (;;) {
    // A fresh record on the heap each time, and the views over buffers that are overwritten.
    auto all = std::make_unique<ws::All>();
    std::wstring wide_backing = L"borrowed \U0001F600";
    std::u16string u16_backing = u"borrowed \U0001F600";
    std::u32string u32_backing = U"borrowed \U0001F600";
    all->wide_view = wide_backing;
    all->u16_view = u16_backing;
    all->u32_view = u32_backing;
    if (ws::f_all(*all) != 1) return 1;
    ws::overwrite(*all);
    wide_backing.assign(wide_backing.size(), L'?');
    u16_backing.assign(u16_backing.size(), u'?');
    u32_backing.assign(u32_backing.size(), U'?');
    all.reset();
    ws::Plain plain;
    if (ws::f_plain(plain) != 1) return 1;
    ws::Long long_text;
    if (ws::f_long(long_text) != 1) return 1;
    ws::StringAlloc arena;
    if (ws::f_allocator(arena) != 1) return 1;
    ws::Partial partial;
    ws::OnlyOdd only;
    if (ws::f_odd(partial, only) != 1) return 1;
    ws::Node node;
    ws::Holder holder;
    holder.node = &node;
    if (ws::f_follow(holder) != 1) return 1;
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
auto u16 = [](std::initializer_list<unsigned> v) { std::u16string s; for (auto u : v) s.push_back(static_cast<char16_t>(u)); return s; };
auto u32 = [](std::initializer_list<unsigned> v) { std::u32string s; for (auto u : v) s.push_back(static_cast<char32_t>(u)); return s; };
auto wide_is = [](const tracer_repl::EventValue& v, const char* type, const char* encoding, unsigned unit_bytes, std::size_t size, const std::string& name) { need(v.cpp_type() == type, name + ": type " + v.cpp_type()); need(v.is_string(), name + ": is_string"); need(v.field("encoding").as<std::string>() == encoding, name + ": encoding"); need(v.field("unit_bytes").as<unsigned>() == unit_bytes, name + ": unit_bytes"); need(v.field("size").as<std::size_t>() == size, name + ": size " + std::to_string(v.field("size").as<std::size_t>())); need(v.field("units").as<std::string>().size() == size * unit_bytes, name + ": units"); };
auto refuses = [](auto call, const char* part, const std::string& name) { try { call(); } catch (const std::invalid_argument& error) { need(has(error.what(), part), name + ": " + error.what()); return; } need(false, name + ": was not refused"); };
"""

REPLACEMENT = r'"\xef\xbf\xbd"'


def all_checks(wchar_encoding):
    """Statements over `e`, the POST event of f_all."""
    w = wchar_encoding
    return " ".join([
        'const auto a = e.argument_snapshot(0);',
        'need(!a.is_partial() && a.field("tag").as<int>() == 42, "the record is whole");',
        'need(a.field("narrow").as<std::string>() == "plain" && a.field("narrow").text() == "plain" '
        '&& a.field("narrow").is_string(), "a narrow string keeps its form");',
        # std::wstring: the width is the target's wchar_t.
        f'wide_is(a.field("wide_ascii"), "std::wstring", "{w}", sizeof(wchar_t), 4, "wide_ascii");',
        'need(a.field("wide_ascii").as<std::wstring>() == L"wide" && a.field("wide_ascii").text() == "wide", "wide_ascii");',
        f'wide_is(a.field("wide_text"), "std::wstring", "{w}", sizeof(wchar_t), std::wstring(L"w\\u00e9 \\U0001F600").size(), "wide_text");',
        'need(a.field("wide_text").as<std::wstring>() == std::wstring(L"w\\u00e9 \\U0001F600") && '
        'a.field("wide_text").text() == "w\\xc3\\xa9 \\xf0\\x9f\\x98\\x80", "wide_text");',
        f'wide_is(a.field("wide_nul"), "std::wstring", "{w}", sizeof(wchar_t), 3, "wide_nul");',
        'need(a.field("wide_nul").as<std::wstring>() == std::wstring(L"a\\0b", 3), "wide_nul");',
        # std::u16string.
        'wide_is(a.field("u16_ascii"), "std::u16string", "utf-16le", 2, 5, "u16_ascii");',
        'need(a.field("u16_ascii").as<std::u16string>() == std::u16string(u"hello") && '
        'a.field("u16_ascii").text() == "hello", "u16_ascii");',
        'wide_is(a.field("u16_bmp"), "std::u16string", "utf-16le", 2, 6, "u16_bmp");',
        'need(a.field("u16_bmp").as<std::u16string>() == std::u16string(u"caf\\u00e9 \\u4e2d") && '
        'a.field("u16_bmp").text() == "caf\\xc3\\xa9 \\xe4\\xb8\\xad", "u16_bmp");',
        # A supplementary character is two units; size counts units.
        'wide_is(a.field("u16_supplementary"), "std::u16string", "utf-16le", 2, 4, "u16_supplementary");',
        'need(a.field("u16_supplementary").as<std::u16string>() == std::u16string(u"a\\U0001F600b") && '
        'a.field("u16_supplementary").text() == std::string("a\\xf0\\x9f\\x98\\x80") + "b", "u16_supplementary");',
        'wide_is(a.field("u16_nul"), "std::u16string", "utf-16le", 2, 3, "u16_nul");',
        'need(a.field("u16_nul").as<std::u16string>() == std::u16string(u"a\\0b", 3) && '
        'a.field("u16_nul").text() == std::string("a\\0b", 3), "u16_nul");',
        'wide_is(a.field("u16_empty"), "std::u16string", "utf-16le", 2, 0, "u16_empty");',
        'need(a.field("u16_empty").as<std::u16string>().empty() && a.field("u16_empty").text().empty(), "u16_empty");',
        # Units that are not text are kept as they are; text() replaces them.
        'wide_is(a.field("u16_high"), "std::u16string", "utf-16le", 2, 2, "u16_high");',
        'need(a.field("u16_high").as<std::u16string>() == u16({0xD800, \'x\'}) && '
        f'a.field("u16_high").text() == std::string({REPLACEMENT}) + "x", "u16_high");',
        'need(a.field("u16_low").as<std::u16string>() == u16({\'x\', 0xDC00}) && '
        f'a.field("u16_low").text() == "x" + std::string({REPLACEMENT}), "u16_low");',
        # std::u32string.
        'wide_is(a.field("u32_ascii"), "std::u32string", "utf-32le", 4, 5, "u32_ascii");',
        'need(a.field("u32_ascii").as<std::u32string>() == std::u32string(U"hello"), "u32_ascii");',
        'wide_is(a.field("u32_supplementary"), "std::u32string", "utf-32le", 4, 3, "u32_supplementary");',
        'need(a.field("u32_supplementary").as<std::u32string>() == std::u32string(U"a\\U0001F600b") && '
        'a.field("u32_supplementary").text() == std::string("a\\xf0\\x9f\\x98\\x80") + "b", "u32_supplementary");',
        'need(a.field("u32_nul").as<std::u32string>() == std::u32string(U"a\\0b", 3) && '
        'a.field("u32_nul").field("size").as<int>() == 3, "u32_nul");',
        'need(a.field("u32_empty").as<std::u32string>().empty() && a.field("u32_empty").field("size").as<int>() == 0, "u32_empty");',
        'wide_is(a.field("u32_invalid"), "std::u32string", "utf-32le", 4, 3, "u32_invalid");',
        'need(a.field("u32_invalid").as<std::u32string>() == u32({0x110000, 0xD800, \'x\'}) && '
        f'a.field("u32_invalid").text() == std::string({REPLACEMENT}) + {REPLACEMENT} + "x", "u32_invalid");',
        # The conversion goes by the width of the units: a std::wstring read as the type of its width.
        'need(sizeof(wchar_t) == 4 ? a.field("wide_ascii").as<std::u32string>() == std::u32string(U"wide") '
        ': a.field("wide_ascii").as<std::u16string>() == std::u16string(u"wide"), "wstring by width");',
        # Views are captured as an owned copy of what they viewed, which the program overwrote.
        f'wide_is(a.field("wide_view"), "std::wstring_view", "{w}", sizeof(wchar_t), std::wstring(L"borrowed \\U0001F600").size(), "wide_view");',
        'need(a.field("wide_view").as<std::wstring>() == std::wstring(L"borrowed \\U0001F600"), "wide_view");',
        'wide_is(a.field("u16_view"), "std::u16string_view", "utf-16le", 2, std::u16string(u"borrowed \\U0001F600").size(), "u16_view");',
        'need(a.field("u16_view").as<std::u16string>() == std::u16string(u"borrowed \\U0001F600") && '
        'a.field("u16_view").text() == std::string("borrowed \\xf0\\x9f\\x98\\x80"), "u16_view");',
        'wide_is(a.field("u32_view"), "std::u32string_view", "utf-32le", 4, std::u32string(U"borrowed \\U0001F600").size(), "u32_view");',
        'need(a.field("u32_view").as<std::u32string>() == std::u32string(U"borrowed \\U0001F600"), "u32_view");',
        # Wide strings inside containers.
        'const auto vec = a.field("vec");',
        'need(vec.size() == 2 && vec.at(0).as<std::u16string>() == std::u16string(u"one") && '
        'vec.at(1).as<std::u16string>() == std::u16string(u"t\\U0001F600o") && vec.at(1).cpp_type() == "std::u16string", "vector");',
        'need(a.field("maybe").as<std::wstring>() == std::wstring(L"maybe") && a.field("maybe").cpp_type() == "std::wstring", "optional");',
        'const auto by_number = a.field("by_number");',
        'need(by_number.size() == 2 && by_number.at(0).field("key").as<int>() == 1 && '
        'by_number.at(0).field("value").as<std::u32string>() == std::u32string(U"first") && '
        'by_number.at(1).field("value").as<std::u32string>() == std::u32string(U"s\\U0001F600"), "map value");',
        'need(a.field("hashed").size() == 1 && a.field("hashed").at(0).as<std::u16string>() == std::u16string(u"only"), "unordered_set");',
        # The typed conversions of the containers.
        'need(a.field("vec").as<std::vector<std::u16string>>() == std::vector<std::u16string>{u"one", u"t\\U0001F600o"}, "typed vector");',
        'need(a.field("maybe").as<std::optional<std::wstring>>() == std::optional<std::wstring>(L"maybe"), "typed optional");',
        'need((a.field("by_number").as<std::map<int, std::u32string>>() == std::map<int, std::u32string>{{1, U"first"}, {2, U"s\\U0001F600"}}), "typed map");',
        'need(a.field("hashed").as<std::unordered_set<std::u16string>>().count(u"only") == 1, "typed unordered_set");',
        # What is refused.
        'refuses([&] { (void)a.field("u16_ascii").as<std::string>(); }, "wide string", "u16 as std::string");',
        'refuses([&] { (void)a.field("u16_ascii").as<std::u32string>(); }, "2-byte code units; std::u32string needs 4", "u16 as u32");',
        'refuses([&] { (void)a.field("u32_ascii").as<std::u16string>(); }, "4-byte code units; std::u16string needs 2", "u32 as u16");',
        'refuses([&] { (void)a.field("tag").as<std::u16string>(); }, "not a wide string", "an int as a wide string");',
        'need(!a.field("tag").is_string() && !a.is_string(), "is_string on a number and a record");',
        'bool no_text = false; try { (void)a.field("tag").text(); } catch (const std::invalid_argument&) { no_text = true; } need(no_text, "text() of a number");',
    ])


def plain_checks():
    return " ".join([
        'const auto a = e.argument_snapshot(0);',
        'need(a.field("w").as<std::wstring>() == std::wstring(L"plain \\u00e9") && a.field("tag").as<int>() == 5, "generic reader");',
        'const auto v = e.argument_as<ws::Plain>(0);',
        'need(v.w == std::wstring(L"plain \\u00e9") && v.u == std::u16string(u"a\\U0001F600b") && '
        'v.v == std::u32string(U"v\\U0001F600") && v.tag == 5, "typed members");',
        'need(v.many == std::vector<std::u16string>{u"x", u"y\\u4e2d"}, "typed vector");',
    ])


def long_checks():
    # A probe with a callback has no option that raises the limit, so the text names none.
    return " ".join([
        'const auto t = e.describe();',
        'need(has(t, "LIMIT_EXCEEDED"), "status: " + t);',
        f'need(has(t, "snapshot exceeds string budget: a string holds more than 4096 bytes"), "detail: " + t);',
        'bool refused = false; try { (void)e.argument_snapshot(0); } catch (const std::runtime_error& error) { '
        'refused = has(error.what(), "string budget") && has(error.what(), "4096 bytes"); } need(refused, "the snapshot is unavailable");',
    ])


ALLOCATOR_CHECKS = " ".join([
    'const auto t = e.describe();',
    'need(has(t, "status: COMPLETE"), "status: " + t);',
    'const auto value = e.argument_snapshot(0);',
    'need(!value.is_partial() && value.field("keep").as<int>() == 7, "the int is captured");',
    # The allocator is never called, and the type name keeps it.
    'need(value.field("text").as<std::string>() == "arena" && value.field("text").text() == "arena", "the text");',
    'need(value.field("text").is_string(), "a plain string");',
    # A wide string with an allocator of its own reads like a plain wide string.
    'const auto w = value.field("wide");',
    'need(w.is_string() && w.text() == "w\\xf0\\x9f\\x98\\x80", "wide text: " + w.cpp_type());',
    'need(w.as<std::u16string>() == std::u16string(u"w\\U0001F600"), "wide units: " + w.cpp_type());',
    'need((w.as<std::basic_string<char16_t, std::char_traits<char16_t>, ws::Arena<char16_t>>>() == '
    'std::basic_string<char16_t, std::char_traits<char16_t>, ws::Arena<char16_t>>(u"w\\U0001F600")), "typed wide");',
])

# A custom-traits string is still left out, with its reason.
ODD_CHECKS = " ".join([
    'const auto t = e.describe();',
    'const auto partial = e.argument_snapshot(0);',
    'need(partial.is_partial() && partial.field("keep").as<int>() == 7, "the int is captured");',
    'const auto found = partial.unavailable().find("text");',
    'need(found != partial.unavailable().end(), "text is listed as left out");',
    'need(has(found->second, "unsupported string traits") && has(found->second, "Traits<char>") && '
    'has(found->second, "(only std::char_traits is captured): text"), "reason: " + found->second);',
    'need(!has(found->second, "character type"), "the character type is not blamed: " + found->second);',
    'bool refused = false; try { (void)partial.field("text"); } catch (const std::out_of_range& error) { '
    'refused = has(error.what(), "was not captured") && has(error.what(), "unsupported string traits"); } need(refused, "reading text");',
    # The record whose only member is the string captures nothing.
    'bool unsupported = false; try { (void)e.argument_snapshot(1); } catch (const std::runtime_error& error) { '
    'unsupported = has(error.what(), "unsupported string traits") && has(error.what(), "(only std::char_traits is captured): s") && '
    '!has(error.what(), "character type"); if (!unsupported) throw std::runtime_error(std::string("argument 1: ") + error.what()); } '
    'need(unsupported, "an unsupported record says why");',
    'need(has(t, "status: PARTIAL") && has(t, "status: UNSUPPORTED"), "statuses: " + t);',
])


def follow_checks():
    return " ".join([
        'const auto root = e.argument_snapshot(0);',
        'need(root.field("id").as<int>() == 1 && root.field("node").as<unsigned long long>() != 0, "root");',
        'need(root.fields().count("node_snapshot") == 1, "the node was followed");',
        'const auto node = root.field("node_snapshot");',
        # 5 bytes: the cap falls in the middle of the unit that holds the low surrogate, and the cut
        # leaves the high surrogate alone. Whole units only; the size is the source's.
        'const auto label = node.field("label");',
        'need(label.cpp_type() == "std::u16string" && label.field("size").as<int>() == 4 && '
        'label.field("unit_bytes").as<int>() == 2 && label.field("units").as<std::string>().size() == 4, "label shape");',
        'need(label.as<std::u16string>() == u16({\'a\', 0xD83D}), "label units");',
        'const auto wide = node.field("wide");',
        'need(wide.field("size").as<int>() == 3 && wide.field("units").as<std::string>().size() == 4 && '
        'wide.as<std::u32string>() == std::u32string(U"x"), "wide units");',
        'need(root.fields().count("node_snapshot_cut") == 1 && '
        'has(root.field("node_snapshot_cut").as<std::string>(), "--string-bytes"), "the note names the option");',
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

    with tempfile.TemporaryDirectory(prefix="tracer-wide-strings-") as path:
        root = Path(args.keep) if args.keep else Path(path)
        root.mkdir(parents=True, exist_ok=True)
        # The REPL keeps its history and caches in HOME.
        env["HOME"] = str(root / "home")
        (root / "home").mkdir(exist_ok=True)
        (root / "ws.hpp").write_text(HEADER)
        (root / "library.cpp").write_text(LIBRARY)
        (root / "program.cpp").write_text(PROGRAM)
        (root / "interceptor.cpp").write_text(CALLBACK)
        flags = ["-std=gnu++17", "-g", "-O0", "-Wno-pedantic"]
        for command in (
                [args.compiler, *flags, "-fPIC", "-shared", "library.cpp", "-o", "libws.so"],
                [args.compiler, *flags, "program.cpp", "-L.", "-lws", "-pthread",
                 "-Wl,-rpath,$ORIGIN", "-o", "program"]):
            built = subprocess.run(command, cwd=root, capture_output=True, text=True)
            assert built.returncode == 0, built.stdout + built.stderr
        # %probe prepare reads the flags of the library from the directory it runs in.
        (root / "compile_commands.json").write_text(json.dumps([{
            "directory": str(root), "file": "library.cpp",
            "arguments": [args.compiler, *flags, "-fPIC", "-c", "library.cpp", "-o",
                          "library.o"]}]))

        header, callback = root / "ws.hpp", root / "interceptor.cpp"
        (root / "packages").mkdir(exist_ok=True)
        # utf-32le for a 4-byte wchar_t, which every Linux target here has.
        wchar_encoding = "utf-32le"
        # case: (selector parameters for the prepared route, event name, checks, extra inject options)
        for route in ("direct", "prepared"):
            cases = {
                "all": ("(const ws::All &)", all_checks(wchar_encoding), ""),
                "plain": ("(const ws::Plain &)", plain_checks(), ""),
                "long": ("(const ws::Long &)", long_checks(), ""),
            }
            cases["allocator"] = ("(const ws::StringAlloc &)", ALLOCATOR_CHECKS, "")
            cases["odd"] = ("(const ws::Partial &, const ws::OnlyOdd &)", ODD_CHECKS, "")
            if route == "prepared":
                cases["follow"] = ("(const ws::Holder &)", follow_checks(),
                                   "--string-bytes 5")
            script = f'%cpp import "{header}" --type ws::Plain\n' + PRELUDE
            for name, (parameters, checks, extra) in cases.items():
                selector = f"ws::f_{name}"
                if route == "prepared":
                    selector += parameters
                    package = root / "packages" / name
                    script += (f'%probe prepare "{selector}" --include {header} --output {package}\n'
                               f'%probe inject "{selector}" --callback {callback} '
                               f"--prepared {package} --prepared-mode require {extra}\n")
                else:
                    script += (f'%probe inject "{selector}" --callback {callback} '
                               f"--include {header} {extra}\n")
                # An event carries the demangled name on the direct route and the selector of
                # the package on the prepared one.
                names = (f'--name "ws::f_{name}{parameters.replace(" &", "&")}" '
                         f'--name "ws::f_{name}{parameters}"')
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
                    if route == "direct":
                        # The capture notes name the member and the reason, at install.
                        notes = [line for line in transcript.splitlines()
                                 if line.startswith("capture note: ")]
                        assert any("ws::Partial::text" in line and
                                   "unsupported string traits" in line for line in notes), \
                            (notes, transcript[-6000:])
                    assert target.poll() is None, f"the program stopped on the {route} route"
                finally:
                    if target.poll() is None:
                        target.terminate()
                        target.wait(timeout=20)

        # A view has no owning local value, and neither has a string whose allocator holds state
        # (the typed conversion would make one from nothing): the import says why. A string with
        # an allocator that holds nothing maps.
        for name, reason in (("HoldsView", "std::basic_string_view member has no owning local value"),
                             ("HoldsPool", "only std::basic_string of char, wchar_t, char16_t or "
                                           "char32_t with the standard traits and a stateless, "
                                           "default-constructible allocator")):
            refused = subprocess.run(
                [args.repl, "--fail-fast"], cwd=root, env=env, capture_output=True, text=True,
                input=f'%cpp import "{header}" --type ws::{name}\n%quit\n', timeout=300)
            assert refused.returncode and reason in refused.stdout + refused.stderr, \
                (name, refused.stdout + refused.stderr)
        mapped = subprocess.run(
            [args.repl, "--fail-fast"], cwd=root, env=env, capture_output=True, text=True,
            input=f'%cpp import "{header}" --type ws::HoldsArena\n%quit\n', timeout=300)
        assert mapped.returncode == 0, mapped.stdout + mapped.stderr
        # as<>() of a view type is refused when the code is compiled: it would dangle.
        view = subprocess.run(
            [args.repl, "--fail-fast"], cwd=root, env=env, capture_output=True, text=True,
            input="tracer_repl::EventValue value; (void)value.as<std::u16string_view>();\n%quit\n",
            timeout=300)
        assert view.returncode and "event conversion returns owning values" in \
            view.stdout + view.stderr, view.stdout + view.stderr
    return 0


if __name__ == "__main__":
    sys.exit(main())
