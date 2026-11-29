#pragma once

#include <algorithm>
#include <any>
#include <array>
#include <cstddef>
#include <deque>
#include <forward_list>
#include <list>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <queue>
#include <set>
#include <stack>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <valarray>
#include <variant>
#include <vector>

#include "bounded_proto.hpp"
#include "context_schema.hpp"
#include "tracer/compat.hpp"

namespace tracer::context_engine {

struct EncodeBudget {
  using Selector = CapturePathSelector;
  using PathStep = CapturePathStep;
  using Truncation = bool (*)(void*, ::tracer::compat::span<const PathStep>, std::uint64_t,
                              std::uint64_t) noexcept;
  std::size_t max_items = 100, items = 0, visits = 0, depth = 0, path_size = 0;
  // Set only while a followed member is encoded: the object came from a
  // pointer the target may have left stale, so out-of-line storage is read
  // through these checked primitives instead of being dereferenced.
  const char *(*copy)(const void *, std::size_t) noexcept = nullptr;
  bool (*readable)(const void *, std::size_t, std::size_t) noexcept = nullptr;
  bool (*in_scratch)(const void *, std::size_t) noexcept = nullptr;
  // Checked reads are system calls: one followed member may spend this many.
  std::size_t max_checks = 0, checks = 0;
  bool spend() noexcept {
    if (!max_checks || ++checks <= max_checks)
      return true;
    cut = "the checked reads of a followed member ran out: raise --checked-reads";
    return false;
  }
  // The most elements of one container (4096 for events; --vector-elements for
  // a followed member) and, in checked mode, the most bytes of one string
  // (--string-bytes). Set by the caller from the user's limits.
  std::size_t item_cap = 4096, string_cap = 0;
  // Why part of a followed member was left out or shortened; a static text
  // that names the option to raise.
  const char *cut = nullptr;
  bool truncated = false;
  CaptureLimits limits{};
  std::array<PathStep, max_capture_depth> path{};
  Truncation truncation = nullptr;
  void *truncation_context = nullptr;
  const char *failure = nullptr;
  // The owned pointees one capture has already taken, by address. It starts in
  // inline storage and grows on the heap up to `limit` addresses, so a capture
  // that meets a few smart pointers allocates nothing.
  struct PointerGraph {
    enum class Admission { added, seen, full };
    explicit PointerGraph(std::size_t limit) noexcept : limit(std::min(limit, max_capture_items)) {}

    // True when the address is new; false when it was seen or does not fit.
    bool admit(std::uintptr_t address) noexcept { return note(address) == Admission::added; }

    Admission note(std::uintptr_t address) noexcept {
      if (!address)
        return Admission::full;
      auto index = slot(address);
      while (slots[index]) {
        if (slots[index] == address)
          return Admission::seen;
        index = (index + 1) & mask;
      }
      if (count >= limit)
        return Admission::full;
      if (count == capacity) {
        if (!grow())
          return Admission::full;
        index = slot(address);
        while (slots[index])
          index = (index + 1) & mask;
      }
      slots[index] = address;
      order[count++] = address;
      return Admission::added;
    }

    std::size_t size() const noexcept { return count; }

    // Forgets the addresses admitted after the capture had `size` of them, in
    // reverse order: the newest entry is always the last of its probe run.
    void rewind(std::size_t size) noexcept {
      while (count > size) {
        const auto address = order[--count];
        auto index = slot(address);
        while (slots[index] != address)
          index = (index + 1) & mask;
        slots[index] = 0;
      }
    }

  private:
    static constexpr std::size_t inline_capacity = 8;

    std::size_t slot(std::uintptr_t address) const noexcept {
      // Mix aligned addresses before indexing a table kept at most half full.
      std::uint64_t hash = address;
      hash = (hash ^ (hash >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
      hash = (hash ^ (hash >> 27)) * UINT64_C(0x94d049bb133111eb);
      return static_cast<std::size_t>(hash ^ (hash >> 31)) & mask;
    }

    // One block holds the addresses in order of admission, then the table.
    bool grow() noexcept {
      const auto wider = std::min(limit, capacity * 4);
      if (wider <= capacity)
        return false;
      std::size_t table = 2 * inline_capacity;
      while (table < 2 * wider)
        table *= 2;
      std::unique_ptr<std::uintptr_t[]> block(new (std::nothrow) std::uintptr_t[wider + table]{});
      if (!block)
        return false;
      for (std::size_t i = 0; i < count; ++i)
        block[i] = order[i];
      heap = std::move(block);
      order = heap.get();
      slots = heap.get() + wider;
      capacity = wider;
      mask = table - 1;
      for (std::size_t i = 0; i < count; ++i) {
        auto index = slot(order[i]);
        while (slots[index])
          index = (index + 1) & mask;
        slots[index] = order[i];
      }
      return true;
    }

    std::uintptr_t inline_order[inline_capacity]{};
    std::uintptr_t inline_slots[2 * inline_capacity]{};
    std::unique_ptr<std::uintptr_t[]> heap;
    std::uintptr_t *order = inline_order, *slots = inline_slots;
    const std::size_t limit;
    std::size_t count = 0, capacity = inline_capacity, mask = 2 * inline_capacity - 1;
  };
  PointerGraph *pointer_graph = nullptr;
  // The objects being captured around the current value, innermost first: the
  // root record and the pointees of the smart pointers followed from it. Each
  // entry lives in the frame of the codec that follows the object, and names
  // its type, because a member at offset 0 shares the address of its owner.
  struct Active {
    std::uintptr_t address = 0;
    const void *type = nullptr;
    const Active *outer = nullptr;
  };
  template <class T> struct TypeTag {
    static constexpr char tag = 0;
  };
  template <class T> static const void *type_of() noexcept {
    return &TypeTag<std::remove_cv_t<T>>::tag;
  }
  const Active *active = nullptr;
  bool is_active(std::uintptr_t address, const void *type) const noexcept {
    for (const auto *entry = active; entry; entry = entry->outer)
      if (entry->address == address && entry->type == type)
        return true;
    return false;
  }
  // The limit behind `failure`, for a codec that can leave the failed part out.
  enum class Limit : std::uint8_t { none, depth, elements, traversal };
  Limit limit_hit = Limit::none;
  // Why the first pointee was left out by a limit: one of the values of a
  // smart pointer's `omitted` field ("depth", "bytes", "elements", "string").
  const char *pointee_cut = nullptr;
  // The limit that stopped the part of the capture a codec is about to leave
  // out, as the `omitted` text, or null when the failure is not one a capture
  // survives (traversal or work budget, a checked read, a codec error).
  const char *limit_reached(CaptureStatus status) const noexcept {
    switch (status) {
    case CaptureStatus::bytes_exceeded:
      return "bytes";
    case CaptureStatus::string_exceeded:
      return "string";
    case CaptureStatus::depth_exceeded:
      return "depth";
    case CaptureStatus::items_exceeded:
      return "elements";
    case CaptureStatus::ok:
      break;
    default:
      return nullptr;
    }
    return limit_hit == Limit::depth      ? "depth"
           : limit_hit == Limit::elements ? "elements"
                                          : nullptr;
  }
  struct Mark {
    std::size_t items = 0, depth = 0, path_size = 0, graph = 0;
    const char *cut = nullptr;
    bool truncated = false;
  };
  Mark mark() const noexcept {
    return {items, depth, path_size, pointer_graph ? pointer_graph->size() : 0, cut, truncated};
  }
  // Returns to a mark after the writer did: what was counted or noted for the
  // dropped part is given back, except the visits and the checked reads, which
  // bound the effort.
  void rewind(const Mark &mark) noexcept {
    items = mark.items;
    depth = mark.depth;
    path_size = mark.path_size;
    if (pointer_graph)
      pointer_graph->rewind(mark.graph);
    cut = mark.cut;
    truncated = mark.truncated;
    failure = nullptr;
    limit_hit = Limit::none;
  }
  bool enter() noexcept {
    if (++visits > limits.visits) {
      failure = "snapshot exceeds traversal budget";
      limit_hit = Limit::traversal;
      return false;
    }
    if (++depth > limits.depth) {
      failure = "snapshot exceeds depth budget";
      limit_hit = Limit::depth;
      return false;
    }
    return true;
  }
  void leave() noexcept {
    if (depth)
      --depth;
  }
  bool push(PathStep step) noexcept {
    if (path_size >= path.size())
      return false;
    path[path_size++] = step;
    return true;
  }
  void pop(std::size_t saved) noexcept { path_size = saved; }
  bool container(std::uint32_t field, std::size_t n,
                 std::size_t &selected) noexcept {
    if (max_items > item_cap)
      return false;
    selected = std::min(n, max_items);
    if (selected > limits.items - std::min(items, limits.items)) {
      failure = "snapshot exceeds element budget";
      limit_hit = Limit::elements;
      return false;
    }
    items += selected;
    ++visits;
    const auto saved = path_size;
    const bool already =
        path_size && path[path_size - 1].selector == Selector::field_number &&
        path[path_size - 1].number == field;
    if (!already && !push({Selector::field_number, field}))
      return false;
    if (n > selected &&
        (!truncation || !truncation(truncation_context,
                                    {path.data(), path_size}, n, selected))) {
      failure = "snapshot exceeds element budget";
      limit_hit = Limit::elements;
      pop(saved);
      return false;
    }
    pop(saved);
    return items <= limits.items && visits <= limits.visits;
  }
  // A container whose size is only known by walking it (std::forward_list) is encoded in one
  // pass: begin_walk() gives the most elements the walk may take, take() counts each element
  // before it is encoded, and end_walk() closes the container. A walk that stops before the end
  // has cut the container at `taken` elements and cannot say how many there were: with a
  // truncation callback the record carries kUnknownTotalItems, without one `text` is the failure.
  bool begin_walk(std::size_t &allowed) noexcept {
    if (max_items > item_cap)
      return false;
    allowed = max_items;
    return ++visits <= limits.visits;
  }
  bool take() noexcept {
    if (items >= limits.items) {
      failure = "snapshot exceeds element budget";
      limit_hit = Limit::elements;
      return false;
    }
    ++items;
    return true;
  }
  bool end_walk(std::uint32_t field, std::size_t taken, bool more, const char *text) noexcept {
    if (more) {
      const auto saved = path_size;
      const bool already =
          path_size && path[path_size - 1].selector == Selector::field_number &&
          path[path_size - 1].number == field;
      if (!already && !push({Selector::field_number, field}))
        return false;
      const bool recorded =
          truncation &&
          truncation(truncation_context, {path.data(), path_size}, kUnknownTotalItems, taken);
      pop(saved);
      if (!recorded) {
        failure = text;
        limit_hit = Limit::elements;
        return false;
      }
    }
    return items <= limits.items && visits <= limits.visits;
  }
};

template <class T> struct Codec;
// Encodes an ordinary State<T> message body into its own writer without adding
// an extra field-1 wrapper. Reusing the same budget across event slots keeps
// item, visit, depth, and truncation accounting cumulative; this function never
// resets counters.
template <class T>
bool encode_state_payload(BoundedProtoWriter &w, const T &value,
                          EncodeBudget &budget) noexcept {
  std::uint32_t field_number = 1;
  return Codec<T>::write_fields(w, value, budget, field_number);
}
template <class T> struct IsContainer : std::false_type {};
template <class T, std::size_t N>
struct IsContainer<T[N]> : std::true_type {};
template <class T, std::size_t N>
struct IsContainer<std::array<T, N>> : std::true_type {};
template <class T, class A>
struct IsContainer<std::vector<T, A>> : std::true_type {};
template <class T, class A>
struct IsContainer<std::deque<T, A>> : std::true_type {};
template <class T, class A>
struct IsContainer<std::list<T, A>> : std::true_type {};
template <class T, class C, class A>
struct IsContainer<std::set<T, C, A>> : std::true_type {};
template <class T, class H, class E, class A>
struct IsContainer<std::unordered_set<T, H, E, A>> : std::true_type {};
template <class K, class V, class C, class A>
struct IsContainer<std::map<K, V, C, A>> : std::true_type {};
template <class K, class V, class H, class E, class A>
struct IsContainer<std::unordered_map<K, V, H, E, A>> : std::true_type {};
template <class K, class V, class C, class A>
struct IsContainer<std::multimap<K, V, C, A>> : std::true_type {};
template <class K, class V, class H, class E, class A>
struct IsContainer<std::unordered_multimap<K, V, H, E, A>> : std::true_type {};
template <class T, class C, class A>
struct IsContainer<std::multiset<T, C, A>> : std::true_type {};
template <class T, class H, class E, class A>
struct IsContainer<std::unordered_multiset<T, H, E, A>> : std::true_type {};
template <class T, class A>
struct IsContainer<std::forward_list<T, A>> : std::true_type {};
template <class T> struct IsContainer<std::valarray<T>> : std::true_type {};
template <class T, class C> struct IsContainer<std::stack<T, C>> : std::true_type {};
template <class T, class C> struct IsContainer<std::queue<T, C>> : std::true_type {};
template <class T, class C, class P>
struct IsContainer<std::priority_queue<T, C, P>> : std::true_type {};
template <class T>
bool encode_value(BoundedProtoWriter &w, std::uint32_t field, const T &v,
                  EncodeBudget &b) noexcept {
  if (!b.enter())
    return false;
  const auto saved = b.path_size;
  if (!b.push({EncodeBudget::Selector::field_number, field})) {
    b.leave();
    return false;
  }
  const bool ok = Codec<T>::write(w, field, v, b);
  b.pop(saved);
  b.leave();
  return ok;
}

// The members of a union as "type name; type name". Generated code supplies them for a
// union it can name; a union's bytes are captured with or without them.
template <class T> struct UnionAlternatives {
  static constexpr const char *text = "";
};
// A union does not record which member is active, so none of them is read. The capture is
// the object representation, its size and the members the union could hold; the active
// member is reported as unknown. Field numbers match the union message in
// context_schema.cpp.
inline bool write_union(BoundedProtoWriter &w, std::uint32_t field, const void *storage,
                        std::size_t size, const char *alternatives) noexcept {
  if (!w.begin_message(field))
    return false;
  const bool ok = w.string(1, std::string_view(static_cast<const char *>(storage), size)) &&
                  w.u64(2, size) && w.string(3, std::string_view("unknown")) &&
                  w.string(4, std::string_view(alternatives));
  return w.end_message() && ok;
}
// For a union whose type has no name: generated code passes the address of its storage.
inline bool encode_union(BoundedProtoWriter &w, std::uint32_t field, const void *storage,
                         std::size_t size, const char *alternatives,
                         EncodeBudget &b) noexcept {
  if (!b.enter())
    return false;
  const bool ok = write_union(w, field, storage, size, alternatives);
  b.leave();
  return ok;
}

template <class T> struct Codec {
  static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T> || std::is_union_v<T>,
                "unsupported scalar codec");
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const T &v,
                    EncodeBudget &) noexcept {
    if constexpr (std::is_union_v<T>)
      return write_union(w, f, __builtin_addressof(v), sizeof(T), UnionAlternatives<T>::text);
    else if constexpr (std::is_same_v<T, bool>)
      return w.boolean(f, v);
    else if constexpr (std::is_floating_point_v<T> && sizeof(T) == 4)
      return w.f32(f, v);
    else if constexpr (std::is_floating_point_v<T>)
      return w.f64(f, v);
    // The varint of the sign-extended value: the encoding of a protobuf enum and, for an
    // enumeration too wide to be one, of int64, uint32 and uint64. Not sint64's ZigZag.
    else if constexpr (std::is_enum_v<T>)
      return w.u64(f, static_cast<std::uint64_t>(static_cast<std::int64_t>(v)));
    else if constexpr (std::is_signed_v<T>)
      return w.s64(f, static_cast<std::int64_t>(v));
    else
      return w.u64(f, static_cast<std::uint64_t>(v));
  }
};
// A volatile scalar is loaded once, as its declared type, and the copy is encoded.
// Volatile does not make the load atomic or the whole object a consistent snapshot.
template <class T> struct Codec<volatile T> {
  static_assert(std::is_scalar_v<T>, "volatile class storage has no codec");
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const volatile T &v,
                    EncodeBudget &b) noexcept {
    const T loaded = v;
    return Codec<T>::write(w, f, loaded, b);
  }
};
#if defined(__SIZEOF_INT128__)
// Two 64-bit halves, value = high * 2^64 + low; the high half of the signed type carries
// the sign. Field numbers match the __int128 messages in context_schema.cpp.
template <> struct Codec<__int128> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const __int128 &v,
                    EncodeBudget &) noexcept {
    if (!w.begin_message(f))
      return false;
    const bool ok = w.u64(1, static_cast<std::uint64_t>(v)) &&
                    w.s64(2, static_cast<std::int64_t>(v >> 64));
    return w.end_message() && ok;
  }
};
template <> struct Codec<unsigned __int128> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const unsigned __int128 &v,
                    EncodeBudget &) noexcept {
    if (!w.begin_message(f))
      return false;
    const bool ok = w.u64(1, static_cast<std::uint64_t>(v)) &&
                    w.u64(2, static_cast<std::uint64_t>(v >> 64));
    return w.end_message() && ok;
  }
};
#endif
// The bytes of the value in the target's long double format, least significant first,
// without the padding of its storage: a conversion to double would lose precision. Field
// numbers and format names match the long double message in context_schema.cpp.
template <> struct Codec<long double> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const long double &v,
                    EncodeBudget &) noexcept {
#if __LDBL_MANT_DIG__ == 64
    constexpr std::size_t size = 10;
    constexpr std::string_view format = "x87-extended-80";
#elif __LDBL_MANT_DIG__ == 113
    constexpr std::size_t size = 16;
    constexpr std::string_view format = "ieee-binary128";
#elif __LDBL_MANT_DIG__ == 53
    constexpr std::size_t size = 8;
    constexpr std::string_view format = "ieee-binary64";
#elif __LDBL_MANT_DIG__ == 106
    constexpr std::size_t size = 16;
    constexpr std::string_view format = "ibm-double-double";
#else
    constexpr std::size_t size = sizeof(long double);
    constexpr std::string_view format = "unknown";
#endif
    char bytes[sizeof(long double)];
    __builtin_memcpy(bytes, __builtin_addressof(v), sizeof(bytes));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    for (std::size_t i = 0; i < sizeof(bytes) / 2; ++i) {
      const char byte = bytes[i];
      bytes[i] = bytes[sizeof(bytes) - 1 - i];
      bytes[sizeof(bytes) - 1 - i] = byte;
    }
#endif
    if (!w.begin_message(f))
      return false;
    const bool ok = w.string(1, format) && w.string(2, std::string_view(bytes, size));
    return w.end_message() && ok;
  }
};
// An explicit null marker. The object is not read: every std::nullptr_t is null.
template <> struct Codec<std::nullptr_t> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const std::nullptr_t &,
                    EncodeBudget &) noexcept {
    if (!w.begin_message(f))
      return false;
    const bool ok = w.boolean(1, true);
    return w.end_message() && ok;
  }
};
// A pointer to member is the parts the Itanium C++ ABI gives it, never an address to
// follow. A data member pointer is the offset of the member (-1 when null). A member
// function pointer is a function address, or a vtable offset when the function is virtual,
// and the adjustment of `this`; the generic ABI marks a virtual function in the low bit of
// the pointer and the ARM variant in the low bit of the adjustment. Field numbers match
// the member pointer messages in context_schema.cpp.
template <class C, class M> struct Codec<M C::*> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, M C::*const &v,
                    EncodeBudget &) noexcept {
    if (!w.begin_message(f))
      return false;
    const bool null = v == nullptr;
    bool ok = false;
    if constexpr (std::is_member_function_pointer_v<M C::*>) {
      static_assert(sizeof(M C::*) == 2 * sizeof(std::ptrdiff_t),
                    "an Itanium member function pointer is two words");
      std::ptrdiff_t raw[2];
      __builtin_memcpy(raw, __builtin_addressof(v), sizeof(raw));
#if defined(__aarch64__) || defined(__arm__)
      constexpr std::string_view abi = "itanium-arm";
      const bool is_virtual = !null && (raw[1] & 1) != 0;
      const std::ptrdiff_t adjustment = raw[1] >> 1;
      const std::ptrdiff_t slot = raw[0];
#else
      constexpr std::string_view abi = "itanium";
      const bool is_virtual = !null && (raw[0] & 1) != 0;
      const std::ptrdiff_t adjustment = raw[1];
      const std::ptrdiff_t slot = raw[0] - 1;
#endif
      ok = w.string(1, abi) && w.boolean(2, null) && w.boolean(3, is_virtual) &&
           w.u64(4, null || is_virtual ? 0 : static_cast<std::uint64_t>(raw[0])) &&
           w.u64(5, is_virtual ? static_cast<std::uint64_t>(slot) : 0) &&
           w.s64(6, adjustment);
    } else {
      static_assert(sizeof(M C::*) == sizeof(std::ptrdiff_t),
                    "an Itanium data member pointer is one word");
      std::ptrdiff_t offset;
      __builtin_memcpy(&offset, __builtin_addressof(v), sizeof(offset));
      ok = w.string(1, std::string_view("itanium")) && w.boolean(2, null) && w.s64(3, offset);
    }
    return w.end_message() && ok;
  }
};
// The bytes of a string in checked mode: copied out with a checked read. A string longer
// than the cap is cut at a whole code unit of `unit` bytes.
inline bool checked_text(EncodeBudget &b, const char *data, std::size_t size,
                         std::string_view &text, std::size_t unit = 1) noexcept {
  if (!size) {
    text = {};
    return true;
  }
  // Checked mode always has a cap (--string-bytes); 0 keeps no bytes of a string.
  if (size > b.string_cap) {
    size = b.string_cap - b.string_cap % unit;
    b.cut = "a string was shortened: raise --string-bytes (and --snapshot-slice, which also bounds it)";
    b.truncated = true;
  }
  // A cap below one code unit keeps none, and there is nothing to read.
  if (!size) {
    text = {};
    return true;
  }
  if (b.in_scratch && b.in_scratch(data, size)) {
    text = std::string_view(data, size);
    return true;
  }
  if (!b.spend())
    return false;
  const char *copy = b.copy(data, size);
  if (!copy)
    return false;
  text = std::string_view(copy, size);
  return true;
}
template <> struct Codec<std::string> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::string &v, EncodeBudget &b) noexcept {
    if (b.copy) {
      std::string_view text;
      return checked_text(b, v.data(), v.size(), text) && w.string(f, text);
    }
    return w.string(f, v);
  }
};
template <> struct Codec<std::string_view> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    std::string_view v, EncodeBudget &b) noexcept {
    if (b.copy) {
      std::string_view text;
      return checked_text(b, v.data(), v.size(), text) && w.string(f, text);
    }
    return w.string(f, v);
  }
};
// A string or view of wchar_t, char16_t or char32_t is a record of its code units exactly as
// stored: no conversion, no validation (an embedded NUL, an unpaired surrogate or an invalid
// UTF-32 value is kept). `units` is in the byte order that `encoding` names; `size` is the
// number of code units the source held, more than `units` holds only when a limit cut the
// string. The limit counts the bytes of the code units. Field numbers match the wide string
// messages in context_schema.cpp.
template <class C>
inline constexpr bool is_wide_string_unit_v =
    std::is_same_v<C, wchar_t> || std::is_same_v<C, char16_t> || std::is_same_v<C, char32_t>;
template <class C>
bool write_wide_string(BoundedProtoWriter &w, std::uint32_t f, const C *data, std::size_t count,
                       EncodeBudget &b) noexcept {
  static_assert(is_wide_string_unit_v<C>, "only wchar_t, char16_t and char32_t strings have a wide codec");
  static_assert(sizeof(C) == 2 || sizeof(C) == 4, "a code unit is two or four bytes");
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  constexpr std::string_view encoding = sizeof(C) == 2 ? "utf-16be" : "utf-32be";
#else
  constexpr std::string_view encoding = sizeof(C) == 2 ? "utf-16le" : "utf-32le";
#endif
  // A length in bytes that does not fit is as good as over the limit: the writer refuses it
  // before a byte is read.
  std::size_t bytes = 0;
  if (__builtin_mul_overflow(count, sizeof(C), &bytes))
    bytes = static_cast<std::size_t>(-1);
  const char *raw = reinterpret_cast<const char *>(data);
  std::string_view units;
  if (b.copy) {
    if (!checked_text(b, raw, bytes, units, sizeof(C)))
      return false;
  } else {
    units = std::string_view(raw, bytes);
  }
  if (!w.begin_message(f))
    return false;
  const bool ok = w.label(1, encoding) && w.u64(2, sizeof(C)) && w.string(3, units) &&
                  w.u64(4, count);
  return w.end_message() && ok;
}
// The traits and the allocator of a string are never called: only data() and size() are read.
// The schema admits a string whose allocator stores an ordinary pointer.
template <class C, class T, class A> struct Codec<std::basic_string<C, T, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const std::basic_string<C, T, A> &v,
                    EncodeBudget &b) noexcept {
    if constexpr (std::is_same_v<C, char>) {
      if (b.copy) {
        std::string_view text;
        return checked_text(b, v.data(), v.size(), text) && w.string(f, text);
      }
      return w.string(f, std::string_view(v.data(), v.size()));
    } else {
      return write_wide_string(w, f, v.data(), v.size(), b);
    }
  }
};
template <class C, class T> struct Codec<std::basic_string_view<C, T>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, std::basic_string_view<C, T> v,
                    EncodeBudget &b) noexcept {
    return write_wide_string(w, f, v.data(), v.size(), b);
  }
};
template <class T> struct Codec<T *> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, T *v,
                    EncodeBudget &) noexcept {
    return w.u64(f, reinterpret_cast<std::uintptr_t>(v));
  }
};
template <class A, class B> struct Codec<std::pair<A, B>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::pair<A, B> &v, EncodeBudget &b) noexcept {
    if (!w.begin_message(f))
      return false;
    const bool ok = encode_value(w, 1, v.first, b) && encode_value(w, 2, v.second, b);
    return w.end_message() && ok;
  }
};
template <class... T> struct Codec<std::tuple<T...>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::tuple<T...> &v, EncodeBudget &b) noexcept {
    if (!w.begin_message(f))
      return false;
    std::uint32_t field = 1;
    const bool ok = std::apply([&](const auto &...item) {
      return (encode_value(w, field++, item, b) && ...);
    }, v);
    return w.end_message() && ok;
  }
};
template <class T>
bool encode_present_value(BoundedProtoWriter &w, std::uint32_t field,
                          const T &value, EncodeBudget &budget) noexcept {
  if (!w.begin_message(field))
    return false;
  const bool ok = encode_value(w, 1, value, budget);
  return w.end_message() && ok;
}

// The payload of a std::any, by the types it is tried as: the non-throwing pointer form of
// std::any_cast. `kind` names the type that matched. An int, a bool and a std::string have a
// field each; every other arithmetic type is widened to signed_value, unsigned_value or
// float_value without loss. A payload of any other type is not copied: `kind` is "opaque"
// and type_name is the name its type_info gives. Field numbers match the std::any snapshot
// descriptor in context_schema.cpp.
template <> struct Codec<std::any> {
  template <class T>
  static bool arithmetic(BoundedProtoWriter &w, const std::any &value, std::string_view kind,
                         bool &ok) noexcept {
    const auto *payload = std::any_cast<T>(&value);
    if (!payload)
      return false;
    if (!w.label(1, kind) || !w.begin_message(std::is_floating_point_v<T> ? 8
                                              : std::is_signed_v<T>       ? 6
                                                                          : 7)) {
      ok = false;
      return true;
    }
    if constexpr (std::is_floating_point_v<T>)
      ok = w.f64(1, static_cast<double>(*payload));
    else if constexpr (std::is_signed_v<T>)
      ok = w.s64(1, static_cast<std::int64_t>(*payload));
    else
      ok = w.u64(1, static_cast<std::uint64_t>(*payload));
    ok = w.end_message() && ok;
    return true;
  }

  static bool write(BoundedProtoWriter &w, std::uint32_t field,
                    const std::any &value, EncodeBudget &budget) noexcept {
    if (!w.begin_message(field))
      return false;
    const auto write_payload = [&] {
      if (!value.has_value())
        return w.string(1, "empty");
      if (const auto *integer = std::any_cast<int>(&value))
        return w.string(1, "int") && encode_present_value(w, 2, *integer, budget);
      if (const auto *flag = std::any_cast<bool>(&value))
        return w.string(1, "bool") && encode_present_value(w, 3, *flag, budget);
      if (const auto *text = std::any_cast<std::string>(&value))
        return w.string(1, "string") && encode_present_value(w, 4, *text, budget);
      bool ok = true;
      if (arithmetic<double>(w, value, "double", ok) || arithmetic<float>(w, value, "float", ok) ||
          arithmetic<long>(w, value, "long", ok) ||
          arithmetic<unsigned long>(w, value, "unsigned long", ok) ||
          arithmetic<unsigned>(w, value, "unsigned int", ok) ||
          arithmetic<long long>(w, value, "long long", ok) ||
          arithmetic<unsigned long long>(w, value, "unsigned long long", ok) ||
          arithmetic<short>(w, value, "short", ok) ||
          arithmetic<unsigned short>(w, value, "unsigned short", ok) ||
          arithmetic<char>(w, value, "char", ok) ||
          arithmetic<signed char>(w, value, "signed char", ok) ||
          arithmetic<unsigned char>(w, value, "unsigned char", ok))
        return ok;
#if defined(__cpp_rtti)
      return w.string(1, "opaque") &&
             encode_present_value(w, 5, std::string_view(value.type().name()), budget);
#else
      return w.string(1, "opaque");
#endif
    };
    const bool ok = write_payload();
    return w.end_message() && ok;
  }
};

// The parts of the standard value types that capture reads through their public interface
// (issue #176). Generated code specializes Codec<T> for each such type it meets and calls
// one of these: the type is complete where that code is compiled, so this header needs none
// of <chrono>, <complex>, <bitset>, <atomic>, <functional>, <system_error>, <exception>,
// <thread> or <filesystem>. Nothing here calls code of the target, takes a lock, allocates
// or changes what it reads. Field numbers match describe_standard in context_schema.cpp.
namespace standard_value {
// The count in the representation of the duration, and the period as a fraction of a second.
template <class Duration>
bool duration(BoundedProtoWriter &w, std::uint32_t field, const Duration &value,
              EncodeBudget &budget) noexcept {
  if (!w.begin_message(field))
    return false;
  const auto count = value.count();
  const bool ok = encode_value(w, 1, count, budget) &&
                  w.s64(2, static_cast<std::int64_t>(Duration::period::num)) &&
                  w.s64(3, static_cast<std::int64_t>(Duration::period::den));
  return w.end_message() && ok;
}
// The clock names what the time is measured against: a steady-clock time is not a date.
template <class TimePoint>
bool time_point(BoundedProtoWriter &w, std::uint32_t field, const TimePoint &value,
                std::string_view clock, EncodeBudget &budget) noexcept {
  if (!w.begin_message(field))
    return false;
  const auto since_epoch = value.time_since_epoch();
  const bool ok = w.label(1, clock) && encode_value(w, 2, since_epoch, budget);
  return w.end_message() && ok;
}
template <class Complex>
bool complex(BoundedProtoWriter &w, std::uint32_t field, const Complex &value,
             EncodeBudget &budget) noexcept {
  if (!w.begin_message(field))
    return false;
  const auto real = value.real(), imag = value.imag();
  const bool ok = encode_value(w, 1, real, budget) && encode_value(w, 2, imag, budget);
  return w.end_message() && ok;
}
// All the bits, where the object stores them: bit i is bit i % 8 of byte i / 8. Generated
// code calls this only for a layout of unsigned words on a little-endian target, so the
// bytes of the object are the bytes of the value and no copy of any size is made. A set of
// at most 64 bits is also given as a number.
inline bool bitset(BoundedProtoWriter &w, std::uint32_t field, const void *storage,
                   unsigned long long bits) noexcept {
  if (!w.begin_message(field))
    return false;
  const auto bytes = static_cast<std::size_t>((bits + 7) / 8);
  bool ok = w.u64(1, bits) &&
            w.string(2, std::string_view(static_cast<const char *>(storage), bytes));
  if (ok && bits <= 64) {
    std::uint64_t number = 0;
    __builtin_memcpy(&number, storage, bytes);
    ok = w.u64(3, number);
  }
  return w.end_message() && ok;
}
// The value one load of an atomic returned, as the type it holds.
template <class T>
bool loaded(BoundedProtoWriter &w, std::uint32_t field, const T &value,
            EncodeBudget &budget) noexcept {
  return Codec<T>::write(w, field, value, budget);
}
// A function wrapper is never called, and neither is its manager: only whether it holds a
// target is read, so the type of the target is reported as unavailable.
inline bool function(BoundedProtoWriter &w, std::uint32_t field, bool empty,
                     std::string_view signature) noexcept {
  if (!w.begin_message(field))
    return false;
  const bool ok = w.boolean(1, empty) && w.label(2, signature) &&
                  w.label(3, empty ? std::string_view() : std::string_view("unavailable"));
  return w.end_message() && ok;
}
// An error code or condition: its value and the identity of its category. The address is
// the identity inside the target process; the name is given for the two categories of the
// library and is "unknown" for any other, whose name() is a virtual function of the program.
inline bool error(BoundedProtoWriter &w, std::uint32_t field, int value, const void *category,
                  const void *generic_category, const void *system_category) noexcept {
  if (!w.begin_message(field))
    return false;
  const std::string_view name = category == generic_category  ? "generic"
                                : category == system_category ? "system"
                                                              : "unknown";
  const bool ok = w.s64(1, value) && w.label(2, name) &&
                  w.u64(3, reinterpret_cast<std::uintptr_t>(category));
  return w.end_message() && ok;
}
// Whether an exception is referred to. The exception is not rethrown, copied or read.
inline bool exception(BoundedProtoWriter &w, std::uint32_t field, bool null) noexcept {
  if (!w.begin_message(field))
    return false;
  const bool ok = w.boolean(1, null);
  return w.end_message() && ok;
}
// A thread id has no public value but its equality: the object representation is kept, so
// that two captures of one session compare, and whether it names a thread at all. It is
// not the thread id of the operating system.
inline bool thread_id(BoundedProtoWriter &w, std::uint32_t field, const void *storage,
                      std::size_t size, bool is_thread) noexcept {
  if (!w.begin_message(field))
    return false;
  const bool ok = w.string(1, std::string_view(static_cast<const char *>(storage), size)) &&
                  w.boolean(2, is_thread);
  return w.end_message() && ok;
}
} // namespace standard_value

template <class T> struct Codec<std::optional<T>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t field,
                    const std::optional<T> &value, EncodeBudget &budget) noexcept {
    return !value || encode_present_value(w, field, *value, budget);
  }
};

template <> struct Codec<std::monostate> {
  static bool write(BoundedProtoWriter &w, std::uint32_t field,
                    std::monostate, EncodeBudget &) noexcept {
    return w.begin_message(field) && w.end_message();
  }
};

template <class... T> struct Codec<std::variant<T...>> {
  using Variant = std::variant<T...>;

  template <std::size_t... I>
  static bool write_active(BoundedProtoWriter &w, const Variant &value,
                           EncodeBudget &budget, std::index_sequence<I...>) noexcept {
    return ((value.index() == I &&
             encode_present_value(w, I + 2, std::get<I>(value), budget)) || ...);
  }

  static bool write(BoundedProtoWriter &w, std::uint32_t field,
                    const Variant &value, EncodeBudget &budget) noexcept {
    if (!w.begin_message(field))
      return false;
    const bool ok = w.u64(1, value.index()) &&
        (value.valueless_by_exception() ||
         write_active(w, value, budget, std::index_sequence_for<T...>{}));
    return w.end_message() && ok;
  }
};

template <class T, class = void> struct CanSnapshotPointee : std::false_type {};
template <class T>
struct CanSnapshotPointee<T, std::void_t<decltype(sizeof(T))>>
    : std::bool_constant<std::is_object_v<T> && !std::is_array_v<T> &&
                         !std::is_volatile_v<T>> {};

// A smart pointer is captured as its address and, when it owns an object that
// can be read, a copy of the object. The copy is left out, and `omitted` says
// why, when the object
//   "cycle"    is being captured around this pointer (it is an owner of itself),
//   "alias"    was captured earlier in the same snapshot, through another pointer,
//   "depth", "bytes", "elements", "string"
//              did not fit a limit of the capture: what was written for it is
//              dropped, the rest of the snapshot is kept and the snapshot carries
//              a note naming the limit.
// The address identifies the object in all three cases. Field numbers match the
// smart pointer descriptor in context_schema.cpp.
template <class T, class Pointer>
bool encode_snapshot_pointer(BoundedProtoWriter &w, std::uint32_t field,
                             Pointer *pointer, bool owned,
                             EncodeBudget &budget) noexcept {
  if (!w.begin_message(field))
    return false;
  const auto address = reinterpret_cast<std::uintptr_t>(pointer);
  const char *omitted = "";
  bool ok = w.u64(1, address);
  if (ok && owned && pointer) {
    // The object is forgotten again if its copy turns out not to fit.
    [[maybe_unused]] const auto budget_mark = budget.mark();
    if (budget.is_active(address, EncodeBudget::type_of<T>())) {
      omitted = "cycle";
    } else if (budget.pointer_graph) {
      const auto admission = budget.pointer_graph->note(address);
      if (admission == EncodeBudget::PointerGraph::Admission::seen)
        omitted = "alias";
      else if (admission == EncodeBudget::PointerGraph::Admission::full)
        omitted = "elements";
    }
    if constexpr (CanSnapshotPointee<T>::value)
      if (!*omitted) {
        // A pointee that is not wholly readable is left out, not dereferenced.
        if (!budget.readable ||
            (budget.spend() && budget.readable(pointer, sizeof(T), alignof(T)))) {
          const auto writer_mark = w.mark();
          const EncodeBudget::Active here{address, EncodeBudget::type_of<T>(), budget.active};
          budget.active = &here;
          ok = encode_present_value(w, 2, *pointer, budget);
          budget.active = here.outer;
          if (!ok) {
            const char *limit = budget.limit_reached(w.status());
            if (limit && w.rewind(writer_mark)) {
              budget.rewind(budget_mark);
              omitted = limit;
              ok = true;
            }
          }
        }
      }
    if (*omitted && omitted[0] != 'c' && omitted[0] != 'a' && !budget.pointee_cut)
      budget.pointee_cut = omitted;
  }
  ok = ok && w.boolean(3, *omitted != 0) && w.label(4, omitted);
  return w.end_message() && ok;
}

// Encodes the root of a capture as field 1. A record root is an object that a
// smart pointer below it may own again; that pointer closes a cycle.
template <class T>
bool encode_root(BoundedProtoWriter &w, const T &value, EncodeBudget &budget) noexcept {
  if constexpr (std::is_class_v<T>) {
    const EncodeBudget::Active root{reinterpret_cast<std::uintptr_t>(std::addressof(value)),
                                    EncodeBudget::type_of<T>(), budget.active};
    budget.active = &root;
    const bool ok = encode_value(w, 1, value, budget);
    budget.active = root.outer;
    return ok;
  } else {
    return encode_value(w, 1, value, budget);
  }
}

// The deleter is never called and ownership is never copied: the address is read as it is
// stored, so any deleter whose pointer is an ordinary pointer is captured.
template <class T, class D> struct Codec<std::unique_ptr<T, D>> {
  static_assert(std::is_pointer_v<typename std::unique_ptr<T, D>::pointer>,
                "a unique_ptr whose deleter stores a class pointer type is not captured");
  static bool write(BoundedProtoWriter &w, std::uint32_t field,
                    const std::unique_ptr<T, D> &value, EncodeBudget &budget) noexcept {
    return encode_snapshot_pointer<T>(w, field, value.get(), true, budget);
  }
};

template <class T> struct Codec<std::shared_ptr<T>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t field,
                    const std::shared_ptr<T> &value, EncodeBudget &budget) noexcept {
    // The control block is not read in checked mode; the pointee is checked.
    return encode_snapshot_pointer<T>(w, field, value.get(),
                                      budget.readable ? true : value.use_count() != 0, budget);
  }
};

template <class T> struct Codec<std::weak_ptr<T>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t field,
                    const std::weak_ptr<T> &value, EncodeBudget &b) noexcept {
    // In checked mode the control block is not read: the pointer is reported
    // as expired, never as alive.
    if (b.readable)
      return w.begin_message(field) && w.boolean(1, true) && w.end_message();
    return w.begin_message(field) && w.boolean(1, value.expired()) && w.end_message();
  }
};

// One element of a sequence, at index `k`; an element that is a container is wrapped in a message.
template <class Value, class Item>
bool encode_sequence_item(BoundedProtoWriter &w, std::uint32_t f, const Item &item,
                          std::size_t k, EncodeBudget &b) noexcept {
  const auto saved = b.path_size;
  if (!b.push({EncodeBudget::Selector::list_index, k}))
    return false;
  if (!b.enter()) {
    b.pop(saved);
    return false;
  }
  bool ok = false;
  if constexpr (IsContainer<Value>::value) {
    ok = w.begin_message(f) && Codec<Value>::write(w, 1, item, b) && w.end_message();
  } else
    ok = Codec<Value>::write(w, f, item, b);
  b.leave();
  b.pop(saved);
  return ok;
}

template <class C>
bool encode_sequence(BoundedProtoWriter &w, std::uint32_t f, const C &v,
                     EncodeBudget &b) noexcept {
  std::size_t n = 0;
  if (!b.container(f, v.size(), n))
    return false;
  auto i = v.begin();
  for (std::size_t k = 0; k < n; ++k, ++i)
    if (!encode_sequence_item<typename C::value_type>(w, f, *i, k, b))
      return false;
  return true;
}
template <class T, std::size_t N> struct Codec<T[N]> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const T (&v)[N], EncodeBudget &b) noexcept {
    struct View {
      using value_type = T;
      const T *data;
      const T *begin() const { return data; }
      std::size_t size() const { return N; }
    };
    return encode_sequence(w, f, View{v}, b);
  }
};
// An array of volatile elements is both a volatile type and an array type.
template <class T, std::size_t N> struct Codec<volatile T[N]> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const volatile T (&v)[N], EncodeBudget &b) noexcept {
    struct View {
      using value_type = volatile T;
      const volatile T *data;
      const volatile T *begin() const { return data; }
      std::size_t size() const { return N; }
    };
    return encode_sequence(w, f, View{v}, b);
  }
};
template <class T, std::size_t N> struct Codec<std::array<T, N>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::array<T, N> &v, EncodeBudget &b) noexcept {
    return encode_sequence(w, f, v, b);
  }
};
template <class T, class A> struct Codec<std::vector<T, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::vector<T, A> &v, EncodeBudget &b) noexcept {
    if (b.readable) {
      // The storage is read through data(); an allocator whose pointer is a class of the
      // program has no address that can be checked, so the vector is not followed.
      if constexpr (!std::is_pointer_v<typename std::allocator_traits<A>::pointer>) {
        b.cut = "a vector whose allocator stores a pointer type of the program is not followed";
        return false;
      } else if constexpr (std::is_same_v<T, bool>)
        // Bit storage cannot be verified; a size no real vector has, or storage
        // that is misaligned, is garbage, and is rejected before any read.
        return false;
      else if (!v.empty()) {
        if (v.size() > b.max_items) {
          b.cut = "a vector was left out because it is larger than the limit: raise --vector-elements";
          return false;
        }
        if (reinterpret_cast<std::uintptr_t>(v.data()) % alignof(T) != 0 || !b.spend() ||
            !b.readable(v.data(), v.size() * sizeof(T), alignof(T)))
          return false;
      }
    }
    return encode_sequence(w, f, v, b);
  }
};
template <class T, class A> struct Codec<std::deque<T, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::deque<T, A> &v, EncodeBudget &b) noexcept {
    return encode_sequence(w, f, v, b);
  }
};
template <class T, class A> struct Codec<std::list<T, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::list<T, A> &v, EncodeBudget &b) noexcept {
    return encode_sequence(w, f, v, b);
  }
};
template <class T, class C, class A> struct Codec<std::set<T, C, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::set<T, C, A> &v, EncodeBudget &b) noexcept {
    return encode_sequence(w, f, v, b);
  }
};
template <class T, class H, class E, class A>
struct Codec<std::unordered_set<T, H, E, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::unordered_set<T, H, E, A> &v,
                    EncodeBudget &b) noexcept {
    return encode_sequence(w, f, v, b);
  }
};

template <class T, class C, class A> struct Codec<std::multiset<T, C, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::multiset<T, C, A> &v, EncodeBudget &b) noexcept {
    return encode_sequence(w, f, v, b);
  }
};
template <class T, class H, class E, class A>
struct Codec<std::unordered_multiset<T, H, E, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::unordered_multiset<T, H, E, A> &v,
                    EncodeBudget &b) noexcept {
    return encode_sequence(w, f, v, b);
  }
};
// The elements are walked once: a forward list has no size, and counting it first would read
// the whole list before any limit applied. A list longer than the element limit is cut, and its
// total is unknown (EncodeBudget::end_walk).
template <class T, class A> struct Codec<std::forward_list<T, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::forward_list<T, A> &v, EncodeBudget &b) noexcept {
    std::size_t allowed = 0;
    if (!b.begin_walk(allowed))
      return false;
    std::size_t taken = 0;
    auto i = v.begin();
    for (; i != v.end() && taken < allowed; ++i, ++taken)
      if (!b.take() || !encode_sequence_item<T>(w, f, *i, taken, b))
        return false;
    return b.end_walk(f, taken, i != v.end(),
                      "a std::forward_list holds more elements than the element limit "
                      "(its total is unknown)");
  }
};
// std::valarray has no iterators over a const object that are safe to rely on: its size and
// operator[] are read. In checked mode the storage is verified before any element is read.
template <class T> struct Codec<std::valarray<T>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const std::valarray<T> &v,
                    EncodeBudget &b) noexcept {
    const std::size_t size = v.size();
    if (b.readable && size) {
      if (size > b.max_items) {
        b.cut = "a valarray was left out because it is larger than the limit: raise --vector-elements";
        return false;
      }
      if (reinterpret_cast<std::uintptr_t>(std::addressof(v[0])) % alignof(T) != 0 || !b.spend() ||
          !b.readable(std::addressof(v[0]), size * sizeof(T), alignof(T)))
        return false;
    }
    std::size_t n = 0;
    if (!b.container(f, size, n))
      return false;
    for (std::size_t k = 0; k < n; ++k)
      if (!encode_sequence_item<T>(w, f, v[k], k, b))
        return false;
    return true;
  }
};
// A container adaptor is captured as the container it holds, as stored: the bottom of a stack
// first, the front of a queue first, a priority queue in the order of its heap. The storage is
// the protected member `c` of the standard adaptors (libstdc++ declares `_Sequence c;` under
// `protected:` in bits/stl_stack.h and bits/stl_queue.h, as the standard requires). A pointer
// to it is formed in a derived class; no derived object exists, nothing is copied or popped.
template <class Adaptor> struct AdaptorStorage : Adaptor {
  using Container = typename Adaptor::container_type;
  static const Container &of(const Adaptor &adaptor) noexcept {
    static_assert(std::is_same_v<decltype(&AdaptorStorage::c), Container Adaptor::*>,
                  "adaptor storage is the standard protected member c");
    return adaptor.*(&AdaptorStorage::c);
  }
};
template <class T, class C> struct Codec<std::stack<T, C>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const std::stack<T, C> &v,
                    EncodeBudget &b) noexcept {
    return Codec<C>::write(w, f, AdaptorStorage<std::stack<T, C>>::of(v), b);
  }
};
template <class T, class C> struct Codec<std::queue<T, C>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const std::queue<T, C> &v,
                    EncodeBudget &b) noexcept {
    return Codec<C>::write(w, f, AdaptorStorage<std::queue<T, C>>::of(v), b);
  }
};
// The comparator is not captured: the storage is the heap the target's comparator made.
template <class T, class C, class P> struct Codec<std::priority_queue<T, C, P>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f, const std::priority_queue<T, C, P> &v,
                    EncodeBudget &b) noexcept {
    return Codec<C>::write(w, f, AdaptorStorage<std::priority_queue<T, C, P>>::of(v), b);
  }
};

// A narrow string or view of any allocator: the schema admits it as a map key, and the
// selector of a truncated value inside it names the key by its characters.
template <class T> struct IsNarrowText : std::false_type {};
template <class T, class A> struct IsNarrowText<std::basic_string<char, T, A>> : std::true_type {};
template <class T> struct IsNarrowText<std::basic_string_view<char, T>> : std::true_type {};

// The keys a capture path names an entry by, so that a receiver finds the entry again: a
// narrow string, a bool, an integer or an enumeration. Any other key has no such step.
template <class K>
inline constexpr bool has_key_selector_v =
    IsNarrowText<K>::value || std::is_integral_v<K> || std::is_enum_v<K>;

template <class K> EncodeBudget::PathStep map_selector(const K &k) noexcept {
  using T = std::remove_cv_t<K>;
  static_assert(has_key_selector_v<T>, "this map key has no path selector");
  if constexpr (IsNarrowText<T>::value)
    return {EncodeBudget::Selector::string_key, 0, 0, false, std::string_view(k.data(), k.size())};
  else if constexpr (std::is_same_v<T, bool>)
    return {EncodeBudget::Selector::bool_key, 0, 0, k, {}};
  else if constexpr (std::is_signed_v<T>)
    return {EncodeBudget::Selector::signed_key, 0, static_cast<std::int64_t>(k)};
  else
    return {EncodeBudget::Selector::unsigned_key, static_cast<std::uint64_t>(k)};
}

// The key of an entry that has no selector, as field 1 of the entry. A container key is one
// field, as a container inside a container is: a message whose field 1 holds the elements,
// so an empty key is still there. The path names the key and then the elements, both field 1.
template <class K>
bool encode_map_key(BoundedProtoWriter &w, const K &key, EncodeBudget &b) noexcept {
  if constexpr (IsContainer<K>::value) {
    if (!b.enter())
      return false;
    const auto saved = b.path_size;
    const bool ok = b.push({EncodeBudget::Selector::field_number, 1}) &&
                    b.push({EncodeBudget::Selector::field_number, 1}) && w.begin_message(1) &&
                    Codec<K>::write(w, 1, key, b) && w.end_message();
    b.pop(saved);
    b.leave();
    return ok;
  } else {
    return encode_value(w, 1, key, b);
  }
}

// A map names the entry of a truncation by its key, where the key has a path selector. A multimap
// has no unique key: two entries can share one, so it names the entry by its index (`Keyed` false),
// as does a map whose key has no selector.
template <class Map, bool Keyed = true>
bool encode_map(BoundedProtoWriter &w, std::uint32_t f, const Map &v,
                EncodeBudget &b) noexcept {
  using Key = std::remove_cv_t<typename Map::key_type>;
  std::size_t n = 0;
  if (!b.container(f, v.size(), n))
    return false;
  auto i = v.begin();
  for (std::size_t k = 0; k < n; ++k, ++i) {
    if (!w.begin_message(f))
      return false;
    const auto saved = b.path_size;
    bool ok = false;
    if constexpr (Keyed && has_key_selector_v<Key>) {
      ok = encode_value(w, 1, i->first, b) && b.push(map_selector(i->first)) &&
           encode_value(w, 2, i->second, b);
    } else {
      // The entry is named by its position in this capture, in iteration order, before the
      // key is written, so that a cut inside the key or inside the value has a valid path.
      // It says where the entry is in this event, not which entry it is: another event
      // can hold the same key at another position (an unordered map may reorder).
      ok = b.push({EncodeBudget::Selector::list_index, k}) && encode_map_key(w, i->first, b) &&
           encode_value(w, 2, i->second, b);
    }
    b.pop(saved);
    if (!ok || !w.end_message())
      return false;
  }
  return true;
}
template <class K, class V, class C, class A>
struct Codec<std::map<K, V, C, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::map<K, V, C, A> &v, EncodeBudget &b) noexcept {
    return encode_map(w, f, v, b);
  }
};
template <class K, class V, class H, class E, class A>
struct Codec<std::unordered_map<K, V, H, E, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::unordered_map<K, V, H, E, A> &v,
                    EncodeBudget &b) noexcept {
    return encode_map(w, f, v, b);
  }
};
// Equal keys are kept: every entry is its own message (see the descriptor of a map field).
template <class K, class V, class C, class A>
struct Codec<std::multimap<K, V, C, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::multimap<K, V, C, A> &v, EncodeBudget &b) noexcept {
    return encode_map<std::multimap<K, V, C, A>, false>(w, f, v, b);
  }
};
template <class K, class V, class H, class E, class A>
struct Codec<std::unordered_multimap<K, V, H, E, A>> {
  static bool write(BoundedProtoWriter &w, std::uint32_t f,
                    const std::unordered_multimap<K, V, H, E, A> &v,
                    EncodeBudget &b) noexcept {
    return encode_map<std::unordered_multimap<K, V, H, E, A>, false>(w, f, v, b);
  }
};

} // namespace tracer::context_engine
