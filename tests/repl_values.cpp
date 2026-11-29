#include <algorithm>
#include <bitset>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdlib>
#include <forward_list>
#include <functional>
#include <iostream>
#include <limits>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__has_include)
#if __has_include(<memory_resource>)
#include <memory_resource>
#define REPL_VALUES_HAS_PMR 1
#endif
#endif

#include "events.hpp"
#include "../src/bounded_proto.hpp"
#include "../src/object_snapshot.hpp"
#include "fixtures/repl_complex_types.hpp"
#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/dynamic_message.h>
#include <unistd.h>

namespace tracer_repl {
class ConstructedRecord {
  std::string label_;

public:
  explicit ConstructedRecord(std::string label) : label_(std::move(label)) {}
  const std::string &label() const { return label_; }
};
template <> struct EventCodec<ConstructedRecord> {
  static ConstructedRecord decode(const EventValue &value) {
    return ConstructedRecord(value.field("label").as<std::string>());
  }
};
template <> struct EventRecord<repl_fixture::Location> {
  static constexpr const char *type_name = "repl_fixture::Location";
  static auto fields() {
    return std::make_tuple(event_member("code", &repl_fixture::Location::code),
                           event_member("name", &repl_fixture::Location::name));
  }
};
template <> struct EventRecord<repl_fixture::Record> {
  static constexpr const char *type_name = "repl_fixture::Record";
  static auto fields() {
    return std::make_tuple(
        event_member("id", &repl_fixture::Record::id),
        event_member("label", &repl_fixture::Record::label),
        event_member("location", &repl_fixture::Record::location),
        event_member("samples", &repl_fixture::Record::samples));
  }
};
// A record used as a map key.
struct MapKeyRecord {
  int a = 0, b = 0;
  bool operator<(const MapKeyRecord &other) const {
    return a != other.a ? a < other.a : b < other.b;
  }
};
template <> struct EventRecord<MapKeyRecord> {
  static constexpr const char *type_name = "mk::Key";
  static auto fields() {
    return std::make_tuple(event_member("a", &MapKeyRecord::a),
                           event_member("b", &MapKeyRecord::b));
  }
};
// Mappings over a record captured without one of its members.
struct PartialGuarded { int guarded = 0; };
struct PartialNeedsLock { int guarded = 0; int m = 0; };
template <> struct EventRecord<PartialGuarded> {
  static constexpr const char *type_name = "pc::Mutex";
  static auto fields() { return std::make_tuple(event_member("guarded", &PartialGuarded::guarded)); }
};
template <> struct EventRecord<PartialNeedsLock> {
  static constexpr const char *type_name = "pc::Mutex";
  static auto fields() {
    return std::make_tuple(event_member("guarded", &PartialNeedsLock::guarded),
                           event_member("m", &PartialNeedsLock::m));
  }
};
} // namespace tracer_repl

using namespace tracer_repl;
namespace api = clangtracer::v1;

namespace {
void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}

template <class Error, class Call>
void rejects(Call call, const char *message) {
  try {
    call();
  } catch (const Error &) {
    return;
  }
  throw std::runtime_error(message);
}

Event snapshot(const api::TraceEvent &message) {
  EventBuffer buffer(1, 16384);
  buffer.push(message);
  return buffer.snapshot().at(0);
}

void native_values() {
  api::TraceEvent message;
  auto *argument = message.add_arguments();
  auto *result = message.mutable_result();
  argument->set_type(api::BOOL);
  result->set_type(api::BOOL);
  for (unsigned truth : {0u, 1u}) {
    argument->set_unsigned_value(truth);
    result->set_signed_value(truth);
    auto event = snapshot(message);
    static_assert(std::is_same_v<decltype(event.result_as<bool>()), bool>);
    static_assert(std::is_same_v<decltype(event.argument_as<int>(0)), int>);
    require(event.has_result() && event.result_as<bool>() == bool(truth),
            "boolean result is a bool");
    require(event.argument_as<bool>(0) == bool(truth),
            "boolean argument is a bool");
    require(std::get<bool>(event.result_value()) == bool(truth),
            "variant retains boolean type");
    require(event.result() == (truth ? "true" : "false"),
            "text accessors stay compatible");
    rejects<std::invalid_argument>([&] { event.result_as<int>(); },
                                   "boolean cannot silently become a number");
  }
  argument->set_type(api::INT32);
  argument->set_signed_value(-21);
  result->set_type(api::INT64);
  result->set_signed_value(42);
  auto event = snapshot(message);
  require(event.argument_as<int>(0) + event.result_as<int>() == 21,
          "integers participate directly in arithmetic");
  require(event.result_as<unsigned>() == 42,
          "checked positive integer conversion");
  rejects<std::out_of_range>([&] { event.argument_as<unsigned>(0); },
                             "negative cannot become unsigned");
  rejects<std::invalid_argument>([&] { event.result_as<bool>(); },
                                 "integer cannot silently become a bool");
  rejects<std::invalid_argument>([&] { event.result_as<double>(); },
                                 "integer is not a floating value");
  rejects<std::out_of_range>([&] { event.argument_as<int>(1); },
                             "argument bounds are checked");
  for (auto edge : {std::numeric_limits<std::int64_t>::min(),
                    std::numeric_limits<std::int64_t>::max()}) {
    result->set_signed_value(edge);
    event = snapshot(message);
    require(event.result_as<std::int64_t>() == edge,
            "signed 64-bit endpoints stay exact");
    rejects<std::out_of_range>([&] { event.result_as<std::int32_t>(); },
                               "narrowing overflow is rejected");
  }
  result->set_type(api::UINT64);
  result->set_unsigned_value(std::numeric_limits<std::uint64_t>::max());
  event = snapshot(message);
  require(event.result_as<std::uint64_t>() ==
              std::numeric_limits<std::uint64_t>::max(),
          "unsigned 64-bit maximum stays exact");
  rejects<std::out_of_range>([&] { event.result_as<std::int64_t>(); },
                             "unsigned overflow cannot become signed");
  rejects<std::out_of_range>([&] { event.result_as<std::uint32_t>(); },
                             "unsigned narrowing is checked");
  result->set_type(api::FLOAT64);
  result->set_real_value(1.25);
  argument->set_type(api::FLOAT32);
  argument->set_real_value(2.5);
  event = snapshot(message);
  require(event.result_as<double>() + event.argument_as<float>(0) == 3.75,
          "floating arithmetic uses native numbers");
  rejects<std::invalid_argument>([&] { event.result_as<int>(); },
                                 "floating values cannot silently truncate");
  result->set_real_value(std::numeric_limits<double>::max());
  event = snapshot(message);
  rejects<std::out_of_range>([&] { event.result_as<float>(); },
                             "floating overflow is rejected");
  result->set_real_value(std::numeric_limits<double>::infinity());
  require(std::isinf(snapshot(message).result_as<float>()),
          "floating infinity is preserved");
  result->set_real_value(std::numeric_limits<double>::quiet_NaN());
  require(std::isnan(snapshot(message).result_as<double>()),
          "floating NaN is preserved");
  result->set_type(api::POINTER);
  result->set_unsigned_value(42);
  event = snapshot(message);
  rejects<std::invalid_argument>([&] { event.result_as<std::uint64_t>(); },
                                 "addresses are not scalar integers");
  result->set_type(api::VOID);
  result->clear_data();
  event = snapshot(message);
  rejects<std::invalid_argument>([&] { event.result_as<int>(); },
                                 "void has no numeric value");
  result->set_type(api::INT32);
  result->set_real_value(42);
  event = snapshot(message);
  rejects<std::invalid_argument>([&] { event.result_as<int>(); },
                                 "payload/type mismatch is rejected");
  result->clear_data();
  event = snapshot(message);
  rejects<std::invalid_argument>([&] { event.result_as<int>(); },
                                 "missing numeric payload is rejected");
  result->set_type(api::BOOL);
  result->set_unsigned_value(2);
  event = snapshot(message);
  rejects<std::invalid_argument>([&] { event.result_as<bool>(); },
                                 "invalid boolean payload is rejected");
  message.clear_result();
  event = snapshot(message);
  require(!event.has_result(), "missing result is discoverable");
  rejects<std::runtime_error>([&] { event.result_as<int>(); },
                              "missing result does not become zero");
}

void callback_error_events() {
  api::TraceEvent message;
  message.set_phase(api::PRE);
  message.set_function_name("Widget::update()");
  message.set_callback_error(true);
  message.set_callback_error_message("interceptor threw");
  const auto event = snapshot(message);
  require(event.callback_error(), "typed callback error accessor is true");
  require(event.callback_error_message() == "interceptor threw",
          "typed callback error message is retained");
  require(callback_error_matches(message, CallbackErrorFilter::include) &&
              callback_error_matches(message, CallbackErrorFilter::only) &&
              !callback_error_matches(message, CallbackErrorFilter::exclude),
          "callback error filters select error events");
  const auto summary = event_summary(message);
  require(summary.find("callback_error_message") != std::string::npos &&
              summary.find("interceptor threw") != std::string::npos,
          "callback failure is visible in event summaries");
  message.set_callback_error(false);
  require(callback_error_matches(message, CallbackErrorFilter::include) &&
              callback_error_matches(message, CallbackErrorFilter::exclude) &&
              !callback_error_matches(message, CallbackErrorFilter::only),
          "success events follow callback error filter mode");

  char path[] = "/tmp/clang-tracer-callback-errors-XXXXXX";
  const int fd = ::mkstemp(path);
  if (fd < 0)
    throw std::runtime_error("cannot create callback error recording fixture");
  api::TraceEvent success;
  success.set_function_name("Widget::update()");
  api::TraceEvent failure = message;
  failure.set_callback_error(true);
  failure.set_callback_error_message("interceptor threw");
  write_record(fd, success);
  write_record(fd, failure);
  write_record(fd, success);
  ::close(fd);
  EventQuery query;
  query.callback_errors = CallbackErrorFilter::only;
  query.count = 1;
  const auto selected = open_recording(path, 8, 1024 * 1024, query).snapshot();
  ::unlink(path);
  require(selected.size() == 1 && selected.at(0).callback_error(),
          "recording query counts matching callback failures");
}

void context_values() {
  api::TraceEvent message;
  auto *context = message.mutable_context()->mutable_event();
  auto *argument = context->add_arguments();
  argument->set_index(3);
  argument->mutable_value()->set_value_type(api::BOOL);
  argument->mutable_value()->set_unsigned_value(1);
  context->mutable_result()->set_value_type(api::FLOAT64);
  context->mutable_result()->set_real_value(3.5);
  message.mutable_result()->set_type(api::INT32);
  message.mutable_result()->set_signed_value(99);
  auto event = snapshot(message);
  require(
      event.has_result() && event.argument_as<bool>(3) &&
          event.result_as<double>() == 3.5,
      "shared context uses recorded argument indices and its own typed result");
  rejects<std::out_of_range>([&] { event.argument_as<bool>(0); },
                             "sparse context indices are not vector positions");
  argument->mutable_value()->set_value_type(api::INT64);
  argument->mutable_value()->set_signed_value(-17);
  context->mutable_result()->set_value_type(api::UINT64);
  context->mutable_result()->set_unsigned_value(42);
  event = snapshot(message);
  require(event.argument_as<int>(3) == -17 && event.result_as<unsigned>() == 42,
          "context integer values stay numeric");
  context->mutable_result()->set_value_type(api::BOOL);
  context->mutable_result()->set_signed_value(0);
  require(!snapshot(message).result_as<bool>(), "context false is a bool");
  context->mutable_result()->set_value_type(api::FLOAT32);
  context->mutable_result()->set_real_value(1.5);
  require(snapshot(message).result_as<float>() == 1.5f,
          "context float32 is supported");
  context->clear_result();
  message.clear_result();
  event = snapshot(message);
  require(!event.has_result(), "context missing result is discoverable");
  rejects<std::runtime_error>([&] { event.result_as<bool>(); },
                              "missing context result does not become false");
}

void complex_values() {
  using FD = google::protobuf::FieldDescriptorProto;
  google::protobuf::FileDescriptorSet files;
  auto *file = files.add_file();
  file->set_name("typed_snapshot.proto");
  file->set_package("repl.test");
  file->set_syntax("proto3");
  const auto field = [](auto *message, const char *name, int number,
                        FD::Type type, bool repeated = false,
                        const char *target = "") {
    auto *f = message->add_field();
    f->set_name(name);
    f->set_number(number);
    f->set_type(type);
    f->set_label(repeated ? FD::LABEL_REPEATED : FD::LABEL_OPTIONAL);
    if (*target)
      f->set_type_name(target);
  };
  auto *location = file->add_message_type();
  location->set_name("Location");
  field(location, "code", 1, FD::TYPE_SINT32);
  field(location, "name", 2, FD::TYPE_BYTES);
  auto *record = file->add_message_type();
  record->set_name("Record");
  field(record, "id", 1, FD::TYPE_SINT32);
  field(record, "label", 2, FD::TYPE_BYTES);
  field(record, "location", 3, FD::TYPE_MESSAGE, false, ".repl.test.Location");
  field(record, "samples", 4, FD::TYPE_SINT32, true);
  auto *root = file->add_message_type();
  root->set_name("Root");
  field(root, "value", 1, FD::TYPE_MESSAGE, false, ".repl.test.Record");
  auto *records = file->add_message_type();
  records->set_name("Records");
  field(records, "items", 1, FD::TYPE_MESSAGE, true, ".repl.test.Record");
  auto *records_root = file->add_message_type();
  records_root->set_name("RecordsRoot");
  field(records_root, "value", 1, FD::TYPE_MESSAGE, false, ".repl.test.Records");
  auto *text_root = file->add_message_type();
  text_root->set_name("Text");
  field(text_root, "value", 1, FD::TYPE_BYTES);
  auto *truth_root = file->add_message_type();
  truth_root->set_name("Truth");
  field(truth_root, "value", 1, FD::TYPE_BOOL);
  auto *truth_list = file->add_message_type();
  truth_list->set_name("TruthList");
  field(truth_list, "value", 1, FD::TYPE_BOOL, true);
  auto *integer_root = file->add_message_type();
  integer_root->set_name("Integer");
  field(integer_root, "value", 1, FD::TYPE_SINT32);
  auto *optional_record = file->add_message_type();
  optional_record->set_name("OptionalRecord");
  field(optional_record, "value", 1, FD::TYPE_MESSAGE, false,
        ".repl.test.Record");
  auto *optional_root = file->add_message_type();
  optional_root->set_name("OptionalRoot");
  field(optional_root, "value", 1, FD::TYPE_MESSAGE, false,
        ".repl.test.OptionalRecord");
  google::protobuf::DescriptorPool pool;
  require(pool.BuildFile(*file), "build owned snapshot test schema");
  google::protobuf::DynamicMessageFactory factory(&pool);
  std::unique_ptr<google::protobuf::Message> body(
      factory.GetPrototype(pool.FindMessageTypeByName("repl.test.Root"))
          ->New());
  auto *value = body->GetReflection()->MutableMessage(
      body.get(), body->GetDescriptor()->field(0));
  const auto *r = value->GetReflection();
  const auto *d = value->GetDescriptor();
  r->SetInt32(value, d->FindFieldByName("id"), 37);
  const std::string bytes("a\0\xffz", 4);
  r->SetString(value, d->FindFieldByName("label"), bytes);
  r->AddInt32(value, d->FindFieldByName("samples"), 2);
  r->AddInt32(value, d->FindFieldByName("samples"), 4);
  auto *nested = r->MutableMessage(value, d->FindFieldByName("location"));
  nested->GetReflection()->SetInt32(nested, nested->GetDescriptor()->field(0),
                                    12);
  nested->GetReflection()->SetString(nested, nested->GetDescriptor()->field(1),
                                     "owned-nested");
  api::TraceEvent message;
  auto *argument = message.add_arguments();
  argument->set_type(api::OBJECT);
  argument->set_unsigned_value(1);
  auto *captured = argument->mutable_snapshot();
  captured->set_cpp_type("repl_fixture::Record");
  captured->set_root_type("repl.test.Root");
  captured->set_descriptor_set(files.SerializeAsString());
  captured->set_payload(body->SerializeAsString());
  captured->set_status(clangtracer::context::v1::ValueSnapshot::COMPLETE);
  captured->add_container_roles("1.4=vector");
  captured->add_record_types("repl.test.Location=repl_fixture::Location");
  captured->add_record_types("repl.test.Record=repl_fixture::Record");
  *message.mutable_result() = *argument;
  auto event = snapshot(message);
  auto decoded = event.argument_as<repl_fixture::Record>(0);
  auto *observed = message.mutable_object_observation()->mutable_snapshot_after();
  tracer_repl::encode_observation_value(event.argument_snapshot(0), *observed);
  api::TraceEvent restored;
  require(restored.ParseFromString(message.SerializeAsString()),
          "round-trip an observation with nested and non-UTF-8 values");
  const auto &observation = restored.object_observation().snapshot_after();
  require(observation.composite_kind() == api::ObjectObservation::SnapshotValue::RECORD &&
              observation.cpp_type() == "repl_fixture::Record",
          "observation retains its captured record type");
  const auto child = [](const auto &parent, std::string_view name) -> const auto & {
    const auto found = std::find_if(parent.children().begin(), parent.children().end(),
        [&](const auto &item) { return item.field_name() == name; });
    if (found == parent.children().end())
      throw std::runtime_error("missing observed field");
    return *found;
  };
  const auto &samples = child(observation, "samples");
  require(child(observation, "label").bytes_value() == bytes &&
              child(child(observation, "location"), "name").string_value() == "owned-nested" &&
              samples.composite_kind() == api::ObjectObservation::SnapshotValue::SEQUENCE &&
              samples.children_size() == 2 && samples.children(1).signed_value() == 4,
          "observation retains nested records, sequences, and binary strings");
  message.clear_object_observation();
  const auto keyed_snapshot = [&](int id) {
    std::unique_ptr<google::protobuf::Message> wrapper(
        factory.GetPrototype(pool.FindMessageTypeByName("repl.test.RecordsRoot"))->New());
    auto *items = wrapper->GetReflection()->MutableMessage(wrapper.get(), wrapper->GetDescriptor()->field(0));
    auto *item = items->GetReflection()->AddMessage(items, items->GetDescriptor()->field(0));
    item->CopyFrom(*value);
    r->SetInt32(item, d->FindFieldByName("id"), id);
    tracer_repl::Snapshot sample = *captured;
    sample.set_cpp_type("repl_fixture::Owner");
    sample.set_root_type("repl.test.RecordsRoot");
    sample.set_payload(wrapper->SerializeAsString());
    sample.clear_container_roles();
    sample.add_container_roles("1.1=vector");
    return sample;
  };
  const auto old_items = keyed_snapshot(37);
  auto new_items = keyed_snapshot(46);
  const auto changes = tracer_repl::compare_snapshots(old_items, new_items, {"items=id"});
  require(changes.size() == 2 && changes[0].detail == "removed" &&
              changes[0].before && changes[0].before->field("label").as<std::string>() == bytes &&
              changes[1].detail == "added" && changes[1].after &&
              changes[1].after->field("location").field("code").as<int>() == 12,
          "keyed changes retain the complete captured element");
  const auto unmatched = tracer_repl::compare_snapshots(old_items, new_items, {"items=unknown"});
  require(unmatched.size() == 1 && unmatched.front().gap &&
              unmatched.front().before && unmatched.front().after &&
              unmatched.front().before->at(0).field("id").as<int>() == 37 &&
              unmatched.front().after->at(0).field("id").as<int>() == 46,
          "an unknown identity retains samples without claiming adds or removals");
  new_items.set_status(tracer_repl::Snapshot::LIMIT_EXCEEDED);
  const auto unavailable = tracer_repl::compare_snapshots(old_items, new_items, {"items=id"});
  require(unavailable.size() == 1 && unavailable.front().gap && !unavailable.front().before &&
              !unavailable.front().after,
          "a limited capture cannot report element removal");
  require(decoded.id == 37 && decoded.label == bytes &&
              decoded.location.code == 12 &&
              decoded.location.name == "owned-nested" &&
              decoded.samples == std::vector<int>({2, 4}),
          "nested class/struct values decode into owning C++ objects");
  require(event.result_as<repl_fixture::Record>().samples.at(1) == 4,
          "record result supports the same typed API");
  require(event.argument_as<ConstructedRecord>(0).label() == bytes,
          "factory codecs reconstruct classes without a default constructor");
  require(event.argument_snapshot(0)
                  .field("location")
                  .field("name")
                  .as<std::string>() == "owned-nested",
          "dynamic named fields need no mapping");
  rejects<std::out_of_range>(
      [&] { event.argument_snapshot(0).field("missing"); },
      "missing fields are explicit");

  std::unique_ptr<google::protobuf::Message> optional_body(
      factory.GetPrototype(pool.FindMessageTypeByName("repl.test.OptionalRoot"))
          ->New());
  auto *wrapper = optional_body->GetReflection()->MutableMessage(
      optional_body.get(), optional_body->GetDescriptor()->field(0));
  wrapper->GetReflection()
      ->MutableMessage(wrapper, wrapper->GetDescriptor()->field(0))
      ->CopyFrom(*value);
  api::TraceEvent optional_message;
  auto *optional_snapshot = optional_message.add_arguments()->mutable_snapshot();
  *optional_snapshot = *captured;
  optional_snapshot->set_cpp_type("std::optional<repl_fixture::Record>");
  optional_snapshot->set_root_type("repl.test.OptionalRoot");
  optional_snapshot->set_payload(optional_body->SerializeAsString());
  optional_snapshot->clear_container_roles();
  optional_snapshot->add_container_roles("1=optional");
  optional_snapshot->add_container_roles("1/value.4=vector");
  for (const auto phase : {api::PRE, api::POST}) {
    optional_message.set_phase(phase);
    const auto optional_event = snapshot(optional_message);
    const auto record = optional_event.argument_as<std::optional<repl_fixture::Record>>(0);
    require(record && record->id == 37 && record->label == bytes &&
                record->location.code == 12 &&
                record->location.name == "owned-nested" &&
                record->samples == std::vector<int>({2, 4}),
            "engaged optional PRE/POST arguments retain nested fields");
    const auto raw = optional_event.argument_snapshot(0);
    require(raw.cpp_type() == "std::optional<repl_fixture::Record>" &&
                !raw.matches_record_type("repl_fixture::Record") &&
                raw.field("location").field("name").as<std::string>() == "owned-nested",
            "optional conversion leaves the snapshot API intact");
    rejects<std::invalid_argument>(
        [&] { optional_event.argument_as<std::optional<repl_fixture::Location>>(0); },
        "an optional cannot decode as a different record type");
    rejects<std::invalid_argument>(
        [&] { optional_event.argument_as<repl_fixture::Record>(0); },
        "a raw optional retains its wrapper identity");
  }
  optional_snapshot->set_cpp_type("std::optional<WrongType>");
  rejects<std::invalid_argument>(
      [&] { snapshot(optional_message).argument_as<std::optional<repl_fixture::Record>>(0); },
      "incorrect optional payload identity is rejected");
  optional_snapshot->set_cpp_type("::std::optional< repl_fixture::Record >");
  require(snapshot(optional_message)
                  .argument_as<std::optional<repl_fixture::Record>>(0)->id == 37,
          "qualified optional spellings retain contained record identity");
  optional_snapshot->set_cpp_type("std::optional<repl_fixture::Record>");
  optional_body->Clear();
  optional_snapshot->set_payload(optional_body->SerializeAsString());
  for (const auto phase : {api::PRE, api::POST}) {
    optional_message.set_phase(phase);
    require(!snapshot(optional_message).argument_as<std::optional<repl_fixture::Record>>(0),
            "disengaged optional PRE/POST arguments remain empty");
  }
  optional_snapshot->set_payload(std::string("\x0a\x01\x0a", 3));
  rejects<std::runtime_error>(
      [&] { snapshot(optional_message).argument_as<std::optional<repl_fixture::Record>>(0); },
      "malformed optional payloads cannot fabricate empty values");
  captured->set_cpp_type("WrongType");
  rejects<std::invalid_argument>(
      [&] { snapshot(message).argument_as<repl_fixture::Record>(0); },
      "typed record identity is checked");
  captured->set_cpp_type("repl_fixture::Record");
  const auto saved_payload = captured->payload();
  captured->clear_payload();
  rejects<std::runtime_error>(
      [&] { snapshot(message).argument_as<repl_fixture::Record>(0); },
      "a missing record payload cannot fabricate a default object");
  captured->set_payload(saved_payload);
  char path[] = "/tmp/tracer-complex-recording.XXXXXX";
  const int temporary = ::mkstemp(path);
  require(temporary >= 0, "create recording test path");
  ::close(temporary);
  ::unlink(path);
  const int fd = create_recording(path);
  write_record(fd, message);
  ::close(fd);
  const auto replay = open_recording(path, 10, 1024 * 1024).snapshot();
  ::unlink(path);
  require(replay.at(0).argument_as<repl_fixture::Record>(0).label == bytes,
          "owned complex values survive recording replay");
  std::unique_ptr<google::protobuf::Message> text(
      factory.GetPrototype(pool.FindMessageTypeByName("repl.test.Text"))
          ->New());
  for (const auto &input :
       {std::string(), std::string("SSO"), std::string(128, 'h'), bytes}) {
    text->GetReflection()->SetString(text.get(),
                                     text->GetDescriptor()->field(0), input);
    captured->set_cpp_type("std::string");
    captured->set_root_type("repl.test.Text");
    captured->set_payload(input.empty() ? std::string("\x0a\x00", 2)
                                        : text->SerializeAsString());
    captured->clear_container_roles();
    *message.mutable_result() = *argument;
    require(snapshot(message).argument_snapshot(0).cpp_type() == "std::string",
            "root string snapshots retain their C++ type metadata");
    require(snapshot(message).argument_as<std::string>(0) == input &&
                snapshot(message).result_as<std::string>() == input,
            "strings preserve empty, SSO, heap, NUL and non-UTF8 bytes");
  }
  auto *context_argument =
      message.mutable_context()->mutable_event()->add_arguments();
  context_argument->set_index(3);
  context_argument->mutable_value()->set_value_type(api::POINTER);
  context_argument->mutable_value()->set_unsigned_value(1);
  *context_argument->mutable_value()->mutable_snapshot() = *captured;
  *message.mutable_context()->mutable_event()->mutable_result() =
      context_argument->value();
  require(snapshot(message).argument_as<std::string>(3) == bytes &&
              snapshot(message).result_as<std::string>() == bytes,
          "shared-context snapshots use the same typed API");
  captured->set_status(clangtracer::context::v1::ValueSnapshot::LIMIT_EXCEEDED);
  message.clear_context();
  rejects<std::runtime_error>(
      [&] { snapshot(message).argument_as<std::string>(0); },
      "partial capture is never returned as a complete value");
  captured->set_status(clangtracer::context::v1::ValueSnapshot::COMPLETE);
  captured->set_payload("corrupt");
  rejects<std::runtime_error>(
      [&] { snapshot(message).argument_as<std::string>(0); },
      "malformed capture is rejected");
  captured->set_root_type("repl.test.Truth");
  captured->set_cpp_type("bool");
  captured->set_payload(std::string("\x08\x02", 2));
  rejects<std::runtime_error>([&] { snapshot(message).argument_as<bool>(0); },
                              "invalid boolean snapshot payload is rejected");
  captured->set_payload(std::string("\x08\x00", 2));
  require(!snapshot(message).argument_as<bool>(0),
          "explicit false snapshot is retained");
  captured->set_payload(std::string("\x08", 1) + std::string(9, '\x80') +
                        std::string("\x02", 1));
  rejects<std::runtime_error>([&] { snapshot(message).argument_as<bool>(0); },
                              "overflowing 64-bit varint cannot become false");
  captured->set_root_type("repl.test.TruthList");
  captured->set_cpp_type("std::vector<bool>");
  captured->add_container_roles("1=vector");
  captured->set_payload(std::string("\x0a\x0a", 2) + std::string(9, '\x80') +
                        std::string("\x02", 1));
  rejects<std::runtime_error>(
      [&] { snapshot(message).argument_as<std::vector<bool>>(0); },
      "overflowing packed varint is rejected");
  captured->clear_container_roles();
  captured->set_root_type("repl.test.Integer");
  captured->set_cpp_type("int");
  captured->set_payload(std::string("\x08\x80\x80\x80\x80\x80\x20", 7));
  rejects<std::runtime_error>(
      [&] { snapshot(message).argument_as<int>(0); },
      "schema integer overflow cannot silently truncate");
}
// Records captured without a member they cannot encode: the other members decode, the one
// left out is reported with its reason, and nothing pretends to have read it.
void partial_values() {
  using FD = google::protobuf::FieldDescriptorProto;
  google::protobuf::FileDescriptorSet files;
  auto *file = files.add_file();
  file->set_name("partial_snapshot.proto");
  file->set_package("repl.partial");
  file->set_syntax("proto3");
  const auto field = [](auto *message, const char *name, int number, FD::Type type,
                        bool repeated = false, const char *target = "") {
    auto *f = message->add_field();
    f->set_name(name);
    f->set_number(number);
    f->set_type(type);
    f->set_label(repeated ? FD::LABEL_REPEATED : FD::LABEL_OPTIONAL);
    if (*target)
      f->set_type_name(target);
  };
  // The record's second member is std::mutex m: it keeps number 2 and is not in the schema.
  auto *mutex = file->add_message_type();
  mutex->set_name("Mutex");
  field(mutex, "guarded", 1, FD::TYPE_SINT32);
  auto *mutex_root = file->add_message_type();
  mutex_root->set_name("MutexRoot");
  field(mutex_root, "value", 1, FD::TYPE_MESSAGE, false, ".repl.partial.Mutex");
  auto *items = file->add_message_type();
  items->set_name("Items");
  field(items, "items", 1, FD::TYPE_MESSAGE, true, ".repl.partial.Mutex");
  auto *items_root = file->add_message_type();
  items_root->set_name("ItemsRoot");
  field(items_root, "value", 1, FD::TYPE_MESSAGE, false, ".repl.partial.Items");
  auto *entry = file->add_message_type();
  entry->set_name("Entry");
  field(entry, "key", 1, FD::TYPE_STRING);
  field(entry, "value", 2, FD::TYPE_MESSAGE, false, ".repl.partial.Mutex");
  auto *by_name = file->add_message_type();
  by_name->set_name("ByName");
  field(by_name, "by_name", 1, FD::TYPE_MESSAGE, true, ".repl.partial.Entry");
  auto *by_name_root = file->add_message_type();
  by_name_root->set_name("ByNameRoot");
  field(by_name_root, "value", 1, FD::TYPE_MESSAGE, false, ".repl.partial.ByName");

  const auto frame = [](char tag, const std::string &body) {
    return std::string(1, tag) + std::string(1, static_cast<char>(body.size())) + body;
  };
  // field 1, a zigzag sint32
  const auto mutex_body = [](int guarded) { return std::string{0x08, static_cast<char>(guarded * 2)}; };
  const std::string reason = "union state layout is unsupported: pthread_mutex_t";
  const auto make = [&](const char *cpp_type, const char *root, const std::string &payload,
                        clangtracer::context::v1::ValueSnapshot::Status status) {
    clangtracer::context::v1::ValueSnapshot captured;
    captured.set_cpp_type(cpp_type);
    captured.set_root_type(root);
    captured.set_descriptor_set(files.SerializeAsString());
    captured.set_payload(payload);
    captured.set_status(status);
    captured.add_record_types("repl.partial.Mutex=pc::Mutex");
    return captured;
  };
  const auto leave_out = [&](clangtracer::context::v1::ValueSnapshot &captured) {
    auto *left_out = captured.add_unavailable();
    left_out->set_record_type("repl.partial.Mutex");
    left_out->set_name("m");
    left_out->set_cpp_type("std::mutex");
    left_out->set_reason(reason);
    left_out->set_number(2);
  };
  const auto event_of = [&](const clangtracer::context::v1::ValueSnapshot &captured) {
    api::TraceEvent message;
    auto *argument = message.add_arguments();
    argument->set_type(api::OBJECT);
    argument->set_unsigned_value(1);
    *argument->mutable_snapshot() = captured;
    return snapshot(message);
  };
  using Status = clangtracer::context::v1::ValueSnapshot;
  const auto mentions = [](auto call, std::initializer_list<const char *> parts) {
    try {
      call();
    } catch (const std::out_of_range &error) {
      const std::string text = error.what();
      return std::all_of(parts.begin(), parts.end(), [&](const char *part) {
        return text.find(part) != std::string::npos;
      });
    }
    return false;
  };

  // One partial record.
  auto partial = make("pc::Mutex", "repl.partial.MutexRoot", frame(0x0a, mutex_body(5)), Status::PARTIAL);
  leave_out(partial);
  const auto event = event_of(partial);
  const auto value = event.argument_snapshot(0);
  require(value.field("guarded").as<int>() == 5, "captured members of a partial record decode");
  require(value.is_partial() && value.unavailable().size() == 1 &&
              value.unavailable().at("m") == reason,
          "the member left out is listed with its reason");
  require(mentions([&] { value.field("m"); }, {"was not captured", ": m: ", reason.c_str()}),
          "reading a member that was left out names it and says why");
  require(value.fields().count("m") == 0, "a member left out is not among the fields");
  require(event.argument_as<PartialGuarded>(0).guarded == 5,
          "a mapping that needs only captured members converts");
  require(mentions([&] { event.argument_as<PartialNeedsLock>(0); }, {"m", reason.c_str()}),
          "a mapping that needs the member left out is rejected, naming it");

  // The same record captured whole is unchanged.
  auto whole = make("pc::Mutex", "repl.partial.MutexRoot", frame(0x0a, mutex_body(5)), Status::COMPLETE);
  const auto whole_value = event_of(whole).argument_snapshot(0);
  require(!whole_value.is_partial() && whole_value.unavailable().empty() &&
              whole_value.field("guarded").as<int>() == 5,
          "a complete record has nothing left out");
  require(mentions([&] { whole_value.field("m"); }, {"event field unavailable: m"}) &&
              !mentions([&] { whole_value.field("m"); }, {"was not captured"}),
          "a complete record keeps the old error for a missing field");
  require(event_of(whole).argument_as<PartialGuarded>(0).guarded == 5, "complete mapping still converts");

  // A partial record inside a vector.
  auto in_vector = make("pc::Items", "repl.partial.ItemsRoot",
                        frame(0x0a, frame(0x0a, mutex_body(1)) + frame(0x0a, mutex_body(2))), Status::PARTIAL);
  in_vector.set_cpp_type("pc::Items");
  in_vector.add_container_roles("1.1=vector");
  in_vector.add_record_types("repl.partial.Items=pc::Items");
  leave_out(in_vector);
  const auto list = event_of(in_vector).argument_snapshot(0);
  const auto &elements = list.field("items").elements();
  require(list.is_partial() && list.unavailable().empty() && elements.size() == 2 &&
              elements[0].field("guarded").as<int>() == 1 && elements[1].field("guarded").as<int>() == 2 &&
              elements[0].unavailable().count("m") == 1 && elements[1].unavailable().at("m") == reason,
          "every element of a vector of partial records carries what it lacks");
  require(mentions([&] { elements[1].field("m"); }, {"was not captured", reason.c_str()}),
          "an element reports the member it lacks");

  // A partial record as a map value.
  const auto entry_body = [&](const char *key, int guarded) {
    return frame(0x0a, key) + frame(0x12, mutex_body(guarded));
  };
  auto in_map = make("pc::ByName", "repl.partial.ByNameRoot",
                     frame(0x0a, frame(0x0a, entry_body("x", 8)) + frame(0x0a, entry_body("y", 9))),
                     Status::PARTIAL);
  in_map.add_container_roles("1.1=map");
  in_map.add_record_types("repl.partial.ByName=pc::ByName");
  leave_out(in_map);
  const auto map = event_of(in_map).argument_snapshot(0);
  const auto &pairs = map.field("by_name").elements();
  require(map.is_partial() && pairs.size() == 2 && pairs[0].field("key").as<std::string>() == "x" &&
              pairs[0].field("value").field("guarded").as<int>() == 8 &&
              pairs[1].field("key").as<std::string>() == "y" &&
              pairs[1].field("value").field("guarded").as<int>() == 9 &&
              pairs[1].field("value").unavailable().at("m") == reason,
          "map values keep their keys and the member they lack");

  // The delta of two samples reports a member neither could capture.
  const auto changes = tracer_repl::compare_snapshots(partial, partial, {});
  require(changes.size() == 1 && changes[0].gap && changes[0].path == "m" &&
              changes[0].detail == "not captured: " + reason,
          "a comparison says which member it could not compare");
}
} // namespace

// Values captured in a form of their own (issue #181): 128-bit integers as two halves, a
// long double as the bytes of its format, std::nullptr_t as a marker, a member pointer as
// the parts its ABI gives it, and a wide enumeration as an integer that names its type.
void abi_values() {
  const auto record = [](EventValue::Object fields, std::string type = {}) {
    return EventValue{std::move(fields), std::move(type)};
  };
  const auto halves = [&](std::uint64_t low, EventValue high) {
    return record({{"low", EventValue{low}}, {"high", std::move(high)}});
  };
  const __int128 big = (static_cast<__int128>(1) << 100) + 5;
  const auto signed_value = [&](__int128 value) {
    return halves(static_cast<std::uint64_t>(value),
                  EventValue{static_cast<std::int64_t>(value >> 64)});
  };
  using Unsigned = unsigned __int128;
  const Unsigned top = ~static_cast<Unsigned>(0) - 1;
  const auto unsigned_top = halves(~0ULL - 1, EventValue{~std::uint64_t(0)});
  require(signed_value(big).as<__int128>() == big && signed_value(-big).as<__int128>() == -big &&
              signed_value(5).as<__int128>() == 5 && signed_value(-1).as<__int128>() == -1,
          "a signed 128-bit integer keeps every bit");
  require(unsigned_top.as<Unsigned>() == top && signed_value(big).as<Unsigned>() == big,
          "an unsigned 128-bit integer keeps its top bit");
  rejects<std::out_of_range>([&] { (void)unsigned_top.as<__int128>(); },
                             "an unsigned value above the signed range is refused");
  rejects<std::out_of_range>([&] { (void)signed_value(-big).as<Unsigned>(); },
                             "a negative value is refused as unsigned");
  require(EventValue{std::int64_t(-3)}.as<__int128>() == -3 &&
              EventValue{std::uint64_t(7)}.as<Unsigned>() == 7,
          "a 64-bit event integer widens");
  rejects<std::out_of_range>([] { (void)EventValue{std::int64_t(-3)}.as<Unsigned>(); },
                             "a negative 64-bit value is refused as unsigned");
  rejects<std::invalid_argument>([&] { (void)record({}).as<__int128>(); },
                                 "a record without halves is not an integer");

  const auto extended = [&](const char *format, std::string bytes) {
    return record({{"format", EventValue{std::string(format)}},
                   {"bytes", EventValue{std::move(bytes)}}},
                  "long double");
  };
  const auto x87 = [&](std::string bytes) { return extended("x87-extended-80", std::move(bytes)); };
  const std::string zeros7(7, '\0');
  // 1.5, 1 + 2^-60, -0, +infinity and a quiet NaN in the x87 extended format.
  require(x87(zeros7 + std::string("\xc0\xff\x3f", 3)).as<long double>() == 1.5L &&
              x87(zeros7 + std::string("\xc0\xff\x3f", 3)).as<double>() == 1.5,
          "an x87 long double decodes");
  const auto precise = x87(std::string("\x08", 1) + std::string(6, '\0') +
                           std::string("\x80\xff\x3f", 3));
  if (std::numeric_limits<long double>::digits >= 64)
    require(precise.as<long double>() == 1.0L + 0x1p-60L && precise.as<long double>() != 1.0L,
            "an x87 long double keeps the bits a double has no room for");
  require(precise.as<double>() == 1.0, "a double is the nearest value on request");
  const auto negative_zero = x87(zeros7 + std::string("\x00\x00\x80", 3)).as<long double>();
  require(negative_zero == 0 && std::signbit(negative_zero), "a negative zero keeps its sign");
  require(std::isinf(x87(zeros7 + std::string("\x80\xff\x7f", 3)).as<long double>()) &&
              std::isnan(x87(zeros7 + std::string("\xc0\xff\x7f", 3)).as<long double>()),
          "infinity and NaN decode");
  // The same values in IEEE binary128 and binary64.
  const auto quad = [&](std::uint64_t low, std::uint64_t high) {
    std::string bytes(16, '\0');
    for (int i = 0; i < 8; ++i) {
      bytes[i] = static_cast<char>(low >> (8 * i));
      bytes[8 + i] = static_cast<char>(high >> (8 * i));
    }
    return extended("ieee-binary128", std::move(bytes));
  };
  require(quad(0, 0x3fff800000000000ULL).as<long double>() == 1.5L &&
              quad(0, 0xbfff800000000000ULL).as<long double>() == -1.5L,
          "a binary128 long double decodes");
  if (std::numeric_limits<long double>::digits >= 64)
    require(quad(1ULL << 52, 0x3fff000000000000ULL).as<long double>() == 1.0L + 0x1p-60L,
            "a binary128 long double keeps its low bits");
  require(std::isinf(quad(0, 0x7fff000000000000ULL).as<long double>()) &&
              std::isnan(quad(1, 0x7fff000000000000ULL).as<long double>()),
          "binary128 infinity and NaN decode");
  require(extended("ieee-binary64", std::string("\0\0\0\0\0\0\xf8\x3f", 8)).as<long double>() ==
              1.5L,
          "a binary64 long double decodes");
  rejects<std::invalid_argument>(
      [&] { (void)extended("ibm-double-double", std::string(16, '\0')).as<long double>(); },
      "an unknown long double format is refused");
  rejects<std::invalid_argument>([&] { (void)record({}).as<double>(); },
                                 "a record is not a floating-point value");

  const auto marker = [&](bool null) {
    return record({{"null", EventValue{null}}}, "std::nullptr_t");
  };
  require(marker(true).as<std::nullptr_t>() == nullptr, "a null marker decodes");
  rejects<std::invalid_argument>([&] { (void)marker(false).as<std::nullptr_t>(); },
                                 "a cleared null marker is refused");

  struct Pair {
    int a, b;
    int sum(int n) { return a + b + n; }
  };
  const auto data_member = [&](const char *abi, bool null, std::int64_t offset) {
    return record({{"abi", EventValue{std::string(abi)}},
                   {"null", EventValue{null}},
                   {"offset", EventValue{offset}}});
  };
  require(data_member("itanium", false, sizeof(int)).as<int Pair::*>() == &Pair::b &&
              data_member("itanium", false, 0).as<int Pair::*>() == &Pair::a &&
              data_member("itanium", true, -1).as<int Pair::*>() == nullptr,
          "a data member pointer is rebuilt from its offset");
  rejects<std::invalid_argument>(
      [&] { (void)data_member("microsoft", false, 4).as<int Pair::*>(); },
      "a data member pointer of another ABI is refused");
  const auto function_member = [&](bool null) {
    return record({{"abi", EventValue{std::string("itanium")}},
                   {"null", EventValue{null}},
                   {"is_virtual", EventValue{false}},
                   {"address", EventValue{std::uint64_t(null ? 0 : 0x401000)}},
                   {"vtable_offset", EventValue{std::uint64_t(0)}},
                   {"this_adjustment", EventValue{std::int64_t(0)}}});
  };
  require(function_member(true).as<int (Pair::*)(int)>() == nullptr,
          "a null member function pointer decodes");
  rejects<std::invalid_argument>([&] { (void)function_member(false).as<int (Pair::*)(int)>(); },
                                 "a member function pointer of the target has no local value");

  // A wide enumeration is an integer field whose options name the enumeration.
  using FD = google::protobuf::FieldDescriptorProto;
  google::protobuf::FileDescriptorSet files;
  auto *file = files.add_file();
  file->set_name("wide_enum.proto");
  file->set_package("repl.test");
  file->set_syntax("proto3");
  auto *holder = file->add_message_type();
  holder->set_name("Holder");
  const auto wide = [&](const char *name, int number, FD::Type type, const char *enum_type) {
    auto *field = holder->add_field();
    field->set_name(name);
    field->set_number(number);
    field->set_type(type);
    field->set_label(FD::LABEL_OPTIONAL);
    if (*enum_type) {
      auto *options = field->mutable_options()->mutable_unknown_fields();
      options->AddLengthDelimited(tracer::context_engine::kEnumTypeOption, enum_type);
      options->AddLengthDelimited(tracer::context_engine::kEnumeratorOption,
                                  "top=18446744073709551615");
    }
  };
  wide("big", 1, FD::TYPE_UINT64, "wide::Big");
  wide("low", 2, FD::TYPE_INT64, "wide::Low");
  wide("top", 3, FD::TYPE_UINT32, "wide::Top32");
  wide("plain", 4, FD::TYPE_UINT64, "");
  auto *root = file->add_message_type();
  root->set_name("HolderRoot");
  auto *value_field = root->add_field();
  value_field->set_name("value");
  value_field->set_number(1);
  value_field->set_type(FD::TYPE_MESSAGE);
  value_field->set_label(FD::LABEL_OPTIONAL);
  value_field->set_type_name(".repl.test.Holder");
  google::protobuf::DescriptorPool pool;
  require(pool.BuildFile(*file), "a pool keeps the options it has no definition for");
  google::protobuf::DynamicMessageFactory factory(&pool);
  std::unique_ptr<google::protobuf::Message> body(
      factory.GetPrototype(pool.FindMessageTypeByName("repl.test.HolderRoot"))->New());
  auto *held = body->GetReflection()->MutableMessage(body.get(), body->GetDescriptor()->field(0));
  const auto *r = held->GetReflection();
  const auto *d = held->GetDescriptor();
  r->SetUInt64(held, d->FindFieldByName("big"), ~0ULL);
  r->SetInt64(held, d->FindFieldByName("low"), std::numeric_limits<std::int64_t>::min());
  r->SetUInt32(held, d->FindFieldByName("top"), 0xffffffffu);
  r->SetUInt64(held, d->FindFieldByName("plain"), 9);
  api::TraceEvent message;
  auto *argument = message.add_arguments();
  argument->set_type(api::OBJECT);
  argument->set_unsigned_value(1);
  auto *captured = argument->mutable_snapshot();
  captured->set_cpp_type("wide::Holder");
  captured->set_root_type("repl.test.HolderRoot");
  captured->set_descriptor_set(files.SerializeAsString());
  captured->set_payload(body->SerializeAsString());
  captured->set_status(clangtracer::context::v1::ValueSnapshot::COMPLETE);
  captured->add_record_types("repl.test.Holder=wide::Holder");
  const auto event = snapshot(message);
  const auto decoded = event.argument_snapshot(0);
  enum class Big : unsigned long long { top = ~0ULL };
  enum class Low : long long { low = std::numeric_limits<long long>::min() };
  require(decoded.field("big").cpp_type() == "wide::Big" &&
              decoded.field("big").as<unsigned long long>() == ~0ULL &&
              decoded.field("big").as<Big>() == Big::top,
          "a wide unsigned enumeration keeps a value above INT64_MAX and names its type");
  require(decoded.field("low").cpp_type() == "wide::Low" &&
              decoded.field("low").as<Low>() == Low::low,
          "a wide signed enumeration keeps INT64_MIN");
  require(decoded.field("top").cpp_type() == "wide::Top32" &&
              decoded.field("top").as<unsigned>() == 0xffffffffu,
          "a 32-bit unsigned enumeration keeps UINT32_MAX");
  require(decoded.field("plain").cpp_type().empty() &&
              decoded.field("plain").as<unsigned long long>() == 9,
          "an integer without the options is not an enumeration");
}

// Wide strings (issue #177): a std::wstring, std::u16string, std::u32string or a view of one
// is captured as a record of its code units. The exact units come back through as<>() of the
// matching character type; text() is for display.
void wide_string_values() {
  // A captured string: `values` are code units of `width` bytes in the given byte order.
  const auto wide = [](const char *type, unsigned width, bool big_endian,
                       const std::vector<std::uint32_t> &values) {
    std::string bytes;
    for (const auto value : values)
      for (unsigned i = 0; i < width; ++i)
        bytes += static_cast<char>(
            (value >> (8 * (big_endian ? width - 1 - i : i))) & 0xff);
    const std::string encoding =
        std::string(width == 2 ? "utf-16" : "utf-32") + (big_endian ? "be" : "le");
    return EventValue{EventValue::Object{{"encoding", EventValue{encoding}},
                                         {"unit_bytes", EventValue{std::uint64_t(width)}},
                                         {"units", EventValue{std::move(bytes)}},
                                         {"size", EventValue{std::uint64_t(values.size())}}},
                      type};
  };
  const auto u16 = [&](const std::vector<std::uint32_t> &values, bool big_endian = false) {
    return wide("std::u16string", 2, big_endian, values);
  };
  const auto u32 = [&](const std::vector<std::uint32_t> &values, bool big_endian = false) {
    return wide("std::u32string", 4, big_endian, values);
  };
  const auto what = [](auto call) {
    try {
      call();
    } catch (const std::exception &error) {
      return std::string(error.what());
    }
    return std::string();
  };

  // The exact units, in either byte order, with a supplementary character, an embedded NUL,
  // an unpaired high and low surrogate and the empty string.
  const std::u16string mixed = std::u16string(u"caf\u00e9 \u4e2d ") + u"\U0001F600" +
                               std::u16string(1, u'\0') + u"z";
  const std::vector<std::uint32_t> mixed_units(mixed.begin(), mixed.end());
  for (const bool big_endian : {false, true}) {
    const auto value = u16(mixed_units, big_endian);
    require(value.as<std::u16string>() == mixed && value.field("size").as<std::uint64_t>() ==
                                                       mixed.size(),
            "a UTF-16 string keeps its units, in either byte order");
  }
  require(u16({0xD800, 'a'}).as<std::u16string>() == std::u16string({0xD800, u'a'}) &&
              u16({'a', 0xDC00}).as<std::u16string>() == std::u16string({u'a', 0xDC00}) &&
              u16({0xDC00, 0xD800}).as<std::u16string>() == std::u16string({0xDC00, 0xD800}),
          "an unpaired surrogate is kept as it is");
  require(u16({}).as<std::u16string>().empty() && u32({}).as<std::u32string>().empty(),
          "an empty string stays empty");
  const std::u32string u32_mixed = std::u32string(U"caf\u00e9 \U0001F600") +
                                   std::u32string(1, U'\0') + U"z";
  const std::vector<std::uint32_t> u32_units(u32_mixed.begin(), u32_mixed.end());
  for (const bool big_endian : {false, true})
    require(u32(u32_units, big_endian).as<std::u32string>() == u32_mixed,
            "a UTF-32 string keeps its units, in either byte order");
  require(u32({0x110000, 0xD800, 0xDFFF, 0xFFFFFFFF}).as<std::u32string>() ==
              std::u32string({0x110000, 0xD800, 0xDFFF, 0xFFFFFFFF}),
          "a UTF-32 value that is not a character is kept as it is");
  // The conversion goes by the width of the units, not by the name of the captured type.
  require(wide("std::wstring", 4, false, {'w', 0x1F600}).as<std::u32string>() ==
              std::u32string({U'w', 0x1F600}),
          "a std::wstring with 4-byte units converts to std::u32string");
  require(wide("std::u32string_view", 4, false, {'v'}).as<std::u32string>() ==
              std::u32string(U"v"),
          "a captured view converts to an owning string");
  if (sizeof(wchar_t) == 4)
    require(wide("std::wstring", 4, false, {'w', 0x1F600}).as<std::wstring>() ==
                std::wstring({L'w', static_cast<wchar_t>(0x1F600)}),
            "a std::wstring converts to std::wstring");
  else
    require(wide("std::wstring", 2, false, {'w'}).as<std::wstring>() == std::wstring(L"w"),
            "a std::wstring converts to std::wstring");
  require(u16({'a'}).cpp_type() == "std::u16string", "a captured string names its type");

  // What is refused.
  require(what([&] { (void)u16({'a'}).as<std::u32string>(); })
                  .find("event string has 2-byte code units; std::u32string needs 4") !=
              std::string::npos,
          "a width mismatch names both widths");
  require(what([&] { (void)u32({'a'}).as<std::u16string>(); })
                  .find("event string has 4-byte code units; std::u16string needs 2") !=
              std::string::npos,
          "a width mismatch names both widths, the other way");
  auto odd = u16({'a', 'b'});
  auto odd_fields = odd.fields();
  odd_fields["units"] = EventValue{std::string("a\0b", 3)};
  rejects<std::invalid_argument>(
      [&] { (void)EventValue{odd_fields, "std::u16string"}.as<std::u16string>(); },
      "units that end inside a code unit are refused");
  auto unknown_fields = u16({'a'}).fields();
  unknown_fields["encoding"] = EventValue{std::string("utf-8")};
  rejects<std::invalid_argument>(
      [&] { (void)EventValue{unknown_fields, "std::u16string"}.as<std::u16string>(); },
      "an unknown encoding is refused");
  auto contradicting_fields = u16({'a'}).fields();
  contradicting_fields["unit_bytes"] = EventValue{std::uint64_t(4)};
  rejects<std::invalid_argument>(
      [&] { (void)EventValue{contradicting_fields, "std::u16string"}.as<std::u16string>(); },
      "an encoding that disagrees with the unit width is refused");
  rejects<std::invalid_argument>([] { (void)EventValue{std::string("abc")}.as<std::u16string>(); },
                                 "a narrow string is not a wide string");
  rejects<std::invalid_argument>([] { (void)EventValue{std::int64_t(1)}.as<std::wstring>(); },
                                 "a number is not a wide string");
  rejects<std::invalid_argument>(
      [] {
        (void)EventValue{EventValue::Object{{"a", EventValue{std::int64_t(1)}}}}
            .as<std::u32string>();
      },
      "a record is not a wide string");
  rejects<std::invalid_argument>(
      [&] {
        (void)EventValue{u16({'a'}).fields(), "demo::Wrapper"}.as<std::u16string>();
      },
      "a record of another type that has the same parts is not a wide string");
  // A wide string with an allocator of its own is named in full, and reads like the plain ones.
  const auto allocated = wide("std::basic_string<char16_t, std::char_traits<char16_t>, "
                              "px::Alloc<char16_t>>",
                              2, false, {'a', 0xD83D, 0xDE00});
  require(allocated.is_string() && allocated.text() == "a\xf0\x9f\x98\x80" &&
              allocated.as<std::u16string>() == std::u16string(u"a\U0001F600") &&
              allocated.as<std::basic_string<char16_t, std::char_traits<char16_t>,
                                             std::allocator<char16_t>>>() ==
                  std::u16string(u"a\U0001F600"),
          "a wide string with a custom allocator is read like a plain one");
  require(wide("std::__cxx11::basic_string<char32_t, std::char_traits<char32_t>, px::Alloc<char32_t>>",
               4, false, {'x'}).is_string() &&
              wide("std::basic_string<wchar_t, std::char_traits<wchar_t>, px::Alloc<wchar_t>>", 4,
                   false, {'x'}).is_string(),
          "the spelled names of the other character types and of the library namespace are read");
  // Only a wide character type is a wide string: a record with the same parts is not.
  require(!wide("std::basic_string<char, std::char_traits<char>, px::Alloc<char>>", 2, false, {'a'})
               .is_string() &&
              !wide("px::basic_string<char16_t, x>", 2, false, {'a'}).is_string() &&
              !wide("std::basic_string<char16_t, x", 2, false, {'a'}).is_string() &&
              !wide("std::vector<std::basic_string<char16_t, x>>", 2, false, {'a'}).is_string(),
          "a record that is not a string of a wide character type is not a wide string");
  const auto narrowed = what([&] { (void)u16({'a'}).as<std::string>(); });
  require(narrowed.find("wide string") != std::string::npos &&
              narrowed.find("as<std::u16string>()") != std::string::npos &&
              narrowed.find("text()") != std::string::npos,
          "a wide string is not a std::string and the error says what to use");

  // is_string(): a narrow or a wide string.
  require(EventValue{std::string("x")}.is_string() && u16({'a'}).is_string() &&
              u32({}).is_string() && wide("std::wstring_view", 4, false, {'a'}).is_string() &&
              !EventValue{std::int64_t(1)}.is_string() && !EventValue{}.is_string() &&
              !EventValue{EventValue::Object{}}.is_string() &&
              !EventValue{u16({'a'}).fields(), "demo::Wrapper"}.is_string(),
          "is_string() is true for a narrow or a wide string only");

  // text(): UTF-8 for display. A narrow string is not touched.
  const std::string narrow("a\0b\xff", 4);
  require(EventValue{narrow}.text() == narrow, "a narrow string is returned as it is");
  require(u16({'h', 'i'}).text() == "hi", "ASCII");
  require(u16(mixed_units).text() ==
              std::string("caf\xc3\xa9 \xe4\xb8\xad \xf0\x9f\x98\x80", 14) + std::string(1, '\0') +
                  "z",
          "UTF-16 with a supplementary character and an embedded NUL");
  require(u16(mixed_units, true).text() == u16(mixed_units).text(), "UTF-16 in either byte order");
  require(u32(u32_units).text() ==
              std::string("caf\xc3\xa9 \xf0\x9f\x98\x80", 10) + std::string(1, '\0') + "z",
          "UTF-32 with a supplementary character and an embedded NUL");
  const std::string replacement = "\xef\xbf\xbd";
  require(u16({0xD800}).text() == replacement && u16({0xDC00}).text() == replacement,
          "an unpaired surrogate becomes U+FFFD");
  require(u16({0xD800, 'a'}).text() == replacement + "a" &&
              u16({'a', 0xDC00}).text() == "a" + replacement &&
              u16({0xDC00, 0xD800}).text() == replacement + replacement &&
              u16({0xD800, 0xD800, 0xDC00}).text() == replacement + "\xf0\x90\x80\x80",
          "only the units that are not part of a valid pair are replaced");
  require(u32({0x110000}).text() == replacement && u32({0xD800}).text() == replacement &&
              u32({0xDFFF}).text() == replacement && u32({0xFFFFFFFF}).text() == replacement &&
              u32({0x10FFFF}).text() == "\xf4\x8f\xbf\xbf" && u32({0xFFFD}).text() == replacement,
          "a UTF-32 value that is not a character becomes U+FFFD");
  require(u32({0x7f, 0x80, 0x7ff, 0x800, 0xffff, 0x10000}).text() ==
              "\x7f\xc2\x80\xdf\xbf\xe0\xa0\x80\xef\xbf\xbf\xf0\x90\x80\x80",
          "the edges of each UTF-8 length");
  require(u16({}).text().empty(), "an empty wide string has no text");
  rejects<std::invalid_argument>([] { (void)EventValue{std::int64_t(1)}.text(); },
                                 "a number has no text");
  rejects<std::invalid_argument>([] { (void)EventValue{EventValue::Object{}}.text(); },
                                 "a record has no text");
  rejects<std::invalid_argument>(
      [&] { (void)EventValue{odd_fields, "std::u16string"}.text(); },
      "text() of units that end inside a code unit is refused");

  // Through the snapshot decoder: a record of the four parts whose type is named by the
  // record types of the event reads as a wide string.
  using FD = google::protobuf::FieldDescriptorProto;
  google::protobuf::FileDescriptorSet files;
  auto *file = files.add_file();
  file->set_name("wide_string.proto");
  file->set_package("repl.test");
  file->set_syntax("proto3");
  const auto field = [](google::protobuf::DescriptorProto *message, const char *name, int number,
                        FD::Type type, const char *type_name = "") {
    auto *item = message->add_field();
    item->set_name(name);
    item->set_number(number);
    item->set_type(type);
    item->set_label(FD::LABEL_OPTIONAL);
    if (*type_name)
      item->set_type_name(type_name);
  };
  auto *text_message = file->add_message_type();
  text_message->set_name("Text");
  field(text_message, "encoding", 1, FD::TYPE_STRING);
  field(text_message, "unit_bytes", 2, FD::TYPE_UINT64);
  field(text_message, "units", 3, FD::TYPE_BYTES);
  field(text_message, "size", 4, FD::TYPE_UINT64);
  auto *holder = file->add_message_type();
  holder->set_name("Holder");
  field(holder, "label", 1, FD::TYPE_MESSAGE, ".repl.test.Text");
  auto *root = file->add_message_type();
  root->set_name("Root");
  field(root, "value", 1, FD::TYPE_MESSAGE, ".repl.test.Holder");
  google::protobuf::DescriptorPool pool;
  require(pool.BuildFile(*file), "the wide string descriptor builds");
  google::protobuf::DynamicMessageFactory factory(&pool);
  std::unique_ptr<google::protobuf::Message> body(
      factory.GetPrototype(pool.FindMessageTypeByName("repl.test.Root"))->New());
  auto *held = body->GetReflection()->MutableMessage(body.get(), body->GetDescriptor()->field(0));
  auto *text = held->GetReflection()->MutableMessage(held, held->GetDescriptor()->field(0));
  const std::u16string wire_text = u"z\U0001F600\u00e9";
  std::string wire_bytes;
  for (const auto unit : wire_text) {
    wire_bytes += static_cast<char>(unit & 0xff);
    wire_bytes += static_cast<char>(unit >> 8);
  }
  const auto *tr = text->GetReflection();
  const auto *td = text->GetDescriptor();
  tr->SetString(text, td->FindFieldByName("encoding"), "utf-16le");
  tr->SetUInt64(text, td->FindFieldByName("unit_bytes"), 2);
  tr->SetString(text, td->FindFieldByName("units"), wire_bytes);
  tr->SetUInt64(text, td->FindFieldByName("size"), wire_text.size());
  api::TraceEvent message;
  auto *argument = message.add_arguments();
  argument->set_type(api::OBJECT);
  argument->set_unsigned_value(1);
  auto *captured = argument->mutable_snapshot();
  captured->set_cpp_type("wide::Holder");
  captured->set_root_type("repl.test.Root");
  captured->set_descriptor_set(files.SerializeAsString());
  captured->set_payload(body->SerializeAsString());
  captured->set_status(clangtracer::context::v1::ValueSnapshot::COMPLETE);
  captured->add_record_types("repl.test.Holder=wide::Holder");
  captured->add_record_types("repl.test.Text=std::u16string");
  const auto event = snapshot(message);
  const auto decoded = event.argument_snapshot(0);
  const auto &label = decoded.field("label");
  require(label.cpp_type() == "std::u16string" && label.is_string() &&
              label.as<std::u16string>() == wire_text &&
              label.field("size").as<std::uint64_t>() == wire_text.size() &&
              label.field("unit_bytes").as<std::uint64_t>() == 2 &&
              label.field("encoding").as<std::string>() == "utf-16le" &&
              label.text() == "z\xf0\x9f\x98\x80\xc3\xa9",
          "a wide string survives the snapshot decoder");
}

// Value types of the standard library captured as a few named parts (issue #176): a typed
// read rebuilds a duration, a time point, a complex number and a bitset from them.
void standard_values() {
  const auto record = [](EventValue::Object fields, std::string type = {}) {
    return EventValue{std::move(fields), std::move(type)};
  };
  const auto duration = [&](EventValue count, std::int64_t num, std::int64_t den) {
    return record({{"count", std::move(count)},
                   {"period_num", EventValue{num}},
                   {"period_den", EventValue{den}}});
  };
  using namespace std::chrono;
  const auto elapsed = duration(EventValue{std::int64_t(-1500)}, 1, 1000);
  require(elapsed.as<milliseconds>() == milliseconds(-1500),
          "a duration keeps its count and its sign");
  rejects<std::invalid_argument>([&] { (void)elapsed.as<seconds>(); },
                                 "a duration of another period is refused");
  rejects<std::invalid_argument>([&] { (void)elapsed.as<microseconds>(); },
                                 "a duration is not converted to a finer period");
  using Minutes = std::chrono::duration<double, std::ratio<60>>;
  require(duration(EventValue{2.5}, 60, 1).as<Minutes>() == Minutes(2.5),
          "a duration keeps a floating-point count and its period");
  rejects<std::out_of_range>(
      [&] {
        (void)duration(EventValue{std::int64_t(1) << 40}, 1, 1)
            .as<std::chrono::duration<int>>();
      },
      "a count outside the representation is refused");
  rejects<std::out_of_range>([&] { (void)record({}).as<milliseconds>(); },
                             "a record without a period is not a duration");

  const auto wall = record({{"clock", EventValue{std::string("std::chrono::system_clock")}},
                            {"time_since_epoch",
                             duration(EventValue{std::int64_t(100)},
                                      system_clock::duration::period::num,
                                      system_clock::duration::period::den)}});
  require(wall.as<system_clock::time_point>() ==
              system_clock::time_point(system_clock::duration(100)) &&
              wall.field("clock").as<std::string>() == "std::chrono::system_clock",
          "a time point keeps its clock and the time since its epoch");
  rejects<std::invalid_argument>(
      [&] { (void)wall.as<time_point<system_clock, seconds>>(); },
      "a time point of another period is refused");

  const auto z = record({{"real", EventValue{1.0}}, {"imag", EventValue{-2.0}}});
  require(z.as<std::complex<double>>() == std::complex<double>(1.0, -2.0) &&
              z.as<std::complex<float>>() == std::complex<float>(1.0f, -2.0f),
          "a complex number keeps both parts");

  const auto bits = [&](std::uint64_t size, std::string bytes) {
    return record({{"size", EventValue{size}}, {"bytes", EventValue{std::move(bytes)}}});
  };
  require(bits(16, std::string("\x05\x00", 2)).as<std::bitset<16>>() == std::bitset<16>(5),
          "a bitset keeps its leading zeroes");
  std::bitset<130> many;
  many.set(0);
  many.set(64);
  many.set(129);
  std::string many_bytes(17, '\0');
  many_bytes[0] = 1;
  many_bytes[8] = 1;
  many_bytes[16] = 2;
  require(bits(130, many_bytes).as<std::bitset<130>>() == many,
          "a bitset wider than 64 bits keeps every bit");
  rejects<std::invalid_argument>(
      [&] { (void)bits(16, std::string("\x05\x00", 2)).as<std::bitset<8>>(); },
      "a bitset of another size is refused");
  rejects<std::invalid_argument>([&] { (void)bits(16, "\x05").as<std::bitset<16>>(); },
                                 "a bitset with missing bytes is refused");
  // A record with a mapping of its own is never taken for one of these types.
  static_assert(!detail::is_duration<PartialGuarded>::value &&
                    !detail::is_complex<std::vector<double>>::value &&
                    !detail::is_bitset<std::vector<bool>>::value &&
                    !detail::is_time_point<milliseconds>::value,
                "structural codecs are too eager");
}

// A container policy that has no state is made from nothing, as before. One that holds state
// (a function pointer, a seed, a bias), or has no default constructor, is not in the capture,
// so the elements are read without it and added to a container the caller built (issue #174).
bool descending(int a, int b) { return a > b; }
struct BiasedLess {
  int bias;
  bool operator()(int a, int b) const { return a + bias < b + bias * 2; }
};
struct SeededHash {
  std::size_t seed;
  std::size_t operator()(int value) const { return static_cast<std::size_t>(value) ^ seed; }
};
template <class T> struct ArenaAllocator {
  using value_type = T;
  ArenaAllocator() = default;
  template <class U> ArenaAllocator(const ArenaAllocator<U> &) {}
  T *allocate(std::size_t count) { return std::allocator<T>().allocate(count); }
  void deallocate(T *pointer, std::size_t count) { std::allocator<T>().deallocate(pointer, count); }
  template <class U> bool operator==(const ArenaAllocator<U> &) const { return true; }
  template <class U> bool operator!=(const ArenaAllocator<U> &) const { return false; }
};
static_assert(detail::stateless_policy<std::less<int>> && detail::stateless_policy<std::hash<int>> &&
                  detail::stateless_policy<std::allocator<int>> &&
                  detail::stateless_policy<ArenaAllocator<int>>,
              "a policy with no state is made from nothing");
static_assert(!detail::stateless_policy<bool (*)(int, int)> && !detail::stateless_policy<BiasedLess> &&
                  !detail::stateless_policy<SeededHash> &&
                  !detail::stateless_policy<const std::less<int> &>,
              "a policy that holds state, or is not a class, is not");

void container_policy_values() {
  const auto ints = [](std::initializer_list<int> values) {
    EventValue::Array items;
    for (const auto value : values)
      items.push_back(EventValue{std::int64_t(value)});
    return EventValue{std::move(items)};
  };
  const auto entries = [](std::initializer_list<std::pair<int, int>> values) {
    EventValue::Array items;
    for (const auto &[key, value] : values)
      items.push_back(EventValue{EventValue::Object{{"key", EventValue{std::int64_t(key)}},
                                                    {"value", EventValue{std::int64_t(value)}}}});
    return EventValue{std::move(items)};
  };
  const auto listed = [](const auto &container) {
    return std::vector<int>(container.begin(), container.end());
  };
  // A policy with no state converts as it always did.
  require(listed(ints({1, 3, 2}).as<std::set<int, std::greater<int>>>()) == std::vector<int>({3, 2, 1}),
          "a set with a stateless comparator converts");
  require(entries({{1, 10}, {2, 20}}).as<std::map<int, int, std::greater<int>>>().begin()->first == 2,
          "a map with a stateless comparator converts");
  require(listed(ints({4, 5}).as<std::vector<int, ArenaAllocator<int>>>()) == std::vector<int>({4, 5}),
          "a vector with a stateless allocator converts");
  require(ints({7}).as<std::unordered_set<int, std::hash<int>, std::equal_to<int>,
                                          ArenaAllocator<int>>>().count(7) == 1,
          "an unordered_set with a stateless allocator converts");
  using ArenaString = std::basic_string<char, std::char_traits<char>, ArenaAllocator<char>>;
  require(EventValue{std::string("arena")}.as<ArenaString>() == ArenaString("arena"),
          "a string with a stateless allocator converts");
#ifdef REPL_VALUES_HAS_PMR
  // A polymorphic allocator is not empty, but its default is the one a program's own container
  // gets, so the typed conversion keeps working for the pmr containers.
  static_assert(detail::stateless_policy<std::pmr::polymorphic_allocator<int>>,
                "a polymorphic allocator is made from nothing");
  require(listed(ints({4, 5}).as<std::pmr::vector<int>>()) == std::vector<int>({4, 5}),
          "a pmr vector converts");
#endif
  // The generic reads need no policy at all.
  const auto held = entries({{1, 10}, {2, 20}});
  require(held.elements().size() == 2 && held.at(1).field("key").as<int>() == 2 &&
              held.at(1).field("value").as<int>() == 20,
          "the entries of a map are read without its policies");

  // into() fills a container built with its own policy objects.
  std::set<int, bool (*)(int, int)> ordered(descending);
  require(&ints({1, 3, 2}).into(ordered) == &ordered &&
              listed(ordered) == std::vector<int>({3, 2, 1}),
          "a set with a function-pointer comparator is filled in its own order");
  std::set<int, BiasedLess> biased(BiasedLess{3});
  ints({5, 1}).into(biased);
  require(biased.size() == 2 && biased.key_comp().bias == 3,
          "a set keeps the stateful comparator it was built with");
  std::map<int, int, bool (*)(int, int)> by_key(descending);
  entries({{1, 10}, {2, 20}}).into(by_key);
  require(by_key.begin()->first == 2 && by_key.at(1) == 10, "a map is filled in its own order");
  std::unordered_set<int, SeededHash> hashed(8, SeededHash{9});
  ints({1, 2, 3}).into(hashed);
  require(hashed.size() == 3 && hashed.hash_function().seed == 9 && hashed.count(2) == 1,
          "an unordered_set keeps the stateful hash it was built with");
  std::unordered_map<int, int, SeededHash> hashed_map(8, SeededHash{4});
  entries({{1, 10}}).into(hashed_map);
  require(hashed_map.at(1) == 10 && hashed_map.hash_function().seed == 4,
          "an unordered_map keeps the stateful hash it was built with");
  std::vector<int, ArenaAllocator<int>> sequence;
  require(listed(ints({8, 9}).into(sequence)) == std::vector<int>({8, 9}), "a vector is filled");
  std::list<int> chain;
  require(listed(ints({6, 7}).into(chain)) == std::vector<int>({6, 7}), "a list is filled");
  ArenaString text;
  require(EventValue{std::string("filled")}.into(text) == "filled", "a string is filled");
  // The containers that keep equal keys follow the same rule (issue #175).
  require(listed(ints({1, 3, 3}).as<std::multiset<int, std::greater<int>>>()) ==
              std::vector<int>({3, 3, 1}),
          "a multiset with a stateless comparator converts");
  std::multiset<int, bool (*)(int, int)> repeated(descending);
  require(listed(ints({3, 3, 1}).into(repeated)) == std::vector<int>({3, 3, 1}),
          "a multiset with a function-pointer comparator is filled in its own order");
  std::multimap<int, int, bool (*)(int, int)> repeated_keys(descending);
  entries({{2, 20}, {2, 21}, {1, 10}}).into(repeated_keys);
  require(repeated_keys.size() == 3 && repeated_keys.begin()->second == 20 &&
              std::next(repeated_keys.begin())->second == 21,
          "a multimap keeps equal keys in the captured order");
  std::unordered_multiset<int, SeededHash> hashed_repeats(8, SeededHash{5});
  ints({4, 4, 5}).into(hashed_repeats);
  require(hashed_repeats.count(4) == 2 && hashed_repeats.hash_function().seed == 5,
          "an unordered_multiset keeps the stateful hash it was built with");
  std::unordered_multimap<int, int, SeededHash> hashed_pairs(8, SeededHash{6});
  entries({{1, 10}, {1, 11}}).into(hashed_pairs);
  require(hashed_pairs.count(1) == 2 && hashed_pairs.hash_function().seed == 6,
          "an unordered_multimap keeps the stateful hash it was built with");
  std::forward_list<int, ArenaAllocator<int>> forward;
  require(listed(ints({6, 7, 8}).into(forward)) == std::vector<int>({6, 7, 8}),
          "a forward_list is filled in the captured order");
  rejects<std::invalid_argument>([&] { ints({1, 1}).into(ordered); },
                                 "a repeated set member is refused in a container you built");
  rejects<std::invalid_argument>([&] { entries({{3, 1}, {3, 2}}).into(by_key); },
                                 "a repeated map key is refused in a container you built");
}

// Maps whose key is not a scalar (issue #173): the entry reads as `key` and `value` whatever the
// key is, a container key is a sequence, a disengaged optional key is null, and a malformed
// entry is refused.
void map_key_values() {
  using FD = google::protobuf::FieldDescriptorProto;
  google::protobuf::FileDescriptorSet files;
  auto *file = files.add_file();
  file->set_name("map_key_snapshot.proto");
  file->set_package("repl.mapkey");
  file->set_syntax("proto3");
  const auto field = [](auto *message, const char *name, int number, FD::Type type,
                        bool repeated = false, const char *target = "") {
    auto *f = message->add_field();
    f->set_name(name);
    f->set_number(number);
    f->set_type(type);
    f->set_label(repeated ? FD::LABEL_REPEATED : FD::LABEL_OPTIONAL);
    if (*target)
      f->set_type_name(target);
  };
  const auto message = [&](const char *name) {
    auto *m = file->add_message_type();
    m->set_name(name);
    return m;
  };
  const auto entry = [&](const char *name, FD::Type key, const char *key_type, FD::Type value,
                         const char *value_type = "") {
    auto *m = message(name);
    field(m, "key", 1, key, false, key_type);
    field(m, "value", 2, value, false, value_type);
  };
  {
    auto *key = message("Key");
    field(key, "a", 1, FD::TYPE_SINT32);
    field(key, "b", 2, FD::TYPE_SINT32);
  }
  field(message("Ints"), "items", 1, FD::TYPE_SINT32, true);
  field(message("Rows"), "items", 1, FD::TYPE_MESSAGE, true, ".repl.mapkey.Ints");
  field(message("Maybe"), "value", 1, FD::TYPE_SINT32);
  {
    auto *pair = message("Pair");
    field(pair, "first", 1, FD::TYPE_SINT32);
    field(pair, "second", 2, FD::TYPE_SINT32);
    auto *tuple = message("Tuple");
    field(tuple, "item_0", 1, FD::TYPE_SINT32);
    field(tuple, "item_1", 2, FD::TYPE_STRING);
  }
  entry("RecordEntry", FD::TYPE_MESSAGE, ".repl.mapkey.Key", FD::TYPE_SINT32);
  entry("DoubleEntry", FD::TYPE_DOUBLE, "", FD::TYPE_SINT32);
  entry("VectorEntry", FD::TYPE_MESSAGE, ".repl.mapkey.Ints", FD::TYPE_SINT32);
  entry("NestedEntry", FD::TYPE_MESSAGE, ".repl.mapkey.Rows", FD::TYPE_SINT32);
  entry("OptionalEntry", FD::TYPE_MESSAGE, ".repl.mapkey.Maybe", FD::TYPE_SINT32);
  entry("PairEntry", FD::TYPE_MESSAGE, ".repl.mapkey.Pair", FD::TYPE_SINT32);
  entry("TupleEntry", FD::TYPE_MESSAGE, ".repl.mapkey.Tuple", FD::TYPE_SINT32);
  entry("HashedEntry", FD::TYPE_MESSAGE, ".repl.mapkey.Maybe", FD::TYPE_STRING);
  auto *holder = message("Holder");
  const std::pair<const char *, const char *> maps[] = {
      {"rec", "RecordEntry"},     {"dbl", "DoubleEntry"},   {"vec", "VectorEntry"},
      {"nested", "NestedEntry"},  {"opt", "OptionalEntry"}, {"pair", "PairEntry"},
      {"tuple", "TupleEntry"},    {"hashed", "HashedEntry"}};
  for (std::size_t i = 0; i < std::size(maps); ++i)
    field(holder, maps[i].first, static_cast<int>(i + 1), FD::TYPE_MESSAGE, true,
          (std::string(".repl.mapkey.") + maps[i].second).c_str());
  field(message("Root"), "value", 1, FD::TYPE_MESSAGE, false, ".repl.mapkey.Holder");

  const auto varint = [](std::uint64_t v) {
    std::string out;
    for (; v >= 0x80; v >>= 7)
      out.push_back(static_cast<char>(v | 0x80));
    out.push_back(static_cast<char>(v));
    return out;
  };
  const auto zigzag = [](std::int64_t v) {
    return (static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63);
  };
  const auto tag = [&](unsigned number, unsigned wire) { return varint(number << 3 | wire); };
  const auto number = [&](unsigned field_number, std::int64_t v) {
    return tag(field_number, 0) + varint(zigzag(v));
  };
  const auto body = [&](unsigned field_number, const std::string &bytes) {
    return tag(field_number, 2) + varint(bytes.size()) + bytes;
  };
  const auto real = [&](unsigned field_number, double v) {
    std::string out = tag(field_number, 1);
    out.append(reinterpret_cast<const char *>(&v), sizeof(v));
    return out;
  };
  const auto ints = [&](std::initializer_list<int> values) {
    std::string out;
    for (const int v : values)
      out += number(1, v);
    return out;
  };
  const auto value_of = [&](int v) { return number(2, v); };
  const auto text_of = [&](const char *v) { return body(2, v); };

  const auto make = [&](const std::string &payload) {
    clangtracer::context::v1::ValueSnapshot captured;
    captured.set_cpp_type("mk::Holder");
    captured.set_root_type("repl.mapkey.Root");
    captured.set_descriptor_set(files.SerializeAsString());
    captured.set_payload(payload);
    captured.set_status(clangtracer::context::v1::ValueSnapshot::COMPLETE);
    for (const char *role :
         {"1.1=map", "1.2=map", "1.3=map", "1.3/key=vector", "1.4=map", "1.4/key=vector",
          "1.4/key/value=vector", "1.5=map", "1.5/key=optional", "1.6=map", "1.7=map",
          "1.8=unordered_map", "1.8/key=optional"})
      captured.add_container_roles(role);
    captured.add_record_types("repl.mapkey.Key=mk::Key");
    return captured;
  };
  const auto read = [&](const std::string &payload) {
    api::TraceEvent event;
    auto *argument = event.add_arguments();
    argument->set_type(api::OBJECT);
    argument->set_unsigned_value(1);
    *argument->mutable_snapshot() = make(payload);
    return snapshot(event).argument_snapshot(0);
  };
  // The text of the error a call throws, or empty.
  const auto thrown = [](auto call) -> std::string {
    try {
      call();
    } catch (const std::exception &error) {
      return error.what();
    }
    return {};
  };
  // The maps of the holder, as field 1 of the record (field `index` of the holder).
  const auto holder_of = [&](const std::string &maps_bytes) { return body(1, maps_bytes); };
  const auto entry_of = [&](unsigned index, const std::string &key, const std::string &value) {
    return body(index, key + value);
  };

  const std::string payload = holder_of(
      // rec: two record keys
      entry_of(1, body(1, number(1, 1) + number(2, 2)), value_of(10)) +
      entry_of(1, body(1, number(1, 3) + number(2, 4)), value_of(20)) +
      // dbl
      entry_of(2, real(1, 1.5), value_of(30)) + entry_of(2, real(1, -2.25), value_of(40)) +
      // vec: an empty key, then two elements
      entry_of(3, body(1, ""), value_of(50)) + entry_of(3, body(1, ints({7, 8})), value_of(60)) +
      // nested: {{1}, {2, 3}}
      entry_of(4, body(1, body(1, ints({1})) + body(1, ints({2, 3}))), value_of(70)) +
      // opt: disengaged, then engaged
      entry_of(5, "", value_of(80)) + entry_of(5, body(1, number(1, 9)), value_of(90)) +
      // pair and tuple
      entry_of(6, body(1, number(1, 5) + number(2, 6)), value_of(100)) +
      entry_of(7, body(1, number(1, 7) + body(2, "seven")), value_of(110)) +
      // hashed: disengaged and engaged keys with text values
      entry_of(8, "", text_of("none")) + entry_of(8, body(1, number(1, 4)), text_of("four")));
  const auto root = read(payload);
  require(!root.is_partial(), "a snapshot with non-scalar map keys is complete");

  const auto &records = root.field("rec").elements();
  require(records.size() == 2 && records[0].field("key").field("a").as<int>() == 1 &&
              records[0].field("key").field("b").as<int>() == 2 &&
              records[0].field("value").as<int>() == 10 &&
              records[1].field("key").field("a").as<int>() == 3 &&
              records[1].field("value").as<int>() == 20,
          "a record key reads as the record");
  const auto by_record = root.field("rec").as<std::map<MapKeyRecord, int>>();
  require(by_record.size() == 2 && by_record.at({1, 2}) == 10 && by_record.at({3, 4}) == 20,
          "a record key converts to its type");

  const auto &doubles = root.field("dbl").elements();
  require(doubles.size() == 2 && doubles[0].field("key").as<double>() == 1.5 &&
              doubles[1].field("key").as<double>() == -2.25 &&
              doubles[1].field("value").as<int>() == 40,
          "a floating-point key reads as a number");
  const auto by_double = root.field("dbl").as<std::map<double, int>>();
  require(by_double.size() == 2 && by_double.at(1.5) == 30 && by_double.at(-2.25) == 40,
          "a double key converts");
  require((root.field("dbl").as<std::map<float, int>>().at(1.5F) == 30),
          "a double key converts to a float key");

  const auto &vectors = root.field("vec").elements();
  require(vectors.size() == 2 && vectors[0].field("key").elements().empty() &&
              vectors[1].field("key").elements().size() == 2 &&
              vectors[1].field("key").at(1).as<int>() == 8 &&
              vectors[1].field("value").as<int>() == 60,
          "a container key reads as a sequence, an empty one as an empty sequence");
  require(!vectors[0].field("key").is_null(), "an empty container key is not null");
  const auto by_vector = root.field("vec").as<std::map<std::vector<int>, int>>();
  require(by_vector.size() == 2 && by_vector.at({}) == 50 && by_vector.at({7, 8}) == 60,
          "a container key converts, the empty one too");

  const auto by_nested = root.field("nested").as<std::map<std::vector<std::vector<int>>, int>>();
  require(by_nested.size() == 1 &&
              by_nested.at(std::vector<std::vector<int>>{{1}, {2, 3}}) == 70,
          "a container key of containers converts");
  require(root.field("nested").at(0).field("key").at(1).at(0).as<int>() == 2,
          "a container key of containers reads as nested sequences");

  const auto &optionals = root.field("opt").elements();
  require(optionals.size() == 2 && optionals[0].field("key").is_null() &&
              optionals[0].field("value").as<int>() == 80 &&
              optionals[1].field("key").as<int>() == 9 &&
              optionals[1].field("value").as<int>() == 90,
          "a disengaged optional key reads as null and an engaged one as its value");
  const auto by_optional = root.field("opt").as<std::map<std::optional<int>, int>>();
  require(by_optional.size() == 2 && by_optional.at(std::nullopt) == 80 &&
              by_optional.at(9) == 90,
          "an optional key converts, the disengaged one too");
  const auto hashed =
      root.field("hashed").as<std::unordered_map<std::optional<int>, std::string>>();
  require(hashed.size() == 2 && hashed.at(std::nullopt) == "none" && hashed.at(4) == "four",
          "an unordered map with optional keys converts");

  require(root.field("pair").at(0).field("key").field("second").as<int>() == 6,
          "a pair key reads as first and second");
  const auto by_pair = root.field("pair").as<std::map<std::pair<int, int>, int>>();
  require(by_pair.size() == 1 && by_pair.at({5, 6}) == 100, "a pair key converts");
  const auto by_tuple = root.field("tuple").as<std::map<std::tuple<int, std::string>, int>>();
  require(by_tuple.size() == 1 && by_tuple.at(std::make_tuple(7, std::string("seven"))) == 110,
          "a tuple key converts");
  require(root.field("pair").at(0).field("key").as<std::pair<int, int>>() ==
              std::make_pair(5, 6) &&
              root.field("tuple").at(0).field("key").as<std::tuple<int, std::string>>() ==
                  std::make_tuple(7, std::string("seven")),
          "a pair and a tuple convert by themselves");
  require(thrown([&] { (void)root.field("pair").at(0).field("key").as<std::tuple<int, int>>(); })
              .find("item_0") != std::string::npos,
          "a tuple is not read from the members of a pair");

  // The same key twice is refused, whatever the key is.
  const auto twice = read(holder_of(entry_of(2, real(1, 1.5), value_of(1)) +
                                    entry_of(2, real(1, 1.5), value_of(2)) +
                                    entry_of(3, body(1, ints({1})), value_of(1)) +
                                    entry_of(3, body(1, ints({1})), value_of(2))));
  require(thrown([&] { (void)twice.field("dbl").as<std::map<double, int>>(); })
                  .find("duplicate event map key") != std::string::npos &&
              thrown([&] { (void)twice.field("vec").as<std::map<std::vector<int>, int>>(); })
                  .find("duplicate event map key") != std::string::npos,
          "duplicate keys are refused");

  // Malformed entries are refused when the snapshot is read.
  const auto refused = [&](const std::string &maps_bytes, const char *reason, const char *what) {
    const auto text = thrown([&] { (void)read(holder_of(maps_bytes)); });
    require(text.find(reason) != std::string::npos, what);
  };
  refused(entry_of(3, body(1, ints({1})) + body(1, ints({2})), value_of(1)),
          "duplicate singular snapshot field", "a container key written as two fields");
  refused(entry_of(1, "", value_of(1)), "event snapshot is missing field: key",
          "an entry without its key");
  refused(entry_of(3, "", value_of(1)), "event snapshot is missing field: key",
          "an entry without a container key");
  refused(entry_of(3, body(1, tag(1, 5) + std::string(4, '\0')), value_of(1)),
          "snapshot field has the wrong wire type", "a wrapper with elements of the wrong type");
  refused(entry_of(2, body(1, "x"), value_of(1)), "snapshot field has the wrong wire type",
          "a floating-point key written as a message");
  refused(entry_of(5, body(1, number(1, 1)) + body(1, number(1, 2)), value_of(1)),
          "duplicate singular snapshot field", "an optional key written twice");
}


// A record of any number of fields reads back whole (issue #172): the descriptor of a value
// snapshot has no size limit of its own, the payload is bounded by the largest snapshot slice, and a
// snapshot whose schema is missing or damaged is refused, never read as an empty value.
void wide_record_values() {
  using FD = google::protobuf::FieldDescriptorProto;
  const auto varint = [](std::uint64_t v) {
    std::string out;
    for (; v >= 0x80; v >>= 7)
      out.push_back(static_cast<char>(v | 0x80));
    out.push_back(static_cast<char>(v));
    return out;
  };
  const auto zigzag = [](std::int64_t v) {
    return (static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63);
  };
  const auto body = [&](unsigned field_number, const std::string &bytes) {
    return varint(field_number << 3 | 2) + varint(bytes.size()) + bytes;
  };
  const auto number = [&](unsigned field_number, std::int64_t v) {
    return varint(field_number << 3) + varint(zigzag(v));
  };
  const auto value_at = [](std::size_t i) { return std::int64_t(i * 7) - 1000; };
  // `count` sint32 fields named by `name`, wrapped in a root record whose field 1 is the value.
  const auto schema = [&](std::size_t count, const std::function<std::string(std::size_t)> &name) {
    google::protobuf::FileDescriptorSet files;
    auto *file = files.add_file();
    file->set_name("wide_snapshot.proto");
    file->set_package("repl.wide");
    file->set_syntax("proto3");
    auto *wide = file->add_message_type();
    wide->set_name("Wide");
    for (std::size_t i = 1; i <= count; ++i) {
      auto *f = wide->add_field();
      f->set_name(name(i));
      f->set_number(static_cast<int>(i));
      f->set_type(FD::TYPE_SINT32);
      f->set_label(FD::LABEL_OPTIONAL);
    }
    auto *root = file->add_message_type();
    root->set_name("Root");
    auto *f = root->add_field();
    f->set_name("value");
    f->set_number(1);
    f->set_type(FD::TYPE_MESSAGE);
    f->set_label(FD::LABEL_OPTIONAL);
    f->set_type_name(".repl.wide.Wide");
    return files.SerializeAsString();
  };
  const auto payload_of = [&](std::size_t count) {
    std::string fields;
    for (std::size_t i = 1; i <= count; ++i)
      fields += number(static_cast<unsigned>(i), value_at(i));
    return body(1, fields);
  };
  const google::protobuf::RepeatedPtrField<std::string> none;
  const auto decode = [&](const std::string &type, const std::string &root,
                          const std::string &descriptors, const std::string &payload) {
    return decode_owned_value(type, root, descriptors, payload, none, none, false, true);
  };
  // The text of the error a call throws, or empty.
  const auto thrown = [](auto call) -> std::string {
    try {
      call();
    } catch (const std::exception &error) {
      return error.what();
    }
    return {};
  };
  const auto field_name = [](std::size_t i) { return "f" + std::to_string(i); };

  // Descriptors from 4 KiB to far above 64 KiB, every field read back.
  for (const std::size_t count : {127u, 129u, 300u, 5000u}) {
    const auto descriptors = schema(count, field_name);
    const auto value = decode("wide::Wide", "repl.wide.Root", descriptors, payload_of(count));
    require(value.cpp_type() == "wide::Wide", "the type of a wide record");
    require(value.fields().size() == count, "a wide record lost fields");
    for (std::size_t i = 1; i <= count; ++i)
      require(value.field(field_name(i)).as<std::int64_t>() == value_at(i),
              "a field of a wide record has the wrong value");
    if (count == 5000)
      require(descriptors.size() > 64 * 1024, "the 5000 field descriptor is not above 64 KiB");
  }
  // Long names alone take a descriptor past the old 16 KiB.
  const auto long_name = [](std::size_t i) {
    return "settlement_instruction_reference_number_with_a_long_tail_" + std::to_string(i);
  };
  const auto long_descriptors = schema(400, long_name);
  require(long_descriptors.size() > 16384, "the long names descriptor is not above 16 KiB");
  const auto long_value = decode("wide::Wide", "repl.wide.Root", long_descriptors, payload_of(400));
  require(long_value.field(long_name(1)).as<std::int64_t>() == value_at(1) &&
              long_value.field(long_name(400)).as<std::int64_t>() == value_at(400),
          "a record with long names lost a value");

  // The same through an event, as the REPL reads it.
  {
    api::TraceEvent event;
    auto *argument = event.add_arguments();
    argument->set_type(api::OBJECT);
    argument->set_unsigned_value(1);
    auto *captured = argument->mutable_snapshot();
    captured->set_cpp_type("wide::Wide");
    captured->set_root_type("repl.wide.Root");
    captured->set_descriptor_set(schema(5000, field_name));
    captured->set_payload(payload_of(5000));
    captured->set_status(clangtracer::context::v1::ValueSnapshot::COMPLETE);
    EventBuffer buffer(1, 4 * 1024 * 1024);
    buffer.push(event);
    const auto value = buffer.snapshot().at(0).argument_snapshot(0);
    require(value.field("f1").as<std::int64_t>() == value_at(1) &&
                value.field("f2500").as<std::int64_t>() == value_at(2500) &&
                value.field("f5000").as<std::int64_t>() == value_at(5000),
            "a wide record read from an event");
  }

  // The payload is bounded by the largest slice, and the note names the option.
  const auto blob_descriptors = [&] {
    google::protobuf::FileDescriptorSet files;
    auto *file = files.add_file();
    file->set_name("blob_snapshot.proto");
    file->set_package("repl.blob");
    file->set_syntax("proto3");
    auto *blob = file->add_message_type();
    blob->set_name("Blob");
    auto *text = blob->add_field();
    text->set_name("text");
    text->set_number(1);
    text->set_type(FD::TYPE_STRING);
    text->set_label(FD::LABEL_OPTIONAL);
    auto *root = file->add_message_type();
    root->set_name("Root");
    auto *f = root->add_field();
    f->set_name("value");
    f->set_number(1);
    f->set_type(FD::TYPE_MESSAGE);
    f->set_label(FD::LABEL_OPTIONAL);
    f->set_type_name(".repl.blob.Blob");
    return files.SerializeAsString();
  }();
  const auto blob_payload = [&](std::size_t total) {
    for (std::size_t length = total > 16 ? total - 16 : 0; length <= total; ++length) {
      auto payload = body(1, body(1, std::string(length, 'x')));
      if (payload.size() == total)
        return payload;
    }
    throw std::runtime_error("no blob has the wanted size");
  };
  const auto blob = decode("repl::Blob", "repl.blob.Root", blob_descriptors, blob_payload(65536));
  require(blob.field("text").as<std::string>().size() > 65000, "a payload of the largest slice");
  const auto too_big =
      thrown([&] { decode("repl::Blob", "repl.blob.Root", blob_descriptors, blob_payload(65537)); });
  require(too_big.find("--snapshot-slice") != std::string::npos &&
              too_big.find("65536") != std::string::npos,
          "a payload above the slice maximum is refused with the option to raise");

  // A record of 5000 optional members, none of them set, has no bytes in the payload for any of
  // them and still reads back: the reader counts what a capture can count.
  {
    google::protobuf::FileDescriptorSet files;
    auto *file = files.add_file();
    file->set_name("optional_snapshot.proto");
    file->set_package("repl.opt");
    file->set_syntax("proto3");
    auto *maybe = file->add_message_type();
    maybe->set_name("Maybe");
    auto *held = maybe->add_field();
    held->set_name("value");
    held->set_number(1);
    held->set_type(FD::TYPE_SINT32);
    held->set_label(FD::LABEL_OPTIONAL);
    auto *wide = file->add_message_type();
    wide->set_name("Wide");
    google::protobuf::RepeatedPtrField<std::string> roles;
    for (int i = 1; i <= 5000; ++i) {
      auto *f = wide->add_field();
      f->set_name("o" + std::to_string(i));
      f->set_number(i);
      f->set_type(FD::TYPE_MESSAGE);
      f->set_label(FD::LABEL_OPTIONAL);
      f->set_type_name(".repl.opt.Maybe");
      *roles.Add() = "1." + std::to_string(i) + "=optional";
    }
    auto *root = file->add_message_type();
    root->set_name("Root");
    auto *f = root->add_field();
    f->set_name("value");
    f->set_number(1);
    f->set_type(FD::TYPE_MESSAGE);
    f->set_label(FD::LABEL_OPTIONAL);
    f->set_type_name(".repl.opt.Wide");
    // Only the member 2500 is set.
    const auto unset = decode_owned_value("opt::Wide", "repl.opt.Root", files.SerializeAsString(),
                                          body(1, body(2500, number(1, 7))), roles, none, false, true);
    require(unset.fields().size() == 5000 && unset.field("o1").is_null() &&
                unset.field("o5000").is_null() && !unset.field("o2500").is_null() &&
                unset.field("o2500").as<std::int64_t>() == 7,
            "a record of unset optional members did not read back");
  }

  // An absent or damaged schema never reads as an empty or complete value.
  const auto descriptors = schema(10, field_name);
  const auto payload = payload_of(10);
  require(!thrown([&] { decode("", "repl.wide.Root", descriptors, payload); }).empty(),
          "an empty type was read");
  require(!thrown([&] { decode("wide::Wide", "", descriptors, payload); }).empty(),
          "an empty root was read");
  require(!thrown([&] { decode("wide::Wide", "repl.wide.Root", "", payload); }).empty(),
          "an empty descriptor was read");
  require(!thrown([&] { decode("wide::Wide", "repl.wide.Root", "\xff\xff\xff garbage", payload); })
               .empty(),
          "a malformed descriptor was read");
  require(!thrown([&] { decode("wide::Wide", "repl.wide.Root", descriptors.substr(0, 40), payload); })
               .empty(),
          "a truncated descriptor was read");
  require(thrown([&] { decode("wide::Wide", "repl.wide.Missing", descriptors, payload); })
                  .find("root type not found") != std::string::npos,
          "a root type missing from the descriptor was read");
  require(!thrown([&] { decode("wide::Wide", "repl.wide.Root", descriptors, ""); }).empty(),
          "an empty payload was read as a value");
  for (const std::size_t keep : {payload.size() - 1, payload.size() / 2, std::size_t{3}})
    require(!thrown([&] { decode("wide::Wide", "repl.wide.Root", descriptors, payload.substr(0, keep)); })
                 .empty(),
            "a truncated payload was read");
}

int main() {
  try {
    standard_values();
    container_policy_values();
    partial_values();
    native_values();
    callback_error_events();
    context_values();
    complex_values();
    abi_values();
    wide_string_values();
    map_key_values();
    wide_record_values();
    std::cout << "typed event value checks passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
