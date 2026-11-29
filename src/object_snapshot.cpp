#include "tracer/compat.hpp"
#include "object_snapshot.hpp"
#include "tracer/protocol.hpp"
#include "bounded_proto.hpp"
#include "snapshot_runtime_limits.hpp"

#include <algorithm>
#include <cstring>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/dynamic_message.h>
#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/stubs/strutil.h>
#include <google/protobuf/unknown_field_set.h>
#include <google/protobuf/wire_format_lite.h>

namespace tracer_repl {
namespace {
using Descriptor = google::protobuf::FieldDescriptor;
using UnavailableMember = clangtracer::context::v1::SnapshotUnavailableMember;

template <class Options>
std::string snapshot_option(const Options &options, const char *name) {
  for (const auto &option : options.uninterpreted_option())
    if (option.name_size() == 1 && option.name(0).name_part() == name &&
        option.has_string_value())
      return option.string_value();
  return {};
}


// The C++ type of a wide enumeration, which is stored as a plain integer field; empty for
// any other field. See kEnumTypeOption.
std::string wide_enum_type(const Descriptor &field) {
  const auto &options = field.options().unknown_fields();
  for (int i = 0; i < options.field_count(); ++i)
    if (options.field(i).number() == tracer::context_engine::kEnumTypeOption &&
        options.field(i).type() == google::protobuf::UnknownField::TYPE_LENGTH_DELIMITED)
      return options.field(i).length_delimited();
  return {};
}

} // namespace

// Shared-context schemas name messages using the canonical C++ type.
std::string context_descriptor_type(std::string_view cpp_type) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (unsigned char byte : cpp_type) {
    hash ^= byte;
    hash *= 1099511628211ULL;
  }
  std::ostringstream name;
  name << "tracer.generated.state.M_" << std::hex << hash;
  return name.str();
}
namespace {
std::string field_path(const std::string &parent, int number) {
  return (parent.empty() ? "" : parent + ".") + std::to_string(number);
}

class SnapshotDecoder {
  std::map<std::string, std::string> roles_;
  std::map<std::string, std::string> types_;
  // Members capture left out, by protobuf message name: member -> reason.
  std::map<std::string, std::map<std::string, std::string>> unavailable_;
  std::size_t visited_ = 0;
  // The record messages open on the way to the current value, each with the
  // role path of its fields. A record that contains itself lists its roles
  // once, under the path of its outermost occurrence (collect_container_roles
  // in context_schema.cpp), so an inner occurrence continues from that path.
  std::vector<std::pair<const google::protobuf::Descriptor *, std::string>> open_;
  class OpenRecord {
    SnapshotDecoder &decoder_;
    std::string path_; // Its own copy: the list moves when a nested record opens.

  public:
    OpenRecord(SnapshotDecoder &decoder, const google::protobuf::Descriptor &type,
               const std::string &path)
        : decoder_(decoder) {
      const auto outer = std::find_if(
          decoder.open_.begin(), decoder.open_.end(),
          [&](const auto &entry) { return entry.first == &type; });
      path_ = outer == decoder.open_.end() ? path : outer->second;
      decoder.open_.emplace_back(&type, path_);
    }
    OpenRecord(const OpenRecord &) = delete;
    OpenRecord &operator=(const OpenRecord &) = delete;
    ~OpenRecord() { decoder_.open_.pop_back(); }
    const std::string &path() const { return path_; }
  };
  const std::string &payload_;
  // A retained state: every visited value or element takes at least a byte of the payload, so the
  // payload size bounds the work. A value snapshot: a capture visits at most max(16384, its bytes)
  // values (the traversal budget of the writer, 65536 bytes at most), also those that take no
  // byte (an unset optional, an empty container), and this reader counts each value once and each
  // message once more, so twice that is the most a capture can produce.
  std::size_t visit_limit() const {
    return context_state_ ? std::max<std::size_t>(16384, payload_.size())
                          : 2 * std::max<std::size_t>(16384, tracer::kMaxSliceBytes);
  }
  // The levels counted here: see max_decode_depth.
  std::size_t max_depth() const {
    return context_state_ ? tracer::context_engine::max_capture_depth
                          : tracer::context_engine::max_decode_depth;
  }
  bool context_state_;
  static std::uint64_t
  read_integer(google::protobuf::io::CodedInputStream &input,
               std::string_view bytes, int end) {
    const int begin = input.CurrentPosition();
    std::uint64_t value = 0;
    if (!input.ReadVarint64(&value) || input.CurrentPosition() > end)
      throw std::runtime_error("invalid snapshot integer payload");
    const int count = input.CurrentPosition() - begin;
    if (count < 1 || count > 10 ||
        (count == 10 && static_cast<unsigned char>(
                            bytes[static_cast<std::size_t>(begin + 9)]) > 1))
      throw std::runtime_error("snapshot varint exceeds 64 bits");
    return value;
  }
  static void validate_integer(const Descriptor &field, std::uint64_t value) {
    if ((field.type() == Descriptor::TYPE_BOOL && value > 1) ||
        ((field.type() == Descriptor::TYPE_SINT32 ||
          field.type() == Descriptor::TYPE_UINT32) &&
         value > std::numeric_limits<std::uint32_t>::max()) ||
        ((field.type() == Descriptor::TYPE_INT32 ||
          field.type() == Descriptor::TYPE_ENUM) &&
         value > std::numeric_limits<std::int32_t>::max() &&
         value < std::numeric_limits<std::uint64_t>::max() -
                     std::numeric_limits<std::int32_t>::max()))
      throw std::runtime_error(
          "snapshot integer payload is outside its schema range");
  }

  void validate(const google::protobuf::Descriptor &type,
                std::string_view bytes, const std::string &path, bool wrapper,
                bool map_entry, unsigned depth) {
    if (wrapper || map_entry)
      return validate_message(type, bytes, path, wrapper, map_entry, depth);
    const OpenRecord record(*this, type, path);
    validate_message(type, bytes, record.path(), false, false, depth);
  }

  void validate_message(const google::protobuf::Descriptor &type,
                        std::string_view bytes, const std::string &path, bool wrapper,
                        bool map_entry, unsigned depth) {
    if (depth > tracer::context_engine::max_capture_depth || ++visited_ > visit_limit())
      throw std::runtime_error("event snapshot exceeds validation limits");
    using Wire = google::protobuf::internal::WireFormatLite;
    google::protobuf::io::CodedInputStream input(
        reinterpret_cast<const std::uint8_t *>(bytes.data()),
        static_cast<int>(bytes.size()));
    std::set<int> present;
    const auto wire_path = [&](int number) {
      if (map_entry)
        return path + (number == 1 ? "/key" : "/value");
      return wrapper && number == 1 ? path
                                    : field_path(path, number);
    };
    for (std::uint32_t tag; (tag = input.ReadTag()) != 0;) {
      const auto *field = type.FindFieldByNumber(static_cast<int>(tag >> 3));
      if (!field) {
        if (!Wire::SkipField(&input, tag))
          throw std::runtime_error("invalid snapshot wire data");
        continue;
      }
      const auto wire = tag & 7;
      const auto expected = Wire::WireTypeForFieldType(
          static_cast<Wire::FieldType>(field->type()));
      if (wire != static_cast<unsigned>(expected) &&
          !(field->is_repeated() && field->is_packable() &&
            wire == Wire::WIRETYPE_LENGTH_DELIMITED))
        throw std::runtime_error("snapshot field has the wrong wire type");
      if (!field->is_repeated() && !present.insert(field->number()).second)
        throw std::runtime_error("duplicate singular snapshot field");
      present.insert(field->number());
      if (field->cpp_type() == Descriptor::CPPTYPE_MESSAGE) {
        std::uint32_t length = 0;
        if (!input.ReadVarint32(&length) ||
            length > bytes.size() -
                         static_cast<std::size_t>(input.CurrentPosition()))
          throw std::runtime_error("truncated snapshot message");
        const auto body = bytes.substr(
            static_cast<std::size_t>(input.CurrentPosition()), length);
        if (!input.Skip(static_cast<int>(length)))
          throw std::runtime_error("invalid snapshot message length");
        auto child = wire_path(field->number());
        const auto role = roles_.find(child);
        const bool child_map =
            field->is_repeated() && role != roles_.end() &&
            (role->second == "map" || role->second == "unordered_map");
        if (field->is_repeated() && !child_map)
          child += "/value";
        const auto child_role = roles_.find(child);
        bool child_wrapper = false;
        if (!child_map && child_role != roles_.end()) {
          if (child_role->second == "optional") {
            child += "/value";
            child_wrapper = true;
          } else if (field->message_type()->field_count() == 1 &&
                     field->message_type()->field(0)->is_repeated())
            child_wrapper = true;
        }
        validate(*field->message_type(), body, child, child_wrapper, child_map,
                 depth + 1);
      } else if (wire == Wire::WIRETYPE_VARINT) {
        const auto value =
            read_integer(input, bytes, static_cast<int>(bytes.size()));
        validate_integer(*field, value);
      } else if (wire == Wire::WIRETYPE_LENGTH_DELIMITED &&
                 expected == Wire::WIRETYPE_VARINT) {
        std::uint32_t length = 0;
        if (!input.ReadVarint32(&length) ||
            length > bytes.size() -
                         static_cast<std::size_t>(input.CurrentPosition()))
          throw std::runtime_error("invalid packed snapshot length");
        const int end = input.CurrentPosition() + static_cast<int>(length);
        while (input.CurrentPosition() < end) {
          const auto value = read_integer(input, bytes, end);
          validate_integer(*field, value);
        }
      } else if (!Wire::SkipField(&input, tag))
        throw std::runtime_error("invalid snapshot scalar payload");
    }
    if (!input.ConsumedEntireMessage())
      throw std::runtime_error("invalid snapshot wire ending");
    for (int i = 0; i < type.field_count(); ++i) {
      const auto *field = type.field(i);
      const auto role = roles_.find(wire_path(field->number()));
      if (!field->is_repeated() &&
          (role == roles_.end() || role->second != "optional") &&
          !present.count(field->number()))
        throw std::runtime_error("event snapshot is missing field: " +
                                 std::string(field->name()));
    }
  }

  EventValue item(const google::protobuf::Message &message,
                  const Descriptor &field, int index, const std::string &path,
                  unsigned depth) {
    const auto *r = message.GetReflection();
    const bool repeated = index >= 0;
    if (depth > max_depth() || ++visited_ > visit_limit())
      throw std::runtime_error("event snapshot exceeds decoding limits");
    switch (field.cpp_type()) {
    case Descriptor::CPPTYPE_BOOL:
      return EventValue{repeated ? r->GetRepeatedBool(message, &field, index)
                                 : r->GetBool(message, &field)};
    case Descriptor::CPPTYPE_INT32:
      return EventValue{
          std::int64_t(repeated ? r->GetRepeatedInt32(message, &field, index)
                                : r->GetInt32(message, &field))};
    case Descriptor::CPPTYPE_INT64:
      return EventValue{
          std::int64_t(repeated ? r->GetRepeatedInt64(message, &field, index)
                                : r->GetInt64(message, &field)),
          wide_enum_type(field)};
    case Descriptor::CPPTYPE_UINT32:
      return EventValue{
          std::uint64_t(repeated ? r->GetRepeatedUInt32(message, &field, index)
                                 : r->GetUInt32(message, &field)),
          wide_enum_type(field)};
    case Descriptor::CPPTYPE_UINT64:
      return EventValue{
          std::uint64_t(repeated ? r->GetRepeatedUInt64(message, &field, index)
                                 : r->GetUInt64(message, &field)),
          wide_enum_type(field)};
    case Descriptor::CPPTYPE_FLOAT:
      return EventValue{double(repeated
                                   ? r->GetRepeatedFloat(message, &field, index)
                                   : r->GetFloat(message, &field))};
    case Descriptor::CPPTYPE_DOUBLE:
      return EventValue{repeated ? r->GetRepeatedDouble(message, &field, index)
                                 : r->GetDouble(message, &field)};
    case Descriptor::CPPTYPE_ENUM:
      return EventValue{std::int64_t(
          repeated ? r->GetRepeatedEnumValue(message, &field, index)
                   : r->GetEnumValue(message, &field))};
    case Descriptor::CPPTYPE_STRING:
      return EventValue{repeated ? r->GetRepeatedString(message, &field, index)
                                 : r->GetString(message, &field)};
    case Descriptor::CPPTYPE_MESSAGE: {
      const auto &nested = repeated
                               ? r->GetRepeatedMessage(message, &field, index)
                               : r->GetMessage(message, &field);
      const auto *type = nested.GetDescriptor();
      const auto parent_path =
          path.size() >= 6 && path.compare(path.size() - 6, 6, "/value") == 0
              ? path.substr(0, path.size() - 6)
              : std::string();
      const auto parent_role = roles_.find(parent_path);
      if (repeated && parent_role != roles_.end() &&
          (parent_role->second == "map" ||
           parent_role->second == "unordered_map")) {
        const auto *key = type->FindFieldByNumber(1),
                   *value = type->FindFieldByNumber(2);
        if (!key || !value)
          throw std::runtime_error("invalid event map schema");
        return EventValue{EventValue::Object{
            {"key",
             decode_field(nested, *key, parent_path + "/key", depth + 1)},
            {"value",
             decode_field(nested, *value, parent_path + "/value", depth + 1)}}};
      }
      const auto role = roles_.find(path);
      if (role != roles_.end() && role->second == "optional") {
        if (!repeated && !r->HasField(message, &field))
          return {};
        const auto *value = type->FindFieldByNumber(1);
        if (!value)
          throw std::runtime_error("invalid optional snapshot schema");
        return decode_field(nested, *value, path + "/value", depth + 1);
      }
      if (role != roles_.end() && role->second != "optional" &&
          type->field_count() == 1 && type->field(0)->is_repeated())
        return decode_field(nested, *type->field(0), path, depth + 1);
      const auto mapped = types_.find(std::string(type->full_name()));
      const OpenRecord record(*this, *type, path);
      return EventValue{
          record_fields(nested, record.path(), depth),
          mapped == types_.end() ? std::string() : mapped->second,
          context_state_ ? std::string(type->full_name()) : std::string(),
          {},
          unavailable_for(*type)};
    }
    }
    throw std::runtime_error("unsupported snapshot field");
  }
  EventValue decode_field(const google::protobuf::Message &message,
                          const Descriptor &field, const std::string &path,
                          unsigned depth) {
    if (!field.is_repeated())
      return item(message, field, -1, path, depth);
    const auto count = message.GetReflection()->FieldSize(message, &field);
    if (count < 0 || static_cast<std::size_t>(count) > std::max<std::size_t>(4096, payload_.size()))
      throw std::runtime_error("event container exceeds decoding limit");
    EventValue::Array values;
    values.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i)
      values.push_back(item(message, field, i, path + "/value", depth + 1));
    const auto role = roles_.find(path);
    return EventValue{std::move(values), {}, {},
                      role == roles_.end() ? std::string{} : role->second};
  }

  std::map<std::string, std::string> unavailable_for(const google::protobuf::Descriptor &type) const {
    const auto found = unavailable_.find(std::string(type.full_name()));
    return found == unavailable_.end() ? std::map<std::string, std::string>{} : found->second;
  }

  EventValue::Object record_fields(const google::protobuf::Message &message,
                                   const std::string &path, unsigned depth) {
    EventValue::Object fields;
    const auto *type = message.GetDescriptor();
    for (int i = 0; i < type->field_count(); ++i) {
      const auto &member = *type->field(i);
      auto name = snapshot_option(member.options(), "tracer_cpp_field_name");
      if (name.empty())
        name = member.has_json_name() ? member.json_name() : member.name();
      fields.emplace(std::move(name),
                     decode_field(message, member, field_path(path, member.number()),
                                  depth + 1));
    }
    return fields;
  }

public:
  SnapshotDecoder(const std::string &payload,
                  const google::protobuf::RepeatedPtrField<std::string> &roles,
                  const google::protobuf::RepeatedPtrField<std::string> &types,
                  bool context_state,
                  const google::protobuf::RepeatedPtrField<UnavailableMember> *unavailable)
      : payload_(payload), context_state_(context_state) {
    if (unavailable)
      for (const auto &member : *unavailable)
        if (!unavailable_[member.record_type()].emplace(member.name(), member.reason()).second)
          throw std::runtime_error("invalid snapshot unavailable members");
    for (const auto &type : types) {
      const auto split = type.find('=');
      if (split == std::string::npos ||
          !types_.emplace(type.substr(0, split), type.substr(split + 1)).second)
        throw std::runtime_error("invalid snapshot record types");
    }
    for (const auto &role : roles) {
      const auto split = role.find('=');
      if (split == std::string::npos ||
          !roles_.emplace(role.substr(0, split), role.substr(split + 1)).second)
        throw std::runtime_error("invalid snapshot container roles");
    }
  }

  EventValue decode(const google::protobuf::Message &message,
                    const std::string &type, bool wrapped) {
    if (!wrapped) {
      validate(*message.GetDescriptor(), payload_, "", false, false, 0);
      const OpenRecord record(*this, *message.GetDescriptor(), "");
      return EventValue{record_fields(message, "", 0), type, {}, {},
                        unavailable_for(*message.GetDescriptor())};
    }
    validate(*message.GetDescriptor(), payload_, "1", true, false, 0);
    const auto *field = message.GetDescriptor()->FindFieldByNumber(1);
    if (!field || message.GetDescriptor()->field_count() != 1)
      throw std::runtime_error("invalid snapshot root schema");
    auto result = decode_field(message, *field, "1", 0);
    return EventValue{result.data(), type, {}, result.container_role(), result.unavailable()};
  }
};

} // namespace
EventValue decode_owned_value(
    const std::string &cpp_type, const std::string &root_type,
    const std::string &descriptors, const std::string &payload,
    const google::protobuf::RepeatedPtrField<std::string> &roles,
    const google::protobuf::RepeatedPtrField<std::string> &types,
    bool context_state, bool wrapped,
    const google::protobuf::RepeatedPtrField<clangtracer::context::v1::SnapshotUnavailableMember> *unavailable) {
  if (cpp_type.empty() || root_type.empty())
    throw std::runtime_error("invalid or oversized event snapshot");
  if (context_state) {
    if (descriptors.size() > 1024 * 1024 || payload.size() > 256 * 1024)
      throw std::runtime_error("invalid or oversized event snapshot");
  } else if (payload.size() > tracer::kMaxSliceBytes) {
    // The descriptor came inside an event that the transport has already bounded; the
    // payload is bounded by the slice the capture was allowed to use.
    throw std::runtime_error("event snapshot payload exceeds the largest snapshot slice of " +
                             std::to_string(tracer::kMaxSliceBytes) +
                             " bytes (--snapshot-slice)");
  }
  google::protobuf::FileDescriptorSet files;
  if (!files.ParseFromString(descriptors) ||
      files.file_size() > 16)
    throw std::runtime_error("invalid event snapshot descriptors");
  google::protobuf::DescriptorPool pool;
  std::vector<bool> built(static_cast<std::size_t>(files.file_size()));
  std::size_t remaining = built.size();
  while (remaining) {
    bool progress = false;
    for (int i = 0; i < files.file_size(); ++i) {
      if (built[static_cast<std::size_t>(i)])
        continue;
      bool ready = true;
      for (const auto &dependency : files.file(i).dependency())
        ready &= pool.FindFileByName(dependency) != nullptr;
      if (ready) {
        if (!pool.BuildFile(files.file(i)))
          throw std::runtime_error("invalid event snapshot schema");
        built[static_cast<std::size_t>(i)] = true;
        --remaining;
        progress = true;
      }
    }
    if (!progress)
      throw std::runtime_error("unresolved snapshot schema dependencies");
  }
  const auto *root = pool.FindMessageTypeByName(root_type);
  if (!root)
    throw std::runtime_error("snapshot root type not found");
  google::protobuf::DynamicMessageFactory factory(&pool);
  const auto *prototype = factory.GetPrototype(root);
  if (!prototype)
    throw std::runtime_error("invalid snapshot root prototype");
  std::unique_ptr<google::protobuf::Message> value(prototype->New());
  if (!value->ParseFromString(payload))
    throw std::runtime_error("invalid event snapshot payload");
  return SnapshotDecoder(payload, roles, types, context_state, unavailable)
      .decode(*value, cpp_type, wrapped);
}

// Places `child` at a dotted path of nested records, such as
// "details.owner_snapshot" or "single.value.impl_snapshot".
// Returns false, leaving the member out, when it has no enclosing record or
// would replace a field of the record: a followed member is optional.
bool insert_member(EventValue::Object &fields, const std::string &path, EventValue child) {
  const auto dot = path.find('.');
  if (dot == std::string::npos)
    return fields.emplace(path, std::move(child)).second;
  const auto found = fields.find(path.substr(0, dot));
  if (found == fields.end() ||
      !std::holds_alternative<EventValue::Object>(found->second.data()))
    return false;
  auto nested = std::get<EventValue::Object>(found->second.data());
  if (!insert_member(nested, path.substr(dot + 1), std::move(child)))
    return false;
  found->second = EventValue{std::move(nested), found->second.cpp_type(),
                             found->second.descriptor_type(), found->second.container_role(),
                             found->second.unavailable()};
  return true;
}

// Followed members nest as deep as --follow-depth allowed when the probe was
// installed; the protobuf parser, which read this message, bounds the nesting.
EventValue decode_snapshot(const clangtracer::context::v1::ValueSnapshot &snapshot,
                           bool root) {
  using Snapshot = clangtracer::context::v1::ValueSnapshot;
  if (snapshot.status() != Snapshot::COMPLETE && snapshot.status() != Snapshot::PARTIAL)
    throw std::runtime_error("event snapshot unavailable: " + snapshot.detail());
  auto value = decode_owned_value(snapshot.cpp_type(), snapshot.root_type(),
                                 snapshot.descriptor_set(), snapshot.payload(),
                                 snapshot.container_roles(), snapshot.record_types(),
                                 false, true, &snapshot.unavailable());
  // A root that carries a note had members left out by a limit.
  const bool noted = root && !snapshot.detail().empty() &&
                     std::holds_alternative<EventValue::Object>(value.data());
  if (snapshot.members().empty() && !noted)
    return value;
  auto fields = value.fields();
  std::set<std::string> names;
  for (const auto &member : snapshot.members()) {
    if (member.name().empty() || !member.has_snapshot() ||
        !names.insert(member.name()).second)
      throw std::runtime_error("invalid or duplicate event snapshot member");
    if (member.snapshot().status() == Snapshot::COMPLETE ||
        member.snapshot().status() == Snapshot::PARTIAL)
      (void)insert_member(fields, member.name(), decode_snapshot(member.snapshot(), false));
    // A limit that left part of a followed member out says which option to raise.
    if (!member.snapshot().detail().empty()) {
      const std::string note = member.name() + "_cut";
      (void)insert_member(fields, note, EventValue{member.snapshot().detail()});
    }
  }
  if (noted)
    (void)insert_member(fields, "snapshot_cut", EventValue{snapshot.detail()});
  return EventValue{std::move(fields), value.cpp_type(), value.descriptor_type(),
                    value.container_role(), value.unavailable()};
}

namespace {
std::optional<std::string> delta_scalar(const EventValue &value) {
  const auto &data = value.data();
  if (value.is_null())
    return "null";
  if (const auto *text = std::get_if<std::string>(&data))
    return "\"" + google::protobuf::CEscape(*text) + "\"";
  if (const auto *boolean = std::get_if<bool>(&data))
    return *boolean ? "true" : "false";
  if (const auto *integer = std::get_if<std::int64_t>(&data))
    return std::to_string(*integer);
  if (const auto *integer = std::get_if<std::uint64_t>(&data))
    return std::to_string(*integer);
  if (const auto *real = std::get_if<double>(&data)) {
    std::ostringstream out;
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << *real;
    return out.str();
  }
  return std::nullopt;
}

bool valid_utf8(std::string_view text) {
  for (std::size_t index = 0; index < text.size();) {
    const auto lead = static_cast<unsigned char>(text[index++]);
    if (lead < 0x80)
      continue;
    if (lead < 0xc2 || lead > 0xf4)
      return false;
    const std::size_t count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    if (count > text.size() - index)
      return false;
    const auto next = static_cast<unsigned char>(text[index]);
    if ((lead == 0xe0 && next < 0xa0) || (lead == 0xed && next >= 0xa0) ||
        (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next >= 0x90))
      return false;
    for (std::size_t i = 0; i < count; ++i)
      if ((static_cast<unsigned char>(text[index++]) & 0xc0) != 0x80)
        return false;
  }
  return true;
}

class ReceiverDelta {
  using Array = EventValue::Array;
  using KeyIndex = std::map<std::string, std::size_t>;
  std::map<std::string, std::string> keys_;
  std::vector<SnapshotChange> changes_;

  void change(const std::string &path, std::string detail,
              const EventValue *before = nullptr, const EventValue *after = nullptr) {
    SnapshotChange change{path, std::move(detail), false};
    if (before)
      change.before = *before;
    if (after)
      change.after = *after;
    changes_.push_back(std::move(change));
  }

  void gap(const std::string &path, std::string_view reason,
           const EventValue *before = nullptr, const EventValue *after = nullptr) {
    SnapshotChange change{path, std::string(reason), true};
    if (before)
      change.before = *before;
    if (after)
      change.after = *after;
    changes_.push_back(std::move(change));
  }

  static std::optional<KeyIndex> index(const Array &items, const std::string &member,
                                       bool associative) {
    KeyIndex result;
    for (std::size_t i = 0; i < items.size(); ++i) {
      const auto *record = std::get_if<EventValue::Object>(&items[i].data());
      if (!record || (associative && !record->count("value")))
        return std::nullopt;
      const auto field = record->find(member);
      if (field == record->end() || field->second.is_null())
        return std::nullopt;
      const auto key = delta_scalar(field->second);
      if (!key || !result.emplace(*key, i).second)
        return std::nullopt;
    }
    return result;
  }

  void array(const std::string &path, const EventValue &old, const EventValue &next,
             bool associative) {
    const auto &before = old.elements();
    const auto &after = next.elements();
    const auto policy = keys_.find(path);
    if (policy == keys_.end()) {
      if (associative) {
        gap(path, "key identity policy unavailable", &old, &next);
        return;
      }
      for (std::size_t i = 0; i < std::min(before.size(), after.size()); ++i)
        compare(path + "[" + std::to_string(i) + "]", before[i], after[i]);
      if (before.size() != after.size())
        change(path + ".size", std::to_string(before.size()) + " -> " +
                                  std::to_string(after.size()));
      return;
    }
    const auto &member = policy->second;
    if (associative && member != "key") {
      gap(path, "associative identity must select key", &old, &next);
      return;
    }
    const auto old_index = index(before, member, associative);
    const auto new_index = index(after, member, associative);
    if (!old_index || !new_index) {
      gap(path, "identity missing, unsupported, or duplicate", &old, &next);
      return;
    }
    const auto member_path = [&](const std::string &key) {
      return path + "[" + (associative ? key : member + "=" + key) + "]";
    };
    for (const auto &[key, i] : *old_index) {
      const auto found = new_index->find(key);
      const auto child = member_path(key);
      if (found == new_index->end()) {
        change(child, "removed", associative ? &before[i].field("value") : &before[i]);
      } else {
        const auto j = found->second;
        if (!associative && i != j)
          change(child, "moved " + std::to_string(i) + " -> " + std::to_string(j));
        compare(child, associative ? before[i].field("value") : before[i],
                       associative ? after[j].field("value") : after[j]);
      }
    }
    for (const auto &[key, i] : *new_index)
      if (!old_index->count(key))
        change(member_path(key), "added", nullptr, associative ? &after[i].field("value") : &after[i]);
  }

  bool compare_tagged(const std::string &path, const EventValue &before, const EventValue &after) {
    const auto &type = before.cpp_type();
    if (::tracer::compat::starts_with(type, "std::variant<") || ::tracer::compat::starts_with(type, "::std::variant<")) {
      const auto &old = before.field("index");
      const auto &next = after.field("index");
      const auto old_index = old.as<std::uint64_t>(), next_index = next.as<std::uint64_t>();
      if (old_index != next_index) {
        const auto text = [](std::uint64_t index) {
          return index == UINT64_MAX ? "valueless" : "index " + std::to_string(index);
        };
        change(path, text(old_index) + " -> " + text(next_index), &old, &next);
      } else if (old_index != UINT64_MAX) {
        const auto member = "alternative_" + std::to_string(old_index);
        compare(path + "." + member, before.field(member), after.field(member));
      }
      return true;
    }
    if (type == "std::any" || type == "::std::any") {
      const auto &old = before.field("kind");
      const auto &next = after.field("kind");
      const auto old_kind = old.as<std::string>(), next_kind = next.as<std::string>();
      if (old_kind != next_kind)
        change(path, old_kind + " -> " + next_kind, &old, &next);
      if (old_kind == "opaque" || next_kind == "opaque") {
        gap(path, "opaque std::any payload");
      } else if (old_kind == next_kind && old_kind != "empty") {
        compare(path + "." + old_kind, before.field(old_kind + "_value"),
                                       after.field(old_kind + "_value"));
      }
      return true;
    }
    const auto *old = std::get_if<EventValue::Object>(&before.data());
    const auto *next = std::get_if<EventValue::Object>(&after.data());
    const bool owning_pointer = ::tracer::compat::starts_with(type, "std::shared_ptr<") || ::tracer::compat::starts_with(type, "std::unique_ptr<") ||
        ::tracer::compat::starts_with(type, "::std::shared_ptr<") || ::tracer::compat::starts_with(type, "::std::unique_ptr<");
    if (owning_pointer && old && next && old->count("suppressed") && next->count("suppressed") &&
        (before.field("suppressed").as<bool>() || after.field("suppressed").as<bool>())) {
      compare(path + ".address", before.field("address"), after.field("address"));
      gap(path + ".value", "pointee alias or capture graph budget exhausted");
      return true;
    }
    return false;
  }

  void compare(const std::string &path, const EventValue &before, const EventValue &after) {
    if (before.cpp_type() != after.cpp_type()) {
      change(path, "type " + before.cpp_type() + " -> " + after.cpp_type());
      return;
    }
    if (compare_tagged(path, before, after))
      return;
    if (const auto *old = std::get_if<EventValue::Object>(&before.data())) {
      if (const auto *next = std::get_if<EventValue::Object>(&after.data())) {
        // A member capture left out of either sample cannot be compared.
        std::map<std::string, std::string> left_out = before.unavailable();
        for (const auto &[name, reason] : after.unavailable())
          left_out.emplace(name, reason);
        for (const auto &[name, reason] : left_out)
          gap(path.empty() ? name : path + "." + name, "not captured: " + reason);
        for (const auto &[name, value] : *old) {
          if ((value.cpp_type() == "std::any" || value.cpp_type() == "::std::any") &&
              old->count(name + "_snapshot") && next->count(name + "_snapshot"))
            continue;
          const auto member = path.empty() ? name : path + "." + name;
          const auto found = next->find(name);
          if (found == next->end())
            gap(member, "missing return sample");
          else
            compare(member, value, found->second);
        }
        for (const auto &[name, value] : *next)
          if (!old->count(name))
            gap(path.empty() ? name : path + "." + name, "missing entry sample");
        return;
      }
    }
    if (std::holds_alternative<Array>(before.data()) &&
        std::holds_alternative<Array>(after.data())) {
      const auto &role = before.container_role();
      if (role != after.container_role())
        gap(path, "incompatible container roles");
      else
        array(path, before, after, role == "map" || role == "unordered_map");
      return;
    }
    const auto old = delta_scalar(before), next = delta_scalar(after);
    if (old && next) {
      if (old != next || before.data().index() != after.data().index())
        change(path, *old + " -> " + *next, &before, &after);
    } else {
      gap(path, "incompatible snapshot shapes");
    }
  }

public:
  explicit ReceiverDelta(const std::vector<std::string> &keys) {
    for (const auto &rule : keys) {
      const auto split = rule.find('=');
      if (split == 0 || split == std::string::npos || split + 1 == rule.size() ||
          !keys_.emplace(rule.substr(0, split), rule.substr(split + 1)).second)
        throw std::invalid_argument("--key requires one unique PATH=MEMBER rule per container");
    }
  }

  std::vector<SnapshotChange> run(const EventValue &before, const EventValue &after) {
    compare("", before, after);
    return std::move(changes_);
  }
};
} // namespace

std::vector<SnapshotChange> compare_snapshots(const Snapshot &before, const Snapshot &after,
                                             const std::vector<std::string> &keys,
                                             const std::vector<std::string> &fields) {
  ReceiverDelta diff(keys);
  try {
    const auto old = decode_snapshot(before);
    const auto next = decode_snapshot(after);
    auto changes = diff.run(old, next);
    const auto contains_path = [](const std::string &parent, const std::string &path) {
      return path == parent || (path.size() > parent.size() &&
          path.compare(0, parent.size(), parent) == 0 &&
          (path[parent.size()] == '.' || path[parent.size()] == '['));
    };
    if (!fields.empty()) {
      changes.erase(std::remove_if(changes.begin(), changes.end(), [&](const auto &change) {
        return !change.path.empty() && std::none_of(fields.begin(), fields.end(),
            [&](const auto &field) {
              return contains_path(field, change.path) || contains_path(change.path, field);
            });
      }), changes.end());
      const auto exists = [](const EventValue &root, std::string_view path) {
        const EventValue *value = &root;
        while (!path.empty()) {
          const auto split = path.find_first_of(".[");
          const auto *record = std::get_if<EventValue::Object>(&value->data());
          if (!record)
            return false;
          const auto found = record->find(std::string(path.substr(0, split)));
          if (found == record->end())
            return false;
          if (split == std::string_view::npos || path[split] == '[')
            return true;
          value = &found->second;
          path.remove_prefix(split + 1);
        }
        return true;
      };
      for (const auto &field : fields)
        if ((!exists(old, field) || !exists(next, field)) &&
            std::none_of(changes.begin(), changes.end(), [&](const auto &change) {
              return change.gap && contains_path(change.path, field);
            }))
          changes.push_back({field, "selected field unavailable in one or both samples", true});
    }
    std::map<std::string, std::string> unavailable;
    for (const auto *sample : {&before, &after})
      for (const auto &member : sample->members())
        if (member.snapshot().status() != Snapshot::COMPLETE &&
            member.snapshot().status() != Snapshot::PARTIAL &&
            (fields.empty() || std::any_of(fields.begin(), fields.end(), [&](const auto &field) {
              return contains_path(member.name(), field);
            })))
          unavailable.try_emplace(member.name(), member.snapshot().detail());
    changes.erase(std::remove_if(changes.begin(), changes.end(), [&](const auto &change) {
      return change.gap && unavailable.count(change.path);
    }), changes.end());
    for (const auto &[path, detail] : unavailable)
      changes.push_back({path, detail.empty() ? "selected snapshot member is unavailable" : detail, true});
    return changes;
  } catch (const std::exception &error) {
    return {{"receiver", error.what(), true}};
  }
}

void validate_snapshot_keys(const std::vector<std::string> &keys) {
  (void)ReceiverDelta(keys);
}

void encode_observation_value(const EventValue &value,
    clangtracer::v1::ObjectObservation::SnapshotValue &output) {
  const auto &data = value.data();
  if (value.is_null()) {
    output.set_null_value(true);
  } else if (const auto *boolean = std::get_if<bool>(&data)) {
    output.set_boolean_value(*boolean);
  } else if (const auto *integer = std::get_if<std::int64_t>(&data)) {
    output.set_signed_value(*integer);
  } else if (const auto *integer = std::get_if<std::uint64_t>(&data)) {
    output.set_unsigned_value(*integer);
  } else if (const auto *real = std::get_if<double>(&data)) {
    output.set_real_value(*real);
  } else if (const auto *text = std::get_if<std::string>(&data)) {
    if (valid_utf8(*text))
      output.set_string_value(*text);
    else
      output.set_bytes_value(*text);
  } else if (const auto *record = std::get_if<EventValue::Object>(&data)) {
    output.set_cpp_type(value.cpp_type());
    output.set_composite_kind(clangtracer::v1::ObjectObservation::SnapshotValue::RECORD);
    for (const auto &[name, field] : *record) {
      auto &child = *output.add_children();
      child.set_field_name(name);
      encode_observation_value(field, child);
    }
  } else {
    output.set_cpp_type(value.cpp_type());
    output.set_container_role(value.container_role());
    output.set_composite_kind(clangtracer::v1::ObjectObservation::SnapshotValue::SEQUENCE);
    for (const auto &element : std::get<EventValue::Array>(data))
      encode_observation_value(element, *output.add_children());
  }
}

// The native REPL JIT needs a stable destructor for snapshot temporaries.
EventValue::~EventValue() = default;

namespace detail {
namespace {
// The pointees that the shared pointers of the running conversion rebuilt, by
// the address the object had in the target and the pointer type.
struct RebuiltPointees {
  unsigned depth = 0;
  std::map<std::pair<std::uint64_t, std::string>, std::shared_ptr<const void>> objects;
};
RebuiltPointees &rebuilt_pointees() {
  thread_local RebuiltPointees state;
  return state;
}
std::uint64_t pointer_address(const EventValue &pointer) {
  const auto *fields = std::get_if<EventValue::Object>(&pointer.data());
  if (!fields)
    return 0;
  const auto found = fields->find("address");
  const auto *address =
      found == fields->end() ? nullptr : std::get_if<std::uint64_t>(&found->second.data());
  return address ? *address : 0;
}
std::string hex_address(std::uint64_t address) {
  std::ostringstream text;
  text << "0x" << std::hex << address;
  return text.str();
}
} // namespace

PointeeScope::PointeeScope() noexcept { ++rebuilt_pointees().depth; }
PointeeScope::~PointeeScope() {
  auto &state = rebuilt_pointees();
  if (--state.depth == 0)
    state.objects.clear();
}

std::string omitted_pointee(const EventValue &pointer) {
  const auto *fields = std::get_if<EventValue::Object>(&pointer.data());
  if (!fields)
    return {};
  const auto found = fields->find("omitted");
  const auto *reason =
      found == fields->end() ? nullptr : std::get_if<std::string>(&found->second.data());
  return reason ? *reason : std::string();
}

void require_captured_pointee(const EventValue &pointer) {
  const auto reason = omitted_pointee(pointer);
  if (reason.empty())
    return;
  const auto object = "the object at " + hex_address(pointer_address(pointer)) + ", owned by " +
                      (pointer.cpp_type().empty() ? std::string("a smart pointer")
                                                  : pointer.cpp_type()) +
                      ", ";
  if (reason == "cycle")
    throw std::runtime_error(object + "is an owner of itself through a cycle of smart pointers "
                                      "(omitted: cycle), which a typed value cannot rebuild: "
                                      "read the snapshot fields");
  if (reason == "alias")
    throw std::runtime_error(object + "was captured through another pointer (omitted: alias) "
                                      "and a typed value cannot share it here: read the "
                                      "snapshot fields");
  throw std::runtime_error(object + "was left out of the snapshot by a capture limit (omitted: " +
                           reason + "), so a typed value would be incomplete: read the snapshot "
                                    "fields");
}

std::shared_ptr<const void> rebuilt_pointee(const EventValue &pointer) {
  if (omitted_pointee(pointer) != "alias")
    return {};
  const auto &objects = rebuilt_pointees().objects;
  const auto found = objects.find({pointer_address(pointer), pointer.cpp_type()});
  return found == objects.end() ? std::shared_ptr<const void>() : found->second;
}

void keep_rebuilt_pointee(const EventValue &pointer, std::shared_ptr<const void> object) {
  auto &state = rebuilt_pointees();
  const auto address = pointer_address(pointer);
  if (state.depth && address && object)
    state.objects.emplace(std::make_pair(address, pointer.cpp_type()), std::move(object));
}
} // namespace detail

bool EventValue::matches_record_type(std::string_view name) const {
  if (!type_.empty())
    return std::string_view(type_) == name;
  return !descriptor_type_.empty() && descriptor_type_ == context_descriptor_type(name);
}

std::string EventValue::text() const {
  if (const auto *narrow = std::get_if<std::string>(&data_))
    return *narrow;
  if (!looks_wide())
    throw std::invalid_argument("event value is not a string");
  const auto parts = wide_units();
  const auto count = parts.bytes.size() / parts.width;
  constexpr std::uint32_t replacement = 0xFFFD;
  std::string out;
  out.reserve(count);
  const auto append = [&out](std::uint32_t scalar) {
    if (scalar < 0x80) {
      out += static_cast<char>(scalar);
    } else if (scalar < 0x800) {
      out += static_cast<char>(0xC0 | (scalar >> 6));
      out += static_cast<char>(0x80 | (scalar & 0x3F));
    } else if (scalar < 0x10000) {
      out += static_cast<char>(0xE0 | (scalar >> 12));
      out += static_cast<char>(0x80 | ((scalar >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (scalar & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (scalar >> 18));
      out += static_cast<char>(0x80 | ((scalar >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((scalar >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (scalar & 0x3F));
    }
  };
  const auto high_surrogate = [](std::uint32_t unit) { return unit >= 0xD800 && unit <= 0xDBFF; };
  const auto low_surrogate = [](std::uint32_t unit) { return unit >= 0xDC00 && unit <= 0xDFFF; };
  for (std::size_t i = 0; i < count; ++i) {
    const auto unit = wide_unit(parts, i);
    if (parts.width == 4) {
      append(unit > 0x10FFFF || (unit >= 0xD800 && unit <= 0xDFFF) ? replacement : unit);
    } else if (high_surrogate(unit) && i + 1 < count && low_surrogate(wide_unit(parts, i + 1))) {
      append(0x10000 + ((unit - 0xD800) << 10) + (wide_unit(parts, i + 1) - 0xDC00));
      ++i;
    } else {
      append(high_surrogate(unit) || low_surrogate(unit) ? replacement : unit);
    }
  }
  return out;
}

} // namespace tracer_repl
