"""Automatic capture of standard containers whose comparator, hash, equality, allocator or deleter
is not the library default (issue #174).

Each case is one record passed by const reference to `int px::f_<case>(const px::<Type> &)` of a
shared library, which a small program calls in a loop. Every case runs on both capture routes:

  direct    %probe inject "px::f_<case>" --callback ... --include px.hpp
  prepared  %probe prepare "px::f_<case>(const px::T &)" --include px.hpp --output DIR
            %probe inject ... --prepared DIR --prepared-mode require

A record holds many members, so that one probe checks many values. Checked for each: the probe
installs, the snapshot has the expected shape, and the decoded values are the ones the program
wrote, in the order the container holds them (unordered containers are compared as sets).

  * ordered: std::map and std::set with std::greater, a transparent std::less<>, a comparator
    class, a comparator that holds a function pointer, a comparator with state and no default
    constructor, a transparent comparator class, a comparator whose call operator has a deduced
    return type, and a user std::less specialization.
  * hashed: std::unordered_set and std::unordered_map with a hash class, a user std::hash
    specialization whose call operator is noexcept (libstdc++ then keeps no hash code in the
    nodes), a hash and an equality with state, a hash nested in a class and a user
    std::equal_to specialization.
  * allocated: std::vector, std::basic_string (char and char16_t), std::map, std::deque and
    std::unordered_map with a C++11 allocator; std::list and std::vector with a C++03 style
    allocator; std::vector and std::set with a stateful allocator whose template has a
    non-type parameter.
  * owned: std::unique_ptr with a deleter class, a function pointer, a deleter with state, a
    deleter that names `pointer` as the ordinary pointer, an empty one, and an array.
  * plain: a record whose containers have stateless policies only, mapped by `%cpp import`
    and read with Event::argument_as<px::Plain>().
  * slow (libstdc++ only, direct route): a hash that says it is not fast, so that every node
    keeps its hash code. The captured values are exact; the prepared route cannot know the node
    layout and refuses (diagnostics session).
  * roots: a std::set with a stateful allocator and a std::unordered_set with a user std::hash,
    passed to the function themselves, and a std::list and a std::unordered_set that share one
    allocator template, which the header only names in the declaration of the function, plus a
    function that takes two such containers by pointer (nothing to read, the probe has to
    install and the event to arrive), on both routes.
  * rejected: a std::unique_ptr whose deleter stores another pointer type. It is left out by
    name, the record is PARTIAL and the member beside it is captured.
  * fancy: a std::vector whose allocator has a class as its pointer type. The direct route
    captures it. The prepared route refuses to prepare it (checked in the diagnostics session).

Capture only reads: no comparator, hash, equality, allocator or deleter is called, and nothing
is copied or changed. Every call operator of every policy of the fixture, every allocate and
deallocate and every deleter call px::note_policy_call(), and so does every copy of a stateful
policy or allocator and of one stateless functor. The program builds each record once
before its loop, then in every round remembers the counter, calls the functions, and stops
(exit code 3) if the counter changed or an owned object did. The test asserts that the program
is still running at the end of each session, and runs the program once for each way the stop
can happen (a call, a copy, a changed object), to show that it does happen.

How a captured value is read, per member: generically (elements(), at(), field("key"),
field("value")), with the deleter present in cpp_type() for the std::unique_ptr members (a
container member has no type name, only its role), and with typed
conversions. as<Container>() default-constructs the policies, so it is used where they are
empty classes. EventValue::into(container) fills a container the caller built with its policy
objects: it is used for a comparator with state, a function pointer, a hash with state and an
allocator with state. In the REPL the header is imported, so typed conversions run the policies
locally: the script defines its own px::note_policy_call().

A third session, the diagnostics session, runs without --fail-fast and attaches to a program of
its own. It runs statements that must fail and checks the texts in the transcript: a typed
conversion that would invent a policy, a typed conversion to a std::unique_ptr with a custom
deleter, a record mapping with a policy that holds state, and the preparation of the fancy
pointer record.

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

# Texts the product prints. They are the only expectations about wording in this file.
# The reason a std::unique_ptr whose deleter stores another pointer type is left out.
REASON_DELETER_POINTER = ("std::unique_ptr deleter 'px::HandleDeleter' stores the pointer type "
                          "'px::Handle' (only an ordinary pointer to the owned type is captured)")
# The direct route of this branch does not capture a std::unique_ptr at all yet (issue #178).
REASON_UNIQUE_DIRECT = "unsupported standard type/specialization: std::unique_ptr"
# A typed conversion that would have to invent a policy, and the way out it names.
TEXT_INTO = "EventValue::into"
TEXT_CUSTOM_DELETER = "custom deleter"
# `%cpp import --type` refuses a record whose container policy holds state.
TEXT_STATE = "holds state or cannot be default-constructed"
# `%probe prepare` refuses an allocator whose pointer is a class.
TEXT_PREPARE_ALLOCATOR = "cannot prepare standalone type 'px::OffsetAlloc<int>'"
TEXT_PREPARE_POINTER = "is not an ordinary pointer"
# `%probe prepare` refuses a container whose layout it cannot reproduce (libstdc++: a hash that
# says it is not fast makes every node keep its hash code).
TEXTS_PREPARE_LAYOUT = ("does not reproduce the layout the target headers give",
                        "inject with --include instead")

HEADER = r"""#pragma once
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace px {
// Every call of a comparator, hash, equality, allocator or deleter of this fixture lands here.
// The program stops when one happens while a probe captures a value.
void note_policy_call() noexcept;
long policy_calls() noexcept;

struct Key {
  int a = 0;
  int b = 0;
  bool operator<(const Key &o) const { return a != o.a ? a < o.a : b < o.b; }
  bool operator==(const Key &o) const { return a == o.a && b == o.b; }
};
struct Key2 {
  int a = 0;
  bool operator==(const Key2 &o) const { return a == o.a; }
};
enum class Color { red, green, blue };
struct LessRecord { int v = 0; };
struct SlowHash;
}

namespace std {
template <> struct hash<px::Key2> {
  size_t operator()(const px::Key2 &k) const noexcept {
    px::note_policy_call();
    return static_cast<size_t>(k.a);
  }
};
template <> struct equal_to<px::Color> {
  bool operator()(px::Color l, px::Color r) const {
    px::note_policy_call();
    return l == r;
  }
};
#ifdef __GLIBCXX__
template <> struct __is_fast_hash<px::SlowHash> : false_type {};
#endif
template <> struct less<px::LessRecord> {
  bool operator()(const px::LessRecord &l, const px::LessRecord &r) const {
    px::note_policy_call();
    return l.v < r.v;
  }
};
}

namespace px {
// Comparators.
struct KeyLess {
  bool operator()(const Key &l, const Key &r) const {
    note_policy_call();
    return l < r;
  }
};
inline bool descending(int l, int r) {
  note_policy_call();
  return l > r;
}
// A comparator with state and no default constructor.
struct ByMode {
  bool reversed;
  explicit ByMode(bool r) noexcept : reversed(r) {}
  ByMode(const ByMode &o) noexcept : reversed(o.reversed) { note_policy_call(); }
  bool operator()(int l, int r) const {
    note_policy_call();
    return reversed ? l > r : l < r;
  }
};
// A call operator with a deduced return type.
struct AutoLess {
  template <class A, class B> auto operator()(const A &a, const B &b) const {
    note_policy_call();
    return a > b;
  }
};
struct Transparent {
  using is_transparent = void;
  template <class L, class R> bool operator()(const L &l, const R &r) const {
    note_policy_call();
    return l < r;
  }
};

// Hashes and equalities.
struct KeyHash {
  // The one stateless functor whose copies are counted too.
  KeyHash() = default;
  KeyHash(const KeyHash &) noexcept { note_policy_call(); }
  std::size_t operator()(const Key &k) const {
    note_policy_call();
    return static_cast<std::size_t>(k.a) * 31u + static_cast<std::size_t>(k.b);
  }
};
// A call operator with a defaulted second parameter.
struct DefaultedHash {
  std::size_t operator()(int v, std::size_t seed = 0) const noexcept {
    note_policy_call();
    return static_cast<std::size_t>(v) + seed;
  }
};
// libstdc++ keeps the hash code in every node unless the hash is "fast"; this one says it is not,
// so the node layout differs from the one a package would assume for a noexcept hash.
struct SlowHash {
  std::size_t operator()(int v) const noexcept {
    note_policy_call();
    return static_cast<std::size_t>(v);
  }
};
struct TextHash {
  std::size_t operator()(const std::string &s) const {
    note_policy_call();
    return s.size();
  }
};
struct SeededHash {
  unsigned seed;
  explicit SeededHash(unsigned s) noexcept : seed(s) {}
  SeededHash(const SeededHash &o) noexcept : seed(o.seed) { note_policy_call(); }
  std::size_t operator()(int v) const noexcept {
    note_policy_call();
    return static_cast<std::size_t>(v) * 2654435761u + seed;
  }
};
struct CountingEqual {
  bool operator()(int l, int r) const noexcept {
    note_policy_call();
    return l == r;
  }
};
struct NoexceptHash {
  std::size_t operator()(int v) const noexcept {
    note_policy_call();
    return static_cast<std::size_t>(v);
  }
};
struct Outer {
  struct Hash {
    std::size_t operator()(int v) const {
      note_policy_call();
      return static_cast<std::size_t>(v) * 7u;
    }
  };
};

// A minimal C++11 allocator.
template <class T> struct Alloc {
  using value_type = T;
  Alloc() noexcept = default;
  template <class U> Alloc(const Alloc<U> &) noexcept {}
  T *allocate(std::size_t n) {
    note_policy_call();
    return static_cast<T *>(::operator new(n * sizeof(T)));
  }
  void deallocate(T *p, std::size_t) noexcept {
    note_policy_call();
    ::operator delete(p);
  }
};
template <class T, class U> bool operator==(const Alloc<T> &, const Alloc<U> &) noexcept {
  return true;
}
template <class T, class U> bool operator!=(const Alloc<T> &, const Alloc<U> &) noexcept {
  return false;
}

// A C++03 style allocator: it names its types, rebinds, and constructs and destroys.
struct LegacyBase {};
template <class T> struct Legacy : LegacyBase {
  typedef T value_type;
  typedef T *pointer;
  typedef const T *const_pointer;
  typedef T &reference;
  typedef const T &const_reference;
  typedef std::size_t size_type;
  typedef std::ptrdiff_t difference_type;
  template <class U> struct rebind { typedef Legacy<U> other; };
  Legacy() noexcept {}
  Legacy(const Legacy &) noexcept { note_policy_call(); }
  template <class U> Legacy(const Legacy<U> &) noexcept { note_policy_call(); }
  pointer allocate(size_type n, const void * = 0) {
    note_policy_call();
    return static_cast<pointer>(::operator new(n * sizeof(T)));
  }
  void deallocate(pointer p, size_type) {
    note_policy_call();
    ::operator delete(p);
  }
  size_type max_size() const noexcept { return static_cast<size_type>(-1) / sizeof(T); }
  void construct(pointer p, const T &v) { ::new (static_cast<void *>(p)) T(v); }
  void destroy(pointer p) { p->~T(); }
};
template <class T, class U> bool operator==(const Legacy<T> &, const Legacy<U> &) { return true; }
template <class T, class U> bool operator!=(const Legacy<T> &, const Legacy<U> &) { return false; }

// A stateful allocator. Its second template argument is not a type, so it has to rebind itself.
struct Pool { int id; };
template <class T, int N> struct Arena {
  using value_type = T;
  const Pool *pool;
  int id;
  Arena(const Pool *p, int i) noexcept : pool(p), id(i) {}
  Arena(const Arena &o) noexcept : pool(o.pool), id(o.id) { note_policy_call(); }
  template <class U> Arena(const Arena<U, N> &o) noexcept : pool(o.pool), id(o.id) {
    note_policy_call();
  }
  template <class U> struct rebind { using other = Arena<U, N>; };
  T *allocate(std::size_t n) {
    note_policy_call();
    return static_cast<T *>(::operator new(n * sizeof(T)));
  }
  void deallocate(T *p, std::size_t) noexcept {
    note_policy_call();
    ::operator delete(p);
  }
};
template <class T, class U, int N>
bool operator==(const Arena<T, N> &l, const Arena<U, N> &r) noexcept {
  return l.pool == r.pool && l.id == r.id;
}
template <class T, class U, int N>
bool operator!=(const Arena<T, N> &l, const Arena<U, N> &r) noexcept {
  return !(l == r);
}

// An allocator whose pointer type is a class (a "fancy pointer"). The address is stored
// scrambled, so that reading it as an ordinary pointer gives nothing useful.
template <class T> class OffsetPtr {
  static constexpr std::uintptr_t mask = 0x2a2a2a2a2a2aULL;
  std::uintptr_t bits_ = 0;
  static std::uintptr_t encode(T *p) noexcept {
    return p ? (reinterpret_cast<std::uintptr_t>(p) ^ mask) : 0;
  }
public:
  using element_type = T;
  using value_type = std::remove_cv_t<T>;
  using difference_type = std::ptrdiff_t;
  using pointer = OffsetPtr;
  using reference = std::add_lvalue_reference_t<T>;
  using iterator_category = std::random_access_iterator_tag;
  template <class U> using rebind = OffsetPtr<U>;

  OffsetPtr() noexcept = default;
  OffsetPtr(std::nullptr_t) noexcept {}
  explicit OffsetPtr(T *p) noexcept : bits_(encode(p)) {}
  template <class U, class = std::enable_if_t<std::is_convertible<U *, T *>::value>>
  OffsetPtr(const OffsetPtr<U> &o) noexcept : bits_(encode(o.get())) {}
  template <class U = T, class = std::enable_if_t<!std::is_void<U>::value>>
  static OffsetPtr pointer_to(U &r) noexcept { return OffsetPtr(std::addressof(r)); }

  T *get() const noexcept {
    return bits_ ? reinterpret_cast<T *>(bits_ ^ mask) : nullptr;
  }
  explicit operator bool() const noexcept { return bits_ != 0; }
  reference operator*() const noexcept { return *get(); }
  T *operator->() const noexcept { return get(); }
  reference operator[](difference_type n) const noexcept { return get()[n]; }
  OffsetPtr &operator++() noexcept { return *this += 1; }
  OffsetPtr operator++(int) noexcept { OffsetPtr old = *this; ++*this; return old; }
  OffsetPtr &operator--() noexcept { return *this -= 1; }
  OffsetPtr operator--(int) noexcept { OffsetPtr old = *this; --*this; return old; }
  OffsetPtr &operator+=(difference_type n) noexcept { bits_ = encode(get() + n); return *this; }
  OffsetPtr &operator-=(difference_type n) noexcept { return *this += -n; }
  friend OffsetPtr operator+(OffsetPtr p, difference_type n) noexcept { return p += n; }
  friend OffsetPtr operator+(difference_type n, OffsetPtr p) noexcept { return p += n; }
  friend OffsetPtr operator-(OffsetPtr p, difference_type n) noexcept { return p -= n; }
  friend difference_type operator-(const OffsetPtr &l, const OffsetPtr &r) noexcept {
    return l.get() - r.get();
  }
  friend bool operator==(const OffsetPtr &p, std::nullptr_t) noexcept { return !p; }
  friend bool operator==(std::nullptr_t, const OffsetPtr &p) noexcept { return !p; }
  friend bool operator!=(const OffsetPtr &p, std::nullptr_t) noexcept { return bool(p); }
  friend bool operator!=(std::nullptr_t, const OffsetPtr &p) noexcept { return bool(p); }
};
template <class A, class B>
bool operator==(const OffsetPtr<A> &l, const OffsetPtr<B> &r) noexcept {
  return l.get() == r.get();
}
template <class A, class B>
bool operator!=(const OffsetPtr<A> &l, const OffsetPtr<B> &r) noexcept {
  return l.get() != r.get();
}
template <class A, class B>
bool operator<(const OffsetPtr<A> &l, const OffsetPtr<B> &r) noexcept {
  return l.get() < r.get();
}
template <class A, class B>
bool operator>(const OffsetPtr<A> &l, const OffsetPtr<B> &r) noexcept {
  return l.get() > r.get();
}
template <class A, class B>
bool operator<=(const OffsetPtr<A> &l, const OffsetPtr<B> &r) noexcept {
  return l.get() <= r.get();
}
template <class A, class B>
bool operator>=(const OffsetPtr<A> &l, const OffsetPtr<B> &r) noexcept {
  return l.get() >= r.get();
}

template <class T> struct OffsetAlloc {
  using value_type = T;
  using pointer = OffsetPtr<T>;
  OffsetAlloc() noexcept = default;
  template <class U> OffsetAlloc(const OffsetAlloc<U> &) noexcept {}
  pointer allocate(std::size_t n) {
    note_policy_call();
    return pointer(static_cast<T *>(::operator new(n * sizeof(T))));
  }
  void deallocate(pointer p, std::size_t) noexcept {
    note_policy_call();
    ::operator delete(p.get());
  }
};
template <class T, class U>
bool operator==(const OffsetAlloc<T> &, const OffsetAlloc<U> &) noexcept {
  return true;
}
template <class T, class U>
bool operator!=(const OffsetAlloc<T> &, const OffsetAlloc<U> &) noexcept {
  return false;
}

// Deleters.
struct IntDeleter {
  void operator()(int *p) const {
    note_policy_call();
    delete p;
  }
};
inline void drop_key(Key *k) {
  note_policy_call();
  delete k;
}
struct StatefulDeleter {
  int *log;
  explicit StatefulDeleter(int *l) noexcept : log(l) {}
  StatefulDeleter(const StatefulDeleter &o) noexcept : log(o.log) { note_policy_call(); }
  void operator()(int *p) const {
    note_policy_call();
    ++*log;
    delete p;
  }
};
struct PointerDeleter {
  using pointer = int *;
  void operator()(int *p) const {
    note_policy_call();
    delete p;
  }
};
struct ArrayDeleter {
  void operator()(int *p) const {
    note_policy_call();
    delete[] p;
  }
};
// A pointer that is a class (a NullablePointer) and not an ordinary pointer.
struct Handle {
  int id = 0;
  Handle() = default;
  Handle(int i) noexcept : id(i) {}
  Handle(std::nullptr_t) noexcept {}
  explicit operator bool() const noexcept { return id != 0; }
  friend bool operator==(Handle l, Handle r) noexcept { return l.id == r.id; }
  friend bool operator!=(Handle l, Handle r) noexcept { return l.id != r.id; }
};
struct HandleDeleter {
  using pointer = Handle;
  void operator()(Handle) const { note_policy_call(); }
};

extern const Pool shared_pool;
extern int deleter_log;

using AllocVector = std::vector<int, Alloc<int>>;
using AllocString = std::basic_string<char, std::char_traits<char>, Alloc<char>>;
using AllocString16 = std::basic_string<char16_t, std::char_traits<char16_t>, Alloc<char16_t>>;
using LegacyString = std::basic_string<char, std::char_traits<char>, Legacy<char>>;
using AllocMap = std::map<int, int, std::less<int>, Alloc<std::pair<const int, int>>>;
using AllocDeque = std::deque<int, Alloc<int>>;
using AllocUnorderedMap = std::unordered_map<int, int, std::hash<int>, std::equal_to<int>,
                                             Alloc<std::pair<const int, int>>>;
using RootSet = std::set<int, std::less<int>, Arena<int, 64>>;
using RootHashed = std::unordered_set<Key2>;

struct Ordered {
  std::map<int, int, std::greater<int>> greater{{1, 10}, {3, 30}, {2, 20}};
  std::map<std::string, int, std::less<>> transparent_map{{"b", 2}, {"a", 1}, {"c", 3}};
  std::set<int, std::greater<int>> greater_set{4, 9, 6};
  std::set<Key, KeyLess> keys{Key{2, 1}, Key{1, 5}, Key{1, 2}};
  std::set<int, bool (*)(int, int)> by_pointer{{5, 1, 3}, &descending};
  std::map<int, std::string, ByMode> by_mode{{{1, "one"}, {3, "three"}, {2, "two"}},
                                             ByMode{true}};
  std::set<std::string, Transparent> transparent_set{"pear", "apple", "fig"};
  std::set<LessRecord> records{LessRecord{30}, LessRecord{10}, LessRecord{20}};
  std::set<int, AutoLess> auto_less{30, 10, 20};
};
struct Hashed {
  std::unordered_set<Key, KeyHash> keys{Key{1, 2}, Key{3, 4}, Key{5, 6}};
  std::unordered_set<Key2> natural{Key2{11}, Key2{22}, Key2{33}, Key2{44}, Key2{55}};
  std::unordered_map<std::string, int, TextHash> text{{"a", 1}, {"bb", 2}, {"cc", 3}, {"dddd", 4}};
  std::unordered_set<int, SeededHash, CountingEqual> seeded{
      {17, 28, 39, 40}, 8, SeededHash{7}, CountingEqual{}};
  std::unordered_map<int, std::string, NoexceptHash> noexcept_map{{1, "x"}, {2, "y"}, {3, "z"}};
  std::unordered_map<int, int, Outer::Hash> nested{{1, 100}, {2, 200}, {3, 300}};
  std::unordered_set<Color, std::hash<Color>, std::equal_to<Color>> colors{Color::red,
                                                                          Color::blue};
  std::unordered_set<int, DefaultedHash> defaulted{5, 6, 7};
};
struct Allocated {
  AllocVector vec{10, 20, 30};
  AllocString shorts{"short"};
  AllocString long_text{"a string that is longer than sixteen characters"};
  AllocString16 wide{u"héllo 世"};
  AllocMap map{{2, 20}, {1, 10}};
  AllocDeque deque{7, 8, 9};
  AllocUnorderedMap umap{{1, 11}, {2, 22}, {3, 33}};
  std::list<int, Legacy<int>> list{1, 2, 3};
  std::vector<long, Legacy<long>> legacy_vec{-1L, 1L << 40};
  std::vector<int, Arena<int, 64>> arena_vec{{4, 5, 6}, Arena<int, 64>(&shared_pool, 3)};
  std::set<int, std::less<int>, Arena<int, 64>> arena_set{
      {9, 8, 7}, std::less<int>(), Arena<int, 64>(&shared_pool, 3)};
  LegacyString legacy_text{"a string with a C++03 allocator, longer than the buffer"};
  std::map<AllocString, int> by_text{{AllocString("one"), 1},
                                     {AllocString("a key longer than sixteen characters"), 2},
                                     {AllocString("two"), 3}};
};
struct Owned {
  std::unique_ptr<int, IntDeleter> counted{new int(5)};
  std::unique_ptr<Key, void (*)(Key *)> keyed{new Key{3, 4}, &drop_key};
  std::unique_ptr<int, StatefulDeleter> stateful{new int(7), StatefulDeleter{&deleter_log}};
  std::unique_ptr<int, PointerDeleter> pointered{new int(8)};
  std::unique_ptr<int, IntDeleter> empty;
  std::unique_ptr<int[], ArrayDeleter> array{new int[3]{1, 2, 3}};
  int after = 9;
};
// Every container has a stateless policy, so `%cpp import` maps the record.
struct Plain {
  std::map<int, int, std::greater<int>> m{{1, 10}, {3, 30}, {2, 20}};
  std::unordered_set<Key, KeyHash> s{Key{1, 2}, Key{3, 4}};
  std::vector<int, Alloc<int>> v{4, 5, 6};
};
struct Rejected {
  std::unique_ptr<int, HandleDeleter> handle{Handle{3}};
  int after = 9;
};
struct Fancy {
  std::vector<int, OffsetAlloc<int>> v{1, 2, 3};
  int after = 9;
};
// libstdc++ only: the hash says it is not fast, so the nodes keep their hash codes.
struct Slow {
  std::unordered_set<int, SlowHash> s{1, 2, 3, 4, 5, 6, 7};
  std::unordered_map<int, std::string, SlowHash> m{{1, "a"}, {2, "b"}, {3, "c"}};
};

#define PX_CASES(X)                                                                      \
  X(ordered, Ordered) X(hashed, Hashed) X(allocated, Allocated) X(owned, Owned)          \
  X(rejected, Rejected) X(fancy, Fancy) X(plain, Plain) X(slow, Slow)
#define PX_DECLARE(name, Type) int f_##name(const Type &value);
PX_CASES(PX_DECLARE)
#undef PX_DECLARE
// Values that are themselves containers.
int f_root_set(const RootSet &value);
int f_root_hashed(const RootHashed &value);
// Containers that the header only names, by reference or by pointer: no member, alias or value
// of these types is in the header. They share one allocator template. The program builds them.
int f_root_pair(
    const std::list<int, Arena<int, 64>> &list,
    const std::unordered_set<int, std::hash<int>, std::equal_to<int>, Arena<int, 64>> &set);
int f_root_pointers(
    const std::deque<int, Arena<int, 64>> *deque,
    const std::unordered_map<int, int, std::hash<int>, std::equal_to<int>,
                             Arena<std::pair<const int, int>, 64>> *map);
}
"""

LIBRARY = r"""#include "px.hpp"
#include <atomic>
namespace px {
namespace {
std::atomic<long> calls{0};
}
void note_policy_call() noexcept { calls.fetch_add(1); }
long policy_calls() noexcept { return calls.load(); }
const Pool shared_pool{3};
int deleter_log = 0;
__attribute__((noinline)) int touch(const void *p) { return p != nullptr; }
#define PX_DEFINE(name, Type) \
  __attribute__((noinline)) int f_##name(const Type &value) { return touch(&value); }
PX_CASES(PX_DEFINE)
__attribute__((noinline)) int f_root_set(const RootSet &value) { return touch(&value); }
__attribute__((noinline)) int f_root_hashed(const RootHashed &value) { return touch(&value); }
// Containers the header only names. Nothing here instantiates them: the only description of
// them is the one that capture and preparation derive from the program.
__attribute__((noinline)) int f_root_pair(
    const std::list<int, Arena<int, 64>> &list,
    const std::unordered_set<int, std::hash<int>, std::equal_to<int>, Arena<int, 64>> &set) {
  return touch(&list) && touch(&set);
}
__attribute__((noinline)) int f_root_pointers(
    const std::deque<int, Arena<int, 64>> *deque,
    const std::unordered_map<int, int, std::hash<int>, std::equal_to<int>,
                             Arena<std::pair<const int, int>, 64>> *map) {
  return touch(deque) && touch(map);
}
}
"""

PROGRAM = r"""#include "px.hpp"
#include <iostream>
#include <string>
#include <unistd.h>
// A policy call during a round stops the program (3), and so does a changed owned object. A
// copy of a policy counts as a call: the copy constructors of the stateful policies and
// allocators note it. The argument asks for one of them on purpose, so that the test can see
// the program stop.
int main(int argc, char **argv) {
  const std::string stop = argc > 1 ? argv[1] : "";
  px::Ordered ordered;
  px::Hashed hashed;
  px::Allocated allocated;
  px::Owned owned;
  px::Rejected rejected;
  px::Fancy fancy;
  px::Plain plain;
  px::Slow slow;
  px::RootSet root_set{std::less<int>(), px::Arena<int, 64>(&px::shared_pool, 3)};
  root_set.insert({5, 3, 9, 1});
  px::RootHashed root_hashed{px::Key2{101}, px::Key2{202}, px::Key2{303}};
  std::list<int, px::Arena<int, 64>> pair_list{{7, 3, 5, 3},
                                               px::Arena<int, 64>(&px::shared_pool, 3)};
  std::unordered_set<int, std::hash<int>, std::equal_to<int>, px::Arena<int, 64>> pair_set(
      8, std::hash<int>(), std::equal_to<int>(), px::Arena<int, 64>(&px::shared_pool, 3));
  pair_set.insert({40, 10, 30, 20});
  std::deque<int, px::Arena<int, 64>> pair_deque{{1, 2, 3},
                                                  px::Arena<int, 64>(&px::shared_pool, 3)};
  std::unordered_map<int, int, std::hash<int>, std::equal_to<int>,
                     px::Arena<std::pair<const int, int>, 64>>
      pair_map(8, std::hash<int>(), std::equal_to<int>(),
               px::Arena<std::pair<const int, int>, 64>(&px::shared_pool, 3));
  pair_map.insert({{1, 10}, {2, 20}});
  std::cout << "ready" << std::endl;
  for (;;) {
    const long before = px::policy_calls();
    const int ok = px::f_ordered(ordered) + px::f_hashed(hashed) + px::f_allocated(allocated) +
                   px::f_owned(owned) + px::f_rejected(rejected) + px::f_fancy(fancy) +
                   px::f_plain(plain) + px::f_slow(slow) + px::f_root_set(root_set) +
                   px::f_root_hashed(root_hashed) + px::f_root_pair(pair_list, pair_set) +
                   px::f_root_pointers(&pair_deque, &pair_map);
    if (ok != 12) _exit(2);
    if (stop == "--stop-on=policy") px::note_policy_call();
    if (stop == "--stop-on=copy") { px::ByMode copy(ordered.by_mode.key_comp()); (void)copy; }
    if (stop == "--stop-on=owned") *owned.counted = 6;
    if (px::policy_calls() != before) _exit(3);
    if (*owned.counted != 5 || owned.keyed->a != 3 || owned.keyed->b != 4 ||
        *owned.stateful != 7 || *owned.pointered != 8 || owned.empty || owned.array[2] != 3 ||
        px::deleter_log != 0 || rejected.handle.get().id != 3 || owned.after != 9)
      _exit(3);
    usleep(100000);
  }
}
"""

CALLBACK = "struct Interceptor {\n  void pre(const Call &) {}\n  void post(const Call &) {}\n};\n"

# Helpers the checks share. `list` renders the elements of a container in the order captured,
# `bag` in sorted order (for the unordered containers).
PRELUDE = r"""#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
using tracer_repl::EventValue;
const bool direct_route = @DIRECT@;
auto need = [](bool ok, const char* what) { if (!ok) throw std::runtime_error(what); };
auto is = [](const std::string& got, const std::string& want, const char* what) { if (got != want) throw std::runtime_error(std::string(what) + ": got '" + got + "', expected '" + want + "'"); };
auto text = [](const EventValue& value) { return value.as<std::string>(); };
auto num = [](const EventValue& value, const char* name) { return value.field(name).as<long long>(); };
auto address = [](const EventValue& value, const char* name) { return value.field(name).as<unsigned long long>(); };
auto show = [](const EventValue& value) { return std::holds_alternative<std::string>(value.data()) ? value.as<std::string>() : std::to_string(value.as<long long>()); };
auto entry = [](const EventValue& item) { return show(item.field("key")) + "=" + show(item.field("value")); };
auto key_text = [](const EventValue& item) { return std::to_string(num(item, "a")) + "." + std::to_string(num(item, "b")); };
auto a_of = [](const EventValue& item) { return show(item.field("a")); };
auto v_of = [](const EventValue& item) { return show(item.field("v")); };
auto list = [](const EventValue& value, auto render) { std::string out; for (const auto& item : value.elements()) out += render(item) + ","; return out; };
auto bag = [](const EventValue& value, auto render) { std::vector<std::string> parts; for (const auto& item : value.elements()) parts.push_back(render(item)); std::sort(parts.begin(), parts.end()); std::string out; for (const auto& part : parts) out += part + ","; return out; };
auto named = [](const EventValue& value, const char* part, const char* what) { if (value.cpp_type().find(part) == std::string::npos) throw std::runtime_error(std::string(what) + ": the type '" + value.cpp_type() + "' does not name " + part); };
auto complete = [](const EventValue& value, const char* what) { if (!value.is_partial()) return; std::string why; for (const auto& item : value.unavailable()) why += item.first + ": " + item.second + "; "; throw std::runtime_error(std::string(what) + " was expected to be captured whole, left out: " + why); };
auto left_out = [](const EventValue& a, const char* member, const char* reason) { const auto found = a.unavailable().find(member); need(a.is_partial() && found != a.unavailable().end(), "the member was expected to be left out"); if (found->second.find(reason) == std::string::npos) throw std::runtime_error(std::string("unexpected reason for ") + member + ": " + found->second); };
// Issue #178: the direct route does not capture a std::unique_ptr member yet, so there it is
// either left out for that reason or captured, and the checks run on what is captured. The
// prepared route must capture it. Returns whether the member is there to be checked.
auto owned_member = [](const EventValue& a, const char* member) { const auto found = a.unavailable().find(member); if (found == a.unavailable().end()) return true; need(direct_route, (std::string("a unique_ptr member was left out on the prepared route: ") + member + ": " + found->second).c_str()); if (found->second.find("@UNIQUE_DIRECT@") == std::string::npos) throw std::runtime_error(std::string("unexpected reason for ") + member + ": " + found->second); return false; };
auto root_event = [](const auto& events, const char* prefix) { for (std::size_t i = events.size(); i-- > 0;) if (events.at(i).function_name().rfind(prefix, 0) == 0) return events.at(i); throw std::runtime_error(std::string("no event of ") + prefix); };
// A captured smart pointer that read its pointee.
auto reads = [](const EventValue& p, const char* what) { need(address(p, "address") != 0 && p.fields().count("value") && !p.field("value").is_null() && (p.fields().count("suppressed") == 0 || !p.field("suppressed").as<bool>()) && (p.fields().count("omitted") == 0 || text(p.field("omitted")).empty()), what); };
// A captured smart pointer that holds nothing, or holds an array whose extent is unknown.
auto no_pointee = [](const EventValue& p) { return p.fields().count("value") == 0 || p.field("value").is_null(); };
""".replace("@UNIQUE_DIRECT@", REASON_UNIQUE_DIRECT)


def checks():
    """{case: C++ statements over `e`, the POST event, and `got`, the events collected}.
    Statements throw on a wrong value."""
    return {
        "ordered": " ".join((
            'const auto a = e.argument_snapshot(0); complete(a, "Ordered");',
            'is(list(a.field("greater"), entry), "3=30,2=20,1=10,", "std::greater map");',
            'is(list(a.field("transparent_map"), entry), "a=1,b=2,c=3,", "std::less<> map");',
            'is(list(a.field("greater_set"), show), "9,6,4,", "std::greater set");',
            'is(list(a.field("keys"), key_text), "1.2,1.5,2.1,", "set with a comparator class");',
            'is(list(a.field("by_pointer"), show), "5,3,1,", "set ordered by a function");',
            'is(list(a.field("by_mode"), entry), "3=three,2=two,1=one,", "comparator with state");',
            'is(list(a.field("transparent_set"), show), "apple,fig,pear,", "transparent set");',
            'is(list(a.field("records"), v_of), "10,20,30,", "user std::less specialization");',
            'is(list(a.field("auto_less"), show), "30,20,10,", "comparator with a deduced '
            'return type");',
            # Typed conversions: the policies are empty classes, so they are made from nothing.
            'const auto g = a.field("greater").as<std::map<int, int, std::greater<int>>>();',
            'need(g.size() == 3 && g.begin()->first == 3 && g.begin()->second == 30 && '
            'g.rbegin()->first == 1, "typed std::greater map");',
            'const auto t = a.field("transparent_map")'
            '.as<std::map<std::string, int, std::less<>>>();',
            'need(t.size() == 3 && t.begin()->first == "a" && t.rbegin()->second == 3, '
            '"typed std::less<> map");',
            'const auto gs = a.field("greater_set").as<std::set<int, std::greater<int>>>();',
            'need(gs.size() == 3 && *gs.begin() == 9 && *gs.rbegin() == 4, '
            '"typed std::greater set");',
            'const auto ks = a.field("keys").as<std::set<px::Key, px::KeyLess>>();',
            'need(ks.size() == 3 && ks.begin()->a == 1 && ks.begin()->b == 2 && '
            'ks.rbegin()->a == 2 && ks.rbegin()->b == 1, "typed set with a comparator class");',
            'const auto ts = a.field("transparent_set")'
            '.as<std::set<std::string, px::Transparent>>();',
            'need(ts.size() == 3 && *ts.begin() == "apple" && *ts.rbegin() == "pear", '
            '"typed transparent set");',
            'const auto al = a.field("auto_less").as<std::set<int, px::AutoLess>>();',
            'need(al.size() == 3 && *al.begin() == 30 && *al.rbegin() == 10, '
            '"typed set with a deduced return type");',
            # into(): the container is built here with the policy objects it needs.
            'std::map<int, std::string, px::ByMode> by_mode((px::ByMode(true)));',
            'a.field("by_mode").into(by_mode);',
            'need(by_mode.size() == 3 && by_mode.begin()->first == 3 && '
            'by_mode.begin()->second == "three" && by_mode.key_comp().reversed, '
            '"into a map with a comparator with state");',
            'std::set<int, bool (*)(int, int)> by_pointer(&px::descending);',
            'a.field("by_pointer").into(by_pointer);',
            'need(by_pointer.size() == 3 && *by_pointer.begin() == 5 && '
            '*by_pointer.rbegin() == 1 && by_pointer.key_comp() == &px::descending, '
            '"into a set ordered by a function pointer");',
            'std::cout << "CASE ordered VALUES_OK\\n";',
        )),
        "hashed": " ".join((
            'const auto a = e.argument_snapshot(0); complete(a, "Hashed");',
            'is(bag(a.field("keys"), key_text), "1.2,3.4,5.6,", "set with a hash class");',
            'is(bag(a.field("natural"), a_of), "11,22,33,44,55,", "user std::hash, noexcept");',
            'is(bag(a.field("text"), entry), "a=1,bb=2,cc=3,dddd=4,", "map with a hash class");',
            'is(bag(a.field("seeded"), show), "17,28,39,40,", "hash and equality with state");',
            'is(bag(a.field("noexcept_map"), entry), "1=x,2=y,3=z,", "noexcept hash class");',
            'is(bag(a.field("nested"), entry), "1=100,2=200,3=300,", "hash nested in a class");',
            'is(bag(a.field("colors"), show), "0,2,", "user std::equal_to specialization");',
            'is(bag(a.field("defaulted"), show), "5,6,7,", "hash with a defaulted parameter");',
            'const auto ks = a.field("keys").as<std::unordered_set<px::Key, px::KeyHash>>();',
            'need(ks.size() == 3 && ks.count(px::Key{3, 4}) == 1 && ks.count(px::Key{9, 9}) == 0, '
            '"typed set with a hash class");',
            'const auto tm = a.field("text")'
            '.as<std::unordered_map<std::string, int, px::TextHash>>();',
            'need(tm.size() == 4 && tm.at("dddd") == 4 && tm.at("bb") == 2 && tm.at("cc") == 3, '
            '"typed map with a hash class");',
            'const auto nm = a.field("noexcept_map")'
            '.as<std::unordered_map<int, std::string, px::NoexceptHash>>();',
            'need(nm.size() == 3 && nm.at(2) == "y", "typed map with a noexcept hash");',
            'const auto ne = a.field("nested")'
            '.as<std::unordered_map<int, int, px::Outer::Hash>>();',
            'need(ne.size() == 3 && ne.at(3) == 300, "typed map with a nested hash");',
            'const auto cs = a.field("colors").as<std::unordered_set<px::Color, '
            'std::hash<px::Color>, std::equal_to<px::Color>>>();',
            'need(cs.size() == 2 && cs.count(px::Color::red) == 1 && '
            'cs.count(px::Color::blue) == 1 && cs.count(px::Color::green) == 0, '
            '"typed set with a user std::equal_to");',
            'const auto df = a.field("defaulted")'
            '.as<std::unordered_set<int, px::DefaultedHash>>();',
            'need(df.size() == 3 && df.count(6) == 1 && df.count(8) == 0, '
            '"typed set with a defaulted parameter");',
            'std::unordered_set<int, px::SeededHash, px::CountingEqual> '
            'seeded(8, px::SeededHash{7}, px::CountingEqual{});',
            'a.field("seeded").into(seeded);',
            'need(seeded.size() == 4 && seeded.count(39) == 1 && seeded.count(5) == 0 && '
            'seeded.hash_function().seed == 7, "into a set with a hash with state");',
            'std::cout << "CASE hashed VALUES_OK\\n";',
        )),
        "allocated": " ".join((
            'const auto a = e.argument_snapshot(0); complete(a, "Allocated");',
            'is(list(a.field("vec"), show), "10,20,30,", "vector with an allocator");',
            'is(text(a.field("shorts")), "short", "short string with an allocator");',
            'is(text(a.field("long_text")), "a string that is longer than sixteen characters", '
            '"long string with an allocator");',
            'need(num(a.field("wide"), "size") == 7 && text(a.field("wide").field("encoding")) == '
            '"utf-16le" && text(a.field("wide").field("units")).size() == 14, "char16_t string");',
            'is(list(a.field("map"), entry), "1=10,2=20,", "map with an allocator");',
            'is(list(a.field("deque"), show), "7,8,9,", "deque with an allocator");',
            'is(bag(a.field("umap"), entry), "1=11,2=22,3=33,", '
            '"unordered map with an allocator");',
            'is(list(a.field("list"), show), "1,2,3,", "list with a C++03 allocator");',
            'is(list(a.field("legacy_vec"), show), "-1,1099511627776,", "vector with a C++03 '
            'allocator");',
            'is(list(a.field("arena_vec"), show), "4,5,6,", "vector with a stateful allocator");',
            'is(list(a.field("arena_set"), show), "7,8,9,", "set with a stateful allocator");',
            'is(text(a.field("legacy_text")), '
            '"a string with a C++03 allocator, longer than the buffer", "string with a C++03 '
            'allocator");',
            'is(list(a.field("by_text"), entry), '
            '"a key longer than sixteen characters=2,one=1,two=3,", "map keyed by strings with an '
            'allocator");',
            'const auto v = a.field("vec").as<px::AllocVector>();',
            'need(v.size() == 3 && v[0] == 10 && v[2] == 30, "typed vector with an allocator");',
            'need(a.field("shorts").as<px::AllocString>() == px::AllocString("short") && '
            'a.field("long_text").as<px::AllocString>() == px::AllocString('
            '"a string that is longer than sixteen characters"), '
            '"typed strings with an allocator");',
            'need(a.field("wide").as<px::AllocString16>() == px::AllocString16('
            'u"h\\u00e9llo \\u4e16"), "typed char16_t string with an allocator");',
            'const auto m = a.field("map").as<px::AllocMap>();',
            'need(m.size() == 2 && m.at(1) == 10 && m.at(2) == 20, "typed map with an allocator");',
            'const auto d = a.field("deque").as<px::AllocDeque>();',
            'need(d.size() == 3 && d[0] == 7 && d[2] == 9, "typed deque with an allocator");',
            'const auto um = a.field("umap").as<px::AllocUnorderedMap>();',
            'need(um.size() == 3 && um.at(2) == 22, "typed unordered map with an allocator");',
            'const auto l = a.field("list").as<std::list<int, px::Legacy<int>>>();',
            'need(l.size() == 3 && l.front() == 1 && l.back() == 3, '
            '"typed list, C++03 allocator");',
            'const auto lv = a.field("legacy_vec").as<std::vector<long, px::Legacy<long>>>();',
            'need(lv.size() == 2 && lv[0] == -1 && lv[1] == (1L << 40), '
            '"typed vector, C++03 allocator");',
            'need(a.field("legacy_text").as<px::LegacyString>() == px::LegacyString('
            '"a string with a C++03 allocator, longer than the buffer"), '
            '"typed string with a C++03 allocator");',
            'const auto bt = a.field("by_text").as<std::map<px::AllocString, int>>();',
            'need(bt.size() == 3 && bt.at(px::AllocString("one")) == 1 && '
            'bt.at(px::AllocString("two")) == 3 && '
            'bt.at(px::AllocString("a key longer than sixteen characters")) == 2, '
            '"typed map keyed by strings with an allocator");',
            'const px::Pool pool{9};',
            'std::vector<int, px::Arena<int, 64>> arena_vec(px::Arena<int, 64>(&pool, 9));',
            'a.field("arena_vec").into(arena_vec);',
            'need(arena_vec.size() == 3 && arena_vec[1] == 5 && '
            'arena_vec.get_allocator().id == 9 && arena_vec.get_allocator().pool == &pool, '
            '"into a vector with a stateful allocator");',
            'std::set<int, std::less<int>, px::Arena<int, 64>> '
            'arena_set(std::less<int>(), px::Arena<int, 64>(&pool, 9));',
            'a.field("arena_set").into(arena_set);',
            'need(arena_set.size() == 3 && *arena_set.begin() == 7 && '
            'arena_set.get_allocator().id == 9, "into a set with a stateful allocator");',
            'std::cout << "CASE allocated VALUES_OK\\n";',
        )),
        "owned": " ".join((
            'const auto a = e.argument_snapshot(0); if (!direct_route) complete(a, "Owned");',
            'if (owned_member(a, "counted")) { const auto p = a.field("counted"); '
            'reads(p, "counted"); need(p.field("value").as<int>() == 5, "counted value"); '
            'named(p, "px::IntDeleter", "counted"); }',
            'if (owned_member(a, "keyed")) { const auto p = a.field("keyed"); reads(p, "keyed"); '
            'need(num(p.field("value"), "a") == 3 && num(p.field("value"), "b") == 4, '
            '"keyed value"); named(p, "(*)(px::Key *)", "keyed"); }',
            'if (owned_member(a, "stateful")) { const auto p = a.field("stateful"); '
            'reads(p, "stateful"); need(p.field("value").as<int>() == 7, "stateful value"); '
            'named(p, "px::StatefulDeleter", "stateful"); }',
            'if (owned_member(a, "pointered")) { const auto p = a.field("pointered"); '
            'reads(p, "pointered"); need(p.field("value").as<int>() == 8, "pointered value"); }',
            'if (owned_member(a, "empty")) { const auto p = a.field("empty"); '
            'need(address(p, "address") == 0 && no_pointee(p), "an empty unique_ptr"); }',
            'if (owned_member(a, "array")) { const auto p = a.field("array"); '
            'need(address(p, "address") != 0 && no_pointee(p), "an array: its address only"); }',
            'need(a.field("after").as<int>() == 9, "the member after the unique_ptr members");',
            'std::cout << "CASE owned VALUES_OK\\n";',
        )),
        "rejected": " ".join((
            'const auto a = e.argument_snapshot(0); need(a.is_partial(), "a partial record");',
            'const auto found = a.unavailable().find("handle");',
            'need(found != a.unavailable().end() && a.unavailable().size() == 1, '
            '"only handle is left out");',
            f'const bool by_deleter = found->second.find("{REASON_DELETER_POINTER}") != '
            'std::string::npos;',
            # Issue #178: the direct route may not know the type at all yet.
            f'const bool by_type = direct_route && found->second.find("{REASON_UNIQUE_DIRECT}") != '
            'std::string::npos;',
            'if (!by_deleter && !by_type) '
            'throw std::runtime_error("unexpected reason for handle: " + found->second);',
            'need(a.field("after").as<int>() == 9, "the member beside the one left out");',
            'std::cout << "CASE rejected VALUES_OK\\n";',
        )),
        "fancy": " ".join((
            'const auto a = e.argument_snapshot(0); complete(a, "Fancy");',
            'is(list(a.field("v"), show), "1,2,3,", "vector with a fancy pointer");',
            'need(a.field("after").as<int>() == 9, "the member after the vector");',
            'const auto v = a.field("v").as<std::vector<int, px::OffsetAlloc<int>>>();',
            'need(v.size() == 3 && v[0] == 1 && v[2] == 3, "typed vector with a fancy pointer");',
            'std::cout << "CASE fancy VALUES_OK\\n";',
        )),
        "slow": " ".join((
            'const auto a = e.argument_snapshot(0); complete(a, "Slow");',
            'is(bag(a.field("s"), show), "1,2,3,4,5,6,7,", "set whose nodes keep hash codes");',
            'is(bag(a.field("m"), entry), "1=a,2=b,3=c,", "map whose nodes keep hash codes");',
            'const auto s = a.field("s").as<std::unordered_set<int, px::SlowHash>>();',
            'need(s.size() == 7 && s.count(7) == 1 && s.count(8) == 0, "typed set");',
            'std::cout << "CASE slow VALUES_OK\\n";',
        )),
        "plain": " ".join((
            'const auto a = e.argument_snapshot(0); complete(a, "Plain");',
            'is(list(a.field("m"), entry), "3=30,2=20,1=10,", "the map of the record");',
            'is(bag(a.field("s"), key_text), "1.2,3.4,", "the set of the record");',
            'is(list(a.field("v"), show), "4,5,6,", "the vector of the record");',
            'const auto v = e.argument_as<px::Plain>(0);',
            'need(v.m.size() == 3 && v.m.begin()->first == 3 && v.m.rbegin()->first == 1 && '
            'v.m.at(2) == 20, "rebuilt std::greater map");',
            'need(v.s.size() == 2 && v.s.count(px::Key{3, 4}) == 1 && '
            'v.s.count(px::Key{1, 2}) == 1 && v.s.count(px::Key{5, 6}) == 0, '
            '"rebuilt set with a hash class");',
            'need(v.v.size() == 3 && v.v[0] == 4 && v.v[2] == 6, '
            '"rebuilt vector with an allocator");',
            'std::cout << "CASE plain VALUES_OK\\n";',
        )),
    }


TYPES = {
    "ordered": "Ordered", "hashed": "Hashed", "allocated": "Allocated", "owned": "Owned",
    "rejected": "Rejected", "fancy": "Fancy", "slow": "Slow", "plain": "Plain",
}


def route_cases(libstdcxx):
    """The cases of each route. The prepared route cannot prepare the fancy pointer record, nor
    the record whose hash codes libstdc++ keeps: the diagnostics session checks that."""
    return {
        "direct": ("ordered", "hashed", "allocated", "owned", "rejected", "fancy",
                   *(("slow",) if libstdcxx else ()), "plain"),
        "prepared": ("ordered", "hashed", "allocated", "owned", "rejected", "plain"),
    }


# Values that are themselves containers: the function, its parameter and the checks over `a`,
# the snapshot of the argument.
ROOTS = (
    ("f_root_set", "const std::set<int, std::less<int>, px::Arena<int, 64>> &", " ".join((
        'const auto a = e.argument_snapshot(0); complete(a, "root set");',
        'is(list(a, show), "1,3,5,9,", "root set with a stateful allocator");',
        'const px::Pool pool{9}; px::RootSet s(std::less<int>(), px::Arena<int, 64>(&pool, 9));',
        'a.into(s);',
        'need(s.size() == 4 && *s.begin() == 1 && *s.rbegin() == 9 && '
        's.get_allocator().id == 9, "into a root set with a stateful allocator");'))),
    ("f_root_hashed", "const std::unordered_set<px::Key2> &", " ".join((
        'const auto a = e.argument_snapshot(0); complete(a, "root hashed set");',
        'is(bag(a, a_of), "101,202,303,", "root set with a user std::hash");',))),
    ("f_root_pair", "const std::list<int, px::Arena<int, 64>> &, const std::unordered_set<int, "
     "std::hash<int>, std::equal_to<int>, px::Arena<int, 64>> &", " ".join((
         'const auto a = e.argument_snapshot(0); complete(a, "first argument");',
         'is(list(a, show), "7,3,5,3,", "root list with a stateful allocator");',
         'const auto b = e.argument_snapshot(1); complete(b, "second argument");',
         'is(bag(b, show), "10,20,30,40,", "root unordered set with a stateful allocator");',
         'const px::Pool pool{9}; '
         'std::list<int, px::Arena<int, 64>> l(px::Arena<int, 64>(&pool, 9));',
         'a.into(l);',
         'std::unordered_set<int, std::hash<int>, std::equal_to<int>, px::Arena<int, 64>> '
         'u(8, std::hash<int>(), std::equal_to<int>(), px::Arena<int, 64>(&pool, 9));',
         'b.into(u);',
         'need(l.size() == 4 && l.front() == 7 && l.get_allocator().id == 9 && u.size() == 4 && '
         'u.count(30) == 1 && u.get_allocator().id == 9, "into both root containers");'))),
    # Pointers are not snapshotted: it is enough that the probe installs (the prepared route
    # has to declare every allocator the two containers need) and that an event arrives.
    ("f_root_pointers", "const std::deque<int, px::Arena<int, 64>> *, const std::unordered_map<"
     "int, int, std::hash<int>, std::equal_to<int>, px::Arena<std::pair<const int, int>, 64>> *",
     ""),
)

# The diagnostics session: (name, the statements, the texts the transcript between this marker
# and the next must contain).
def diagnostics(header, packages, libstdcxx):
    return (
        ("into", 'std::cout << "DIAG into begin\\n";\n'
         '(void)tracer_repl::EventValue{}.as<std::map<int, std::string, px::ByMode>>();\n',
         (TEXT_INTO,)),
        ("deleter", 'std::cout << "DIAG deleter begin\\n";\n'
         '(void)tracer_repl::EventValue{}.as<std::unique_ptr<int, px::IntDeleter>>();\n',
         (TEXT_CUSTOM_DELETER,)),
        ("mapping", 'std::cout << "DIAG mapping begin\\n";\n'
         f'%cpp import "{header}" --type px::Ordered\n',
         (TEXT_STATE,)),
        ("prepare", 'std::cout << "DIAG prepare begin\\n";\n'
         f'%probe prepare "px::f_fancy(const px::Fancy &)" --include {header} '
         f"--output {packages / 'fancy'}\n",
         (TEXT_PREPARE_ALLOCATOR, TEXT_PREPARE_POINTER)),
        *((("layout", 'std::cout << "DIAG layout begin\\n";\n'
            f'%probe prepare "px::f_slow(const px::Slow &)" --include {header} '
            f"--output {packages / 'slow'}\n",
            TEXTS_PREPARE_LAYOUT),) if libstdcxx else ()),
    )


def uses_libstdcxx(compiler):
    """Whether the compiler's standard library is libstdc++ (its macro is defined by any of its
    headers)."""
    probe = subprocess.run([compiler, "-x", "c++", "-std=gnu++17", "-dM", "-E", "-"],
                           input="#include <cstddef>\n", capture_output=True, text=True)
    return "__GLIBCXX__" in probe.stdout


def run_program_alone(root, stop):
    """Runs the program with a request to stop on purpose. It must exit with 3."""
    with subprocess.Popen([root / "program", f"--stop-on={stop}"], cwd=root,
                          stdout=subprocess.PIPE, text=True) as target:
        try:
            assert target.stdout and target.stdout.readline().strip() == "ready"
            code = target.wait(timeout=60)
            assert code == 3, f"the program did not stop on a {stop} change: exit code {code}"
        finally:
            if target.poll() is None:
                target.terminate()
                target.wait(timeout=20)


def session(args, root, env, name, script, fail_fast, verify):
    """Runs the REPL over `script` against a fresh program; `verify(transcript)` runs while the
    program is still there. The program is gone on every path out."""
    with subprocess.Popen([root / "program"], cwd=root, stdout=subprocess.PIPE,
                          text=True) as target:
        try:
            assert target.stdout and target.stdout.readline().strip() == "ready"
            command = [args.repl, *(["--fail-fast"] if fail_fast else []), "--server", args.server,
                       "--agent", args.agent, "--attach", str(target.pid), "--timeout", "120"]
            result = subprocess.run(command, input=script + "%detach\n%quit\n", cwd=root, env=env,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                    timeout=1500)
            transcript = result.stdout
            (root / f"{name}.script").write_text(script)
            (root / f"{name}.log").write_text(transcript)
            verify(result, transcript)
            # A policy call, a deleter call or a change of an owned object stops the program.
            assert target.poll() is None, \
                f"the program stopped during the {name} session: {target.returncode}"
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
    expected = checks()
    assert set(expected) == set(TYPES)
    libstdcxx = uses_libstdcxx(args.compiler)
    cases = route_cases(libstdcxx)

    with tempfile.TemporaryDirectory(prefix="tracer-policies-") as path:
        root = Path(args.keep) if args.keep else Path(path)
        root.mkdir(parents=True, exist_ok=True)
        # The REPL keeps its history and caches in HOME.
        env["HOME"] = str(root / "home")
        (root / "home").mkdir(exist_ok=True)
        (root / "px.hpp").write_text(HEADER)
        (root / "library.cpp").write_text(LIBRARY)
        (root / "program.cpp").write_text(PROGRAM)
        (root / "interceptor.cpp").write_text(CALLBACK)
        flags = ["-std=gnu++17", "-g", "-O0", "-Wno-pedantic"]
        for command in (
                [args.compiler, *flags, "-fPIC", "-shared", "library.cpp", "-o", "libpx.so"],
                [args.compiler, *flags, "program.cpp", "-L.", "-lpx", "-pthread",
                 "-Wl,-rpath,$ORIGIN", "-o", "program"]):
            built = subprocess.run(command, cwd=root, capture_output=True, text=True)
            assert built.returncode == 0, built.stdout + built.stderr
        # %probe prepare reads the flags of the library from the directory it runs in.
        (root / "compile_commands.json").write_text(json.dumps([{
            "directory": str(root), "file": "library.cpp",
            "arguments": [args.compiler, *flags, "-fPIC", "-c", "library.cpp", "-o",
                          "library.o"]}]))

        # The program must stop when a policy is called or copied, or an owned object changes:
        # otherwise "still running at the end" would prove nothing.
        for stop in ("policy", "copy", "owned"):
            run_program_alone(root, stop)

        header, callback = root / "px.hpp", root / "interceptor.cpp"
        (root / "packages").mkdir(exist_ok=True)
        for route in ("direct", "prepared"):
            # The header is imported, so a typed conversion runs the policies here; they call
            # px::note_policy_call(), which the target defines, so the REPL defines its own.
            script = (f'%cpp import "{header}" --type px::Key\n'
                      "namespace px { void note_policy_call() noexcept {} }\n"
                      + PRELUDE.replace("@DIRECT@", "true" if route == "direct" else "false"))
            # Values that are themselves containers come first, while theirs are the only probes
            # of the session: the events are found by the prefix of their name in everything
            # the session receives for a few seconds.
            for name, parameter, _ in ROOTS:
                if route == "prepared":
                    selector, package = f"px::{name}({parameter})", root / "packages" / name
                    script += (f'%probe prepare "{selector}" --include {header} '
                               f"--output {package}\n"
                               f'%probe inject "{selector}" --callback {callback} '
                               f"--prepared {package} --prepared-mode require\n")
                else:
                    script += (f'%probe inject "px::{name}" --callback {callback} '
                               f"--include {header}\n")
            script += "%collect --phase POST --count 100000 --timeout 6 --as got_roots\n"
            for name, _, statements in ROOTS:
                script += (
                    f'{{ const auto e = root_event(tracer.batch("got_roots"), "px::{name}("); '
                    f'{statements} std::cout << "CASE {name} VALUES_OK\\n"; }}\n')
            for name in cases[route]:
                selector = f"px::f_{name}"
                if name == "plain":
                    # The one record `%cpp import` maps: the others have policies with state.
                    script += f'%cpp import "{header}" --type px::Plain\n'
                if route == "prepared":
                    selector += f"(const px::{TYPES[name]} &)"
                    package = root / "packages" / name
                    script += (f'%probe prepare "{selector}" --include {header} '
                               f"--output {package}\n"
                               f'%probe inject "{selector}" --callback {callback} '
                               f"--prepared {package} --prepared-mode require\n")
                else:
                    script += (f'%probe inject "{selector}" --callback {callback} '
                               f"--include {header}\n")
                # An event carries the demangled name on the direct route and the selector of
                # the package on the prepared one.
                script += (
                    f'%collect --name "px::f_{name}(const px::{TYPES[name]}&)" '
                    f'--name "px::f_{name}(const px::{TYPES[name]} &)" --phase POST '
                    f"--count 1 --timeout 60 --as got_{name}\n"
                    f'{{ auto got = tracer.batch("got_{name}"); '
                    f'if (got.size() < 1) throw std::runtime_error("no event: {name}"); '
                    f"const auto& e = got.at(0); {expected[name]} }}\n")

            def verify(result, transcript, route=route):
                assert result.returncode == 0, f"{route} route:\n{transcript[-6000:]}"
                for name in [*cases[route], *(name for name, _, _ in ROOTS)]:
                    assert f"CASE {name} VALUES_OK" in transcript, (route, name,
                                                                    transcript[-6000:])
            session(args, root, env, route, script, True, verify)

        # The statements that must fail run without --fail-fast, in one session. Each prints a
        # marker first, so the text of its failure is looked for between its marker and the next.
        steps = diagnostics(header, root / "packages", libstdcxx)
        script = (f'%cpp import "{header}" --type px::Key\n'
                  "namespace px { void note_policy_call() noexcept {} }\n"
                  "#include <map>\n#include <memory>\n#include <string>\n"
                  + "".join(statements for _, statements, _ in steps)
                  + 'std::cout << "DIAG done\\n";\n')

        def verify_diagnostics(_result, transcript):
            assert "DIAG done" in transcript, \
                f"the diagnostics session did not run to its end:\n{transcript[-6000:]}"
            for position, (name, _, texts) in enumerate(steps):
                start = transcript.index(f"DIAG {name} begin")
                following = [transcript.find(f"DIAG {other} begin", start)
                             for other, _, _ in steps[position + 1:]]
                end = min([index for index in following if index >= 0],
                          default=transcript.index("DIAG done", start))
                section = transcript[start:end]
                for text in texts:
                    assert text in section, (name, text, section[-3000:])
        session(args, root, env, "diagnostics", script, False, verify_diagnostics)
    return 0


if __name__ == "__main__":
    sys.exit(main())
