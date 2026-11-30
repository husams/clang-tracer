#include <array>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "context_capture.hpp"
#include "context_schema.hpp"
#include "context_transport.pb.h"
#include "tracer/compat.hpp"
#include "tracer/protocol.hpp"

namespace tracer::context_engine::test {
namespace {
void require(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}

std::string id(char c) { return std::string(16, c); }

struct LeasedSink {
  std::shared_ptr<const void> token;
  std::size_t bytes = 0;
};

bool retain_capture(void* opaque, ::tracer::compat::span<const std::byte> bytes,
                    const std::shared_ptr<const void>& token) noexcept {
  auto &sink = *static_cast<LeasedSink *>(opaque);
  sink.token = token;
  sink.bytes = bytes.size();
  return true;
}

// A value snapshot as generated code supplies it: the descriptor, the roles and the record
// types are schema text of any size.
struct SnapshotFixture {
  std::string descriptor, payload;
  std::vector<std::string> role_text, type_text;
  std::vector<const char *> roles, types;
  tracer::ValueSnapshot snapshot{};
  SnapshotFixture(std::size_t descriptor_bytes, std::size_t role_count, std::size_t type_count) {
    for (std::size_t i = 0; i < descriptor_bytes; ++i)
      descriptor.push_back(static_cast<char>(i * 31 + i / 251));
    payload = "payload-of-a-wide-record";
    for (std::size_t i = 0; i < role_count; ++i)
      role_text.push_back("1." + std::to_string(i + 1) + "=vector");
    for (std::size_t i = 0; i < type_count; ++i)
      type_text.push_back("M_" + std::to_string(i) + "=demo::Record" + std::to_string(i));
    for (const auto &role : role_text)
      roles.push_back(role.c_str());
    for (const auto &type : type_text)
      types.push_back(type.c_str());
    snapshot.cpp_type = "demo::Wide";
    snapshot.root_type = "demo.generated.Root";
    snapshot.descriptor = descriptor.data();
    snapshot.descriptor_size = descriptor.size();
    snapshot.payload = reinterpret_cast<const std::byte *>(payload.data());
    snapshot.payload_size = payload.size();
    snapshot.status = tracer::ValueSnapshot::Complete;
    snapshot.container_roles = roles.data();
    snapshot.container_role_count = roles.size();
    snapshot.record_types = types.data();
    snapshot.record_type_count = types.size();
  }
  SnapshotFixture(const SnapshotFixture &) = delete;
  SnapshotFixture &operator=(const SnapshotFixture &) = delete;
};

// Writes an event with `snapshot` as its one argument into a pool of `event_bytes`; the
// parsed event, or nothing when the event could not be written.
std::optional<clangtracer::context::v1::EventRecord>
write_snapshot_event(const tracer::ValueSnapshot &snapshot, std::size_t event_bytes) {
  ContextCapturePool pool(event_bytes);
  auto lease = pool.try_reserve(5, event_bytes);
  require(bool(lease), "snapshot event reservation failed");
  tracer::TraceContext trace{};
  tracer::TraceValue argument{};
  const char *argument_name = "value";
  argument.type = tracer::ValueType::Object;
  argument.snapshot = &snapshot;
  trace.arguments = &argument;
  trace.argument_names = &argument_name;
  trace.argument_count = 1;
  trace.phase = tracer::TracePhase::Pre;
  const auto event_id = id('E'), source_id = id('S'), task_id = id('T'), parent_task_id = id('P'),
             parent_source_id = id('R'), invocation_id = id('I'), probe_id = id('Q');
  const CaptureEventMetadata metadata{event_id, source_id, 1, task_id, parent_task_id,
                                      parent_source_id, 0, "wide", 23, "", 2, invocation_id,
                                      probe_id, &trace, true, false};
  // A refused structure ends the capture with no bytes, and nothing to publish.
  const auto result = lease.capture(metadata, {}, {});
  if (!result || result.bytes == 0)
    return std::nullopt;
  clangtracer::context::v1::EventRecord event;
  require(event.ParseFromArray(lease.bytes().data(), static_cast<int>(lease.bytes().size())),
          "snapshot event was not valid protobuf");
  return event;
}

// The descriptor, the roles and the record types of a snapshot are not captured data: they are
// written whatever their size when the event has room, and a value that does not fit is replaced
// by a note instead of costing the event (issue #172).
void verify_snapshot_event_writing() {
  using Snapshot = clangtracer::context::v1::ValueSnapshot;
  const auto same = [](const SnapshotFixture &fixture, const Snapshot &written) {
    bool equal = written.status() == Snapshot::COMPLETE && written.cpp_type() == "demo::Wide" &&
                 written.root_type() == "demo.generated.Root" &&
                 written.descriptor_set() == fixture.descriptor &&
                 written.payload() == fixture.payload &&
                 static_cast<std::size_t>(written.container_roles_size()) == fixture.role_text.size() &&
                 static_cast<std::size_t>(written.record_types_size()) == fixture.type_text.size();
    for (int i = 0; equal && i < written.container_roles_size(); ++i)
      equal = written.container_roles(i) == fixture.role_text[static_cast<std::size_t>(i)];
    for (int i = 0; equal && i < written.record_types_size(); ++i)
      equal = written.record_types(i) == fixture.type_text[static_cast<std::size_t>(i)];
    return equal;
  };
  // Above the old 4096 bytes, 128 roles and 128 record types; and above the 64 KiB of a string.
  for (const auto &[descriptor_bytes, count] :
       {std::pair<std::size_t, std::size_t>{5000, 10}, {5000, 129}, {100 * 1024, 300}}) {
    const SnapshotFixture fixture(descriptor_bytes, count, count);
    const auto event = write_snapshot_event(fixture.snapshot, 1024 * 1024);
    require(event && event->arguments_size() == 1 && event->arguments(0).value().has_snapshot() &&
                same(fixture, event->arguments(0).value().snapshot()),
            "a snapshot with a large schema was not written whole");
  }
  // An event too small for the value still comes out, and the value says what to raise.
  {
    const SnapshotFixture fixture(100 * 1024, 300, 300);
    const auto small = write_snapshot_event(fixture.snapshot, 32 * 1024);
    require(small && small->arguments_size() == 1, "an event with a value that did not fit was lost");
    const auto &note = small->arguments(0).value().snapshot();
    require(note.status() == Snapshot::LIMIT_EXCEEDED && note.cpp_type() == "demo::Wide" &&
                note.detail() == "the value did not fit the event: raise --context-event-bytes of "
                                 "the server" &&
                note.descriptor_set().empty() && note.payload().empty(),
            "a value that did not fit the event has the wrong note");
    // The same value in an event with room carries the value.
    const auto large = write_snapshot_event(fixture.snapshot, 1024 * 1024);
    require(large && same(fixture, large->arguments(0).value().snapshot()),
            "a larger event did not carry the value");
  }
  // A root that fits is kept when its followed members do not all fit: the members that fit are
  // written and the others say so. The root alone decides whether the root fits.
  {
    SnapshotFixture root(200, 2, 2);
    std::vector<std::unique_ptr<SnapshotFixture>> followed;
    std::vector<std::string> names;
    std::array<tracer::ValueSnapshotMember, 4> members{};
    for (std::size_t i = 0; i < members.size(); ++i) {
      followed.push_back(std::make_unique<SnapshotFixture>(40 * 1024, 2, 2));
      names.push_back("member" + std::to_string(i));
    }
    for (std::size_t i = 0; i < members.size(); ++i)
      members[i] = {names[i].c_str(), &followed[i]->snapshot};
    root.snapshot.members = members.data();
    root.snapshot.member_count = members.size();
    // The root and the members together are more than 100 KiB, the root alone is not.
    const auto event = write_snapshot_event(root.snapshot, 100 * 1024);
    require(event && event->arguments_size() == 1, "an event with followed members was lost");
    const auto &written = event->arguments(0).value().snapshot();
    require(same(root, written), "a root that fits was dropped with its members");
    require(written.members_size() == 4, "a followed member was left out although its note fits");
    std::size_t kept = 0, noted = 0;
    for (int i = 0; i < written.members_size(); ++i) {
      const auto &member = written.members(i).snapshot();
      if (member.status() == Snapshot::COMPLETE && same(*followed[static_cast<std::size_t>(i)], member))
        ++kept;
      else if (member.status() == Snapshot::LIMIT_EXCEEDED &&
               member.detail() == "the followed member did not fit the event: raise "
                                  "--context-event-bytes of the server")
        ++noted;
    }
    require(kept == 2 && noted == 2 && written.members(0).snapshot().status() == Snapshot::COMPLETE,
            "the members that fit were not kept, or the others carry no note");
  }
  // A damaged count is refused at once, never walked: each role and each record type names a
  // field or a message of the descriptor, so there are not more of them than it has bytes.
  {
    SnapshotFixture fixture(100, 3, 3);
    fixture.snapshot.container_role_count = 101;
    require(!write_snapshot_event(fixture.snapshot, 1024 * 1024), "more roles than descriptor bytes were written");
    fixture.snapshot.container_role_count = std::numeric_limits<std::size_t>::max();
    require(!write_snapshot_event(fixture.snapshot, 1024 * 1024), "a damaged role count was written");
    fixture.snapshot.container_role_count = 3;
    fixture.snapshot.record_type_count = std::numeric_limits<std::size_t>::max();
    require(!write_snapshot_event(fixture.snapshot, 1024 * 1024), "a damaged record type count was written");
    fixture.snapshot.record_type_count = 3;
    fixture.snapshot.descriptor_size = std::numeric_limits<std::size_t>::max();
    // A size no event holds is a value that did not fit: a note, never the descriptor.
    const auto huge = write_snapshot_event(fixture.snapshot, 1024 * 1024);
    require(!huge || (huge->arguments(0).value().snapshot().status() == Snapshot::LIMIT_EXCEEDED &&
                      huge->arguments(0).value().snapshot().descriptor_set().empty()),
            "a damaged descriptor size was written");
  }
  // A damaged structure is refused, not written as an empty schema.
  {
    SnapshotFixture fixture(100, 3, 3);
    fixture.snapshot.descriptor = nullptr;
    require(!write_snapshot_event(fixture.snapshot, 1024 * 1024), "a snapshot with no descriptor was written");
    fixture.snapshot.descriptor = fixture.descriptor.data();
    fixture.snapshot.container_roles = nullptr;
    require(!write_snapshot_event(fixture.snapshot, 1024 * 1024), "roles that are missing were written");
    fixture.snapshot.container_roles = fixture.roles.data();
    fixture.snapshot.root_type = nullptr;
    require(!write_snapshot_event(fixture.snapshot, 1024 * 1024), "a snapshot with no root was written");
  }
}
} // namespace

void verify_context_capture() {
  auto pool = std::make_unique<ContextCapturePool>();
  auto lease = pool->try_reserve(3);
  require(bool(lease), "capture reservation failed");
  require(pool->outstanding(3) == 1, "capture quota was not reserved");

  const auto lineage = id('L');
  const auto event_id = id('E');
  const auto source_id = id('S');
  const auto task_id = id('T');
  const auto parent_task_id = id('P');
  const auto parent_source_id = id('R');
  const auto invocation_id = id('I');
  const auto probe_id = id('Q');
  tracer::TraceContext trace{};
  tracer::TraceValue argument_storage[3]{};
  const char* argument_names[3]{};
  tracer::detail::NamedValueStorage named_storage;
  named_storage.values.resize(1);
  trace.arguments = argument_storage;
  trace.argument_names = argument_names;
  trace.named_values = named_storage.values.data();
  trace.named_storage = &named_storage;
  trace.argument_count = 3;
  trace.argument_names[0] = "count";
  trace.arguments[0] = {tracer::ValueType::Int32, 0, -7, 0, 0.0};
  trace.argument_names[1] = "address";
  trace.arguments[1] = {tracer::ValueType::Pointer, 0, 0, 0x1234, 0.0};
  trace.argument_names[2] = "enabled";
  trace.arguments[2] = {tracer::ValueType::Bool, 0, 1, 0, 0.0};
  trace.named_count = 1;
  trace.named_values[0].kind = 2;
  trace.named_values[0].name = "f";
  trace.named_values[0].name_size = 1;
  trace.named_values[0].value = {tracer::ValueType::Float64, 0, 0, 0, 2.5};
  trace.phase = tracer::TracePhase::Post;
  trace.result = {tracer::ValueType::UInt64, 0, 0, 42, 0};
  std::array<std::string, 1> roles{"1=vector"};
  std::array<std::uint8_t, 16> lineage_bytes{};
  lineage_bytes.fill('L');
  StateFamilyKey family{lineage_bytes, "int", "demo::Scope"};
  const std::string large_descriptor(400 * 1024, 'D');
  auto schema_record = std::make_shared<const SchemaRecord>(
      family, "demo::Numbers", "schema-A", large_descriptor, nullptr,
      std::vector<std::string>{"1=vector"});
  std::array<CaptureSchemaView, 1> schemas{
      {{"schema-A", "demo::Numbers", large_descriptor, lineage, "int",
        "demo::Scope", "schema-A", roles, 7, schema_record}}};
  const CaptureEventMetadata metadata{event_id,
                                      source_id,
                                      19,
                                      task_id,
                                      parent_task_id,
                                      parent_source_id,
                                      123,
                                      "numbers",
                                      23,
                                      "opaque",
                                      2,
                                      invocation_id,
                                      probe_id,
                                      &trace,
                                      true,
                                      true};
  const std::vector<int> values{10, 20, 30, 40};
  const CaptureStateView state{
      11,      "schema-A", 7,
      &values, nullptr,    encode_capture_payload_root<std::vector<int>>};
  const auto result = lease.capture(metadata, schemas, {&state, 1});
  require(bool(result), "capture serialization failed");
  require(result.bytes <= kCaptureEventBytes, "capture exceeded event bound");
  require(schema_record->descriptor_set.size() > kCaptureEventBytes,
          "large descriptor fixture did not exceed the event limit");
  require(lease.bytes().size() == result.bytes, "captured byte view mismatch");

  clangtracer::context::v1::EventRecord event;
  require(event.ParseFromArray(lease.bytes().data(),
                               static_cast<int>(lease.bytes().size())),
          "serialized event record was not valid protobuf");
  require(event.states_size() == 1, "event omitted state payload");
  const auto schema_token = lease.schema_lease_token();
  const auto *schema_set = capture_schema_set(schema_token);
  require(schema_set && schema_set->size() == 1 &&
              schema_set->epoch_schema_id(0) == 7 &&
              schema_set->record(0) == schema_record.get() &&
              schema_set->record(0)->container_roles.size() == 1 &&
              schema_set->record(0)->container_roles[0] == "1=vector",
          "schema lease did not preserve retained metadata");
  require(event.event_id() == event_id && event.source_sequence() == 19 &&
              event.parent_source_id() == parent_source_id &&
              event.parent_submission_sequence() == 123 &&
              event.print_arguments() && event.print_result() &&
              event.states(0).scope_id() == 11,
          "event identity metadata was not preserved");
  require(event.arguments_size() == 3 && event.arguments(0).name() == "count" &&
              event.arguments(0).value().value_type() ==
                  static_cast<std::uint32_t>(tracer::ValueType::Int32) &&
              event.arguments(0).value().value_case() ==
                  clangtracer::context::v1::TypedTraceValue::kSignedValue &&
              event.arguments(0).value().signed_value() == -7 &&
              event.arguments(1).value().value_case() ==
                  clangtracer::context::v1::TypedTraceValue::kUnsignedValue &&
              event.arguments(1).value().unsigned_value() == 0x1234 &&
              event.arguments(2).name() == "enabled" &&
              event.arguments(2).value().value_type() ==
                  static_cast<std::uint32_t>(tracer::ValueType::Bool) &&
              event.arguments(2).value().value_case() ==
                  clangtracer::context::v1::TypedTraceValue::kSignedValue &&
              event.arguments(2).value().signed_value() == 1,
          "typed PRE/POST arguments were not preserved");
  require(event.named_values_size() == 1 && event.named_values(0).kind() == 2 &&
              event.named_values(0).name() == "f" &&
              event.named_values(0).value().value_case() ==
                  clangtracer::context::v1::TypedTraceValue::kRealValue &&
              event.named_values(0).value().real_value() == 2.5 &&
              event.has_result() &&
              event.result().value_type() ==
                  static_cast<std::uint32_t>(tracer::ValueType::UInt64) &&
              event.result().unsigned_value() == 42 &&
              event.phase() ==
                  static_cast<std::uint32_t>(tracer::TracePhase::Post),
          "named values, POST result, or phase were not preserved");
  require(event.states(0).truncations_size() == 1,
          "truncated vector had no truncation record");
  const auto &truncation = event.states(0).truncations(0);
  require(truncation.total_items() == 4 && truncation.captured_items() == 2 &&
              truncation.path_size() == 1 &&
              truncation.path(0).value_case() ==
                  clangtracer::context::v1::TruncationPathStep::kFieldNumber &&
              truncation.path(0).field_number() == 1,
          "typed truncation path or item counts were incorrect");

  LeasedSink sink;
  require(lease.publish_leased(&retain_capture, &sink),
          "capture did not publish with its schema lease");
  require(sink.bytes == result.bytes && pool->outstanding(3) == 1,
          "published schema lease released capture storage too early");
  schema_record.reset();
  schemas[0].retained_record.reset();
  const auto *retained = capture_schema_set(sink.token);
  require(retained && retained->size() == 1 &&
              retained->record(0)->descriptor_set.size() > kCaptureEventBytes,
          "queued schema lease failed to pin large descriptor metadata");
  release_capture_schema_set(sink.token);
  require(pool->outstanding(3) == 0,
          "terminal schema lease did not release capture reservation");
  sink.token.reset();

  // Cross the old per-hook (16), global slot (190), and hook-ID (256) caps.
  std::vector<ContextCapturePool::Lease> held;
  for (unsigned i = 0; i < 300; ++i) {
    auto lease = pool->try_reserve(1000, 1024);
    require(bool(lease), "dynamic capture reservation failed");
    held.push_back(std::move(lease));
  }
  require(pool->outstanding(1000) == 300, "dynamic outstanding count mismatch");
  held.clear();
  require(pool->outstanding(1000) == 0, "capture accounting leaked");
  require(!pool->try_reserve(3, pool->capacity() + 1), "configured per-event budget was ignored");
  pool.reset();

  {
    const auto event_bytes = 49u * 1024 * 1024;
    ContextCapturePool expanded(event_bytes);
    auto first = expanded.try_reserve(3, event_bytes);
    auto second = expanded.try_reserve(4, event_bytes);
    auto third = expanded.try_reserve(5, event_bytes);
    require(bool(first) && bool(second) && bool(third), "large dynamic captures could not coexist");
  }

  auto short_lived_pool = std::make_unique<ContextCapturePool>();
  auto detached = short_lived_pool->try_reserve(9);
  const std::string detached_descriptor(300 * 1024, 'X');
  std::array<std::uint8_t, 16> detached_lineage{};
  detached_lineage.fill('V');
  StateFamilyKey detached_family{detached_lineage, "int", "demo::Scope"};
  auto detached_record = std::make_shared<const SchemaRecord>(
      detached_family, "demo::Numbers", "detached-revision",
      detached_descriptor, nullptr);
  const auto detached_lineage_bytes = id('V');
  std::array<CaptureSchemaView, 1> detached_schemas{{{"detached-revision",
                                                      "demo::Numbers",
                                                      detached_descriptor,
                                                      detached_lineage_bytes,
                                                      "int",
                                                      "demo::Scope",
                                                      "detached-revision",
                                                      {},
                                                      3,
                                                      detached_record}}};
  const CaptureStateView detached_state{
      4,       "detached-revision",
      3,       &values,
      nullptr, encode_capture_payload_root<std::vector<int>>};
  const auto detached_result =
      detached.capture(metadata, detached_schemas, {&detached_state, 1});
  require(bool(detached_result), "short-lived pool capture failed");
  LeasedSink detached_sink;
  require(detached.publish_leased(&retain_capture, &detached_sink),
          "short-lived pool lease publication failed");
  detached_record.reset();
  detached_schemas[0].retained_record.reset();
  short_lived_pool.reset();
  const auto *detached_set = capture_schema_set(detached_sink.token);
  require(detached_set && detached_set->size() == 1 &&
              detached_set->record(0)->descriptor_set == detached_descriptor,
          "queued metadata lease did not pin its arena after pool destruction");
  clangtracer::context::v1::EventRecord detached_event;
  const auto detached_bytes = detached_set->event_bytes();
  require(detached_event.ParseFromArray(
              detached_bytes.data(), static_cast<int>(detached_bytes.size())) &&
              detached_event.event_id() == metadata.event_id,
          "queued token did not retain its event bytes after pool destruction");
  release_capture_schema_set(detached_sink.token);
  detached_sink.token.reset();

  verify_snapshot_event_writing();
}

} // namespace tracer::context_engine::test
