#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "tracer/compat.hpp"

namespace clang {
class ASTContext;
class CXXRecordDecl;
class FieldDecl;
class QualType;
} // namespace clang

namespace tracer::context_engine {

// Stable grouping identity; revision identity additionally includes the root,
// exact descriptor bytes, and canonical container-role table.
struct StateFamilyKey {
  std::array<std::uint8_t, 16> source_lineage_id{};
  std::string cpp_state_type, cpp_scope_type;
  friend bool operator==(const StateFamilyKey &left,
                         const StateFamilyKey &right) noexcept {
    return left.source_lineage_id == right.source_lineage_id &&
           left.cpp_state_type == right.cpp_state_type &&
           left.cpp_scope_type == right.cpp_scope_type;
  }
  friend bool operator!=(const StateFamilyKey &left,
                         const StateFamilyKey &right) noexcept {
    return !(left == right);
  }
};

enum class SchemaKind : std::uint8_t {
  boolean,
  signed_integer,
  unsigned_integer,
  float32,
  float64,
  enumeration,
  string,
  message,
  optional,
  array,
  vector,
  map,
  deque,
  list,
  set,
  unordered_set,
  unordered_map,
  // Raw bytes: a union's object representation, a long double's value bytes, the code
  // units of a wide string.
  bytes,
  // The containers of standard_containers() below that came after the first ones.
  multimap,
  unordered_multimap,
  multiset,
  unordered_multiset,
  forward_list,
  valarray,
  // An adaptor is captured as the container it holds (SchemaField::underlying).
  stack,
  queue,
  priority_queue
};
enum class CapturePathSelector : std::uint8_t {
  field_number,
  list_index,
  string_key,
  signed_key,
  unsigned_key,
  bool_key
};

struct CapturePathStep {
  CapturePathSelector selector = CapturePathSelector::field_number;
  std::uint64_t number = 0;
  std::int64_t signed_value = 0;
  bool bool_value = false;
  std::string_view string_value{};
};

// The total of a truncation record whose container was cut before its size was known: a
// std::forward_list is walked, not measured. Anything that prints a total says "unknown".
inline constexpr std::uint64_t kUnknownTotalItems = ~std::uint64_t{0};

struct CaptureLimitView {
  ::tracer::compat::span<const CapturePathStep> path;
  // `total_items` is kUnknownTotalItems when the container was cut before its size was known.
  std::uint64_t total_items = 0, captured_items = 0;
};

struct SchemaField {
  std::string name, cpp_type, enum_name;
  // An unsigned enumerator above INT64_MAX keeps its bit pattern; see enum_unsigned.
  std::vector<std::pair<std::string, std::int64_t>> enum_values;
  std::uint32_t number = 0;
  SchemaKind kind = SchemaKind::message;
  unsigned bit_width = 0;
  bool repeated = false, optional = false;
  std::shared_ptr<const struct SchemaMessage> message;
  // Set instead of `message` where a record contains itself, directly or
  // through other records: the record is still being described higher up and
  // already owns this field, so the field refers back to it without owning it.
  std::weak_ptr<const struct SchemaMessage> recursive;
  std::shared_ptr<const SchemaField> key, value;
  std::size_t fixed_count = 0;
  // A container adaptor: the kind of the container it holds (SchemaKind::deque, vector or list).
  SchemaKind underlying = SchemaKind::vector;
  // The record this field holds, whichever way it is referenced.
  std::shared_ptr<const struct SchemaMessage> record() const {
    return message ? message : recursive.lock();
  }
  // A wide enumeration does not fit a protobuf enum, whose numbers are 32-bit: its
  // underlying type is wider than 32 bits or an enumerator is outside the int32 range.
  // It is stored as an integer of the underlying width and signedness.
  bool enum_wide = false, enum_unsigned = false;
};

// The standard containers capture admits, described once. The schema builder, the codec
// generator, the descriptor emitter and the role validators of the receiver, the reader and
// the query all go through it, so they cannot disagree about one.
enum class ContainerShape : std::uint8_t {
  sequence, // repeated element (std::array, std::vector, std::list, ...)
  set,      // repeated element, a comparator or hash and equality
  map,      // repeated entry message {key = 1, value = 2}; keys may repeat in a multimap
  adaptor   // the adaptor's underlying container, a repeated element
};

constexpr unsigned container_bit(SchemaKind kind) noexcept {
  return 1u << static_cast<unsigned>(kind);
}

struct StandardContainer {
  static constexpr int none = -1;
  std::string_view name;
  // The role of the field. std::array has none of its own ("array:<N>"); an adaptor's role is
  // followed by ":" and the role of its underlying container ("stack:vector").
  std::string_view role;
  SchemaKind kind;
  ContainerShape shape;
  // Template arguments of the only form that is captured, and where the allocator, the
  // comparator, the hash and the equality predicate sit among them.
  unsigned arguments;
  int allocator, comparator, hash, equal;
  // An adaptor: the containers it may hold, as container_bit() of their kinds.
  unsigned containers;
  // Captured in value snapshots and generic context payloads, not in State<T>.
  bool payload_only;
};

inline constexpr StandardContainer kStandardContainers[] = {
    {"std::array", "", SchemaKind::array, ContainerShape::sequence, 2, -1, -1, -1, -1, 0, false},
    {"std::vector", "vector", SchemaKind::vector, ContainerShape::sequence, 2, 1, -1, -1, -1, 0,
     false},
    {"std::deque", "deque", SchemaKind::deque, ContainerShape::sequence, 2, 1, -1, -1, -1, 0,
     false},
    {"std::list", "list", SchemaKind::list, ContainerShape::sequence, 2, 1, -1, -1, -1, 0, false},
    {"std::forward_list", "forward_list", SchemaKind::forward_list, ContainerShape::sequence, 2,
     1, -1, -1, -1, 0, true},
    {"std::valarray", "valarray", SchemaKind::valarray, ContainerShape::sequence, 1, -1, -1, -1,
     -1, 0, true},
    {"std::set", "set", SchemaKind::set, ContainerShape::set, 3, 2, 1, -1, -1, 0, false},
    {"std::multiset", "multiset", SchemaKind::multiset, ContainerShape::set, 3, 2, 1, -1, -1, 0,
     true},
    {"std::unordered_set", "unordered_set", SchemaKind::unordered_set, ContainerShape::set, 4, 3,
     -1, 1, 2, 0, false},
    {"std::unordered_multiset", "unordered_multiset", SchemaKind::unordered_multiset,
     ContainerShape::set, 4, 3, -1, 1, 2, 0, true},
    {"std::map", "map", SchemaKind::map, ContainerShape::map, 4, 3, 2, -1, -1, 0, false},
    {"std::multimap", "multimap", SchemaKind::multimap, ContainerShape::map, 4, 3, 2, -1, -1, 0,
     true},
    {"std::unordered_map", "unordered_map", SchemaKind::unordered_map, ContainerShape::map, 5, 4,
     -1, 2, 3, 0, false},
    {"std::unordered_multimap", "unordered_multimap", SchemaKind::unordered_multimap,
     ContainerShape::map, 5, 4, -1, 2, 3, 0, true},
    // The underlying container is template argument 1 of every adaptor; its allocator is the
    // standard one. A priority queue's comparator is argument 2.
    {"std::stack", "stack", SchemaKind::stack, ContainerShape::adaptor, 2, -1, -1, -1, -1,
     container_bit(SchemaKind::deque) | container_bit(SchemaKind::vector) |
         container_bit(SchemaKind::list),
     true},
    {"std::queue", "queue", SchemaKind::queue, ContainerShape::adaptor, 2, -1, -1, -1, -1,
     container_bit(SchemaKind::deque) | container_bit(SchemaKind::list), true},
    {"std::priority_queue", "priority_queue", SchemaKind::priority_queue,
     ContainerShape::adaptor, 3, -1, 2, -1, -1,
     container_bit(SchemaKind::vector) | container_bit(SchemaKind::deque), true},
};

// By the qualified template name, "std::multimap".
inline const StandardContainer *standard_container(std::string_view name) noexcept {
  for (const auto &container : kStandardContainers)
    if (container.name == name)
      return &container;
  return nullptr;
}
inline const StandardContainer *standard_container(SchemaKind kind) noexcept {
  for (const auto &container : kStandardContainers)
    if (container.kind == kind)
      return &container;
  return nullptr;
}
// By the role without the underlying container of an adaptor, "multimap" or "stack".
inline const StandardContainer *standard_container_role(std::string_view role) noexcept {
  for (const auto &container : kStandardContainers)
    if (!container.role.empty() && container.role == role)
      return &container;
  return nullptr;
}

// The role of a field that is a container or an optional, "vector", "array:4", "stack:deque",
// "optional"; empty for any other field. The descriptor emitter and the role table of the
// schema both take it from here.
inline std::string container_role(const SchemaField &field) {
  if (field.kind == SchemaKind::optional)
    return "optional";
  if (field.kind == SchemaKind::array)
    return "array:" + std::to_string(field.fixed_count);
  const auto *container = standard_container(field.kind);
  if (!container || container->role.empty())
    return {};
  std::string role(container->role);
  if (container->shape == ContainerShape::adaptor) {
    const auto *held = standard_container(field.underlying);
    role += ':';
    role += held ? held->role : std::string_view{};
  }
  return role;
}

// A role as the receiver, the reader and the query see it.
enum class RoleClass : std::uint8_t {
  unknown,
  optional,
  array,    // "array:<N>"; the caller checks N
  sequence, // everything that is a repeated element, adaptors included
  map       // a repeated {key, value} entry
};
struct ContainerRole {
  RoleClass kind = RoleClass::unknown;
  const StandardContainer *container = nullptr; // set for sequence and map
  // The role of an adaptor's underlying container, empty for the others.
  std::string_view underlying;
};
// Parses a role strictly: an adaptor needs one of the containers it may hold ("stack:map",
// "stack:" and "vector:deque" are unknown).
inline ContainerRole parse_container_role(std::string_view role) noexcept {
  if (role == "optional")
    return {RoleClass::optional, nullptr, {}};
  if (role.substr(0, 6) == "array:")
    return {RoleClass::array, standard_container(SchemaKind::array), {}};
  const auto colon = role.find(':');
  const auto *container = standard_container_role(role.substr(0, colon));
  if (!container)
    return {};
  if (container->shape != ContainerShape::adaptor)
    return colon == std::string_view::npos
               ? ContainerRole{container->shape == ContainerShape::map ? RoleClass::map
                                                                       : RoleClass::sequence,
                               container, {}}
               : ContainerRole{};
  if (colon == std::string_view::npos)
    return {};
  const auto underlying = role.substr(colon + 1);
  const auto *held = standard_container_role(underlying);
  if (!held || held->shape != ContainerShape::sequence ||
      !(container->containers & container_bit(held->kind)))
    return {};
  return {RoleClass::sequence, container, underlying};
}
inline bool is_map_role(std::string_view role) noexcept {
  return parse_container_role(role).kind == RoleClass::map;
}
// A repeated element: the sequences, the sets, std::array and the adaptors.
inline bool is_sequence_role(std::string_view role) noexcept {
  const auto parsed = parse_container_role(role);
  return parsed.kind == RoleClass::sequence || parsed.kind == RoleClass::array;
}
inline bool is_container_role(std::string_view role) noexcept {
  return parse_container_role(role).kind != RoleClass::unknown;
}

// A member that capture leaves out of a record. It keeps its field number.
struct SchemaUnavailable {
  // `name` is unique among the fields and the members left out of one message. It is
  // the member's own name unless that is shared with another member of the message
  // (then `Owner::name`), or an unnamed member's description, which carries its field
  // number when several share it: "(anonymous union #3)". `owner` is the record that
  // declares the member, which can be a base of the message's record.
  std::string name, cpp_type, reason, owner;
  std::uint32_t number = 0;
};

struct SchemaMessage {
  std::string cpp_type, full_name;
  std::vector<SchemaField> fields;
  std::vector<SchemaUnavailable> unavailable;
};

struct SchemaRecord final {
  const StateFamilyKey family;
  const std::string root_type;
  const std::string revision_id;
  const std::string descriptor_set;
  const std::vector<std::string> container_roles;
  const std::shared_ptr<const SchemaMessage> root;
  const std::size_t accounted_bytes;
  SchemaRecord(StateFamilyKey, std::string, std::string, std::string,
               std::shared_ptr<const SchemaMessage>,
               std::vector<std::string> = {});
};

struct SchemaLimits {
  std::size_t descriptor_bytes = 1024 * 1024;
  std::size_t files = 64, messages = 1024, fields = 8192, depth = 32;
  std::size_t name_bytes = 4096;
  // Container roles the schema may list (the receiver of a retained payload refuses more).
  std::size_t roles = 8192;
  // The limits of a value snapshot, which is read while the call is live and bounded at run
  // time by the byte and nesting options: no ceiling on the size of the schema, and the nesting
  // of max_capture_depth levels (the depth of the writer's messages) as the one bound that
  // something else forces.
  static SchemaLimits value_snapshot();
};

struct SchemaResult {
  std::shared_ptr<const SchemaRecord> record;
  std::string error;

  explicit operator bool() const noexcept { return bool(record); }
};

// Canonical, unambiguous identity for one immutable schema revision. The
// descriptor bytes, family components, root and every ordered role are each
// length-prefixed before hashing; caller-provided role order is significant.
std::string compute_schema_revision_id(std::string_view descriptor_bytes,
                                       const StateFamilyKey& family, std::string_view root_type,
                                       ::tracer::compat::span<const std::string> container_roles);

struct CodecSourceResult {
  std::string source, error;

  explicit operator bool() const noexcept {
    return error.empty() && !source.empty();
  }
};

struct RevisionField {
  std::string revision_id;
  bool family_matches = true, present = false;
  SchemaKind kind = SchemaKind::message;
  std::string cpp_type;
  bool optional = false, repeated = false;
};

// Builds descriptors directly from the checked AST. The returned record owns
// only copied metadata and is safe to retain after the originating JIT retires.
SchemaResult build_state_schema(clang::ASTContext &,
                                const clang::CXXRecordDecl &, StateFamilyKey,
                                SchemaLimits = {});
enum class CodecAccess { public_members, snapshot_members };
// Whether a record may contain itself (a tree or list node). The schema of such
// a record is a finite graph: the inner occurrence refers back to the outer one
// (SchemaField::recursive) and names the same descriptor message.
enum class SchemaRecursion { reject, allow };
// Whether a std::basic_string_view member is captured where the access policy would not
// admit it. A value snapshot is encoded while the call is live, so the view's storage is
// still there; a retained payload outlives it and rejects the view.
enum class SchemaBorrowedViews { reject, allow };
// Which container allocators, comparators, hashes, equalities and unique_ptr deleters a payload
// admits. A captured value is only read where it lives: it is iterated and its bytes are
// copied, and no policy is ever called, so `any` admits them all. A retained state or a
// generic payload is copied and decoded back into typed objects inside the target, where the
// policies of the program would run, so `standard` admits the library defaults only.
enum class SchemaPolicies { standard, any };
// Whether a map may be keyed by any type that can itself be captured. A retained context
// payload is read by the receiver, which identifies an entry by a scalar key (queries,
// truncation paths), so it keeps the scalar rule; a value snapshot is read back as key/value
// entries and admits any key.
enum class SchemaMapKeys { scalar, any };

// The members one generated capture unit leaves out, with the reason. The schema
// builder fills it; the codec generator and the type check read it, so the
// descriptor and the codec cannot disagree about a field or its number.
struct CapturePlan {
  std::map<const clang::FieldDecl *, std::string> omitted; // member -> reason
  std::set<const clang::FieldDecl *> described;            // members some schema kept
  bool conflict = false; // A member was omitted after a schema had kept it.
  // Extra per-member admission check: a reason, or empty to admit the member.
  std::function<std::string(clang::QualType)> reject;
  const std::string *reason(const clang::FieldDecl &field) const;
  void omit(const clang::FieldDecl &field, std::string reason);
};

// Generic scoped payloads need no state/shared_state marker. The root
// descriptor is a wrapper whose field 1 is named `value`.
struct SnapshotFieldSelection {
  const clang::CXXRecordDecl *record = nullptr;
  std::vector<std::string> names;
  // When set, a member that cannot be captured is left out instead of failing
  // the whole value. Null behaves exactly as before.
  CapturePlan *plan = nullptr;
  bool includes(const clang::CXXRecordDecl *root, const clang::FieldDecl &field) const;
};

SchemaResult build_payload_schema(clang::ASTContext &, clang::QualType payload,
                                  StateFamilyKey, SchemaLimits = {},
                                  CodecAccess = CodecAccess::public_members,
                                  const SnapshotFieldSelection & = {},
                                  SchemaRecursion = SchemaRecursion::reject,
                                  SchemaBorrowedViews = SchemaBorrowedViews::reject,
                                  SchemaMapKeys = SchemaMapKeys::scalar,
                                  SchemaPolicies = SchemaPolicies::standard);
// Emits owner-side Codec<T> specializations from declarations. The caller
// appends this source to the checked owner compilation unit; no user mappings.
CodecSourceResult render_state_codec_source(const clang::CXXRecordDecl &);
CodecSourceResult
render_state_codec_sources(::tracer::compat::span<const clang::CXXRecordDecl* const> roots,
                           CodecAccess = CodecAccess::public_members,
                           const SnapshotFieldSelection & = {},
                           SchemaRecursion = SchemaRecursion::reject);
// Combines marked State<T> record roots and generic payload QualTypes into one
// deduplicated recursive codec emission pass.
CodecSourceResult
render_context_codec_sources(clang::ASTContext&,
                             ::tracer::compat::span<const clang::CXXRecordDecl* const> state_roots,
                             ::tracer::compat::span<const clang::QualType> payload_roots,
                             CodecAccess = CodecAccess::public_members,
                             const SnapshotFieldSelection & = {},
                             SchemaRecursion = SchemaRecursion::reject);
struct SnapshotMemberAccessor {
  const clang::CXXRecordDecl *root_type = nullptr;
  std::string member_name;
  bool erased_any = false;
};
CodecSourceResult render_snapshot_member_accessors(
    clang::ASTContext &,
    ::tracer::compat::span<const clang::QualType> payload_roots,
    ::tracer::compat::span<const SnapshotMemberAccessor> members,
    CodecAccess = CodecAccess::snapshot_members,
    const SnapshotFieldSelection & = {},
    SchemaRecursion = SchemaRecursion::reject);
// Emits any required user-record codecs plus a root call that encodes payload
// as field 1; builtin/string/container roots use encode_value directly.
CodecSourceResult render_payload_codec_source(clang::ASTContext &,
                                              clang::QualType payload,
                                              CodecAccess = CodecAccess::public_members,
                                              const SnapshotFieldSelection & = {},
                                              SchemaRecursion = SchemaRecursion::reject,
                                              SchemaBorrowedViews = SchemaBorrowedViews::reject,
                                              SchemaMapKeys = SchemaMapKeys::scalar,
                                              SchemaPolicies = SchemaPolicies::standard,
                                              // The limits the payload is validated against; a
                                              // value snapshot passes the ones its schema was
                                              // built with.
                                              SchemaLimits = {});
// True for a value type of the standard library that a payload captures through an adapter
// instead of through its members: std::chrono::duration and time_point, std::complex,
// std::bitset, std::atomic, std::reference_wrapper, std::function, std::error_code,
// std::error_condition, std::exception_ptr, std::thread::id and std::filesystem::path. The
// schema builder decides whether one value of it can be captured.
bool has_standard_value_adapter(clang::QualType type);
// Resolves a dotted logical field path independently against each immutable
// revision. Missing paths remain explicit; renamed fields are never inferred.
std::vector<RevisionField>
query_field_path(::tracer::compat::span<const std::shared_ptr<const SchemaRecord>> revisions,
                 ::tracer::compat::span<const std::string_view> path);

} // namespace tracer::context_engine
