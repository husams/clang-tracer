"""Automatic capture of multimap, multiset, forward_list, the container adaptors and valarray
(issue #175).

A std::multimap, std::multiset, std::unordered_multimap, std::unordered_multiset,
std::forward_list, std::stack, std::queue, std::priority_queue or std::valarray member made the
whole argument UNSUPPORTED ("unsupported standard type/specialization"). They are captured now,
in value snapshots and generic context payloads (not in State<T>): a multimap or unordered
multimap as repeated {key, value} entries that keep their duplicate keys, the other containers as
repeated elements, and an adaptor as the storage it holds, as it is (the bottom of a stack first,
the front of a queue first, a priority queue in the order of its heap).

The program passes one record that holds every kind of container (an empty one of each too, and
records inside them) to a function of a shared library, in a loop. The function returns a
fingerprint of what the containers hold, computed after the capture, so a capture that changed or
popped something shows in the result. The checks run in the REPL through the C++ event API, on both
capture routes:

  direct    %probe inject "cn::f_all" --callback ... --include cn.hpp
  prepared  %probe prepare "cn::f_all(const cn::Cases &)" --include cn.hpp --output DIR
            %probe inject ... --prepared DIR --prepared-mode require

  all   the generic view (elements, order, duplicate multiplicities, container_role()), the typed
        reads (as<std::multimap<int, int>>(), as<std::stack<int>>(), a priority queue with its
        storage, ...), a record that `%cpp import` maps, the result of the function against the
        fingerprint of the known values, on two events. On the prepared route also the objects
        a pointer member refers to: one with an adaptor over a vector and a valarray (verified
        before they are read) is followed, one with an adaptor over a deque is not.
  long  a forward_list above the element limit: the snapshot is LIMIT_EXCEEDED and says that the
        total is unknown (a forward list is walked, never counted).

A priority queue with a stateful comparator is captured (its storage) and read generically, but has
no typed reconstruction: the import and as<>() refuse it with the reason.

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
#include <deque>
#include <forward_list>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <queue>
#include <set>
#include <stack>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <valarray>
#include <vector>

namespace cn {
struct Rec {
  int id = 0;
  std::string name;
};
// A comparator with state: captured as the storage it ordered, and not rebuilt.
struct Stateful {
  int bias = 0;
  bool operator()(int left, int right) const { return left + bias < right + bias; }
};
// The storage of an adaptor, through a derived class that names its protected member.
template <class Adaptor> struct Open : Adaptor {
  static const typename Adaptor::container_type &of(const Adaptor &adaptor) {
    return adaptor.*(&Open::c);
  }
};

// A record `%cpp import` maps to a local type.
struct Plain {
  std::multimap<int, int> multimap{{1, 2}, {1, 3}};
  std::multiset<int> multiset{2, 2, 1};
  std::unordered_multiset<int> umultiset{7, 7};
  std::forward_list<int> forward{1, 2};
  std::stack<int> stack{std::deque<int>{1, 2}};
  std::queue<int, std::list<int>> queue{std::list<int>{3, 4}};
  std::priority_queue<int> heap{std::less<int>(), std::vector<int>{3, 2, 1}};
  std::valarray<double> reals{0.5};
  int tag = 5;
};
// Refused by the import: the comparator is not captured.
struct HoldsStateful {
  std::priority_queue<int, std::vector<int>, Stateful> queue;
};

// Objects a pointer member of Holder refers to. An adaptor over a vector and a valarray are
// verified before they are read, so the prepared route follows the pointer; one over a deque is not.
struct Safe {
  std::stack<int, std::vector<int>> stack{std::vector<int>{4, 5}};
  std::valarray<int> values{7, 8, 9};
  std::priority_queue<int> heap{std::less<int>(), std::vector<int>{3, 1, 2}};
};
struct Unsafe {
  std::stack<int> stack{std::deque<int>{1, 2}};
};

struct Cases {
  std::multimap<int, int> multimap{{1, 2}, {1, 3}, {0, 9}};
  std::multiset<int> multiset{3, 1, 1};
  std::unordered_multimap<int, std::string> umultimap{{1, "a"}, {1, "b"}, {2, "c"}};
  std::unordered_multiset<int> umultiset{4, 4, 5, 5, 5};
  std::forward_list<int> forward{1, 2, 3};
  std::stack<int> stack{std::deque<int>{1, 2, 3}};
  std::stack<int, std::vector<int>> stack_vector{std::vector<int>{4, 5}};
  std::stack<int, std::list<int>> stack_list{std::list<int>{6, 7}};
  std::queue<int> queue{std::deque<int>{1, 2, 3}};
  std::queue<int, std::list<int>> queue_list{std::list<int>{8, 9}};
  std::priority_queue<int> heap{std::less<int>(), std::vector<int>{1, 5, 3}};
  std::priority_queue<int, std::deque<int>, std::greater<int>> heap_deque{
      std::greater<int>(), std::deque<int>{4, 2, 9}};
  std::priority_queue<int, std::vector<int>, Stateful> heap_stateful{Stateful{1},
                                                                    std::vector<int>{2, 7, 4}};
  std::valarray<int> numbers{1, 2};
  std::valarray<double> reals{0.5, -1.5};
  std::vector<bool> control{true, false, true};
  std::multimap<int, int> empty_multimap;
  std::multiset<int> empty_multiset;
  std::unordered_multimap<int, int> empty_umultimap;
  std::unordered_multiset<int> empty_umultiset;
  std::forward_list<int> empty_forward;
  std::stack<int> empty_stack;
  std::queue<int> empty_queue;
  std::priority_queue<int> empty_heap;
  std::valarray<int> empty_valarray;
  std::multimap<int, Rec> by_record{{1, {10, "x"}}, {1, {11, "y"}}};
  std::forward_list<Rec> records{{1, "one"}, {2, "two"}};
  std::stack<Rec> stacked{std::deque<Rec>{{3, "three"}}};
  std::vector<std::forward_list<int>> nested{{1}, {}, {2, 3}};
  Plain plain;
};
// Pointers to the objects above. The direct route captures a pointer member as the address it
// holds; the prepared route follows a pointer to an object it can verify.
struct Holder {
  int tag = 1;
  const Safe *safe = nullptr;
  const Unsafe *unsafe = nullptr;
};

// A forward list longer than the element limit (4096 by default).
struct LongList {
  int tag = 1;
  std::forward_list<int> items = std::forward_list<int>(5000, 7);
};

// What the containers hold, in order where an order is defined, computed in the target after the
// capture. An unordered container is summed: its order is the library's.
struct Mix {
  unsigned long long h = 1469598103934665603ull;
  void add(unsigned long long x) { h = (h ^ x) * 1099511628211ull; }
  void text(const std::string &s) {
    for (unsigned char c : s) add(c);
    add(0x100);
  }
  long value() const { return static_cast<long>(h >> 2); }
};
template <class Container> void mix_values(Mix &m, const Container &c) {
  for (const auto &x : c) m.add(static_cast<unsigned long long>(x));
  m.add(0xa0 + std::distance(c.begin(), c.end()));
}
inline long fingerprint(const Cases &v) {
  Mix m;
  for (const auto &entry : v.multimap) {
    m.add(entry.first);
    m.add(entry.second);
  }
  mix_values(m, v.multiset);
  unsigned long long sum = 0;
  for (const auto &entry : v.umultimap) {
    Mix p;
    p.add(entry.first);
    p.text(entry.second);
    sum += p.h;
  }
  m.add(sum);
  sum = 0;
  for (const auto x : v.umultiset) {
    Mix p;
    p.add(x);
    sum += p.h;
  }
  m.add(sum);
  mix_values(m, v.forward);
  // An adaptor is read through a copy, top down: nothing of the original is touched.
  for (auto copy = v.stack; !copy.empty(); copy.pop()) m.add(copy.top());
  mix_values(m, Open<std::stack<int, std::vector<int>>>::of(v.stack_vector));
  mix_values(m, Open<std::stack<int, std::list<int>>>::of(v.stack_list));
  mix_values(m, Open<std::queue<int>>::of(v.queue));
  mix_values(m, Open<std::queue<int, std::list<int>>>::of(v.queue_list));
  mix_values(m, Open<std::priority_queue<int>>::of(v.heap));
  mix_values(m, Open<std::priority_queue<int, std::deque<int>, std::greater<int>>>::of(
                    v.heap_deque));
  mix_values(m, Open<std::priority_queue<int, std::vector<int>, Stateful>>::of(v.heap_stateful));
  for (std::size_t i = 0; i < v.numbers.size(); ++i) m.add(v.numbers[i]);
  for (std::size_t i = 0; i < v.reals.size(); ++i)
    m.add(static_cast<unsigned long long>(static_cast<long long>(v.reals[i] * 1000)));
  for (const bool b : v.control) m.add(b);
  m.add(v.empty_multimap.empty() + v.empty_multiset.empty() + v.empty_umultimap.empty() +
        v.empty_umultiset.empty() + v.empty_forward.empty() + v.empty_stack.empty() +
        v.empty_queue.empty() + v.empty_heap.empty() + (v.empty_valarray.size() == 0));
  for (const auto &entry : v.by_record) {
    m.add(entry.first);
    m.add(entry.second.id);
    m.text(entry.second.name);
  }
  for (const auto &rec : v.records) {
    m.add(rec.id);
    m.text(rec.name);
  }
  for (auto copy = v.stacked; !copy.empty(); copy.pop()) m.text(copy.top().name);
  for (const auto &list : v.nested) mix_values(m, list);
  return m.value();
}
// Replaces what the containers hold, so that a snapshot read later would not match.
void scribble(Cases &value);

long f_all(const Cases &value, const Holder &holder);
int f_long(const LongList &value);
}
"""

LIBRARY = r"""#include "cn.hpp"
namespace cn {
__attribute__((noinline)) int touch(const void *p) { return p != nullptr; }
void scribble(Cases &value) {
  value.multimap = {{7, 7}};
  value.multiset = {7};
  value.umultimap = {{7, "z"}};
  value.umultiset = {7};
  value.forward = {7};
  value.stack.push(99);
  value.stack_vector.push(99);
  value.stack_list.push(99);
  value.queue.push(99);
  value.queue_list.push(99);
  value.heap.push(100);
  value.heap_deque.push(-100);
  value.heap_stateful.push(100);
  value.numbers = std::valarray<int>(7, 5);
  value.reals = std::valarray<double>(7.0, 3);
  value.by_record.clear();
  value.records = {{7, "seven"}};
  value.nested.assign(2, std::forward_list<int>{7});
}
__attribute__((noinline)) long f_all(const Cases &value, const Holder &holder) {
  touch(&value);
  touch(&holder);
  return fingerprint(value);
}
__attribute__((noinline)) int f_long(const LongList &value) { return touch(&value); }
}
"""

PROGRAM = r"""#include "cn.hpp"
#include <iostream>
#include <memory>
#include <unistd.h>
int main() {
  std::cout << "ready" << std::endl;
  for (;;) {
    auto cases = std::make_unique<cn::Cases>();
    cn::Safe safe;
    cn::Unsafe unsafe;
    cn::Holder holder;
    holder.safe = &safe;
    holder.unsafe = &unsafe;
    if (cn::f_all(*cases, holder) == 0) return 1;
    cn::scribble(*cases);
    cases.reset();
    cn::LongList longs;
    if (cn::f_long(longs) != 1) return 1;
    usleep(100000);
  }
}
"""

CALLBACK = "struct Interceptor {\n  void pre(const Call &) {}\n  void post(const Call &) {}\n};\n"

# Helpers the checks share, one statement per line of the script.
PRELUDE = r"""#include <algorithm>
#include <exception>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
auto need = [](bool ok, const std::string& what) { if (!ok) throw std::runtime_error("CHECK FAILED: " + what); };
auto has = [](const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; };
auto longs = [](const tracer_repl::EventValue& v) { std::vector<long> out; for (const auto& item : v.elements()) out.push_back(item.as<long>()); return out; };
auto role_is = [](const tracer_repl::EventValue& v, const char* role, const std::string& name) { need(v.container_role() == role, name + ": role '" + v.container_role() + "'"); };
auto elements_are = [](const tracer_repl::EventValue& v, std::vector<long> want, const std::string& name) { need(longs(v) == want, name + ": wrong elements"); };
auto refused_with = [](auto call, const char* part, const std::string& name) { try { call(); } catch (const std::exception& error) { need(has(error.what(), part), name + ": " + error.what()); return; } need(false, name + ": was not refused"); };
"""


def follow_checks(follow):
    """The second argument: pointers to objects. The prepared route follows a pointer to an object
    whose containers can be verified; the direct route captures a pointer member as the address it
    holds and reads no object through it."""
    if not follow:
        return [
            'const auto holder = e.argument_snapshot(1);',
            'need(!holder.is_partial() && holder.unavailable().empty() && holder.field("tag").as<int>() == 1, "the holder is whole");',
            'need(holder.field("safe").as<unsigned long long>() != 0 && holder.field("unsafe").as<unsigned long long>() != 0 && holder.field("safe").as<unsigned long long>() != holder.field("unsafe").as<unsigned long long>(), "the pointers are captured as the addresses they hold");',
            'need(holder.fields().count("safe_snapshot") == 0 && holder.fields().count("unsafe_snapshot") == 0, "the direct route follows no pointer");',
        ]
    return [
        'const auto holder = e.argument_snapshot(1);',
        'need(holder.field("tag").as<int>() == 1 && holder.fields().count("safe_snapshot") == 1, "the object with verifiable containers was followed");',
        'const auto safe = holder.field("safe_snapshot");',
        'role_is(safe.field("stack"), "stack:vector", "followed stack"); elements_are(safe.field("stack"), {4, 5}, "followed stack");',
        'role_is(safe.field("values"), "valarray", "followed valarray"); elements_are(safe.field("values"), {7, 8, 9}, "followed valarray");',
        'role_is(safe.field("heap"), "priority_queue:vector", "followed heap"); elements_are(safe.field("heap"), {3, 1, 2}, "followed heap");',
        'need(holder.fields().count("unsafe_snapshot") == 0, "an adaptor over a deque cannot be verified, so its object is not followed");',
    ]


def all_checks(follow):
    """Statements over `e`, a POST event of f_all; run for two events."""
    return " ".join([*follow_checks(follow),
        'const auto a = e.argument_snapshot(0);',
        'const auto t = e.describe();',
        'need(!a.is_partial() && has(t, "status: COMPLETE") && !has(t, "LIMIT_EXCEEDED") && !has(t, "UNSUPPORTED"), "the record is whole: " + t);',
        'const cn::Cases want{};',
        # The capture changed nothing: the target computed this after the capture.
        'need(e.result_as<long>() == cn::fingerprint(want), "the containers changed: fingerprint " + std::to_string(e.result_as<long>()) + " != " + std::to_string(cn::fingerprint(want)));',
        # multimap: ascending, equal keys in their stored order.
        'const auto mm = a.field("multimap"); role_is(mm, "multimap", "multimap"); need(mm.size() == 3, "multimap size");',
        'const std::vector<std::pair<int, int>> mm_want{{0, 9}, {1, 2}, {1, 3}};',
        'for (std::size_t i = 0; i < 3; ++i) need(mm.at(i).field("key").as<int>() == mm_want[i].first && mm.at(i).field("value").as<int>() == mm_want[i].second, "multimap entry " + std::to_string(i));',
        'need(a.field("multimap").as<std::multimap<int, int>>() == want.multimap, "typed multimap");',
        # multiset.
        'role_is(a.field("multiset"), "multiset", "multiset"); elements_are(a.field("multiset"), {1, 1, 3}, "multiset");',
        'need(a.field("multiset").as<std::multiset<int>>() == want.multiset, "typed multiset");',
        # Unordered containers come in the library's order: compared as multisets.
        'const auto um = a.field("umultimap"); role_is(um, "unordered_multimap", "umultimap"); need(um.size() == 3, "umultimap size");',
        'std::multiset<std::pair<int, std::string>> um_got; for (const auto& entry : um.elements()) um_got.emplace(entry.field("key").as<int>(), entry.field("value").as<std::string>());',
        'need((um_got == std::multiset<std::pair<int, std::string>>{{1, "a"}, {1, "b"}, {2, "c"}}), "umultimap entries");',
        'need(a.field("umultimap").as<std::unordered_multimap<int, std::string>>() == want.umultimap, "typed umultimap");',
        'role_is(a.field("umultiset"), "unordered_multiset", "umultiset"); const auto us = longs(a.field("umultiset"));',
        'need(std::multiset<long>(us.begin(), us.end()) == std::multiset<long>({4, 4, 5, 5, 5}), "umultiset multiplicities");',
        'need(a.field("umultiset").as<std::unordered_multiset<int>>() == want.umultiset, "typed umultiset");',
        # forward_list.
        'role_is(a.field("forward"), "forward_list", "forward"); elements_are(a.field("forward"), {1, 2, 3}, "forward");',
        'need(a.field("forward").as<std::forward_list<int>>() == want.forward, "typed forward_list");',
        # Adaptors: the storage as it is.
        'role_is(a.field("stack"), "stack:deque", "stack"); elements_are(a.field("stack"), {1, 2, 3}, "stack");',
        'role_is(a.field("stack_vector"), "stack:vector", "stack_vector"); elements_are(a.field("stack_vector"), {4, 5}, "stack_vector");',
        'role_is(a.field("stack_list"), "stack:list", "stack_list"); elements_are(a.field("stack_list"), {6, 7}, "stack_list");',
        'role_is(a.field("queue"), "queue:deque", "queue"); elements_are(a.field("queue"), {1, 2, 3}, "queue");',
        'role_is(a.field("queue_list"), "queue:list", "queue_list"); elements_are(a.field("queue_list"), {8, 9}, "queue_list");',
        'const auto stack = a.field("stack").as<std::stack<int>>(); need(stack == want.stack && stack.top() == 3 && stack.size() == 3, "typed stack: top is the last element");',
        'need((a.field("stack_vector").as<std::stack<int, std::vector<int>>>() == want.stack_vector), "typed stack on a vector");',
        'need((a.field("stack_list").as<std::stack<int, std::list<int>>>() == want.stack_list), "typed stack on a list");',
        'const auto queue = a.field("queue").as<std::queue<int>>(); need(queue == want.queue && queue.front() == 1 && queue.back() == 3, "typed queue: front first, back last");',
        'need((a.field("queue_list").as<std::queue<int, std::list<int>>>() == want.queue_list), "typed queue on a list");',
        # A priority queue is its heap, not sorted and not in pop order, and comes back as it was.
        'role_is(a.field("heap"), "priority_queue:vector", "heap"); elements_are(a.field("heap"), {5, 1, 3}, "heap storage");',
        'role_is(a.field("heap_deque"), "priority_queue:deque", "heap_deque"); elements_are(a.field("heap_deque"), {2, 4, 9}, "heap_deque storage");',
        'role_is(a.field("heap_stateful"), "priority_queue:vector", "heap_stateful"); elements_are(a.field("heap_stateful"), {7, 2, 4}, "heap_stateful storage");',
        'const auto heap = a.field("heap").as<std::priority_queue<int>>(); need(heap.top() == 5 && cn::Open<std::priority_queue<int>>::of(heap) == cn::Open<std::priority_queue<int>>::of(want.heap), "typed heap keeps its storage");',
        'using MinHeap = std::priority_queue<int, std::deque<int>, std::greater<int>>; const auto min_heap = a.field("heap_deque").as<MinHeap>(); need(min_heap.top() == 2 && cn::Open<MinHeap>::of(min_heap) == cn::Open<MinHeap>::of(want.heap_deque), "typed heap with a comparator class");',
        'refused_with([&] { (void)a.field("stack").as<std::priority_queue<int>>(); }, "not a heap under the requested comparator", "a sequence that is not a heap");',
        'refused_with([&] { (void)a.field("heap_deque").as<std::priority_queue<int, std::deque<int>>>(); }, "not a heap under the requested comparator", "a heap of the other order");',
        # valarray.
        'role_is(a.field("numbers"), "valarray", "numbers"); elements_are(a.field("numbers"), {1, 2}, "numbers");',
        'const auto reals = a.field("reals").as<std::valarray<double>>(); need(reals.size() == 2 && reals[0] == 0.5 && reals[1] == -1.5, "typed valarray<double>");',
        'const auto numbers = a.field("numbers").as<std::valarray<int>>(); need(numbers.size() == 2 && numbers[0] == 1 && numbers[1] == 2, "typed valarray<int>");',
        # The control keeps working.
        'role_is(a.field("control"), "vector", "control"); need(a.field("control").size() == 3 && a.field("control").at(0).as<bool>() && !a.field("control").at(1).as<bool>(), "vector<bool>");',
        # An empty one of each kind.
        'for (const auto& [name, role] : std::vector<std::pair<const char*, const char*>>{{"empty_multimap", "multimap"}, {"empty_multiset", "multiset"}, {"empty_umultimap", "unordered_multimap"}, {"empty_umultiset", "unordered_multiset"}, {"empty_forward", "forward_list"}, {"empty_stack", "stack:deque"}, {"empty_queue", "queue:deque"}, {"empty_heap", "priority_queue:vector"}, {"empty_valarray", "valarray"}}) { role_is(a.field(name), role, name); need(a.field(name).size() == 0, std::string(name) + " is not empty"); }',
        'need(a.field("empty_multimap").as<std::multimap<int, int>>().empty() && a.field("empty_forward").as<std::forward_list<int>>().empty() && a.field("empty_stack").as<std::stack<int>>().empty() && a.field("empty_heap").as<std::priority_queue<int>>().empty() && a.field("empty_valarray").as<std::valarray<int>>().size() == 0, "typed empty containers");',
        # Records inside containers, and a container inside a container.
        'const auto by_record = a.field("by_record"); role_is(by_record, "multimap", "by_record"); need(by_record.size() == 2 && by_record.at(0).field("key").as<int>() == 1 && by_record.at(1).field("key").as<int>() == 1, "multimap of records");',
        'need(by_record.at(0).field("value").field("id").as<int>() == 10 && by_record.at(0).field("value").field("name").as<std::string>() == "x" && by_record.at(1).field("value").field("id").as<int>() == 11 && by_record.at(1).field("value").field("name").as<std::string>() == "y", "multimap record values");',
        'const auto records = a.field("records"); role_is(records, "forward_list", "records"); need(records.size() == 2 && records.at(1).field("id").as<int>() == 2 && records.at(1).field("name").as<std::string>() == "two", "forward_list of records");',
        'const auto stacked = a.field("stacked"); role_is(stacked, "stack:deque", "stacked"); need(stacked.size() == 1 && stacked.at(0).field("name").as<std::string>() == "three", "stack of records");',
        'const auto nested = a.field("nested"); role_is(nested, "vector", "nested"); need(nested.size() == 3 && nested.at(0).container_role() == "forward_list" && longs(nested.at(0)) == std::vector<long>{1} && longs(nested.at(1)).empty() && longs(nested.at(2)) == std::vector<long>({2, 3}), "vector of forward_list");',
        'need(a.field("nested").as<std::vector<std::forward_list<int>>>() == cn::Cases().nested, "typed vector of forward_list");',
        # An entry that does not convert says which one.
        'refused_with([&] { (void)a.field("by_record").as<std::multimap<int, int>>(); }, "event multimap entry 0:", "the entry of a multimap that does not convert");',
        # A record that `%cpp import` maps.
        'const auto plain = a.field("plain").as<cn::Plain>(); const cn::Plain plain_want{};',
        'need(plain.multimap == plain_want.multimap && plain.multiset == plain_want.multiset && plain.umultiset == plain_want.umultiset && plain.forward == plain_want.forward && plain.stack == plain_want.stack && plain.queue == plain_want.queue && plain.tag == 5, "typed record: containers");',
        'need(cn::Open<std::priority_queue<int>>::of(plain.heap) == cn::Open<std::priority_queue<int>>::of(plain_want.heap) && plain.reals.size() == 1 && plain.reals[0] == 0.5, "typed record: heap and valarray");',
    ])


def long_checks():
    return " ".join([
        'const auto t = e.describe();',
        'need(has(t, "LIMIT_EXCEEDED"), "status: " + t);',
        'need(has(t, "std::forward_list") && has(t, "its total is unknown"), "the total is unknown: " + t);',
        'bool refused = false; try { (void)e.argument_snapshot(0); } catch (const std::runtime_error& error) { '
        'refused = has(error.what(), "total is unknown"); } need(refused, "the snapshot is unavailable");',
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

    with tempfile.TemporaryDirectory(prefix="tracer-containers-") as path:
        root = Path(args.keep) if args.keep else Path(path)
        root.mkdir(parents=True, exist_ok=True)
        # The REPL keeps its history and caches in HOME.
        env["HOME"] = str(root / "home")
        (root / "home").mkdir(exist_ok=True)
        (root / "cn.hpp").write_text(HEADER)
        (root / "library.cpp").write_text(LIBRARY)
        (root / "program.cpp").write_text(PROGRAM)
        (root / "interceptor.cpp").write_text(CALLBACK)
        flags = ["-std=gnu++17", "-g", "-O0", "-Wno-pedantic"]
        for command in (
                [args.compiler, *flags, "-fPIC", "-shared", "library.cpp", "-o", "libcn.so"],
                [args.compiler, *flags, "program.cpp", "-L.", "-lcn", "-pthread",
                 "-Wl,-rpath,$ORIGIN", "-o", "program"]):
            built = subprocess.run(command, cwd=root, capture_output=True, text=True)
            assert built.returncode == 0, built.stdout + built.stderr
        # %probe prepare reads the flags of the library from the directory it runs in.
        (root / "compile_commands.json").write_text(json.dumps([{
            "directory": str(root), "file": "library.cpp",
            "arguments": [args.compiler, *flags, "-fPIC", "-c", "library.cpp", "-o",
                          "library.o"]}]))

        header, callback = root / "cn.hpp", root / "interceptor.cpp"
        (root / "packages").mkdir(exist_ok=True)
        # case: (selector parameters for the prepared route, events to collect, checks, extra
        # inject options). The default 4-KiB slice of a snapshot is full after about 2000 elements,
        # before the element limit: a larger slice lets the element limit decide.
        for route in ("direct", "prepared"):
            cases = {
                "all": ("(const cn::Cases &, const cn::Holder &)", 2, all_checks(route == "prepared"), ""),
                "long": ("(const cn::LongList &)", 1, long_checks(),
                         "--snapshot-slice 32768 --snapshot-arena 65536"),
            }
            script = f'%cpp import "{header}" --type cn::Plain\n' + PRELUDE
            for name, (parameters, count, checks, extra) in cases.items():
                selector = f"cn::f_{name}"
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
                names = (f'--name "cn::f_{name}{parameters.replace(" &", "&")}" '
                         f'--name "cn::f_{name}{parameters}"')
                script += (
                    f"%collect {names} --phase POST --count {count} --timeout 60 --as got_{name}\n"
                    f'{{ auto got = tracer.batch("got_{name}"); '
                    f'if (got.size() < {count}) throw std::runtime_error("no event: {name}"); '
                    f"auto check = [&](const tracer_repl::Event& e) {{ {checks} }}; "
                    f"for (std::size_t i = 0; i < {count}; ++i) check(got.at(i)); "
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

        # A priority queue with a stateful comparator has no typed reconstruction: the import
        # says why, and so does a conversion.
        reason = ("std::priority_queue with a stateful comparator has no automatic codec: its "
                  "comparator state is not captured (issue #174)")
        refused = subprocess.run(
            [args.repl, "--fail-fast"], cwd=root, env=env, capture_output=True, text=True,
            input=f'%cpp import "{header}" --type cn::HoldsStateful\n%quit\n', timeout=300)
        assert refused.returncode and reason in refused.stdout + refused.stderr, \
            refused.stdout + refused.stderr
        conversion = subprocess.run(
            [args.repl, "--fail-fast"], cwd=root, env=env, capture_output=True, text=True,
            input=(f'#include "{header}"\n'
                   "tracer_repl::EventValue value; "
                   "(void)value.as<std::priority_queue<int, std::vector<int>, cn::Stateful>>();\n"
                   "%quit\n"),
            timeout=300)
        assert conversion.returncode and reason in conversion.stdout + conversion.stderr, \
            conversion.stdout + conversion.stderr
    return 0


if __name__ == "__main__":
    sys.exit(main())
