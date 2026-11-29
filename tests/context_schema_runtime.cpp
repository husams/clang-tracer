// clang-format off
#include "tracer/callback.hpp"
#include "tracer/compat.hpp"
#include "fixtures/context_schema_catalog.cpp"
#include "fixtures/context_schema_generic.cpp"
#include "fixtures/context_schema_history_v1.cpp"
#include "fixtures/context_schema_query.cpp"
#include "fixtures/shared_context_nested.cpp"
#include "context_codec.hpp"
#include "context_schema_generated.hpp"
#include "context_query.hpp"
#include "context_receiver.hpp"
// clang-format on

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace {
using namespace tracer::context_engine;
void require(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <std::size_t N>
std::string as_string(const unsigned char (&bytes)[N]) {
  return {reinterpret_cast<const char *>(bytes), N};
}
template <class T, std::size_t N, std::size_t M>
void register_schema(ContextReceiver &r, std::uint64_t id,
                     const unsigned char (&bytes)[N], const char *root,
                     const char *state, const char *scope,
                     const unsigned char (&lineage)[16],
                     const char *const (&role_values)[M],
                     std::size_t role_count) {
  google::protobuf::FileDescriptorSet set;
  auto encoded = as_string(bytes);
  require(set.ParseFromString(encoded), "descriptor bundle failed to parse");
  StateFamilyKey key;
  key.cpp_state_type = state;
  key.cpp_scope_type = scope;
  std::copy(lineage, lineage + 16, key.source_lineage_id.begin());
  std::vector<std::string> roles;
  roles.reserve(role_count);
  for (std::size_t i = 0; i < role_count; ++i)
    roles.emplace_back(role_values[i]);
  std::string error;
  require(r.register_schema(id, set, root, key, &error, roles), error.c_str());
}
struct Limits {
  std::size_t truncations = 0;
  bool saw_billing = false, saw_unsigned_key = false;

  static bool record(void* context, ::tracer::compat::span<const EncodeBudget::PathStep> path,
                     std::uint64_t total, std::uint64_t captured) noexcept {
    auto &self = *static_cast<Limits *>(context);
    if (total <= captured)
      return false;
    ++self.truncations;
    for (const auto &step : path) {
      if (step.selector == EncodeBudget::Selector::string_key &&
          step.string_value == "billing")
        self.saw_billing = true;
      if (step.selector == EncodeBudget::Selector::unsigned_key)
        self.saw_unsigned_key = true;
    }
    return true;
  }
};
template <class T>
std::vector<std::byte> encode_root(const T &value, Limits &limits,
                                  std::size_t max_items = 1) {
  std::vector<std::byte> storage(256 * 1024);
  BoundedProtoWriter writer(storage);
  EncodeBudget budget;
  budget.max_items = max_items;
  budget.truncation = &Limits::record;
  budget.truncation_context = &limits;
  require(encode_state_payload(writer, value, budget),
          "generated bounded codec rejected fixture state");
  auto bytes = writer.finish();
  require(!bytes.empty(), "generated bounded codec wrote no root payload");
  return {bytes.begin(), bytes.end()};
}
const google::protobuf::FieldDescriptor *
field(const google::protobuf::Message &m, const char *name) {
  return m.GetDescriptor()->FindFieldByName(name);
}
const google::protobuf::Reflection *
reflection(const google::protobuf::Message &m) {
  return m.GetReflection();
}
} // namespace

namespace {
// The containers of issue #175: the generated schema and codec of a record that holds them,
// the order of what is stored, and the budgets that apply to them.
void verify_standard_containers(ContextReceiver &receiver) {
  register_schema<generic_payload::Containers>(
      receiver, 13, context_schema_generated::generic_containers_descriptor,
      context_schema_generated::generic_containers_root,
      context_schema_generated::generic_containers_state,
      context_schema_generated::generic_containers_scope,
      context_schema_generated::generic_containers_lineage,
      context_schema_generated::generic_containers_roles,
      context_schema_generated::generic_containers_role_count);
  const auto has_role = [](const std::string &role) {
    for (std::size_t i = 0; i < context_schema_generated::generic_containers_role_count; ++i) {
      const std::string entry = context_schema_generated::generic_containers_roles[i];
      if (entry.size() > role.size() &&
          entry.compare(entry.size() - role.size() - 1, std::string::npos, "=" + role) == 0)
        return true;
    }
    return false;
  };
  for (const char *role :
       {"multimap", "multiset", "unordered_multimap", "unordered_multiset", "forward_list",
        "valarray", "stack:deque", "stack:vector", "stack:list", "queue:deque", "queue:list",
        "priority_queue:vector", "priority_queue:deque", "vector"})
    require(has_role(role), role);

  generic_payload::Containers values;
  std::vector<std::byte> storage(64 * 1024);
  BoundedProtoWriter writer(storage);
  EncodeBudget budget;
  require(encode_generic_payload_root(writer, values, budget), "container payload encode failed");
  auto bytes = writer.finish();
  StateAttachmentView attachment{13, bytes};
  auto event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&attachment, 1));
  require(bool(event), "container payload decode failed");
  const auto &root = *event->states[0].message();
  const auto &message = reflection(root)->GetMessage(root, field(root, "value"));
  const auto *r = reflection(message);
  const auto size = [&](const char *name) {
    const auto *member = field(message, name);
    require(member && member->is_repeated(), name);
    return r->FieldSize(message, member);
  };
  const auto ints = [&](const char *name) {
    std::vector<int> out;
    const auto *member = field(message, name);
    for (int i = 0, n = size(name); i < n; ++i)
      out.push_back(r->GetRepeatedInt32(message, member, i));
    return out;
  };
  const auto entry = [&](const char *name, int index) -> const google::protobuf::Message & {
    return r->GetRepeatedMessage(message, field(message, name), index);
  };
  // A multimap keeps its duplicate keys, ascending, equal keys in their stored order.
  require(size("multimap") == 3, "multimap lost an entry");
  const std::vector<std::pair<int, int>> expected_multimap{{0, 9}, {1, 2}, {1, 3}};
  for (int i = 0; i < 3; ++i) {
    const auto &item = entry("multimap", i);
    require(reflection(item)->GetInt32(item, field(item, "key")) == expected_multimap[i].first &&
                reflection(item)->GetInt32(item, field(item, "value")) ==
                    expected_multimap[i].second,
            "multimap entry");
  }
  require(ints("multiset") == (std::vector<int>{1, 1, 3}), "multiset");
  // Unordered containers come in bucket order: compared as multisets.
  require(size("umultimap") == 2, "unordered_multimap lost an entry");
  std::multiset<std::pair<int, std::string>> umap;
  for (int i = 0; i < 2; ++i) {
    const auto &item = entry("umultimap", i);
    umap.emplace(reflection(item)->GetInt32(item, field(item, "key")),
                 reflection(item)->GetString(item, field(item, "value")));
  }
  require(umap == (std::multiset<std::pair<int, std::string>>{{1, "a"}, {1, "b"}}),
          "unordered_multimap entries");
  const auto uset = ints("umultiset");
  require(std::multiset<int>(uset.begin(), uset.end()) == (std::multiset<int>{4, 4, 5}),
          "unordered_multiset");
  require(ints("forward") == (std::vector<int>{1, 2, 3}), "forward_list");
  require(size("empty_forward") == 0, "empty forward_list");
  require(ints("numbers") == (std::vector<int>{1, 2}), "valarray<int>");
  require(size("reals") == 2 &&
              r->GetRepeatedDouble(message, field(message, "reals"), 0) == 0.5 &&
              r->GetRepeatedDouble(message, field(message, "reals"), 1) == -1.5,
          "valarray<double>");
  // The storage of an adaptor, as it is: the bottom of a stack and the front of a queue first.
  require(ints("stack") == (std::vector<int>{1, 2, 3}), "stack<deque>");
  require(ints("stack_vector") == (std::vector<int>{4, 5}), "stack<vector>");
  require(ints("stack_list") == (std::vector<int>{6}), "stack<list>");
  require(ints("queue") == (std::vector<int>{1, 2, 3}), "queue<deque>");
  require(ints("queue_list") == (std::vector<int>{7, 8}), "queue<list>");
  // A priority queue is its heap, not sorted and not in pop order.
  const auto heap_order = [](auto &queue) {
    const auto &storage = AdaptorStorage<std::decay_t<decltype(queue)>>::of(queue);
    return std::vector<int>(storage.begin(), storage.end());
  };
  require(ints("heap") == heap_order(values.heap) && ints("heap").front() == 5 &&
              ints("heap").size() == 3,
          "priority_queue<vector>");
  require(ints("heap_deque") == heap_order(values.heap_deque) && ints("heap_deque").front() == 2,
          "priority_queue<deque, greater>");
  // Descending orders the smallest first.
  require(ints("heap_custom") == heap_order(values.heap_custom) &&
              ints("heap_custom").front() == 1,
          "priority_queue with a comparator class");
  require(ints("heap_biased") == heap_order(values.heap_biased) &&
              ints("heap_biased").size() == 3,
          "priority_queue with a stateful comparator keeps its storage");
  // Records inside them get their codecs.
  require(size("by_record") == 2, "multimap of records");
  for (int i = 0; i < 2; ++i) {
    const auto &item = entry("by_record", i);
    const auto &record = reflection(item)->GetMessage(item, field(item, "value"));
    require(reflection(item)->GetInt32(item, field(item, "key")) == 1 &&
                reflection(record)->GetInt32(record, field(record, "id")) == 10 + i &&
                reflection(record)->GetString(record, field(record, "label")) ==
                    (i ? "y" : "x"),
            "multimap record entry");
  }
  require(size("records") == 2 && size("stacked") == 1, "records in forward_list and stack");
  {
    const auto &record = entry("records", 1);
    require(reflection(record)->GetInt32(record, field(record, "id")) == 2 &&
                reflection(record)->GetString(record, field(record, "label")) == "two",
            "forward_list record");
    const auto &top = entry("stacked", 0);
    require(reflection(top)->GetString(top, field(top, "label")) == "three", "stack record");
  }
  // A container that holds a forward list is wrapped like any nested container.
  require(size("nested") == 3, "vector of forward_list");
  const std::vector<std::vector<int>> expected_nested{{1}, {}, {2, 3}};
  for (int i = 0; i < 3; ++i) {
    const auto &wrapper = entry("nested", i);
    const auto *items = field(wrapper, "items");
    std::vector<int> got;
    for (int k = 0, n = reflection(wrapper)->FieldSize(wrapper, items); k < n; ++k)
      got.push_back(reflection(wrapper)->GetRepeatedInt32(wrapper, items, k));
    require(got == expected_nested[i], "nested forward_list");
  }
  // The query reads through the roles of the new containers the way it does for the old ones.
  {
    auto admitted = receiver.admitted_schemas();
    const auto view = std::find_if(admitted.begin(), admitted.end(), [](const auto &schema) {
      return schema.revision_id() == context_schema_generated::generic_containers_revision;
    });
    require(view != admitted.end(), "receiver did not expose the container schema");
    const auto paths = tracer::context_query::discover_field_paths(*view);
    std::string listed;
    for (const auto &path : paths.paths)
      listed += path + " ";
    for (const char *path : {"value.records.id", "value.stacked.label", "value.by_record.label",
                             "value.nested", "value.multimap", "value.heap_deque"})
      require(::tracer::compat::contains(paths.paths, path),
              (std::string("path not discovered: ") + path + " in " + listed).c_str());
    const auto query = [&](const char *path) {
      return tracer::context_query::query_field(root, *view, path);
    };
    require(query("value.records.id") == "[int32:1, int32:2]",
            ("query of a forward_list of records: " + query("value.records.id")).c_str());
    require(query("value.stacked.label") == "[string:\"three\"]",
            ("query of a stack of records: " + query("value.stacked.label")).c_str());
    // Both entries of the key are there.
    require(query("value.by_record.label") == "[int32:1=string:\"x\", int32:1=string:\"y\"]",
            ("query of a multimap: " + query("value.by_record.label")).c_str());
    require(query("value.nested") == "[[int32:1], [], [int32:2, int32:3]]",
            ("query of a vector of forward lists: " + query("value.nested")).c_str());
  }
  // Nothing was popped, copied away or changed.
  require(values.stack.size() == 3 && values.stack.top() == 3 && values.queue.size() == 3 &&
              values.queue.front() == 1 && values.queue.back() == 3 && values.heap.size() == 3 &&
              values.heap.top() == 5 && values.forward.front() == 1 && values.numbers.size() == 2,
          "encoding changed a container");

  // The path of a truncation inside a map names the entry by its key. Two entries of a multimap
  // can share a key, so a multimap names the entry by its index.
  struct Paths {
    std::vector<std::vector<CapturePathStep>> paths;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> counts;
    static bool record(void *context, ::tracer::compat::span<const EncodeBudget::PathStep> path,
                       std::uint64_t total, std::uint64_t captured) noexcept {
      auto &self = *static_cast<Paths *>(context);
      self.paths.emplace_back(path.begin(), path.end());
      self.counts.emplace_back(total, captured);
      return true;
    }
  };
  const auto cut_paths = [](const auto &container) {
    Paths recorded;
    EncodeBudget limited;
    limited.max_items = 2;
    limited.truncation = &Paths::record;
    limited.truncation_context = &recorded;
    std::vector<std::byte> out(1024);
    BoundedProtoWriter w(out);
    require(encode_value(w, 1, container, limited), "a map of cut values was refused");
    return recorded;
  };
  const auto ends_with = [](const std::vector<CapturePathStep> &path, CapturePathSelector selector,
                            std::uint64_t number) {
    return path.size() == 3 && path[0].selector == CapturePathSelector::field_number &&
           path[0].number == 1 && path[1].selector == selector && path[1].number == number &&
           path[2].selector == CapturePathSelector::field_number && path[2].number == 2;
  };
  {
    const std::multimap<int, std::vector<int>> duplicate{{1, {1, 2, 3}}, {1, {4, 5, 6}}};
    const auto multi = cut_paths(duplicate);
    require(multi.paths.size() == 2 && ends_with(multi.paths[0], CapturePathSelector::list_index, 0) &&
                ends_with(multi.paths[1], CapturePathSelector::list_index, 1) &&
                multi.counts[0] == std::make_pair(std::uint64_t{3}, std::uint64_t{2}),
            "the cut values of a multimap with a duplicate key are not named by their entries");
    const std::unordered_multimap<int, std::vector<int>> unordered{{2, {7, 8, 9}}};
    const auto hashed = cut_paths(unordered);
    require(hashed.paths.size() == 1 &&
                ends_with(hashed.paths[0], CapturePathSelector::list_index, 0),
            "the cut value of an unordered_multimap is not named by its entry");
    // A map still names the entry by its key.
    const auto ordered = cut_paths(std::map<int, std::vector<int>>{{1, {1, 2, 3}}, {5, {4, 5, 6}}});
    require(ordered.paths.size() == 2 &&
                ends_with(ordered.paths[0], CapturePathSelector::signed_key, 0) &&
                ordered.paths[0][1].signed_value == 1 &&
                ends_with(ordered.paths[1], CapturePathSelector::signed_key, 0) &&
                ordered.paths[1][1].signed_value == 5,
            "a map does not name a cut value by its key");
    const auto keyed = cut_paths(std::unordered_map<unsigned, std::vector<int>>{{9, {1, 2, 3}}});
    require(keyed.paths.size() == 1 && keyed.paths[0][1].selector == CapturePathSelector::unsigned_key &&
                keyed.paths[0][1].number == 9,
            "an unordered_map does not name a cut value by its key");
  }
  {
    // The receiver resolves those paths against the schema of a record that holds them.
    Paths recorded;
    EncodeBudget limited;
    limited.max_items = 2;
    limited.truncation = &Paths::record;
    limited.truncation_context = &recorded;
    std::vector<std::byte> out(64 * 1024);
    BoundedProtoWriter w(out);
    require(encode_generic_payload_root(w, values, limited), "a cut container record was refused");
    const auto cut_bytes = w.finish();
    std::vector<CaptureLimitView> views;
    for (std::size_t i = 0; i < recorded.paths.size(); ++i)
      views.push_back({::tracer::compat::span<const CapturePathStep>(recorded.paths[i].data(),
                                                                     recorded.paths[i].size()),
                       recorded.counts[i].first, recorded.counts[i].second});
    // [root value, member, entry index, value of the entry] for each of the two multimaps.
    std::size_t indexed = 0;
    for (const auto &path : recorded.paths)
      if (path.size() == 4 && path[2].selector == CapturePathSelector::list_index &&
          path[3].selector == CapturePathSelector::field_number && path[3].number == 2)
        ++indexed;
    require(indexed == 4, "the record's multimaps did not record an entry index");
    StateAttachmentView cut_attachment{
        13, cut_bytes, ::tracer::compat::span<const CaptureLimitView>(views.data(), views.size())};
    std::string cut_error;
    require(bool(receiver.decode_event(
                ::tracer::compat::span<const StateAttachmentView>(&cut_attachment, 1), &cut_error)),
            ("the receiver refused the truncation paths: " + cut_error).c_str());
  }

  // The same bytes as the container an adaptor holds.
  const auto written = [](const auto &value, EncodeBudget &limits) {
    std::vector<std::byte> out(4096);
    BoundedProtoWriter w(out);
    require(encode_value(w, 1, value, limits), "encode");
    const auto done = w.finish();
    return std::vector<std::byte>(done.begin(), done.end());
  };
  {
    EncodeBudget a, b;
    require(written(values.stack, a) == written(std::deque<int>{1, 2, 3}, b),
            "a stack is not written as its deque");
    EncodeBudget c, d;
    require(written(values.stack_vector, c) == written(std::vector<int>{4, 5}, d),
            "a stack is not written as its vector");
  }

  // A forward list is walked once, never counted: a list over the element limit is cut, and the
  // record says its total is unknown. Without a way to say so the capture fails.
  struct Cut {
    bool called = false;
    std::uint64_t total = 0, captured = 0;
    std::uint32_t field = 0;
    static bool record(void *context, ::tracer::compat::span<const EncodeBudget::PathStep> path,
                       std::uint64_t total, std::uint64_t captured) noexcept {
      auto &self = *static_cast<Cut *>(context);
      self.called = true;
      self.total = total;
      self.captured = captured;
      if (!path.empty())
        self.field = static_cast<std::uint32_t>(path.back().number);
      return true;
    }
  };
  const std::forward_list<int> three{1, 2, 3};
  {
    Cut cut;
    EncodeBudget limited;
    limited.max_items = 2;
    limited.truncation = &Cut::record;
    limited.truncation_context = &cut;
    std::vector<std::byte> out(256);
    BoundedProtoWriter w(out);
    require(encode_value(w, 7, three, limited), "a cut forward list was refused");
    require(cut.called && cut.total == kUnknownTotalItems && cut.captured == 2 && cut.field == 7 &&
                limited.items == 2,
            "the cut of a forward list did not record an unknown total");
    // The receiver accepts a record with that total.
    require(kUnknownTotalItems > cut.captured, "the unknown total is above any count");
  }
  {
    EncodeBudget limited;
    limited.max_items = 2;
    std::vector<std::byte> out(256);
    BoundedProtoWriter w(out);
    require(!encode_value(w, 7, three, limited) && limited.failure &&
                std::string(limited.failure).find("total is unknown") != std::string::npos &&
                limited.limit_hit == EncodeBudget::Limit::elements,
            "a cut forward list without a callback was not refused with the reason");
  }
  {
    Cut cut;
    EncodeBudget fits;
    fits.max_items = 3;
    fits.truncation = &Cut::record;
    fits.truncation_context = &cut;
    std::vector<std::byte> out(256);
    BoundedProtoWriter w(out);
    require(encode_value(w, 7, three, fits) && !cut.called && fits.items == 3,
            "a forward list at the limit was cut");
    EncodeBudget empty;
    empty.max_items = 0;
    BoundedProtoWriter e(out);
    require(encode_value(e, 7, std::forward_list<int>{}, empty),
            "an empty forward list needs no room");
    EncodeBudget none;
    none.max_items = 0;
    none.truncation = &Cut::record;
    none.truncation_context = &cut;
    BoundedProtoWriter n(out);
    require(encode_value(n, 7, three, none) && cut.called && cut.captured == 0 &&
                cut.total == kUnknownTotalItems,
            "a limit of zero keeps no element");
  }
  {
    // The element budget of the whole capture applies to a walk as it does to a size.
    EncodeBudget tight;
    tight.limits.items = 2;
    std::vector<std::byte> out(256);
    BoundedProtoWriter w(out);
    require(!encode_value(w, 7, three, tight) && tight.failure &&
                std::string(tight.failure) == "snapshot exceeds element budget",
            "a forward list overran the element budget");
  }

  // A valarray in checked mode: its storage is verified before it is read.
  struct Checked {
    static std::vector<std::pair<const void *, std::size_t>> &calls() {
      static std::vector<std::pair<const void *, std::size_t>> value;
      return value;
    }
    static bool &allow() {
      static bool value = true;
      return value;
    }
    static bool readable(const void *data, std::size_t size, std::size_t) noexcept {
      calls().emplace_back(data, size);
      return allow();
    }
  };
  {
    const std::valarray<int> two{7, 9};
    EncodeBudget checked;
    checked.max_items = 4;
    checked.readable = &Checked::readable;
    std::vector<std::byte> out(256);
    Checked::calls().clear();
    Checked::allow() = true;
    BoundedProtoWriter w(out);
    require(encode_value(w, 1, two, checked) && Checked::calls().size() == 1 &&
                Checked::calls()[0].first == std::addressof(two[0]) &&
                Checked::calls()[0].second == 2 * sizeof(int),
            "a checked valarray did not verify its storage");
    Checked::calls().clear();
    Checked::allow() = false;
    BoundedProtoWriter denied(out);
    require(!encode_value(denied, 1, two, checked), "an unreadable valarray was captured");
    Checked::calls().clear();
    Checked::allow() = true;
    EncodeBudget small = checked;
    small.max_items = 1;
    small.cut = nullptr;
    BoundedProtoWriter large(out);
    require(!encode_value(large, 1, two, small) && Checked::calls().empty() && small.cut &&
                std::string(small.cut).find("valarray") != std::string::npos,
            "a valarray over the limit was read");
    BoundedProtoWriter none(out);
    require(encode_value(none, 1, std::valarray<int>{}, checked) && Checked::calls().empty(),
            "an empty valarray was checked");
    // An adaptor on a vector is checked as the vector; one on a deque reads no checked memory.
    const std::stack<int, std::vector<int>> on_vector(std::vector<int>{1, 2});
    BoundedProtoWriter held(out);
    require(encode_value(held, 1, on_vector, checked) && Checked::calls().size() == 1 &&
                Checked::calls()[0].second == 2 * sizeof(int),
            "a stack on a vector was not checked as the vector");
    Checked::calls().clear();
    Checked::allow() = false;
    BoundedProtoWriter refused(out);
    require(!encode_value(refused, 1, on_vector, checked), "an unreadable stack was captured");
    Checked::allow() = true;
  }
}
} // namespace

void verify_context_schema_roundtrip() {
  auto ledger = std::make_shared<ReceiverLedger>();
  ContextReceiver receiver(ledger);
  register_schema<demo::RequestState>(
      receiver, 1, context_schema_generated::demo_descriptor,
      context_schema_generated::demo_root, context_schema_generated::demo_state,
      context_schema_generated::demo_scope,
      context_schema_generated::demo_lineage,
      context_schema_generated::demo_roles,
      context_schema_generated::demo_role_count);
  register_schema<catalog::CatalogState>(
      receiver, 2, context_schema_generated::catalog_descriptor,
      context_schema_generated::catalog_root,
      context_schema_generated::catalog_state,
      context_schema_generated::catalog_scope,
      context_schema_generated::catalog_lineage,
      context_schema_generated::catalog_roles,
      context_schema_generated::catalog_role_count);
  register_schema<history::State>(
      receiver, 3, context_schema_generated::history_v1_descriptor,
      context_schema_generated::history_v1_root,
      context_schema_generated::history_v1_state,
      context_schema_generated::history_v1_scope,
      context_schema_generated::history_v1_lineage,
      context_schema_generated::history_v1_roles,
      context_schema_generated::history_v1_role_count);
  // Same automatically generated StateFamily key, distinct original schema
  // revision.
  register_schema<history::State>(
      receiver, 4, context_schema_generated::history_v2_descriptor,
      context_schema_generated::history_v2_root,
      context_schema_generated::history_v2_state,
      context_schema_generated::history_v2_scope,
      context_schema_generated::history_v2_lineage,
      context_schema_generated::history_v2_roles,
      context_schema_generated::history_v2_role_count);
  register_schema<query_fixture::State>(
      receiver, 9, context_schema_generated::query_descriptor,
      context_schema_generated::query_root,
      context_schema_generated::query_state,
      context_schema_generated::query_scope,
      context_schema_generated::query_lineage,
      context_schema_generated::query_roles,
      context_schema_generated::query_role_count);
  register_schema<int>(receiver, 5,
                       context_schema_generated::generic_int_descriptor,
                       context_schema_generated::generic_int_root,
                       context_schema_generated::generic_int_state,
                       context_schema_generated::generic_int_scope,
                       context_schema_generated::generic_int_lineage,
                       context_schema_generated::generic_int_roles,
                       context_schema_generated::generic_int_role_count);
  register_schema<std::string>(
      receiver, 6, context_schema_generated::generic_text_descriptor,
      context_schema_generated::generic_text_root,
      context_schema_generated::generic_text_state,
      context_schema_generated::generic_text_scope,
      context_schema_generated::generic_text_lineage,
      context_schema_generated::generic_text_roles,
      context_schema_generated::generic_text_role_count);
  register_schema<std::vector<int>>(
      receiver, 7, context_schema_generated::generic_values_descriptor,
      context_schema_generated::generic_values_root,
      context_schema_generated::generic_values_state,
      context_schema_generated::generic_values_scope,
      context_schema_generated::generic_values_lineage,
      context_schema_generated::generic_values_roles,
      context_schema_generated::generic_values_role_count);
  register_schema<generic_payload::Object>(
      receiver, 8, context_schema_generated::generic_object_descriptor,
      context_schema_generated::generic_object_root,
      context_schema_generated::generic_object_state,
      context_schema_generated::generic_object_scope,
      context_schema_generated::generic_object_lineage,
      context_schema_generated::generic_object_roles,
      context_schema_generated::generic_object_role_count);

  query_fixture::State query_state;
  query_state.matrix = {{1, 2}, {3}};
  query_state.groups["billing"] = {{10, "invoice"}, {11, "refund"}};
  query_state.recent = std::vector<query_fixture::Record>{{90, "latest"}};
  Limits query_limits;
  auto query_bytes = encode_root(query_state, query_limits, 100);
  StateAttachmentView query_attachment{9, query_bytes};
  auto query_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&query_attachment, 1));
  require(bool(query_event), "container-aware query fixture decode failed");
  const auto &query_message = *query_event->states[0].message();
  auto admitted = receiver.admitted_schemas();
  const auto query_schema = std::find_if(admitted.begin(), admitted.end(),
      [](const auto &schema) {
        return schema.revision_id() == context_schema_generated::query_revision;
      });
  require(query_schema != admitted.end(),
          "receiver did not expose a leased query schema view");
  const auto query_paths = tracer::context_query::discover_field_paths(*query_schema);
  require(!query_paths.truncated && ::tracer::compat::contains(query_paths.paths, "matrix") &&
              ::tracer::compat::contains(query_paths.paths, "groups.label") &&
              ::tracer::compat::contains(query_paths.paths, "recent.id") &&
              !::tracer::compat::contains(query_paths.paths, "matrix.items") &&
              !::tracer::compat::contains(query_paths.paths, "groups.key") &&
              !::tracer::compat::contains(query_paths.paths, "groups.value") &&
              !::tracer::compat::contains(query_paths.paths, "recent.value"),
          "logical paths exposed protobuf container wrappers");
  require(tracer::context_query::query_field(query_message, *query_schema,
                                              "matrix") ==
              "[[int32:1, int32:2], [int32:3]]" &&
              tracer::context_query::query_field(query_message, *query_schema,
                                                  "groups.label") ==
              "[string:\"billing\"=[string:\"invoice\", string:\"refund\"]]" &&
              tracer::context_query::query_field(query_message, *query_schema,
                                                  "recent.id") ==
              "[int32:90]",
          "container-aware query failed to unwrap nested values or typed map keys");
  const auto capped_paths =
      tracer::context_query::discover_field_paths(*query_schema, 1);
  require(capped_paths.truncated && capped_paths.paths.size() == 1,
          "field-path discovery cap was not reported explicitly");

  int generic_int = 42;
  std::array<std::byte, 128> generic_storage{};
  BoundedProtoWriter generic_writer(generic_storage);
  EncodeBudget generic_budget;
  require(
      encode_generic_payload_root(generic_writer, generic_int, generic_budget),
      "generic int payload encode failed");
  auto generic_bytes = generic_writer.finish();
  StateAttachmentView generic_int_attachment{5, generic_bytes};
  auto generic_int_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&generic_int_attachment, 1));
  require(bool(generic_int_event), "generic int payload decode failed");
  const auto &generic_int_message = *generic_int_event->states[0].message();
  const auto *generic_value = field(generic_int_message, "value");
  require(generic_value &&
              reflection(generic_int_message)
                      ->GetInt32(generic_int_message, generic_value) == 42,
          "generic int payload value did not roundtrip");
  require(generic_int_event->states[0].schema()->revision_id ==
              context_schema_generated::generic_int_revision,
          "receiver revision identity differs from sender revision");
  std::string generic_text = "hello";
  BoundedProtoWriter text_writer(generic_storage);
  EncodeBudget text_budget;
  require(encode_generic_payload_root(text_writer, generic_text, text_budget),
          "generic string payload encode failed");
  auto text_bytes = text_writer.finish();
  StateAttachmentView text_attachment{6, text_bytes};
  auto text_event =
      receiver.decode_event(::tracer::compat::span<const StateAttachmentView>(&text_attachment, 1));
  require(bool(text_event), "generic string payload decode failed");
  const auto &text_message = *text_event->states[0].message();
  require(reflection(text_message)
                  ->GetString(text_message, field(text_message, "value")) ==
              "hello",
          "generic string payload value did not roundtrip");
  std::vector<int> generic_values{3, 4, 5};
  Limits generic_limits;
  BoundedProtoWriter vector_writer(generic_storage);
  EncodeBudget vector_budget;
  vector_budget.max_items = 1;
  vector_budget.truncation = &Limits::record;
  vector_budget.truncation_context = &generic_limits;
  require(
      encode_generic_payload_root(vector_writer, generic_values, vector_budget),
      "generic vector payload encode failed");
  auto vector_bytes = vector_writer.finish();
  const std::array<CapturePathStep, 1> generic_path{
      {{CapturePathSelector::field_number, 1}}};
  const CaptureLimitView generic_limit{generic_path, 3, 1};
  StateAttachmentView vector_attachment{
      7, vector_bytes, ::tracer::compat::span<const CaptureLimitView>(&generic_limit, 1)};
  auto vector_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&vector_attachment, 1));
  require(bool(vector_event), "generic vector payload decode failed");
  const auto &vector_message = *vector_event->states[0].message();
  const auto *vector_field = field(vector_message, "value");
  require(reflection(vector_message)->FieldSize(vector_message, vector_field) ==
                  1 &&
              reflection(vector_message)
                      ->GetRepeatedInt32(vector_message, vector_field, 0) == 3,
          "generic vector payload value/cap did not roundtrip");
  require(vector_event->states[0].truncations().size() == 1,
          "generic vector truncation metadata was lost");
  const auto generic_admitted = receiver.admitted_schemas();
  const auto generic_schema = std::find_if(generic_admitted.begin(),
      generic_admitted.end(), [](const auto &schema) {
        return schema.revision_id() ==
               context_schema_generated::generic_values_revision;
      });
  require(generic_schema != generic_admitted.end() &&
              ::tracer::compat::contains(
                  tracer::context_query::discover_field_paths(*generic_schema).paths, "value") &&
              tracer::context_query::query_field(vector_message, *generic_schema, "value") ==
                  "[int32:3]",
          "generic container root was not queried through its admitted schema");
  generic_payload::Object generic_object{17, "payload"};
  BoundedProtoWriter object_writer(generic_storage);
  EncodeBudget object_budget;
  require(
      encode_generic_payload_root(object_writer, generic_object, object_budget),
      "generic object payload encode failed");
  auto object_bytes = object_writer.finish();
  StateAttachmentView object_attachment{8, object_bytes};
  auto object_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&object_attachment, 1));
  require(bool(object_event), "generic object payload decode failed");
  const auto &object_root = *object_event->states[0].message();
  const auto &object_message =
      reflection(object_root)
          ->GetMessage(object_root, field(object_root, "value"));
  require(reflection(object_message)
                      ->GetInt32(object_message, field(object_message, "id")) ==
                  17 &&
              reflection(object_message)
                      ->GetString(object_message,
                                  field(object_message, "label")) == "payload",
          "generic recursive object payload did not roundtrip");

  // Unions, long double, 128-bit integers, wide enumerations, member pointers,
  // std::nullptr_t and a volatile scalar: the generated codec and the generated schema
  // agree, and the receiver admits the result (issue #181).
  register_schema<generic_payload::Scalars>(
      receiver, 10, context_schema_generated::generic_scalars_descriptor,
      context_schema_generated::generic_scalars_root,
      context_schema_generated::generic_scalars_state,
      context_schema_generated::generic_scalars_scope,
      context_schema_generated::generic_scalars_lineage,
      context_schema_generated::generic_scalars_roles,
      context_schema_generated::generic_scalars_role_count);
  generic_payload::Scalars scalars;
  std::array<std::byte, 2048> scalar_storage{};
  BoundedProtoWriter scalar_writer(scalar_storage);
  EncodeBudget scalar_budget;
  require(encode_generic_payload_root(scalar_writer, scalars, scalar_budget),
          "scalar record payload encode failed");
  auto scalar_bytes = scalar_writer.finish();
  StateAttachmentView scalar_attachment{10, scalar_bytes};
  auto scalar_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&scalar_attachment, 1));
  require(bool(scalar_event), "scalar record payload decode failed");
  const auto &scalar_root = *scalar_event->states[0].message();
  const auto &scalar_message =
      reflection(scalar_root)->GetMessage(scalar_root, field(scalar_root, "value"));
  const auto part = [&](const char *name) -> const google::protobuf::Message & {
    const auto *member = field(scalar_message, name);
    require(member && member->cpp_type() ==
                          google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE,
            name);
    return reflection(scalar_message)->GetMessage(scalar_message, member);
  };
  const auto text = [&](const google::protobuf::Message &m, const char *name) {
    return reflection(m)->GetString(m, field(m, name));
  };
  const auto raw = [](const auto &object, std::size_t size) {
    return std::string(reinterpret_cast<const char *>(&object), size);
  };
  const std::pair<const char *, int> unions[] = {{"number", 5}, {"__anonymous_union_0", 6}};
  for (const auto &[name, value] : unions) {
    const auto &opaque = part(name);
    require(field(opaque, "bytes")->type() ==
                    google::protobuf::FieldDescriptor::TYPE_BYTES &&
                text(opaque, "bytes") == raw(value, sizeof(value)) &&
                reflection(opaque)->GetUInt64(opaque, field(opaque, "size")) == sizeof(int) &&
                text(opaque, "active_member") == "unknown" &&
                text(opaque, "alternatives") == "int i; float f",
            "union is not its bytes, size, unknown active member and alternatives");
  }
  const auto &extended = part("extended");
#if __LDBL_MANT_DIG__ == 64
  require(text(extended, "format") == "x87-extended-80" &&
              text(extended, "bytes") == raw(scalars.extended, 10),
          "long double lost its extended-precision bytes");
#elif __LDBL_MANT_DIG__ == 113
  require(text(extended, "format") == "ieee-binary128" &&
              text(extended, "bytes") == raw(scalars.extended, 16),
          "long double lost its quadruple-precision bytes");
#endif
  const auto &wide = part("wide");
  require(reflection(wide)->GetUInt64(wide, field(wide, "low")) ==
                  static_cast<std::uint64_t>(scalars.wide) &&
              reflection(wide)->GetInt64(wide, field(wide, "high")) ==
                  static_cast<std::int64_t>(scalars.wide >> 64) &&
              reflection(wide)->GetInt64(wide, field(wide, "high")) < 0,
          "signed 128-bit integer was narrowed");
  const auto &uwide = part("uwide");
  require(reflection(uwide)->GetUInt64(uwide, field(uwide, "low")) == ~0ULL - 1 &&
              reflection(uwide)->GetUInt64(uwide, field(uwide, "high")) == ~0ULL,
          "unsigned 128-bit integer was narrowed");
  require(field(scalar_message, "big")->type() ==
                  google::protobuf::FieldDescriptor::TYPE_UINT64 &&
              reflection(scalar_message)->GetUInt64(scalar_message,
                                                    field(scalar_message, "big")) == ~0ULL &&
              field(scalar_message, "low")->type() ==
                  google::protobuf::FieldDescriptor::TYPE_INT64 &&
              reflection(scalar_message)->GetInt64(scalar_message,
                                                   field(scalar_message, "low")) ==
                  std::numeric_limits<std::int64_t>::min(),
          "wide enumeration lost its value, width or signedness");
  const auto &big_options = field(scalar_message, "big")->options().unknown_fields();
  bool named = false, listed = false;
  for (int i = 0; i < big_options.field_count(); ++i) {
    named |= big_options.field(i).number() == kEnumTypeOption &&
             big_options.field(i).length_delimited() == "generic_payload::Big";
    listed |= big_options.field(i).number() == kEnumeratorOption &&
              big_options.field(i).length_delimited() == "top=18446744073709551615";
  }
  require(named && listed, "wide enumeration lost its type or enumerators");
  std::ptrdiff_t member_words[2] = {};
  std::memcpy(member_words, &scalars.data, sizeof(scalars.data));
  const auto &data = part("data");
  require(text(data, "abi") == "itanium" &&
              !reflection(data)->GetBool(data, field(data, "null")) &&
              reflection(data)->GetInt64(data, field(data, "offset")) == member_words[0] &&
              member_words[0] > 0,
          "data member pointer is not its offset");
  const auto &no_data = part("no_data");
  require(reflection(no_data)->GetBool(no_data, field(no_data, "null")) &&
              reflection(no_data)->GetInt64(no_data, field(no_data, "offset")) == -1,
          "null data member pointer is not marked");
  std::memcpy(member_words, &scalars.function, sizeof(scalars.function));
  const auto &function = part("function");
  require(!reflection(function)->GetBool(function, field(function, "null")) &&
              !reflection(function)->GetBool(function, field(function, "is_virtual")) &&
              reflection(function)->GetUInt64(function, field(function, "address")) ==
                  static_cast<std::uint64_t>(member_words[0]) &&
              reflection(function)->GetUInt64(function, field(function, "address")) != 0 &&
              reflection(function)->GetInt64(function,
                                             field(function, "this_adjustment")) == 0,
          "member function pointer is not its address and adjustment");
  const auto &virtual_function = part("virtual_function");
  require(reflection(virtual_function)
                  ->GetBool(virtual_function, field(virtual_function, "is_virtual")) &&
              reflection(virtual_function)
                      ->GetUInt64(virtual_function, field(virtual_function, "address")) == 0 &&
              reflection(virtual_function)
                      ->GetUInt64(virtual_function,
                                  field(virtual_function, "vtable_offset")) % sizeof(void *) == 0,
          "virtual member function pointer is not a vtable offset");
  const auto &null = part("null");
  require(reflection(null)->GetBool(null, field(null, "null")),
          "std::nullptr_t is not an explicit null marker");
  require(reflection(scalar_message)->GetInt32(scalar_message,
                                               field(scalar_message, "counter")) == 7,
          "volatile scalar was not loaded");
  const auto *numbers = field(scalar_message, "numbers");
  require(reflection(scalar_message)->FieldSize(scalar_message, numbers) == 1,
          "container of unions lost an element");
  const auto &element =
      reflection(scalar_message)->GetRepeatedMessage(scalar_message, numbers, 0);
  require(text(element, "bytes") == raw(8, sizeof(int)) &&
              text(element, "alternatives") == "int i; float f",
          "union in a container lost its bytes or alternatives");

  // Value types of the standard library (issue #176): the generated codec reads each one
  // through its public interface, and the generated schema describes what it writes.
  register_schema<generic_payload::Standard>(
      receiver, 11, context_schema_generated::generic_standard_descriptor,
      context_schema_generated::generic_standard_root,
      context_schema_generated::generic_standard_state,
      context_schema_generated::generic_standard_scope,
      context_schema_generated::generic_standard_lineage,
      context_schema_generated::generic_standard_roles,
      context_schema_generated::generic_standard_role_count);
  generic_payload::Standard standard;
  std::array<std::byte, 4096> standard_storage{};
  BoundedProtoWriter standard_writer(standard_storage);
  EncodeBudget standard_budget;
  require(encode_generic_payload_root(standard_writer, standard, standard_budget),
          "standard value payload encode failed");
  auto standard_bytes = standard_writer.finish();
  StateAttachmentView standard_attachment{11, standard_bytes};
  auto standard_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&standard_attachment, 1));
  require(bool(standard_event), "standard value payload decode failed");
  const auto &standard_root = *standard_event->states[0].message();
  const auto &standard_message =
      reflection(standard_root)->GetMessage(standard_root, field(standard_root, "value"));
  const auto sub = [](const google::protobuf::Message &m,
                      const char *name) -> const google::protobuf::Message & {
    const auto *member = field(m, name);
    require(member && member->cpp_type() ==
                          google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE,
            name);
    return reflection(m)->GetMessage(m, member);
  };
  const auto std_part = [&](const char *name) -> const google::protobuf::Message & {
    return sub(standard_message, name);
  };
  const auto i64 = [](const google::protobuf::Message &m, const char *name) {
    return reflection(m)->GetInt64(m, field(m, name));
  };
  const auto u64 = [](const google::protobuf::Message &m, const char *name) {
    return reflection(m)->GetUInt64(m, field(m, name));
  };
  const auto i32 = [](const google::protobuf::Message &m, const char *name) {
    return reflection(m)->GetInt32(m, field(m, name));
  };
  const auto flag = [](const google::protobuf::Message &m, const char *name) {
    return reflection(m)->GetBool(m, field(m, name));
  };
  const auto str = [](const google::protobuf::Message &m, const char *name) {
    return reflection(m)->GetString(m, field(m, name));
  };
  const auto &elapsed = std_part("elapsed");
  require(i64(elapsed, "count") == -1500 && i64(elapsed, "period_num") == 1 &&
              i64(elapsed, "period_den") == 1000,
          "duration lost its count, its sign or its period");
  const auto &minutes = std_part("minutes");
  require(reflection(minutes)->GetDouble(minutes, field(minutes, "count")) == 2.5 &&
              i64(minutes, "period_num") == 60 && i64(minutes, "period_den") == 1,
          "duration lost its floating-point count or its period");
  const auto &wall = std_part("wall");
  const auto &wall_since = sub(wall, "time_since_epoch");
  using WallPeriod = std::chrono::system_clock::duration::period;
  require(str(wall, "clock") == "std::chrono::system_clock" &&
              i64(wall_since, "count") == standard.wall.time_since_epoch().count() &&
              i64(wall_since, "count") * WallPeriod::num == 100 * WallPeriod::den &&
              i64(wall_since, "period_num") == WallPeriod::num &&
              i64(wall_since, "period_den") == WallPeriod::den,
          "system clock time point is not its clock and the time since the epoch");
  const auto &steady = std_part("steady");
  require(str(steady, "clock") == "std::chrono::steady_clock" &&
              i64(sub(steady, "time_since_epoch"), "count") ==
                  standard.steady.time_since_epoch().count(),
          "steady clock time point does not name its clock");
  const auto &z = std_part("z");
  require(reflection(z)->GetDouble(z, field(z, "real")) == 1.0 &&
              reflection(z)->GetDouble(z, field(z, "imag")) == -2.0,
          "complex number lost a part");
  const auto &flags = std_part("flags");
  require(u64(flags, "size") == 16 && str(flags, "bytes") == std::string("\x05\x00", 2) &&
              u64(flags, "value") == 5,
          "bitset lost its size, its leading zeroes or its value");
  const auto &many = std_part("many");
  std::string many_bytes(17, '\0');
  many_bytes[0] = 1;
  many_bytes[8] = 1;
  many_bytes[16] = 2;
  require(u64(many, "size") == 130 && str(many, "bytes") == many_bytes &&
              field(many, "value") == nullptr,
          "bitset wider than 64 bits lost a bit");
  require(reflection(standard_message)->GetInt32(standard_message,
                                                 field(standard_message, "counter")) == 5 &&
              flag(standard_message, "ready") &&
              reflection(standard_message)
                      ->GetEnumValue(standard_message, field(standard_message, "mode")) == 1,
          "atomic was not loaded");
  const auto target_address = reinterpret_cast<std::uintptr_t>(&standard.target);
  require(u64(standard_message, "current") == target_address &&
              u64(standard_message, "ref") == target_address,
          "atomic pointer or reference wrapper is not the address it refers to");
  const auto &callback = std_part("callback");
  require(!flag(callback, "empty") && str(callback, "signature") == "int (int)" &&
              str(callback, "target_type") == "unavailable",
          "function wrapper is not reported as holding a target");
  const auto &nothing = std_part("nothing");
  require(flag(nothing, "empty") && str(nothing, "signature") == "void ()" &&
              str(nothing, "target_type").empty(),
          "empty function wrapper is not reported as empty");
  const auto &generic_error = std_part("error");
  require(i32(generic_error, "value") == static_cast<int>(std::errc::invalid_argument) &&
              str(generic_error, "category") == "generic" &&
              u64(generic_error, "category_address") ==
                  reinterpret_cast<std::uintptr_t>(&std::generic_category()),
          "error code lost its value or its category");
  const auto &system_error = std_part("system");
  require(i32(system_error, "value") == 5 && str(system_error, "category") == "system",
          "system error code lost its category");
  const auto &own_error = std_part("own");
  require(i32(own_error, "value") == 7 && str(own_error, "category") == "unknown" &&
              u64(own_error, "category_address") ==
                  reinterpret_cast<std::uintptr_t>(&generic_payload::own_category),
          "error code of a category of the program is not identified by its address");
  const auto &condition = std_part("condition");
  require(i32(condition, "value") == static_cast<int>(std::errc::timed_out) &&
              str(condition, "category") == "generic",
          "error condition lost its value or its category");
  require(flag(std_part("no_failure"), "null") && !flag(std_part("failure"), "null"),
          "exception pointer does not say whether it refers to an exception");
  const auto &nobody = std_part("nobody");
  const auto &owner = std_part("owner");
  require(!flag(nobody, "is_thread") && flag(owner, "is_thread") &&
              str(owner, "bytes") ==
                  std::string(reinterpret_cast<const char *>(&standard.owner),
                              sizeof(standard.owner)) &&
              str(owner, "bytes") != str(nobody, "bytes"),
          "thread id lost its identity");
  const auto optional_value = [&](const google::protobuf::Message &any, const char *name)
      -> const google::protobuf::Message & { return sub(any, name); };
  const auto &real = std_part("real");
  const auto &real_value = optional_value(real, "float_value");
  require(str(real, "kind") == "double" &&
              reflection(real_value)->GetDouble(real_value, field(real_value, "value")) == 1.5,
          "any of a double lost its value");
  require(!reflection(real)->HasField(real, field(real, "int_value")) &&
              !reflection(real)->HasField(real, field(real, "signed_value")),
          "any of a double has more than one value");
  const auto *history = field(standard_message, "history");
  require(reflection(standard_message)->FieldSize(standard_message, history) == 2 &&
              i64(reflection(standard_message)->GetRepeatedMessage(standard_message, history, 1),
                  "count") == -2,
          "container of durations lost an element");

  // Wide strings and views (issue #177): the code units come back exactly as stored, through
  // the generated codec and the generated schema.
  register_schema<generic_payload::Wide>(
      receiver, 12, context_schema_generated::generic_texts_descriptor,
      context_schema_generated::generic_texts_root,
      context_schema_generated::generic_texts_state,
      context_schema_generated::generic_texts_scope,
      context_schema_generated::generic_texts_lineage,
      context_schema_generated::generic_texts_roles,
      context_schema_generated::generic_texts_role_count);
  const generic_payload::Wide texts{};
  std::array<std::byte, 4096> wide_text_storage{};
  BoundedProtoWriter wide_text_writer(wide_text_storage);
  EncodeBudget wide_text_budget;
  require(encode_generic_payload_root(wide_text_writer, texts, wide_text_budget),
          "wide string record payload encode failed");
  auto wide_text_bytes = wide_text_writer.finish();
  StateAttachmentView wide_text_attachment{12, wide_text_bytes};
  auto wide_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&wide_text_attachment, 1));
  require(bool(wide_event), "wide string record payload decode failed");
  const auto &wide_root = *wide_event->states[0].message();
  const auto &wide_message =
      reflection(wide_root)->GetMessage(wide_root, field(wide_root, "value"));
  const auto units_of = [](const auto &string) {
    return std::string(reinterpret_cast<const char *>(string.data()),
                       string.size() * sizeof(string[0]));
  };
  // The four parts of one wide string.
  const auto wide_part = [&](const google::protobuf::Message &holder, const char *name,
                             const std::string &encoding, const std::string &units,
                             std::size_t unit_bytes, std::size_t count) {
    const auto *member = field(holder, name);
    require(member && member->cpp_type() == google::protobuf::FieldDescriptor::CPPTYPE_MESSAGE,
            name);
    const auto &part = reflection(holder)->GetMessage(holder, member);
    require(field(part, "units")->type() == google::protobuf::FieldDescriptor::TYPE_BYTES &&
                reflection(part)->GetString(part, field(part, "encoding")) == encoding &&
                reflection(part)->GetUInt64(part, field(part, "unit_bytes")) == unit_bytes &&
                reflection(part)->GetString(part, field(part, "units")) == units &&
                reflection(part)->GetUInt64(part, field(part, "size")) == count,
            name);
  };
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
  const std::string utf16 = "utf-16be", utf32 = "utf-32be";
#else
  const std::string utf16 = "utf-16le", utf32 = "utf-32le";
#endif
  const std::string wchar_encoding = sizeof(wchar_t) == 2 ? utf16 : utf32;
  wide_part(wide_message, "wide", wchar_encoding, units_of(texts.wide), sizeof(wchar_t),
            texts.wide.size());
  wide_part(wide_message, "ascii", utf16, units_of(texts.ascii), 2, 5);
  wide_part(wide_message, "bmp", utf16, units_of(texts.bmp), 2, texts.bmp.size());
  // A supplementary character is two units, and the size counts units, not characters.
  wide_part(wide_message, "supplementary", utf16, units_of(texts.supplementary), 2, 4);
  wide_part(wide_message, "with_nul", utf16, units_of(texts.with_nul), 2, 3);
  wide_part(wide_message, "empty", utf16, "", 2, 0);
  wide_part(wide_message, "high_surrogate", utf16, units_of(texts.high_surrogate), 2, 2);
  wide_part(wide_message, "low_surrogate", utf16, units_of(texts.low_surrogate), 2, 2);
  wide_part(wide_message, "supplementary32", utf32, units_of(texts.supplementary32), 4, 3);
  wide_part(wide_message, "invalid32", utf32, units_of(texts.invalid32), 4, 3);
  wide_part(wide_message, "view", utf16, units_of(texts.view), 2, texts.view.size());
  wide_part(wide_message, "wide_view", wchar_encoding,
            std::string(reinterpret_cast<const char *>(texts.wide_view.data()),
                        texts.wide_view.size() * sizeof(wchar_t)),
            sizeof(wchar_t), texts.wide_view.size());
  const auto *wide_many = field(wide_message, "many");
  require(reflection(wide_message)->FieldSize(wide_message, wide_many) == 2,
          "a vector of wide strings lost an element");
  {
    const auto &second = reflection(wide_message)->GetRepeatedMessage(wide_message, wide_many, 1);
    require(reflection(second)->GetString(second, field(second, "units")) ==
                    units_of(texts.many[1]) &&
                reflection(second)->GetUInt64(second, field(second, "size")) ==
                    texts.many[1].size(),
            "a wide string in a vector lost its units");
  }
  // The names a reader sees.
  const auto message_type = [&](const char *name) {
    return std::string(field(wide_message, name)->message_type()->name());
  };
  require(message_type("ascii") == message_type("bmp") &&
              message_type("ascii") != message_type("supplementary32") &&
              message_type("view") != message_type("ascii"),
          "wide strings of one type share a message, other types do not");

  // A limit counts the bytes of the code units, and a string over it fails the capture.
  {
    std::array<std::byte, 256> small_storage{};
    CaptureLimits small;
    small.string_bytes = 7;
    BoundedProtoWriter small_writer(small_storage, small);
    EncodeBudget small_budget;
    const std::u16string eight(4, u'x'); // 8 bytes: one over the limit
    require(!encode_value(small_writer, 1, eight, small_budget) &&
                small_writer.status() == CaptureStatus::string_exceeded,
            "a wide string over the string limit was captured");
    BoundedProtoWriter fits_writer(small_storage, small);
    const std::u16string three(3, u'x'); // 6 bytes
    require(encode_value(fits_writer, 1, three, small_budget) &&
                fits_writer.status() == CaptureStatus::ok,
            "a wide string within the string limit was refused");
    BoundedProtoWriter narrow_writer(small_storage, small);
    const std::u32string two(2, U'x'); // 8 bytes: the limit is in bytes, not units
    require(!encode_value(narrow_writer, 1, two, small_budget) &&
                narrow_writer.status() == CaptureStatus::string_exceeded,
            "the string limit counted code units, not bytes");
  }

  // Checked mode (a followed member): a string over the cap is cut at a whole code unit,
  // the cut is noted, `size` stays the length of the source, and no byte past the cut is read.
  struct CheckedRead {
    static std::vector<std::size_t> &sizes() {
      static std::vector<std::size_t> value;
      return value;
    }
    static std::string &scratch() {
      static std::string value;
      return value;
    }
    static const char *copy(const void *data, std::size_t size) noexcept {
      sizes().push_back(size);
      scratch().assign(static_cast<const char *>(data), size);
      return scratch().data();
    }
  };
  // The parts of the message that encode_value wrote as field 1.
  struct Written {
    std::string encoding, units;
    std::uint64_t unit_bytes = 0, size = 0;
  };
  const auto parse_written = [](std::vector<std::byte> bytes) {
    const auto *p = reinterpret_cast<const unsigned char *>(bytes.data());
    const auto *end = p + bytes.size();
    const auto varint = [&] {
      std::uint64_t value = 0;
      for (unsigned shift = 0; p < end; shift += 7) {
        const auto byte = *p++;
        value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
        if (!(byte & 0x80))
          break;
      }
      return value;
    };
    require(p < end && *p++ == 0x0a, "the string is not field 1");
    const auto length = varint();
    require(p + length == end, "the string message has the wrong length");
    Written parsed;
    while (p < end) {
      const auto tag = varint();
      if ((tag & 7) == 0) {
        auto &target = (tag >> 3) == 2 ? parsed.unit_bytes : parsed.size;
        target = varint();
      } else {
        const auto n = varint();
        auto &target = (tag >> 3) == 1 ? parsed.encoding : parsed.units;
        target.assign(reinterpret_cast<const char *>(p), n);
        p += n;
      }
    }
    return parsed;
  };
  const auto checked = [&](const auto &source, std::size_t cap) {
    std::vector<std::byte> storage(512);
    CaptureLimits limits;
    limits.string_bytes = cap;
    BoundedProtoWriter writer(storage, limits);
    EncodeBudget budget;
    budget.string_cap = cap;
    budget.copy = &CheckedRead::copy;
    CheckedRead::sizes().clear();
    const bool ok = encode_value(writer, 1, source, budget);
    require(ok && writer.status() == CaptureStatus::ok, "a checked wide string was refused");
    const auto bytes = writer.finish();
    struct Result {
      Written written;
      bool cut;
      std::vector<std::size_t> reads;
    };
    return Result{parse_written(std::vector<std::byte>(bytes.begin(), bytes.end())), budget.truncated,
                  CheckedRead::sizes()};
  };
  {
    // Five units of UTF-16, the last two a surrogate pair: "ab" + U+1F600 + "c" is 5 units.
    const std::u16string source = std::u16string(u"ab") + u"\U0001F600" + u"c";
    const auto whole = checked(source, 100);
    require(!whole.cut && whole.written.units == units_of(source) && whole.written.size == 5 &&
                whole.written.unit_bytes == 2,
            "a checked string within the cap was changed");
    // 6 bytes: "ab" and the high surrogate; the cap falls between the two halves of the pair.
    const auto between = checked(source, 6);
    require(between.cut && between.written.size == 5 &&
                between.written.units == units_of(source).substr(0, 6) &&
                between.reads == std::vector<std::size_t>{6},
            "a cut between the halves of a pair keeps whole units and reads nothing more");
    // 7 bytes: the cap falls in the middle of the code unit that follows.
    const auto inside = checked(source, 7);
    require(inside.cut && inside.written.size == 5 &&
                inside.written.units == units_of(source).substr(0, 6) &&
                inside.reads == std::vector<std::size_t>{6},
            "a cut inside a code unit keeps whole units and reads nothing more");
    const auto tiny = checked(source, 1);
    require(tiny.cut && tiny.written.units.empty() && tiny.written.size == 5 &&
                tiny.reads.size() <= 1 && (tiny.reads.empty() || tiny.reads[0] == 0),
            "a cap below one code unit keeps no bytes");
    const std::u32string source32 = U"a\U0001F600bc";
    const auto cut32 = checked(source32, 10);
    require(cut32.cut && cut32.written.size == 4 && cut32.written.unit_bytes == 4 &&
                cut32.written.units == units_of(source32).substr(0, 8) &&
                cut32.reads == std::vector<std::size_t>{8},
            "a cut in a UTF-32 string keeps whole units and reads nothing more");
    const auto view_cut = checked(std::u16string_view(source), 7);
    require(view_cut.cut && view_cut.written.units == units_of(source).substr(0, 6) &&
                view_cut.written.size == 5 && view_cut.reads == std::vector<std::size_t>{6},
            "a cut in a view keeps whole units");
    const auto exact = checked(source, 10);
    require(!exact.cut && exact.written.units == units_of(source),
            "a string that fills the cap exactly is not cut");
  }

  verify_standard_containers(receiver);

  demo::RequestState request;
  request.request_id = "request-42";
  request.items.push_back({"book", 2});
  auto &billing = request.services["billing"];
  billing.calls = 3;
  billing.durations_ms = {12.5, 8.0};
  request.failure = demo::Failure{-17, "declined"};
  std::array<std::byte, 256 * 1024> shared_slot_a{}, shared_slot_b{};
  EncodeBudget event_budget;
  Limits shared_event_limits;
  event_budget.max_items = 1;
  event_budget.truncation = &Limits::record;
  event_budget.truncation_context = &shared_event_limits;
  BoundedProtoWriter slot_a_writer(shared_slot_a);
  require(encode_state_payload(slot_a_writer, request, event_budget),
          "first shared-budget state slot failed");
  const auto first_slot_items = event_budget.items,
             first_slot_visits = event_budget.visits;
  BoundedProtoWriter slot_b_writer(shared_slot_b);
  require(encode_state_payload(slot_b_writer, request, event_budget),
          "second shared-budget state slot failed");
  require(event_budget.items > first_slot_items &&
              event_budget.visits > first_slot_visits,
          "state slot codec reset event-wide capture budgets");
  Limits limits;
  auto request_bytes = encode_root(request, limits);
  require(limits.truncations > 0 && limits.saw_billing,
          "nested map truncation metadata lost its typed string key");
  const std::array<CapturePathStep, 4> duration_path{
      {{CapturePathSelector::field_number, 3},
       {CapturePathSelector::string_key, 0, 0, false, "billing"},
       {CapturePathSelector::field_number, 2},
       {CapturePathSelector::field_number, 2}}};
  const CaptureLimitView duration_limit{duration_path, 2, 1};
  StateAttachmentView request_attachment{
      1, request_bytes, ::tracer::compat::span<const CaptureLimitView>(&duration_limit, 1)};
  auto request_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&request_attachment, 1));
  require(bool(request_event), "request event decode failed");
  const auto decoded_limits = request_event->states[0].truncations();
  require(decoded_limits.size() == 1 && decoded_limits[0].total_items == 2 &&
              decoded_limits[0].captured_items == 1 &&
              decoded_limits[0].path[1].selector ==
                  CapturePathSelector::string_key &&
              decoded_limits[0].path[1].string_value == "billing",
          "receiver did not retain typed truncation metadata");
  const auto &request_message = *request_event->states[0].message();
  const auto *request_id = field(request_message, "request_id");
  require(
      request_id &&
          reflection(request_message)->GetString(request_message, request_id) ==
              "request-42",
      "request scalar did not roundtrip");
  const auto *items = field(request_message, "items");
  require(items &&
              reflection(request_message)->FieldSize(request_message, items) ==
                  1,
          "request repeated item was not captured");
  const auto &item = reflection(request_message)
                         ->GetRepeatedMessage(request_message, items, 0);
  require(reflection(item)->GetString(item, field(item, "sku")) == "book" &&
              reflection(item)->GetUInt32(item, field(item, "quantity")) == 2,
          "nested request item did not roundtrip");
  const auto *services = field(request_message, "services");
  require(
      services &&
          reflection(request_message)->FieldSize(request_message, services) ==
              1,
      "request map entry missing");
  const auto &entry = reflection(request_message)
                          ->GetRepeatedMessage(request_message, services, 0);
  require(reflection(entry)->GetString(entry, field(entry, "key")) == "billing",
          "request map key did not roundtrip");
  const auto &service =
      reflection(entry)->GetMessage(entry, field(entry, "value"));
  require(reflection(service)->GetUInt64(service, field(service, "calls")) == 3,
          "nested map value did not roundtrip");
  const auto *durations = field(service, "durations_ms");
  require(reflection(service)->FieldSize(service, durations) == 1 &&
              reflection(service)->GetRepeatedDouble(service, durations, 0) ==
                  12.5,
          "nested vector cap was not enforced");
  const auto *failure = field(request_message, "failure");
  const auto &optional =
      reflection(request_message)->GetMessage(request_message, failure);
  const auto &failure_value =
      reflection(optional)->GetMessage(optional, field(optional, "value"));
  require(
      reflection(failure_value)
                  ->GetInt32(failure_value, field(failure_value, "code")) ==
              -17 &&
          reflection(failure_value)
                  ->GetString(failure_value, field(failure_value, "message")) ==
              "declined",
      "nested optional value did not roundtrip");

  catalog::CatalogState catalog_state;
  catalog_state.queues.push_back({"first", "omitted"});
  catalog_state.queues.push_back({"second"});
  catalog_state.ids = {4, 9};
  catalog_state.flags = {false, true};
  catalog::Nested nested;
  nested.mode = catalog::Mode::active;
  nested.fixed = {1.25, 2.5};
  catalog_state.values["tenant"][7] = nested;
  catalog_state.values["tenant"][8] = nested;
  Limits catalog_limits;
  auto catalog_bytes = encode_root(catalog_state, catalog_limits);
  require(catalog_limits.truncations >= 5 && catalog_limits.saw_unsigned_key,
          "catalog container caps or typed map keys were not reported");
  StateAttachmentView catalog_attachment{2, catalog_bytes};
  auto catalog_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&catalog_attachment, 1));
  require(bool(catalog_event), "catalog event decode failed");
  const auto &catalog_message = *catalog_event->states[0].message();
  const auto *queues = field(catalog_message, "queues");
  require(reflection(catalog_message)->FieldSize(catalog_message, queues) == 1,
          "deque cap did not select one entry");
  const auto &queue = reflection(catalog_message)
                          ->GetRepeatedMessage(catalog_message, queues, 0);
  require(reflection(queue)->FieldSize(queue, field(queue, "items")) == 1,
          "nested list cap did not select one entry");
  require(reflection(catalog_message)
                      ->FieldSize(catalog_message,
                                  field(catalog_message, "ids")) == 1 &&
              reflection(catalog_message)
                      ->FieldSize(catalog_message,
                                  field(catalog_message, "flags")) == 1,
          "set and unordered_set codecs did not roundtrip");
  const auto *values = field(catalog_message, "values");
  require(reflection(catalog_message)->FieldSize(catalog_message, values) == 1,
          "unordered_map cap did not select one entry");
  const auto &outer = reflection(catalog_message)
                          ->GetRepeatedMessage(catalog_message, values, 0);
  const auto *inner_value = field(outer, "value");
  require(reflection(outer)->FieldSize(outer, inner_value) == 1,
          "nested unordered_map cap did not select one entry");
  const auto &inner =
      reflection(outer)->GetRepeatedMessage(outer, inner_value, 0);
  const auto &optional_nested =
      reflection(inner)->GetMessage(inner, field(inner, "value"));
  const auto &nested_message =
      reflection(optional_nested)
          ->GetMessage(optional_nested, field(optional_nested, "value"));
  require(
      reflection(nested_message)
              ->GetEnumValue(nested_message, field(nested_message, "mode")) ==
          static_cast<int>(catalog::Mode::active),
      "enum did not roundtrip");
  require(reflection(nested_message)
                  ->FieldSize(nested_message, field(nested_message, "fixed")) ==
              1,
          "std::array cap did not select one value");

  history::State old_state;
  old_state.retained = 42;
  old_state.removed = "legacy";
  old_state.changed = -7;
  Limits history_limits;
  auto old_bytes = encode_root(old_state, history_limits);
  StateAttachmentView old_attachment{3, old_bytes};
  auto old_event =
      receiver.decode_event(::tracer::compat::span<const StateAttachmentView>(&old_attachment, 1));
  require(bool(old_event), "old revision decode failed");
  const auto &old_message = *old_event->states[0].message();
  require(field(old_message, "removed") &&
              reflection(old_message)
                      ->GetString(old_message, field(old_message, "removed")) ==
                  "legacy",
          "old revision field was not retained");
  require(field(old_message, "changed")->type() ==
                  google::protobuf::FieldDescriptor::TYPE_SINT32 &&
              reflection(old_message)
                      ->GetInt32(old_message, field(old_message, "changed")) ==
                  -7,
          "old revision type/value changed");
  std::array<std::byte, 32> newer_storage{};
  BoundedProtoWriter newer_writer(newer_storage);
  newer_writer.u64(1, 42);
  newer_writer.f64(2, 3.25);
  newer_writer.boolean(3, true);
  auto newer_bytes = newer_writer.finish();
  StateAttachmentView newer_attachment{4, newer_bytes};
  auto newer_event = receiver.decode_event(
      ::tracer::compat::span<const StateAttachmentView>(&newer_attachment, 1));
  require(bool(newer_event), "new revision decode failed");
  const auto &new_message = *newer_event->states[0].message();
  require(!field(new_message, "removed") && field(new_message, "added") &&
              reflection(new_message)
                  ->GetBool(new_message, field(new_message, "added")),
          "schema-absent fields were not kept absent");
  require(field(new_message, "changed")->type() ==
                  google::protobuf::FieldDescriptor::TYPE_DOUBLE &&
              reflection(new_message)
                      ->GetDouble(new_message, field(new_message, "changed")) ==
                  3.25,
          "changed field was not decoded with its original revision type");

  receiver.close_epoch();
  require(reflection(request_message)->GetString(request_message, request_id) ==
              "request-42",
          "decoded wrapper lost its schema lease after epoch close");
}
