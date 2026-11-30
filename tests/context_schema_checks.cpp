#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>
#include <google/protobuf/io/coded_stream.h>

#include <clang/AST/RecursiveASTVisitor.h>
#include <clang/Frontend/ASTUnit.h>
#include <clang/Tooling/Tooling.h>

#include "context_codec.hpp"
#include "context_receiver.hpp"
#include "context_test_config.hpp"
#include "tracer/compat.hpp"
#include "snapshot_members.hpp"

void verify_context_schema_roundtrip();

namespace {
// A string whose allocator is its own: a captured map may be keyed by it (issue #174).
template <class T> struct KeyAllocator {
  using value_type = T;
  KeyAllocator() = default;
  template <class U> KeyAllocator(const KeyAllocator<U> &) {}
  T *allocate(std::size_t count) { return std::allocator<T>().allocate(count); }
  void deallocate(T *pointer, std::size_t count) { std::allocator<T>().deallocate(pointer, count); }
  template <class U> bool operator==(const KeyAllocator<U> &) const { return true; }
  template <class U> bool operator!=(const KeyAllocator<U> &) const { return false; }
};
using AllocatedKey = std::basic_string<char, std::char_traits<char>, KeyAllocator<char>>;
} // namespace

namespace {
struct SchemaRecordFinder final
    : clang::RecursiveASTVisitor<SchemaRecordFinder> {
  std::string name;
  const clang::CXXRecordDecl *record = nullptr;
  bool VisitCXXRecordDecl(clang::CXXRecordDecl *r) {
    if (r->isThisDeclarationADefinition() &&
        r->getQualifiedNameAsString() == name)
      record = r;
    return true;
  }
};
// The name the schema emitter gives the message of a C++ type.
std::string ident_for_test(std::string_view text) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  std::ostringstream out;
  out << "M_" << std::hex << hash;
  return out.str();
}
struct SchemaAliasFinder final : clang::RecursiveASTVisitor<SchemaAliasFinder> {
  std::string name;
  const clang::TypeAliasDecl *alias = nullptr;
  bool VisitTypeAliasDecl(clang::TypeAliasDecl *candidate) {
    if (candidate->getNameAsString() == name)
      alias = candidate;
    return true;
  }
};
} // namespace

namespace tracer::context_engine {
// A member capture leaves out keeps its field number, in the descriptor and in the
// generated codec, for both ways of reading members.
void verify_partial_schema(const std::vector<std::string> &arguments) {
  const std::string source = R"cpp(
#include <cstdint>
#include <mutex>
#include <vector>
namespace partial {
using Raw = std::mutex;
struct First  { Raw raw; int b = 22; int c = 33; };
struct Middle { int a = 11; Raw raw; int c = 33; };
struct Last   { int a = 11; int b = 22; Raw raw; };
struct Two    { Raw one; int keep = 1; Raw two; };
struct Nothing { Raw only; };
struct Nested { int tag = 4; Middle inner; };
struct Anons { struct { int a; float b; }; struct { int c; float d; }; struct { int e; float f; }; int g = 9; };
struct AnonMutex { struct { int a = 1; Raw m; int b = 2; }; int z = 3; };
struct Bits { int : 3; int : 4; int : 5; int x = 1; };
struct Base { Raw m; };
struct Derived : Base { int m = 6; };
struct Early { int m = 7; };
struct Late : Early { Raw m; };
struct L { Raw lock; };
struct R { Raw lock; };
struct Both : L, R { int own = 3; };
struct Tree { int v = 1; Raw m; std::vector<Tree> kids; };
}
)cpp";
  auto ast = clang::tooling::buildASTFromCodeWithArgs(
      source, arguments, "partial-schema-fixture.cc");
  if (!ast || ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("partial schema fixture failed to parse");
  struct Expected {
    const char *name;
    std::vector<std::pair<std::string, std::uint32_t>> kept;
    std::vector<std::uint32_t> left_out;
    // Source text that must come before the matching one in the generated codec.
    std::vector<std::string> order;
  };
  const std::vector<Expected> cases{
      {"First", {{"b", 2}, {"c", 3}}, {1}, {"++field_number;", "value.b", "value.c"}},
      {"Middle", {{"a", 1}, {"c", 3}}, {2}, {"value.a", "++field_number;", "value.c"}},
      {"Last", {{"a", 1}, {"b", 2}}, {3}, {"value.a", "value.b", "++field_number;"}},
      {"Two", {{"keep", 2}}, {1, 3}, {"++field_number;", "value.keep", "++field_number;"}},
  };
  // Names in one message are unique across what is captured and what is left out.
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    struct Naming {
      const char *record;
      std::vector<std::string> kept, left_out;
    };
    const bool direct = access == CodecAccess::public_members;
    const std::vector<Naming> naming{
        // A retained state leaves them out; a snapshot captures each as a message of its own.
        {"Anons",
         direct ? std::vector<std::string>{"g"}
                : std::vector<std::string>{"__anonymous_struct_0", "__anonymous_struct_1",
                                           "__anonymous_struct_2", "g"},
         direct ? std::vector<std::string>{"(anonymous struct #1)", "(anonymous struct #2)",
                                           "(anonymous struct #3)"}
                : std::vector<std::string>{}},
        // An unnamed bit-field is only left out when members are read publicly.
        {"Bits", {"x"},
         direct ? std::vector<std::string>{"(unnamed bit-field #1)", "(unnamed bit-field #2)",
                                           "(unnamed bit-field #3)"}
                : std::vector<std::string>{}},
        // The member that is captured keeps its name; the one left out names its owner.
        {"Derived", {"m"}, {"partial::Base::m"}},
        {"Late", {"m"}, {"partial::Late::m"}},
        {"Both", {"own"}, {"partial::L::lock", "partial::R::lock"}},
    };
    for (const auto &expected : naming) {
      SchemaRecordFinder finder;
      finder.name = std::string("partial::") + expected.record;
      finder.TraverseDecl(ast->getASTContext().getTranslationUnitDecl());
      assert(finder.record);
      const auto type = clang::QualType(finder.record->getTypeForDecl(), 0);
      StateFamilyKey family;
      family.source_lineage_id[0] = 0x53;
      family.cpp_state_type = finder.name;
      family.cpp_scope_type = "partial::Scope";
      CapturePlan plan;
      SnapshotFieldSelection selection;
      selection.plan = &plan;
      const auto schema =
          build_payload_schema(ast->getASTContext(), type, family, {}, access, selection);
      if (!schema)
        throw std::runtime_error("partial naming schema failed: " + schema.error);
      const auto &message = *schema.record->root->fields[0].message;
      std::vector<std::string> kept, left_out;
      for (const auto &field : message.fields)
        kept.push_back(field.name);
      for (const auto &item : message.unavailable)
        left_out.push_back(item.name);
      if (kept != expected.kept || left_out != expected.left_out)
        throw std::runtime_error(std::string("unexpected member names in ") + expected.record);
      std::set<std::string> distinct(kept.begin(), kept.end());
      distinct.insert(left_out.begin(), left_out.end());
      assert(distinct.size() == kept.size() + left_out.size());
      // The owner is the record that declares the member, whatever the message is.
      const std::string name = expected.record;
      for (const auto &item : message.unavailable) {
        assert(!item.owner.empty());
        if (name == "Derived")
          assert(item.owner == "partial::Base");
        if (name == "Both")
          assert(item.owner + "::lock" == item.name);
        if (name == "Anons")
          assert(direct && item.owner == "partial::Anons");
      }
      const auto codec = render_payload_codec_source(ast->getASTContext(), type, access, selection);
      if (!codec)
        throw std::runtime_error("partial naming codec failed: " + codec.error);
      auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
          "#include \"context_codec.hpp\"\n" + source + codec.source, arguments,
          "partial-naming-codec-fixture.cc");
      if (!codec_ast || codec_ast->getDiagnostics().hasErrorOccurred())
        throw std::runtime_error("generated partial naming codec did not compile");
    }
  }
  {
    // A member left out of an anonymous struct is left out of its message, whose members are
    // numbered from 1 again; the codec skips the number inside the nested message.
    SchemaRecordFinder finder;
    finder.name = "partial::AnonMutex";
    finder.TraverseDecl(ast->getASTContext().getTranslationUnitDecl());
    assert(finder.record);
    const auto type = clang::QualType(finder.record->getTypeForDecl(), 0);
    StateFamilyKey family;
    family.source_lineage_id[0] = 0x55;
    family.cpp_state_type = finder.name;
    family.cpp_scope_type = "partial::Scope";
    CapturePlan plan;
    SnapshotFieldSelection selection;
    selection.plan = &plan;
    const auto schema = build_payload_schema(ast->getASTContext(), type, family, {},
                                             CodecAccess::snapshot_members, selection);
    if (!schema)
      throw std::runtime_error("anonymous struct partial schema failed: " + schema.error);
    const auto &outer = *schema.record->root->fields[0].message;
    if (outer.fields.size() != 2 || outer.fields[0].name != "__anonymous_struct_0" ||
        outer.fields[0].number != 1 || outer.fields[1].name != "z" || outer.fields[1].number != 2 ||
        !outer.unavailable.empty())
      throw std::runtime_error("anonymous struct owner has unexpected members");
    const auto &inner = *outer.fields[0].message;
    if (inner.cpp_type != "partial::AnonMutex::(anonymous struct #0)" || inner.fields.size() != 2 ||
        inner.fields[0].number != 1 || inner.fields[1].name != "b" || inner.fields[1].number != 3 ||
        inner.unavailable.size() != 1 || inner.unavailable[0].name != "m" ||
        inner.unavailable[0].number != 2 ||
        inner.unavailable[0].owner != "partial::AnonMutex::(anonymous struct #0)")
      throw std::runtime_error("anonymous struct message has unexpected members");
    const auto codec = render_payload_codec_source(ast->getASTContext(), type,
                                                   CodecAccess::snapshot_members, selection);
    if (!codec || codec.source.find("++field_number_0;") == std::string::npos)
      throw std::runtime_error("anonymous struct codec does not skip the member: " + codec.error);
    auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + source + codec.source, arguments,
        "partial-anonymous-codec-fixture.cc");
    if (!codec_ast || codec_ast->getDiagnostics().hasErrorOccurred())
      throw std::runtime_error("generated anonymous struct codec did not compile");
  }
  // A record that contains itself is partial at every level: the inner occurrence refers
  // back to the one message, which lists the member left out and keeps its numbers.
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    SchemaRecordFinder finder;
    finder.name = "partial::Tree";
    finder.TraverseDecl(ast->getASTContext().getTranslationUnitDecl());
    assert(finder.record);
    const auto type = clang::QualType(finder.record->getTypeForDecl(), 0);
    StateFamilyKey family;
    family.source_lineage_id[0] = 0x54;
    family.cpp_state_type = finder.name;
    family.cpp_scope_type = "partial::Scope";
    CapturePlan plan;
    SnapshotFieldSelection selection;
    selection.plan = &plan;
    const auto schema = build_payload_schema(ast->getASTContext(), type, family, {}, access,
                                             selection, SchemaRecursion::allow);
    if (!schema)
      throw std::runtime_error("recursive partial schema failed: " + schema.error);
    assert(!plan.conflict);
    const auto &tree = schema.record->root->fields[0].message;
    assert(tree && tree->fields.size() == 2 && tree->unavailable.size() == 1);
    assert(tree->fields[0].name == "v" && tree->fields[0].number == 1);
    assert(tree->fields[1].name == "kids" && tree->fields[1].number == 3);
    assert(tree->unavailable[0].name == "m" && tree->unavailable[0].number == 2);
    // The element of kids is the very message that was described, not a copy.
    assert(tree->fields[1].value && !tree->fields[1].value->message &&
           tree->fields[1].value->recursive.lock() == tree);
    const auto codec = render_payload_codec_source(ast->getASTContext(), type, access, selection,
                                                   SchemaRecursion::allow);
    if (!codec)
      throw std::runtime_error("recursive partial codec failed: " + codec.error);
    const auto first = codec.source.find("value.v"), skipped = codec.source.find("++field_number;"),
               last = codec.source.find("value.kids");
    assert(first != std::string::npos && first < skipped && skipped < last);
    assert(codec.source.find("++field_number;", skipped + 1) == std::string::npos);
    auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + source + codec.source, arguments,
        "partial-recursive-codec-fixture.cc");
    if (!codec_ast || codec_ast->getDiagnostics().hasErrorOccurred())
      throw std::runtime_error("generated recursive partial codec did not compile");
  }
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    for (const auto &expected : cases) {
      SchemaRecordFinder finder;
      finder.name = std::string("partial::") + expected.name;
      finder.TraverseDecl(ast->getASTContext().getTranslationUnitDecl());
      assert(finder.record);
      const auto type = clang::QualType(finder.record->getTypeForDecl(), 0);
      StateFamilyKey family;
      family.source_lineage_id[0] = 0x51;
      family.cpp_state_type = finder.name;
      family.cpp_scope_type = "partial::Scope";
      // Without a plan the whole value fails, with the old text.
      const auto whole = build_payload_schema(ast->getASTContext(), type, family, {}, access);
      assert(!whole &&
             whole.error.find("unsupported standard type: std::mutex") != std::string::npos);
      CapturePlan plan;
      SnapshotFieldSelection selection;
      selection.plan = &plan;
      for (int round = 0; round < 2; ++round) { // A second schema agrees with the first.
        const auto schema =
            build_payload_schema(ast->getASTContext(), type, family, {}, access, selection);
        if (!schema)
          throw std::runtime_error("partial schema failed: " + schema.error);
        assert(!plan.conflict);
        assert(schema.record->root->fields.size() == 1 && schema.record->root->fields[0].message);
        const auto &message = *schema.record->root->fields[0].message;
        assert(message.fields.size() == expected.kept.size());
        for (std::size_t i = 0; i < expected.kept.size(); ++i) {
          assert(message.fields[i].name == expected.kept[i].first);
          assert(message.fields[i].number == expected.kept[i].second);
        }
        assert(message.unavailable.size() == expected.left_out.size());
        for (std::size_t i = 0; i < expected.left_out.size(); ++i) {
          assert(message.unavailable[i].number == expected.left_out[i]);
          assert(message.unavailable[i].cpp_type == "std::mutex");
          assert(message.unavailable[i].reason.find("unsupported standard type: std::mutex") !=
                 std::string::npos);
        }
        if (std::string(expected.name) == "Two")
          assert(message.unavailable[0].name == "one" && message.unavailable[1].name == "two");
        else
          assert(message.unavailable[0].name == "raw");
      }
      const auto codec = render_payload_codec_source(ast->getASTContext(), type, access, selection);
      if (!codec)
        throw std::runtime_error("partial codec failed: " + codec.error);
      std::size_t at = 0;
      for (const auto &part : expected.order) {
        const auto found = codec.source.find(part, at);
        assert(found != std::string::npos);
        at = found + part.size();
      }
      // The same count of skipped numbers the descriptor leaves out.
      std::size_t skipped = 0;
      for (auto found = codec.source.find("++field_number;"); found != std::string::npos;
           found = codec.source.find("++field_number;", found + 1))
        ++skipped;
      assert(skipped == expected.left_out.size());
      auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
          "#include \"context_codec.hpp\"\n" + source + codec.source, arguments,
          "partial-codec-fixture.cc");
      if (!codec_ast || codec_ast->getDiagnostics().hasErrorOccurred())
        throw std::runtime_error("generated partial codec did not compile");
    }
    // A record that captures nothing is still a schema; the caller decides what that means.
    SchemaRecordFinder nothing;
    nothing.name = "partial::Nothing";
    nothing.TraverseDecl(ast->getASTContext().getTranslationUnitDecl());
    assert(nothing.record);
    StateFamilyKey family;
    family.source_lineage_id[0] = 0x52;
    family.cpp_state_type = "partial::Nothing";
    family.cpp_scope_type = "partial::Scope";
    CapturePlan plan;
    SnapshotFieldSelection selection;
    selection.plan = &plan;
    const auto schema = build_payload_schema(
        ast->getASTContext(), clang::QualType(nothing.record->getTypeForDecl(), 0), family, {},
        access, selection);
    assert(schema && schema.record->root->fields[0].message->fields.empty() &&
           schema.record->root->fields[0].message->unavailable.size() == 1);
    // A nested record is partial in its own right and does not shift its parent's numbers.
    SchemaRecordFinder nested;
    nested.name = "partial::Nested";
    nested.TraverseDecl(ast->getASTContext().getTranslationUnitDecl());
    assert(nested.record);
    family.cpp_state_type = "partial::Nested";
    CapturePlan nested_plan;
    selection.plan = &nested_plan;
    const auto nested_schema = build_payload_schema(
        ast->getASTContext(), clang::QualType(nested.record->getTypeForDecl(), 0), family, {},
        access, selection);
    assert(nested_schema);
    const auto &outer = *nested_schema.record->root->fields[0].message;
    assert(outer.fields.size() == 2 && outer.fields[1].number == 2 && outer.unavailable.empty());
    assert(outer.fields[1].message && outer.fields[1].message->unavailable.size() == 1 &&
           outer.fields[1].message->unavailable[0].number == 2);
  }
}

// A base the record holds more than once (issue #179): the descriptor and the generated codec
// walk the same subobjects, so their field numbers agree, for both ways of reading members.
void verify_repeated_base_schema(const std::vector<std::string> &arguments) {
  const std::string source = R"cpp(
#include <cstdint>
#include <mutex>
namespace repeated {
struct DBase { int b = 0; };
struct DLeft : DBase { DLeft() { b = 11; } };
struct DRight : DBase { DRight() { b = 22; } };
struct Diamond3 : DLeft, DRight { int own = 33; };
struct VBase { int v = 7; };
struct VLeft : virtual VBase { int l = 11; };
struct VRight : virtual VBase { int r = 22; };
struct VDiamond : VLeft, VRight { int own = 33; };
struct MLeft : virtual DBase { MLeft() { b = 44; } };
struct Mixed : MLeft, DLeft { int own = 55; };
struct DMid : DLeft { DMid() { b = 99; } int m = 5; };
struct Deep4 : DMid, Diamond3 { int own2 = 77; };
struct HoldsDiamond { int pre = 1; Diamond3 d; int post = 2; };
struct MBase { std::mutex m; int k = 1; };
struct ML : MBase {};
struct MR : MBase {};
struct MDiamond : ML, MR { int own = 3; };
}
)cpp";
  auto ast = clang::tooling::buildASTFromCodeWithArgs(
      source, arguments, "repeated-base-schema-fixture.cc");
  if (!ast || ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("repeated base schema fixture failed to parse");
  using Fields = std::vector<std::pair<std::string, std::uint32_t>>;
  struct Expected {
    const char *record;
    Fields fields;
    // Source text that comes in this order in the codec of the record.
    std::vector<std::string> order_direct, order_snapshot;
  };
  const Fields diamond3{{"repeated::DLeft::DBase::b", 1}, {"repeated::DRight::DBase::b", 2},
                        {"own", 3}};
  const std::vector<Expected> cases{
      {"Diamond3", diamond3,
       {"static_cast<const ::repeated::DLeft&>(value)", "static_cast<const ::repeated::DRight&>(value)",
        "value.own"},
       {"((const ::repeated::DLeft&)value)", "((const ::repeated::DRight&)value)", "value.own"}},
      // The virtual base is one subobject: it keeps its plain name and is written once.
      {"VDiamond", {{"v", 1}, {"l", 2}, {"r", 3}, {"own", 4}},
       {"static_cast<const ::repeated::VBase&>", "static_cast<const ::repeated::VRight&>(value)",
        "value.own"},
       {"((const ::repeated::VBase&)", "((const ::repeated::VRight&)value)", "value.own"}},
      // A virtual base and a non-virtual one of the same record are two subobjects.
      {"Mixed", {{"repeated::MLeft::DBase::b", 1}, {"repeated::DLeft::DBase::b", 2}, {"own", 3}},
       {"static_cast<const ::repeated::MLeft&>(value)", "static_cast<const ::repeated::DLeft&>(value)",
        "value.own"},
       {"((const ::repeated::MLeft&)value)", "((const ::repeated::DLeft&)value)", "value.own"}},
      {"Deep4",
       {{"repeated::DMid::DLeft::DBase::b", 1},
        {"m", 2},
        {"repeated::Diamond3::DLeft::DBase::b", 3},
        {"repeated::Diamond3::DRight::DBase::b", 4},
        {"own", 5},
        {"own2", 6}},
       {"static_cast<const ::repeated::DMid&>(value)", "static_cast<const ::repeated::Diamond3&>(value)",
        "value.own2"},
       {"((const ::repeated::DMid&)value)", "((const ::repeated::Diamond3&)value)", "value.own2"}},
      {"HoldsDiamond", {{"pre", 1}, {"d", 2}, {"post", 3}},
       {"value.pre", "value.d", "value.post"}, {"value.pre", "value.d", "value.post"}},
  };
  const auto find_record = [&](const std::string &name) {
    SchemaRecordFinder finder;
    finder.name = "repeated::" + name;
    finder.TraverseDecl(ast->getASTContext().getTranslationUnitDecl());
    assert(finder.record);
    return finder.record;
  };
  const auto count_of = [](const std::string &text, const std::string &part) {
    std::size_t count = 0;
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1))
      ++count;
    return count;
  };
  // What the codec of one record writes: its own body, up to the end of the function.
  const auto body_of = [](const std::string &source, const std::string &record) {
    const auto head = "Codec<::repeated::" + record + ">::write_fields(";
    const auto start = source.find("inline bool " + head);
    assert(start != std::string::npos);
    return source.substr(start, source.find("return true;", start) - start);
  };
  const auto compiles = [&](const std::string &generated, const char *name) {
    auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + source + generated, arguments,
        std::string("repeated-base-") + name + "-codec-fixture.cc");
    if (!codec_ast || codec_ast->getDiagnostics().hasErrorOccurred())
      throw std::runtime_error(std::string("generated codec did not compile: ") + name);
  };
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    const bool direct = access == CodecAccess::public_members;
    for (const auto &expected : cases) {
      const auto *record = find_record(expected.record);
      const auto type = clang::QualType(record->getTypeForDecl(), 0);
      StateFamilyKey family;
      family.source_lineage_id[0] = 0x61;
      family.cpp_state_type = std::string("repeated::") + expected.record;
      family.cpp_scope_type = "repeated::Scope";
      const auto schema = build_payload_schema(ast->getASTContext(), type, family, {}, access);
      if (!schema)
        throw std::runtime_error(std::string("repeated base schema failed: ") + expected.record +
                                 ": " + schema.error);
      const auto &message = *schema.record->root->fields[0].message;
      if (message.fields.size() != expected.fields.size())
        throw std::runtime_error(std::string("unexpected field count in ") + expected.record);
      for (std::size_t i = 0; i < expected.fields.size(); ++i)
        if (message.fields[i].name != expected.fields[i].first ||
            message.fields[i].number != expected.fields[i].second)
          throw std::runtime_error(std::string("unexpected field ") + message.fields[i].name +
                                   " in " + expected.record);
      const auto codec = render_payload_codec_source(ast->getASTContext(), type, access, {});
      if (!codec)
        throw std::runtime_error(std::string("repeated base codec failed: ") + expected.record +
                                 ": " + codec.error);
      assert(codec.error.find("repeated non-virtual") == std::string::npos);
      const auto body = body_of(codec.source, expected.record);
      assert(count_of(body, "field_number++") == expected.fields.size());
      std::size_t at = 0;
      for (const auto &part : direct ? expected.order_direct : expected.order_snapshot) {
        const auto found = body.find(part, at);
        if (found == std::string::npos)
          throw std::runtime_error("codec of " + std::string(expected.record) + " lacks " + part);
        at = found + part.size();
      }
      compiles(codec.source, expected.record);
    }
    // The record that holds a diamond keeps its own numbers, and the diamond its own.
    {
      const auto type = clang::QualType(find_record("HoldsDiamond")->getTypeForDecl(), 0);
      StateFamilyKey family;
      family.source_lineage_id[0] = 0x62;
      family.cpp_state_type = "repeated::HoldsDiamond";
      family.cpp_scope_type = "repeated::Scope";
      const auto schema = build_payload_schema(ast->getASTContext(), type, family, {}, access);
      assert(schema);
      const auto &held = schema.record->root->fields[0].message->fields[1].message;
      assert(held && held->fields.size() == diamond3.size());
      for (std::size_t i = 0; i < diamond3.size(); ++i)
        assert(held->fields[i].name == diamond3[i].first && held->fields[i].number == diamond3[i].second);
      const auto codec = render_payload_codec_source(ast->getASTContext(), type, access, {});
      assert(codec);
      assert(count_of(body_of(codec.source, "Diamond3"), "field_number++") == diamond3.size());
    }
    // Members left out inside a repeated base are named by the path, and keep their numbers.
    {
      const auto type = clang::QualType(find_record("MDiamond")->getTypeForDecl(), 0);
      StateFamilyKey family;
      family.source_lineage_id[0] = 0x63;
      family.cpp_state_type = "repeated::MDiamond";
      family.cpp_scope_type = "repeated::Scope";
      CapturePlan plan;
      SnapshotFieldSelection selection;
      selection.plan = &plan;
      const auto schema =
          build_payload_schema(ast->getASTContext(), type, family, {}, access, selection);
      if (!schema)
        throw std::runtime_error("repeated base partial schema failed: " + schema.error);
      assert(!plan.conflict);
      const auto &message = *schema.record->root->fields[0].message;
      const Fields kept{{"repeated::ML::MBase::k", 2}, {"repeated::MR::MBase::k", 4}, {"own", 5}};
      assert(message.fields.size() == kept.size());
      for (std::size_t i = 0; i < kept.size(); ++i)
        assert(message.fields[i].name == kept[i].first && message.fields[i].number == kept[i].second);
      assert(message.unavailable.size() == 2);
      assert(message.unavailable[0].name == "repeated::ML::MBase::m" &&
             message.unavailable[0].owner == "repeated::ML::MBase" &&
             message.unavailable[0].number == 1);
      assert(message.unavailable[1].name == "repeated::MR::MBase::m" &&
             message.unavailable[1].owner == "repeated::MR::MBase" &&
             message.unavailable[1].number == 3);
      const auto codec = render_payload_codec_source(ast->getASTContext(), type, access, selection);
      if (!codec)
        throw std::runtime_error("repeated base partial codec failed: " + codec.error);
      const auto body = body_of(codec.source, "MDiamond");
      assert(count_of(body, "field_number++") == kept.size());
      assert(count_of(body, "++field_number;") == 2);
      const auto skipped = body.find("++field_number;");
      assert(skipped < body.find("field_number++") && body.find("value.own") > skipped);
      compiles(codec.source, "MDiamond");
    }
  }
}

namespace {
// Records that contain themselves (issue #180): admitted only where the caller
// asks for it, described as a finite graph, and encoded by codecs that call
// each other.
void verify_recursive_schema(const std::vector<std::string> &arguments) {
  std::ifstream fixture(TRACER_TEST_SOURCE_DIR "/tests/fixtures/snapshot_recursive.hpp");
  const std::string source{std::istreambuf_iterator<char>(fixture), {}};
  const std::string extra = R"cpp(
#include <filesystem>
#include "tracer/context.hpp"
namespace recursive_fixture {
struct WithPath { std::filesystem::path path; };
struct Scope {};
struct RecursiveState : tracer::shared_state<Scope> { std::vector<TreeNode> nodes; };
}
)cpp";
  auto ast = clang::tooling::buildASTFromCodeWithArgs(source + extra, arguments,
                                                      "recursive-schema-fixture.cc");
  if (!ast || ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("recursive schema fixture failed to parse");
  auto &context = ast->getASTContext();
  const auto record = [&](const std::string &name) {
    SchemaRecordFinder finder;
    finder.name = "recursive_fixture::" + name;
    finder.TraverseDecl(context.getTranslationUnitDecl());
    if (!finder.record)
      throw std::runtime_error("recursive fixture record not found: " + name);
    return finder.record;
  };
  const auto family = [](const std::string &name) {
    StateFamilyKey key;
    key.source_lineage_id[0] = 0x18;
    key.cpp_state_type = "recursive_fixture::" + name;
    key.cpp_scope_type = "tracer::EventValueSnapshot";
    return key;
  };
  const auto type = [&](const std::string &name) {
    return clang::QualType(record(name)->getTypeForDecl(), 0);
  };
  const std::string rejected_text = "recursive/cyclic state schema is unsupported: ";
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    // Without the option a record that contains itself is still refused.
    const auto rejected = build_payload_schema(context, type("TreeNode"), family("TreeNode"), {},
                                               access);
    if (rejected || rejected.error != rejected_text + "recursive_fixture::TreeNode")
      throw std::runtime_error("a recursive record was admitted without the option: " +
                               rejected.error);
    if (render_payload_codec_source(context, type("TreeNode"), access))
      throw std::runtime_error("a recursive codec was generated without the option");
    const auto schema = build_payload_schema(context, type("TreeNode"), family("TreeNode"), {},
                                             access, {}, SchemaRecursion::allow);
    if (!schema)
      throw std::runtime_error("a recursive record was refused: " + schema.error);
    const auto &tree = schema.record->root->fields[0].message;
    if (!tree || tree->fields.size() != 3 || tree->fields[2].kind != SchemaKind::vector ||
        !tree->fields[2].value || tree->fields[2].value->message ||
        tree->fields[2].value->recursive.lock() != tree ||
        tree->fields[2].value->record() != tree)
      throw std::runtime_error("the inner record does not refer back to the outer one");
    // The reference does not own the record: the schema is released with its root.
    std::weak_ptr<const SchemaMessage> watched = tree;
    if (watched.use_count() != 1)
      throw std::runtime_error("a recursive schema owns itself");
    if (schema.record->container_roles != std::vector<std::string>{"1.3=vector"})
      throw std::runtime_error("the roles of a recursive record are not listed once");
    google::protobuf::FileDescriptorSet set;
    google::protobuf::DescriptorPool pool;
    if (!set.ParseFromString(schema.record->descriptor_set) || set.file_size() != 1 ||
        !pool.BuildFile(set.file(0)))
      throw std::runtime_error("the descriptor of a recursive record is invalid");
    const auto *root = pool.FindMessageTypeByName(schema.record->root_type);
    const auto *node = root ? root->field(0)->message_type() : nullptr;
    if (!node || node->field_count() != 3 || node->field(2)->message_type() != node)
      throw std::runtime_error("a recursive record does not name its own descriptor");
    std::shared_ptr<const SchemaRecord> revision = schema.record;
    const std::array<std::string_view, 5> path{"value", "kids", "kids", "kids", "name"};
    const auto found = query_field_path(
        ::tracer::compat::span<const std::shared_ptr<const SchemaRecord>>(&revision, 1), path);
    if (found.size() != 1 || !found[0].present || found[0].kind != SchemaKind::string)
      throw std::runtime_error("a field path through a recursive record was not resolved");
    const auto codec = render_payload_codec_source(context, type("TreeNode"), access, {},
                                                   SchemaRecursion::allow);
    if (!codec)
      throw std::runtime_error("a recursive codec was refused: " + codec.error);
    auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + source + codec.source, arguments,
        "recursive-codec-fixture.cc");
    if (!codec_ast || codec_ast->getDiagnostics().hasErrorOccurred())
      throw std::runtime_error("the codec of a recursive record did not compile");
  }
  // Smart pointers, records that contain each other, private members and a base
  // that holds the derived record, as the prepared route captures them.
  std::vector<clang::QualType> roots;
  for (const char *name : {"ListNode", "SharedNode", "Folder", "Hidden", "Grid", "Holder"}) {
    const auto schema =
        build_payload_schema(context, type(name), family(name), {}, CodecAccess::snapshot_members,
                             {}, SchemaRecursion::allow);
    if (!schema)
      throw std::runtime_error(std::string("a recursive record was refused: ") + name + ": " +
                               schema.error);
    for (const auto &role : schema.record->container_roles)
      if (role.size() > 64)
        throw std::runtime_error("a role of a recursive record repeats its path: " + role);
    roots.push_back(type(name));
  }
  const auto list = build_payload_schema(context, type("ListNode"), family("ListNode"), {},
                                         CodecAccess::snapshot_members, {}, SchemaRecursion::allow);
  if (list.record->container_roles != std::vector<std::string>{"1.2.2=optional"})
    throw std::runtime_error("the roles of a list node are not those of its outermost pointer");
  const auto codecs = render_context_codec_sources(context, {}, roots,
                                                   CodecAccess::snapshot_members, {},
                                                   SchemaRecursion::allow);
  if (!codecs)
    throw std::runtime_error("codecs of records that contain each other were refused: " +
                             codecs.error);
  // Folder and Entry call each other: both are declared before either is defined.
  const auto entry_declared = codecs.source.find("template <> struct Codec<::recursive_fixture::Entry>");
  const auto folder_defined = codecs.source.find("inline bool Codec<::recursive_fixture::Folder>::write_fields");
  if (entry_declared == std::string::npos || folder_defined == std::string::npos ||
      entry_declared > folder_defined)
    throw std::runtime_error("codecs of records that contain each other are not declared first");
  auto codecs_ast = clang::tooling::buildASTFromCodeWithArgs(
      "#include \"context_codec.hpp\"\n" + source + codecs.source, arguments,
      "recursive-codecs-fixture.cc");
  if (!codecs_ast || codecs_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("codecs of records that contain each other did not compile");
  // A standard-library record is not captured through its private layout: a path is its
  // native string, not the components it caches, which are paths again. Shared context
  // state stays a tree.
  const auto path = build_payload_schema(context, type("WithPath"), family("WithPath"), {},
                                         CodecAccess::snapshot_members, {}, SchemaRecursion::allow);
  if (!path || path.record->root->fields[0].message->fields.size() != 1 ||
      path.record->root->fields[0].message->fields[0].kind != SchemaKind::string)
    throw std::runtime_error("std::filesystem::path is not captured as its native string: " +
                             path.error);
  StateFamilyKey state_family;
  state_family.source_lineage_id[0] = 0x18;
  state_family.cpp_state_type = "recursive_fixture::RecursiveState";
  state_family.cpp_scope_type = "recursive_fixture::Scope";
  const auto state = build_state_schema(context, *record("RecursiveState"), state_family);
  if (state || state.error != rejected_text + "recursive_fixture::TreeNode")
    throw std::runtime_error("recursive shared state was admitted: " + state.error);
}
} // namespace

namespace {
// Value types of the standard library (issue #176): each is described as the parts its
// adapter reads through the public interface, on both capture routes, and the generated
// codec compiles against the headers of the toolchain.
void verify_standard_value_schema(const std::vector<std::string> &arguments) {
  const std::string source = R"cpp(
#include <any>
#include <atomic>
#include <bitset>
#include <chrono>
#include <complex>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <sstream>
#include <system_error>
#include <thread>
#include <vector>
#include "tracer/context.hpp"
namespace std_values {
struct Scope {};
struct Key { int a = 1; };
struct Wide { long a = 1, b = 2, c = 3; };
enum class Kind { off, on };
struct All {
  std::chrono::milliseconds elapsed{1500};
  std::chrono::duration<double, std::ratio<60>> minutes{2.5};
  std::chrono::system_clock::time_point wall;
  std::chrono::steady_clock::time_point steady;
  std::complex<double> z;
  std::complex<long double> wide_z;
  std::bitset<16> flags;
  std::bitset<130> many;
  std::atomic<int> counter{5};
  std::atomic<bool> ready{true};
  std::atomic<Kind> kind{Kind::on};
  std::atomic<Key *> current{nullptr};
  Key target;
  std::reference_wrapper<Key> key{target};
  std::function<int(int)> callback;
  std::error_code error;
  std::error_condition condition;
  std::exception_ptr failure;
  std::thread::id owner;
  std::filesystem::path file;
  std::any any;
  std::optional<std::chrono::seconds> timeout;
  std::vector<std::chrono::seconds> history;
  const std::chrono::seconds fixed{1};
};
struct Refused {
  int kept = 1;
  std::atomic<Wide> wide;
  std::mutex lock;
  std::condition_variable ready;
  std::ostringstream out;
  std::chrono::duration<Key> odd;
  int last = 2;
};
struct DurationState : tracer::shared_state<Scope> { std::chrono::seconds elapsed; };
struct AtomicState : tracer::shared_state<Scope> { std::atomic<int> counter; };
using Elapsed = std::chrono::milliseconds;
using History = std::vector<std::chrono::system_clock::time_point>;
}
)cpp";
  auto ast = clang::tooling::buildASTFromCodeWithArgs(source, arguments,
                                                      "standard-value-schema-fixture.cc");
  if (!ast || ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("standard value fixture failed to parse");
  auto &context = ast->getASTContext();
  const auto check = [](bool ok, const std::string &what) {
    if (!ok)
      throw std::runtime_error("standard value schema: " + what);
  };
  const auto record = [&](const std::string &name) {
    SchemaRecordFinder finder;
    finder.name = "std_values::" + name;
    finder.TraverseDecl(context.getTranslationUnitDecl());
    check(finder.record != nullptr, "fixture record missing: " + name);
    return finder.record;
  };
  const auto family = [](const std::string &type) {
    StateFamilyKey key;
    key.source_lineage_id[0] = 0x76;
    key.cpp_state_type = type;
    key.cpp_scope_type = "std_values::Scope";
    return key;
  };
  const auto count = [](const std::string &text, const std::string &part) {
    std::size_t found = 0;
    for (auto at = text.find(part); at != std::string::npos; at = text.find(part, at + 1))
      ++found;
    return found;
  };
  const clang::QualType all(record("All")->getTypeForDecl(), 0);
  const clang::QualType refused(record("Refused")->getTypeForDecl(), 0);
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    const auto built =
        build_payload_schema(context, all, family("std_values::All"), {}, access);
    check(bool(built), "payload rejected: " + built.error);
    const auto &members = built.record->root->fields[0].message->fields;
    const auto member = [&](const char *name) -> const SchemaField & {
      const auto found = std::find_if(members.begin(), members.end(),
                                      [&](const auto &f) { return f.name == name; });
      check(found != members.end(), std::string("field missing: ") + name);
      return *found;
    };
    using Parts = std::initializer_list<std::pair<const char *, SchemaKind>>;
    const auto parts = [&](const SchemaField &field, const std::string &type, Parts expected) {
      check(field.kind == SchemaKind::message && field.message &&
                field.message->cpp_type.rfind(type, 0) == 0 &&
                field.message->fields.size() == expected.size(),
            "wrong form of " + field.name + ": " +
                (field.message ? field.message->cpp_type : "not a message"));
      std::size_t index = 0;
      for (const auto &[part, kind] : expected) {
        const auto &actual = field.message->fields[index++];
        check(actual.name == part && actual.kind == kind && actual.number == index,
              "wrong part of " + field.name + ": " + part);
      }
    };
    const Parts integer_duration = {{"count", SchemaKind::signed_integer},
                                    {"period_num", SchemaKind::signed_integer},
                                    {"period_den", SchemaKind::signed_integer}};
    parts(member("elapsed"), "std::chrono::duration<long", integer_duration);
    parts(member("minutes"), "std::chrono::duration<double",
          {{"count", SchemaKind::float64},
           {"period_num", SchemaKind::signed_integer},
           {"period_den", SchemaKind::signed_integer}});
    for (const char *name : {"wall", "steady"}) {
      parts(member(name), "std::chrono::time_point<",
            {{"clock", SchemaKind::string}, {"time_since_epoch", SchemaKind::message}});
      parts(member(name).message->fields[1], "std::chrono::duration<long", integer_duration);
    }
    parts(member("z"), "std::complex<double>",
          {{"real", SchemaKind::float64}, {"imag", SchemaKind::float64}});
    parts(member("wide_z"), "std::complex<long double>",
          {{"real", SchemaKind::message}, {"imag", SchemaKind::message}});
    parts(member("flags"), "std::bitset<16>",
          {{"size", SchemaKind::unsigned_integer},
           {"bytes", SchemaKind::bytes},
           {"value", SchemaKind::unsigned_integer}});
    parts(member("many"), "std::bitset<130>",
          {{"size", SchemaKind::unsigned_integer}, {"bytes", SchemaKind::bytes}});
    // An atomic is the value its load returns; the field keeps the type of the atomic.
    check(member("counter").kind == SchemaKind::signed_integer &&
              member("counter").bit_width == 32 &&
              member("counter").cpp_type == "std::atomic<int>",
          "std::atomic<int> is not a 32-bit integer");
    check(member("ready").kind == SchemaKind::boolean, "std::atomic<bool> is not a bool");
    check(member("kind").kind == SchemaKind::enumeration &&
              member("kind").cpp_type == "std::atomic<std_values::Kind>",
          "std::atomic of an enumeration is not an enumeration");
    for (const char *name : {"current", "key"})
      check(member(name).kind == SchemaKind::unsigned_integer && member(name).bit_width == 64,
            std::string(name) + " is not an address");
    parts(member("callback"), "std::function<int (int)>",
          {{"empty", SchemaKind::boolean},
           {"signature", SchemaKind::string},
           {"target_type", SchemaKind::string}});
    const Parts error = {{"value", SchemaKind::signed_integer},
                         {"category", SchemaKind::string},
                         {"category_address", SchemaKind::unsigned_integer}};
    parts(member("error"), "std::error_code", error);
    parts(member("condition"), "std::error_condition", error);
    parts(member("failure"), "std::exception_ptr", {{"null", SchemaKind::boolean}});
    check(member("failure").message->cpp_type == "std::exception_ptr",
          "std::exception_ptr is named by the namespace that declares it");
    parts(member("owner"), "std::thread::id",
          {{"bytes", SchemaKind::bytes}, {"is_thread", SchemaKind::boolean}});
    check(member("file").kind == SchemaKind::string &&
              member("file").cpp_type == "std::filesystem::path",
          "std::filesystem::path is not its native string");
    const auto &any = member("any");
    check(any.kind == SchemaKind::message && any.message->fields.size() == 8 &&
              any.message->fields[5].name == "signed_value" &&
              any.message->fields[6].name == "unsigned_value" &&
              any.message->fields[7].name == "float_value" &&
              any.message->fields[7].value->kind == SchemaKind::float64,
          "std::any does not carry the arithmetic payloads");
    check(member("timeout").kind == SchemaKind::optional &&
              member("timeout").value->kind == SchemaKind::message &&
              member("history").kind == SchemaKind::vector &&
              member("history").value->message->cpp_type ==
                  member("timeout").value->message->cpp_type &&
              member("fixed").message->cpp_type == member("timeout").value->message->cpp_type,
          "one duration type has more than one name");
    google::protobuf::FileDescriptorSet set;
    check(set.ParseFromString(built.record->descriptor_set), "descriptor malformed");
    google::protobuf::DescriptorPool pool;
    for (const auto &f : set.file())
      check(pool.BuildFile(f) != nullptr, "descriptor rejected by a pool");

    const auto codec = render_payload_codec_source(context, all, access);
    check(bool(codec), "codec generation failed: " + codec.error);
    const auto &text = codec.source;
    // One codec for each type, however often the type is used.
    // (milliseconds, minutes of double, the nanoseconds of both clocks, seconds.)
    check(count(text, "template <> struct Codec<::std::chrono::duration<") == 4 &&
              count(text, "template <> struct Codec<::std::chrono::time_point<") == 2,
          "a duration or time point codec is missing or repeated");
    check(text.find("\"std::chrono::system_clock\"") != std::string::npos &&
              text.find("\"std::chrono::steady_clock\"") != std::string::npos,
          "a time point does not name its clock");
    // The atomic is loaded once, and nothing calls into what a wrapper or a category holds.
    check(count(text, "v.load(::std::memory_order_relaxed)") == 4, "atomics are not loaded");
    for (const char *call : {"target_type", "target<", ".name(", ".message(", "rethrow", "lock(",
                             "native_handle", "hash<", ".what("})
      check(text.find(call) == std::string::npos,
            std::string("generated codec calls ") + call);
    check(text.find("standard_value::function(w, f, !static_cast<bool>(v), \"int (int)\")") !=
              std::string::npos,
          "a function wrapper is not read as empty or not");
    auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + source + codec.source, arguments,
        "standard-value-codec-fixture.cc");
    check(codec_ast && !codec_ast->getDiagnostics().hasErrorOccurred(),
          "generated codec did not compile");

    // A value that is itself a standard value type, or a container of one, gets its codec.
    for (const char *alias : {"Elapsed", "History"}) {
      clang::QualType root;
      for (const auto *decl : record("All")->getDeclContext()->decls())
        if (const auto *found = llvm::dyn_cast<clang::TypedefNameDecl>(decl);
            found && found->getName() == alias)
          root = found->getUnderlyingType();
      check(!root.isNull(), std::string("fixture alias missing: ") + alias);
      auto key = family(root.getCanonicalType().getAsString());
      const auto schema = build_payload_schema(context, root, key, {}, access);
      check(bool(schema), std::string(alias) + " rejected: " + schema.error);
      const auto root_codec = render_payload_codec_source(context, root, access);
      check(bool(root_codec), std::string(alias) + " codec failed: " + root_codec.error);
      auto root_ast = clang::tooling::buildASTFromCodeWithArgs(
          "#include \"context_codec.hpp\"\n" + source + root_codec.source, arguments,
          "standard-value-root-codec-fixture.cc");
      check(root_ast && !root_ast->getDiagnostics().hasErrorOccurred(),
            std::string(alias) + " codec did not compile");
    }

    // What has no value to read is left out by name, and the members beside it are kept.
    const auto whole =
        build_payload_schema(context, refused, family("std_values::Refused"), {}, access);
    check(!whole && whole.error.find("std::atomic is loaded only where it holds a lock-free "
                                     "scalar: wide") != std::string::npos,
          "an atomic that is not lock-free: " + whole.error);
    CapturePlan plan;
    SnapshotFieldSelection selection;
    selection.plan = &plan;
    const auto partial = build_payload_schema(context, refused, family("std_values::Refused"),
                                              {}, access, selection);
    check(bool(partial), "partial payload rejected: " + partial.error);
    const auto &message = *partial.record->root->fields[0].message;
    check(message.fields.size() == 2 && message.fields[0].name == "kept" &&
              message.fields[1].name == "last" && message.fields[1].number == 7,
          "the members beside the ones left out are not kept");
    const std::pair<const char *, const char *> reasons[] = {
        {"wide", "std::atomic is loaded only where it holds a lock-free scalar"},
        {"lock", "unsupported standard type: std::mutex"},
        {"ready", "unsupported standard type: std::condition_variable"},
        {"out", "unsupported standard type/specialization: std::basic_ostringstream"},
        {"odd", "std::chrono::duration needs an arithmetic representation"}};
    check(message.unavailable.size() == std::size(reasons), "members left out");
    for (std::size_t i = 0; i < std::size(reasons); ++i)
      check(message.unavailable[i].name == reasons[i].first &&
                message.unavailable[i].reason.find(reasons[i].second) != std::string::npos,
            std::string("reason of ") + reasons[i].first + ": " + message.unavailable[i].reason);
    const auto partial_codec = render_payload_codec_source(context, refused, access, selection);
    check(bool(partial_codec), "partial codec failed: " + partial_codec.error);
    check(partial_codec.source.find("memory_order") == std::string::npos,
          "an atomic that is not lock-free is loaded");
    auto partial_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + source + partial_codec.source, arguments,
        "standard-value-partial-codec-fixture.cc");
    check(partial_ast && !partial_ast->getDiagnostics().hasErrorOccurred(),
          "generated partial codec did not compile");
  }
  // Retained shared state keeps refusing them: a state is not copied out once.
  const std::pair<const char *, const char *> states[] = {
      {"DurationState", "unsupported standard type/specialization: std::chrono::duration"},
      {"AtomicState", "unsupported standard type/specialization: std::atomic"}};
  for (const auto &[name, reason] : states) {
    const auto state = build_state_schema(context, *record(name),
                                          family(std::string("std_values::") + name));
    check(!state && state.error.find(reason) != std::string::npos,
          std::string(name) + " expected '" + reason + "', got '" + state.error + "'");
  }
}

// The containers of issue #175: multimap, multiset, unordered_multimap, unordered_multiset,
// forward_list, valarray and the adaptors stack, queue and priority_queue.
void verify_standard_container_schema(const std::vector<std::string> &arguments) {
  const std::string source = R"cpp(
#include <deque>
#include <forward_list>
#include <functional>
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
#include "tracer/context.hpp"
namespace containers {
struct Scope {};
struct Rec {
  int id = 0;
  std::string name;
  bool operator<(const Rec &other) const { return id < other.id; }
};
struct RecHash { std::size_t operator()(const Rec &r) const { return r.id; } };
struct RecEqual { bool operator()(const Rec &a, const Rec &b) const { return a.id == b.id; } };
template <class T> struct Allocator : std::allocator<T> {};
template <class T> struct Held : std::deque<T> {};
struct Biased {
  int bias = 0;
  bool operator()(int a, int b) const { return a + bias < b + bias; }
};
struct Every {
  std::multimap<int, int> multimap;
  std::multiset<int> multiset;
  std::unordered_multimap<int, std::string> umultimap;
  std::unordered_multiset<int> umultiset;
  std::forward_list<int> forward;
  std::valarray<double> valarray;
  std::stack<int> stack;
  std::stack<int, std::vector<int>> stack_vector;
  std::stack<int, std::list<int>> stack_list;
  std::queue<int> queue;
  std::queue<int, std::list<int>> queue_list;
  std::priority_queue<int> heap;
  std::priority_queue<int, std::deque<int>, std::greater<int>> heap_deque;
  std::priority_queue<int, std::vector<int>, Biased> heap_biased;
  std::multimap<std::string, int> by_text;
};
struct Nested {
  std::vector<std::forward_list<int>> lists;
  std::map<int, std::stack<int>> by_key;
};
struct Records {
  std::multimap<int, Rec> by_id;
  std::forward_list<Rec> list;
  std::stack<Rec> stacked;
  std::multiset<Rec> sorted;
  std::valarray<Rec> values;
  std::vector<std::priority_queue<Rec>> heaps;
};
struct CustomStack { std::stack<int, Held<int>> bad; };
struct QueueOnVector { std::queue<int, std::vector<int>> bad; };
struct HeapOnList { std::priority_queue<int, std::list<int>> bad; };
struct StackOnAllocator { std::stack<int, std::vector<int, Allocator<int>>> bad; };
struct StackOfOther { std::stack<int, std::deque<long>> bad; };
struct SetCompare { std::multiset<int, std::greater<int>> bad; };
struct MapCompare { std::multimap<int, int, std::greater<int>> bad; };
struct SetAllocator { std::multiset<int, std::less<int>, Allocator<int>> bad; };
struct ListAllocator { std::forward_list<int, Allocator<int>> bad; };
struct RecordKey { std::multimap<Rec, int> bad; };
struct RecordHash { std::unordered_multiset<Rec, RecHash, RecEqual> bad; };
struct DoubleKeys {
  std::multimap<double, int> ordered;
  std::unordered_multimap<double, int> hashed;
  std::multimap<std::vector<int>, int> by_list;
};
struct OrdinaryState : tracer::shared_state<Scope> {
  std::map<int, int> m;
  std::set<int> s;
  std::deque<int> d;
  std::unordered_map<int, int> u;
};
struct MultimapState : tracer::shared_state<Scope> { std::multimap<int, int> m; };
struct MultisetState : tracer::shared_state<Scope> { std::multiset<int> m; };
struct UMultimapState : tracer::shared_state<Scope> { std::unordered_multimap<int, int> m; };
struct UMultisetState : tracer::shared_state<Scope> { std::unordered_multiset<int> m; };
struct ForwardState : tracer::shared_state<Scope> { std::forward_list<int> m; };
struct ValarrayState : tracer::shared_state<Scope> { std::valarray<int> m; };
struct StackState : tracer::shared_state<Scope> { std::stack<int> m; };
struct QueueState : tracer::shared_state<Scope> { std::queue<int> m; };
struct HeapState : tracer::shared_state<Scope> { std::priority_queue<int> m; };
struct NestedState : tracer::shared_state<Scope> { std::vector<std::forward_list<int>> m; };
}
)cpp";
  auto ast = clang::tooling::buildASTFromCodeWithArgs(source, arguments,
                                                      "standard-container-schema-fixture.cc");
  if (!ast || ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("standard container fixture failed to parse");
  auto &context = ast->getASTContext();
  const auto check = [](bool ok, const std::string &what) {
    if (!ok)
      throw std::runtime_error("standard container schema: " + what);
  };
  const auto record = [&](const std::string &name) {
    SchemaRecordFinder finder;
    finder.name = "containers::" + name;
    finder.TraverseDecl(context.getTranslationUnitDecl());
    check(finder.record != nullptr, "fixture record missing: " + name);
    return finder.record;
  };
  const auto family = [](const std::string &type) {
    StateFamilyKey key;
    key.source_lineage_id[0] = 0x7c;
    key.cpp_state_type = type;
    key.cpp_scope_type = "containers::Scope";
    return key;
  };
  const auto type_of = [&](const char *name) {
    return clang::QualType(record(name)->getTypeForDecl(), 0);
  };
  const auto build = [&](const char *name, CodecAccess access) {
    return build_payload_schema(context, type_of(name), family(std::string("containers::") + name),
                                {}, access);
  };
  const auto fields_of = [](const SchemaResult &built) -> const std::vector<SchemaField> & {
    return built.record->root->fields[0].message->fields;
  };
  const auto named = [&](const std::vector<SchemaField> &fields,
                         const char *name) -> const SchemaField & {
    const auto found = std::find_if(fields.begin(), fields.end(),
                                    [&](const auto &f) { return f.name == name; });
    check(found != fields.end(), std::string("field missing: ") + name);
    return *found;
  };
  const auto has_role = [](const SchemaResult &built, const std::string &entry) {
    const auto &roles = built.record->container_roles;
    return std::find(roles.begin(), roles.end(), entry) != roles.end();
  };

  // The role strings are what the receiver, the reader and the query understand.
  for (const auto [role, kind] : std::initializer_list<std::pair<const char *, RoleClass>>{
           {"vector", RoleClass::sequence},
           {"multimap", RoleClass::map},
           {"unordered_multimap", RoleClass::map},
           {"multiset", RoleClass::sequence},
           {"unordered_multiset", RoleClass::sequence},
           {"forward_list", RoleClass::sequence},
           {"valarray", RoleClass::sequence},
           {"stack:deque", RoleClass::sequence},
           {"stack:vector", RoleClass::sequence},
           {"stack:list", RoleClass::sequence},
           {"queue:deque", RoleClass::sequence},
           {"queue:list", RoleClass::sequence},
           {"priority_queue:vector", RoleClass::sequence},
           {"priority_queue:deque", RoleClass::sequence},
           {"array:4", RoleClass::array},
           {"optional", RoleClass::optional},
           // An adaptor names a container it may hold, and nothing else is a role.
           {"stack:map", RoleClass::unknown},
           {"stack:", RoleClass::unknown},
           {"stack", RoleClass::unknown},
           {"queue:vector", RoleClass::unknown},
           {"priority_queue:list", RoleClass::unknown},
           {"stack:stack", RoleClass::unknown},
           {"vector:deque", RoleClass::unknown},
           {"multimap:", RoleClass::unknown},
           {"queue:vector:deque", RoleClass::unknown},
           {"Stack:deque", RoleClass::unknown},
           {"array", RoleClass::unknown},
           {"", RoleClass::unknown}})
    check(parse_container_role(role).kind == kind, std::string("role ") + role);
  check(is_map_role("multimap") && is_map_role("unordered_multimap") && is_map_role("map") &&
            !is_map_role("multiset") && !is_map_role("stack:deque"),
        "map roles");
  check(is_sequence_role("forward_list") && is_sequence_role("priority_queue:deque") &&
            !is_sequence_role("multimap") && !is_sequence_role("optional") &&
            is_container_role("optional") && !is_container_role("stack:"),
        "sequence roles");
  check(parse_container_role("stack:vector").underlying == "vector" &&
            parse_container_role("vector").underlying.empty(),
        "an adaptor's role names its container");

  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    const auto every = build("Every", access);
    check(bool(every), "containers rejected: " + every.error);
    const auto &held = fields_of(every);
    const std::pair<const char *, std::pair<SchemaKind, const char *>> expected[] = {
        {"multimap", {SchemaKind::multimap, "multimap"}},
        {"multiset", {SchemaKind::multiset, "multiset"}},
        {"umultimap", {SchemaKind::unordered_multimap, "unordered_multimap"}},
        {"umultiset", {SchemaKind::unordered_multiset, "unordered_multiset"}},
        {"forward", {SchemaKind::forward_list, "forward_list"}},
        {"valarray", {SchemaKind::valarray, "valarray"}},
        {"stack", {SchemaKind::stack, "stack:deque"}},
        {"stack_vector", {SchemaKind::stack, "stack:vector"}},
        {"stack_list", {SchemaKind::stack, "stack:list"}},
        {"queue", {SchemaKind::queue, "queue:deque"}},
        {"queue_list", {SchemaKind::queue, "queue:list"}},
        {"heap", {SchemaKind::priority_queue, "priority_queue:vector"}},
        {"heap_deque", {SchemaKind::priority_queue, "priority_queue:deque"}},
        {"heap_biased", {SchemaKind::priority_queue, "priority_queue:vector"}},
        {"by_text", {SchemaKind::multimap, "multimap"}}};
    for (const auto &[name, form] : expected) {
      const auto &field = named(held, name);
      check(field.kind == form.first && field.repeated && container_role(field) == form.second &&
                has_role(every, "1." + std::to_string(field.number) + "=" + form.second),
            std::string("form of ") + name + ": " + container_role(field));
      check(parse_container_role(container_role(field)).kind != RoleClass::unknown,
            std::string("role of ") + name + " is not understood");
    }
    // A map-like field is a repeated entry message, the same as map's, so that equal keys stay.
    for (const char *name : {"multimap", "umultimap", "by_text"}) {
      const auto &field = named(held, name);
      check(field.key && field.value && !field.key->repeated, std::string(name) + " has no key");
    }
    check(named(held, "umultimap").key->kind == SchemaKind::signed_integer &&
              named(held, "umultimap").value->kind == SchemaKind::string &&
              named(held, "by_text").key->kind == SchemaKind::string,
          "entry parts of a multimap");
    // The sequences hold their element; an adaptor's element is the one of its container.
    for (const char *name : {"multiset", "forward", "stack", "queue_list", "heap_deque"})
      check(named(held, name).value && named(held, name).value->kind == SchemaKind::signed_integer,
            std::string("element of ") + name);
    check(named(held, "valarray").value->kind == SchemaKind::float64, "element of a valarray");
    check(named(held, "stack_vector").underlying == SchemaKind::vector &&
              named(held, "stack_list").underlying == SchemaKind::list &&
              named(held, "queue").underlying == SchemaKind::deque,
          "the container an adaptor holds");

    // The descriptor: a multimap is a plain repeated message (a protobuf map would lose a
    // duplicate key), and the others are repeated elements.
    google::protobuf::FileDescriptorSet set;
    check(set.ParseFromString(every.record->descriptor_set), "descriptor malformed");
    google::protobuf::DescriptorPool pool;
    for (const auto &f : set.file())
      check(pool.BuildFile(f) != nullptr, "descriptor rejected by a pool");
    const auto *root = pool.FindMessageTypeByName(every.record->root_type);
    check(root != nullptr, "descriptor has no root");
    const auto *value = root->FindFieldByNumber(1)->message_type();
    for (const char *name : {"multimap", "umultimap", "by_text"}) {
      const auto *field = value->FindFieldByNumber(named(held, name).number);
      check(field && field->is_repeated() &&
                field->type() == google::protobuf::FieldDescriptor::TYPE_MESSAGE &&
                !field->message_type()->options().map_entry() &&
                field->message_type()->field_count() == 2 &&
                field->message_type()->FindFieldByNumber(1) &&
                field->message_type()->FindFieldByNumber(2),
            std::string("descriptor of ") + name);
    }
    for (const char *name : {"multiset", "forward", "valarray", "stack", "queue", "heap"}) {
      const auto *field = value->FindFieldByNumber(named(held, name).number);
      check(field && field->is_repeated() &&
                field->type() != google::protobuf::FieldDescriptor::TYPE_MESSAGE,
            std::string("descriptor of ") + name);
    }
    // The receiver accepts the roles of the schema and refuses a role it does not know.
    const auto receiver_accepts = [&](std::vector<std::string> roles) {
      ContextReceiver receiver(std::make_shared<ReceiverLedger>());
      std::string error;
      const bool ok = receiver.register_schema(1, set, every.record->root_type,
                                               family("containers::Every"), &error, roles);
      return std::make_pair(ok, error);
    };
    check(receiver_accepts(every.record->container_roles).first,
          "the receiver refuses the roles of the schema: " +
              receiver_accepts(every.record->container_roles).second);
    const auto replaced = [&](const std::string &from, const std::string &to) {
      auto roles = every.record->container_roles;
      bool found = false;
      for (auto &role : roles)
        if (role.size() > from.size() &&
            role.compare(role.size() - from.size() - 1, std::string::npos, "=" + from) == 0) {
          role.replace(role.size() - from.size(), from.size(), to);
          found = true;
          break;
        }
      check(found, "role to replace is missing: " + from);
      return roles;
    };
    for (const char *bad : {"stack:map", "stack:", "stack", "stack:stack", "queue:vector",
                            "priority_queue:list", "stack:vector:deque", "forward_list:",
                            "valarray:vector", "multimap:vector", "Multimap"}) {
      const auto result = receiver_accepts(replaced("stack:vector", bad));
      check(!result.first && result.second == "unknown container role",
            std::string("the receiver accepted the role ") + bad + ": " + result.second);
    }
    // A role has to match the shape of its field: an entry role on an element field, and the
    // other way round.
    for (const auto &[from, to] : std::initializer_list<std::pair<const char *, const char *>>{
             {"multiset", "multimap"}, {"stack:vector", "unordered_multimap"}})
      check(!receiver_accepts(replaced(from, to)).first,
            std::string("the receiver accepted ") + to + " for a " + from + " field");
    // A role of the schema that left out one of the repeated fields is refused too.
    auto missing = every.record->container_roles;
    missing.erase(std::remove_if(missing.begin(), missing.end(),
                                 [](const std::string &role) {
                                   return role.size() > 8 &&
                                          role.compare(role.size() - 8, 8, "multiset") == 0;
                                 }),
                  missing.end());
    check(!receiver_accepts(missing).first,
          "the receiver accepted a repeated field without a role");

    // A container inside a container is wrapped, and its role sits under the outer one.
    const auto nested = build("Nested", access);
    check(bool(nested), "nested containers rejected: " + nested.error);
    check(has_role(nested, "1.1=vector") && has_role(nested, "1.1/value=forward_list") &&
              has_role(nested, "1.2=map") && has_role(nested, "1.2/value=stack:deque"),
          "roles of nested containers");

    // Records inside them are described and get codecs.
    const auto records = build("Records", access);
    check(bool(records), "containers of records rejected: " + records.error);
    for (const char *name : {"by_id", "list", "stacked", "sorted", "values"}) {
      const auto &field = named(fields_of(records), name);
      const auto &element = *field.value;
      check(element.kind == SchemaKind::message && element.message &&
                element.message->cpp_type == "containers::Rec",
            std::string("element of ") + name);
    }
    check(named(fields_of(records), "heaps").value->kind == SchemaKind::priority_queue &&
              has_role(records, "1.6/value=priority_queue:vector"),
          "a vector of priority queues");
    for (const char *name : {"Every", "Nested", "Records"}) {
      const auto codec = render_payload_codec_source(context, type_of(name), access);
      check(bool(codec), std::string("codec generation failed for ") + name + ": " + codec.error);
      check(std::string(name) != "Records" ||
                codec.source.find("Codec<::containers::Rec>") != std::string::npos,
            "a record held by a container has no codec");
      auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
          "#include \"context_codec.hpp\"\n" + source + codec.source, arguments,
          "standard-container-codec-fixture.cc");
      check(codec_ast && !codec_ast->getDiagnostics().hasErrorOccurred(),
            std::string("generated codec did not compile for ") + name);
    }

    // What is not captured says so, and names the member.
    const std::pair<const char *, const char *> refused[] = {
        {"CustomStack", "unsupported adaptor container '"},
        {"QueueOnVector", "unsupported adaptor container '"},
        {"HeapOnList", "unsupported adaptor container '"},
        {"StackOnAllocator", "unsupported adaptor container '"},
        {"StackOfOther", "unsupported adaptor container '"},
        {"SetCompare", "unsupported comparator/hash/equality specialization: bad"},
        {"MapCompare", "unsupported map comparator/allocator: bad"},
        {"SetAllocator", "unsupported container allocator: bad"},
        {"ListAllocator", "unsupported container allocator: bad"},
        {"RecordKey", "unsupported map key type 'containers::Rec'"},
        {"RecordHash", "unsupported comparator/hash/equality specialization: bad"}};
    for (const auto &[name, reason] : refused) {
      const auto result = build(name, access);
      // Every reason names the member, which is called `bad`.
      check(!result && result.error.find(reason) != std::string::npos &&
                result.error.size() >= 5 &&
                result.error.compare(result.error.size() - 5, 5, ": bad") == 0,
            std::string(name) + " expected '" + reason + "', got '" + result.error + "'");
    }
  }

  // The multi maps take the key rule of the maps: any capturable key in a value snapshot, a scalar
  // one in a retained payload.
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    const auto retained = build_payload_schema(context, type_of("DoubleKeys"),
                                               family("containers::DoubleKeys"), {}, access);
    check(!retained && retained.error.find("unsupported map key type 'double'") != std::string::npos,
          "a retained multimap keyed by a double: " + retained.error);
    const auto snapshot = build_payload_schema(
        context, type_of("DoubleKeys"), family("containers::DoubleKeys"), {}, access, {},
        SchemaRecursion::reject, SchemaBorrowedViews::reject, SchemaMapKeys::any);
    check(bool(snapshot), "a multimap keyed by a double in a snapshot: " + snapshot.error);
    check(named(fields_of(snapshot), "by_list").key->repeated &&
              named(fields_of(snapshot), "by_list").kind == SchemaKind::multimap,
          "a container key of a multimap");
    const auto codec = render_payload_codec_source(
        context, type_of("DoubleKeys"), access, {}, SchemaRecursion::reject,
        SchemaBorrowedViews::reject, SchemaMapKeys::any);
    check(bool(codec), "codec of multimaps with any key: " + codec.error);
    auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + source + codec.source, arguments,
        "standard-container-key-codec-fixture.cc");
    check(codec_ast && !codec_ast->getDiagnostics().hasErrorOccurred(),
          "generated codec for multimaps with any key did not compile");
  }

  // Retained shared state keeps the containers it had, and refuses the new ones with a reason
  // that names the container and the member.
  check(bool(build_state_schema(context, *record("OrdinaryState"),
                                family("containers::OrdinaryState"))),
        "the containers a state had are refused");
  const std::pair<const char *, const char *> states[] = {
      {"MultimapState", "std::multimap"},        {"MultisetState", "std::multiset"},
      {"UMultimapState", "std::unordered_multimap"},
      {"UMultisetState", "std::unordered_multiset"},
      {"ForwardState", "std::forward_list"},     {"ValarrayState", "std::valarray"},
      {"StackState", "std::stack"},              {"QueueState", "std::queue"},
      {"HeapState", "std::priority_queue"},      {"NestedState", "std::forward_list"}};
  for (const auto &[name, container] : states) {
    const auto state = build_state_schema(context, *record(name),
                                          family(std::string("containers::") + name));
    const std::string reason = std::string("unsupported shared state member m") +
                               (std::string(name) == "NestedState" ? "[]" : "") + ": " +
                               container + " is captured in value snapshots and context "
                                           "payloads only";
    check(!state && state.error == reason,
          std::string(name) + " expected '" + reason + "', got '" + state.error + "'");
  }
}
} // namespace

namespace {
// Map keys (issue #173): a value snapshot admits any key that can itself be captured, a
// retained context payload keeps the scalar rule. A container key is one message that holds
// its elements, so the entry has a single `key` field.
void verify_map_key_schema(const std::vector<std::string> &arguments) {
  const std::string source = R"cpp(
#include <array>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <variant>
#include <vector>
#include "tracer/context.hpp"
namespace map_keys {
struct Scope {};
enum class Color { red, green };
struct Key {
  int a = 0, b = 0;
  bool operator<(const Key &o) const { return a != o.a ? a < o.a : b < o.b; }
};
struct HashedKey {
  int a = 0;
  bool operator==(const HashedKey &o) const { return a == o.a; }
};
}
namespace std {
template <> struct hash<map_keys::HashedKey> {
  size_t operator()(const map_keys::HashedKey &k) const { return static_cast<size_t>(k.a); }
};
}
namespace map_keys {
struct RecordKey { std::map<Key, int> m; };
struct DoubleKey { std::map<double, int> m; };
struct FloatKey { std::map<float, std::string> m; };
struct OptionalKey { std::map<std::optional<int>, int> m; };
struct VectorKey { std::map<std::vector<int>, int> m; };
struct NestedKey { std::map<std::vector<std::vector<int>>, int> m; };
struct MapKey { std::map<std::map<int, int>, int> m; };
struct ArrayKey { std::map<std::array<int, 2>, int> m; };
struct HashedOptional { std::unordered_map<std::optional<int>, std::string> m; };
struct WideKey { std::map<std::u16string, int> m; };
struct RecordValue { std::map<Key, std::vector<std::string>> m; };
struct DoubleVector { std::map<double, std::vector<int>> m; };
struct StringVector { std::map<std::string, std::vector<int>> m; };
struct IntVector { std::map<int, std::vector<int>> m; };
struct PairKey { std::map<std::pair<int, int>, int> m; };
struct TupleKey { std::map<std::tuple<int, std::string>, int> m; };
struct VariantKey { std::map<std::variant<int, std::string>, int> m; };
struct Scalars {
  std::map<std::string, int> by_name;
  std::map<Color, int> by_color;
  std::map<int, int> by_number;
  std::map<bool, int> by_flag;
  std::unordered_map<unsigned, int> by_unsigned;
};
struct CustomHash { std::unordered_map<HashedKey, int, std::hash<HashedKey>> m; };
struct BadKey { int keep = 1; std::map<std::mutex, int> by_lock; int last = 2; };
struct DoubleState : tracer::shared_state<Scope> { std::map<double, int> m; };
struct RecordState : tracer::shared_state<Scope> { std::map<Key, int> m; };
struct ScalarState : tracer::shared_state<Scope> { std::map<std::string, int> m; };
}
)cpp";
  auto ast = clang::tooling::buildASTFromCodeWithArgs(source, arguments, "map-key-fixture.cc");
  if (!ast || ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("map key fixture failed to parse");
  auto &context = ast->getASTContext();
  const auto check = [](bool ok, const std::string &what) {
    if (!ok)
      throw std::runtime_error("map key schema: " + what);
  };
  const auto record = [&](const std::string &name) {
    SchemaRecordFinder finder;
    finder.name = "map_keys::" + name;
    finder.TraverseDecl(context.getTranslationUnitDecl());
    check(finder.record != nullptr, "fixture record missing: " + name);
    return finder.record;
  };
  const auto family = [](const std::string &type) {
    StateFamilyKey key;
    key.source_lineage_id[0] = 0x73;
    key.cpp_state_type = type;
    key.cpp_scope_type = "map_keys::Scope";
    return key;
  };
  const auto type_of = [&](const char *name) {
    return clang::QualType(record(name)->getTypeForDecl(), 0);
  };
  const auto build = [&](const char *name, CodecAccess access, SchemaMapKeys keys,
                         CapturePlan *plan = nullptr) {
    SnapshotFieldSelection selection;
    selection.plan = plan;
    return build_payload_schema(context, type_of(name), family(std::string("map_keys::") + name),
                                {}, access, selection, SchemaRecursion::allow,
                                SchemaBorrowedViews::allow, keys);
  };
  const auto compiles = [&](const char *name, CodecAccess access) {
    const auto codec = render_payload_codec_source(context, type_of(name), access, {},
                                                   SchemaRecursion::allow,
                                                   SchemaBorrowedViews::allow, SchemaMapKeys::any);
    check(bool(codec), std::string("codec generation failed for ") + name + ": " + codec.error);
    auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + source + codec.source, arguments,
        "map-key-codec-fixture.cc");
    check(codec_ast && !codec_ast->getDiagnostics().hasErrorOccurred(),
          std::string("generated codec did not compile for ") + name);
  };
  using FD = google::protobuf::FieldDescriptor;
  // The entry message of the map `m`, its key field, and the roles the schema lists.
  const auto root_of = [&](const SchemaResult &built, google::protobuf::DescriptorPool &pool) {
    google::protobuf::FileDescriptorSet files;
    check(files.ParseFromString(built.record->descriptor_set), "descriptor set does not parse");
    for (const auto &file : files.file())
      check(pool.BuildFile(file) != nullptr, "descriptor rejected by a pool");
    const auto *root = pool.FindMessageTypeByName(built.record->root_type);
    check(root != nullptr, "root message is missing");
    return root;
  };
  const auto entry_of = [&](const SchemaResult &built, google::protobuf::DescriptorPool &pool,
                            int number) -> const google::protobuf::Descriptor * {
    const auto *root = root_of(built, pool);
    const auto *value = root->FindFieldByNumber(1);
    check(value && value->message_type(), "root has no record");
    const auto *map = value->message_type()->FindFieldByNumber(number);
    check(map && map->is_repeated() && map->message_type(), "the map is not a repeated entry");
    return map->message_type();
  };
  const auto has_role = [&](const SchemaResult &built, const std::string &role) {
    const auto &roles = built.record->container_roles;
    return std::find(roles.begin(), roles.end(), role) != roles.end();
  };
  const auto map_field = [&](const SchemaResult &built) -> const SchemaField & {
    const auto &fields = built.record->root->fields[0].message->fields;
    check(!fields.empty() && fields[0].key && fields[0].value, "the first member is not a map");
    return fields[0];
  };

  struct Case {
    const char *name;
    SchemaKind key;
    bool container;                // The key is a container: one wrapper message.
    FD::Type type;                 // The type of `key` in the entry.
    std::vector<std::string> roles; // Roles the key adds.
    const char *spelling;          // Part of the key type in the refusal of a retained payload.
    bool snapshot_only = false;    // The key type is only described under snapshot access.
  };
  const std::vector<Case> cases{
      {"RecordKey", SchemaKind::message, false, FD::TYPE_MESSAGE, {}, "map_keys::Key"},
      {"DoubleKey", SchemaKind::float64, false, FD::TYPE_DOUBLE, {}, "'double'"},
      {"FloatKey", SchemaKind::float32, false, FD::TYPE_FLOAT, {}, "'float'"},
      {"OptionalKey", SchemaKind::optional, false, FD::TYPE_MESSAGE, {"1.1/key=optional"},
       "std::optional"},
      {"VectorKey", SchemaKind::vector, true, FD::TYPE_MESSAGE, {"1.1/key=vector"}, "std::vector"},
      {"NestedKey", SchemaKind::vector, true, FD::TYPE_MESSAGE,
       {"1.1/key=vector", "1.1/key/value=vector"}, "std::vector"},
      {"MapKey", SchemaKind::map, true, FD::TYPE_MESSAGE, {"1.1/key=map"}, "std::map"},
      {"ArrayKey", SchemaKind::array, true, FD::TYPE_MESSAGE, {"1.1/key=array:2"}, "std::array"},
      {"HashedOptional", SchemaKind::optional, false, FD::TYPE_MESSAGE, {"1.1/key=optional"},
       "std::optional"},
      {"WideKey", SchemaKind::message, false, FD::TYPE_MESSAGE, {}, "u16string"},
      {"RecordValue", SchemaKind::message, false, FD::TYPE_MESSAGE, {}, "map_keys::Key"},
      {"PairKey", SchemaKind::message, false, FD::TYPE_MESSAGE, {}, "std::pair", true},
      {"TupleKey", SchemaKind::message, false, FD::TYPE_MESSAGE, {}, "std::tuple", true},
      {"VariantKey", SchemaKind::message, false, FD::TYPE_MESSAGE,
       {"1.1/key.2=optional", "1.1/key.3=optional"}, "std::variant", true},
  };
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    const bool snapshot = access == CodecAccess::snapshot_members;
    for (const auto &c : cases) {
      const std::string what = std::string(c.name) + (snapshot ? " (snapshot)" : " (public)");
      const auto refused = build(c.name, access, SchemaMapKeys::scalar);
      check(!refused, what + " was accepted by a retained payload");
      if (c.snapshot_only && !snapshot) {
        // The key type is not described at all on this route (issue #178).
        const auto any = build(c.name, access, SchemaMapKeys::any);
        check(!any && any.error.find("unsupported standard type/specialization") !=
                          std::string::npos,
              what + " expected the standard type refusal, got '" + any.error + "'");
        continue;
      }
      check(refused.error.rfind("unsupported map key type '", 0) == 0 &&
                refused.error.find(c.spelling) != std::string::npos &&
                refused.error.find("an integer, bool, enumeration or std::string): m") !=
                    std::string::npos,
            what + " refusal: " + refused.error);
      const auto built = build(c.name, access, SchemaMapKeys::any);
      check(bool(built), what + " rejected with the switch: " + built.error);
      const auto &field = map_field(built);
      check(field.kind == SchemaKind::map || field.kind == SchemaKind::unordered_map,
            what + " is not a map");
      check(field.key->kind == c.key && field.key->repeated == c.container,
            what + " key shape");
      google::protobuf::DescriptorPool pool;
      const auto *entry = entry_of(built, pool, 1);
      check(entry->field_count() == 2, what + " entry fields");
      const auto *key = entry->FindFieldByNumber(1);
      check(key && key->name() == "key" && key->label() == FD::LABEL_OPTIONAL &&
                key->type() == c.type,
            what + " the key is a singular " + (key ? key->type_name() : "missing"));
      const auto *value = entry->FindFieldByNumber(2);
      check(value && value->name() == "value", what + " value field");
      if (c.container) {
        const auto *wrapper = key->message_type();
        check(wrapper && wrapper->field_count() == 1 && wrapper->field(0)->number() == 1 &&
                  wrapper->field(0)->name() == "items" && wrapper->field(0)->is_repeated(),
              what + " the container key is not one wrapper message");
      } else if (field.key->kind == SchemaKind::optional) {
        const auto *wrapper = key->message_type();
        check(wrapper && wrapper->field_count() == 1 && !wrapper->field(0)->is_repeated(),
              what + " the optional key is not one value");
      }
      check(has_role(built, field.kind == SchemaKind::map ? "1.1=map" : "1.1=unordered_map"),
            what + " map role");
      for (const auto &role : c.roles)
        check(has_role(built, role), what + " role " + role);
      std::size_t key_roles = 0;
      for (const auto &role : built.record->container_roles)
        key_roles += role.find("/key") != std::string::npos;
      std::string listed;
      for (const auto &role : built.record->container_roles)
        listed += " " + role;
      check(key_roles == c.roles.size(), what + " roles of the key:" + listed);
      compiles(c.name, access);
    }
    // The one key a container wraps keeps its elements as the wrapper's own: a vector of
    // vectors nests one wrapper in the other.
    {
      const auto built = build("NestedKey", access, SchemaMapKeys::any);
      google::protobuf::DescriptorPool pool;
      const auto *wrapper = entry_of(built, pool, 1)->FindFieldByNumber(1)->message_type();
      const auto *inner = wrapper->field(0)->message_type();
      check(inner && inner->field_count() == 1 && inner->field(0)->is_repeated() &&
                inner->field(0)->type() == FD::TYPE_SINT32,
            "the nested container key holds no inner wrapper");
    }
    // What a retained payload accepts is not changed by the switch.
    const auto scalars = build("Scalars", access, SchemaMapKeys::scalar);
    check(bool(scalars), "scalar keys rejected: " + scalars.error);
    const auto with_switch = build("Scalars", access, SchemaMapKeys::any);
    check(bool(with_switch), "scalar keys rejected with the switch: " + with_switch.error);
    check(scalars.record->descriptor_set == with_switch.record->descriptor_set &&
              scalars.record->container_roles == with_switch.record->container_roles,
          "the switch changed the schema of scalar keys");
    // A custom hash stays unsupported with or without the switch (issue #174).
    for (const auto keys : {SchemaMapKeys::scalar, SchemaMapKeys::any}) {
      const auto custom = build("CustomHash", access, keys);
      check(!custom && custom.error.find("unsupported map hash/equality/allocator: m") !=
                           std::string::npos,
            "a custom hash: " + custom.error);
    }
    // A key that cannot be captured says why, and a capture plan leaves the member out and
    // keeps the rest.
    const auto bad = build("BadKey", access, SchemaMapKeys::any);
    check(!bad && bad.error.find("std::mutex") != std::string::npos &&
              bad.error.find("map key") == std::string::npos,
          "an unsupported key reports its own reason: " + bad.error);
    CapturePlan plan;
    const auto partial = build("BadKey", access, SchemaMapKeys::any, &plan);
    check(bool(partial), "a plan rejected an unsupported key: " + partial.error);
    const auto &message = *partial.record->root->fields[0].message;
    check(message.fields.size() == 2 && message.fields[0].name == "keep" &&
              message.fields[1].name == "last" && message.unavailable.size() == 1 &&
              message.unavailable[0].name == "by_lock" && message.unavailable[0].number == 2 &&
              message.unavailable[0].reason.find("std::mutex") != std::string::npos &&
              message.unavailable[0].reason.find("map key") == std::string::npos,
          "the member with the unsupported key is not left out with its reason");
  }
  // The codecs write what the descriptor says. Each map is encoded as a member of a record
  // (the path starts with the record field and the map field), read back from the wire, and
  // every cut is checked against the descriptor of the schema.
  struct Item {
    std::uint32_t field;
    unsigned wire;
    std::uint64_t number;
    std::string bytes;
  };
  const auto walk = [&](std::string_view bytes) {
    std::vector<Item> items;
    google::protobuf::io::CodedInputStream in(reinterpret_cast<const std::uint8_t *>(bytes.data()),
                                              static_cast<int>(bytes.size()));
    for (std::uint32_t tag; (tag = in.ReadTag()) != 0;) {
      Item item{tag >> 3, tag & 7, 0, {}};
      if (item.wire == 0) {
        check(in.ReadVarint64(&item.number), "bad varint");
      } else if (item.wire == 1) {
        check(in.ReadLittleEndian64(&item.number), "bad fixed64");
      } else if (item.wire == 2) {
        std::uint32_t size = 0;
        check(in.ReadVarint32(&size) && in.ReadString(&item.bytes, static_cast<int>(size)),
              "bad length-delimited field");
      } else {
        check(false, "unexpected wire type");
      }
      items.push_back(std::move(item));
    }
    check(in.ConsumedEntireMessage(), "the wire does not end cleanly");
    return items;
  };
  const auto zigzag = [](std::int64_t v) {
    return (static_cast<std::uint64_t>(v) << 1) ^ static_cast<std::uint64_t>(v >> 63);
  };
  const auto bits = [](double v) {
    std::uint64_t out = 0;
    std::memcpy(&out, &v, sizeof(out));
    return out;
  };
  const auto numbered = [&](const std::vector<Item> &items, std::uint32_t field) {
    std::vector<const Item *> found;
    for (const auto &item : items)
      if (item.field == field)
        found.push_back(&item);
    return found;
  };
  // The path of a cut as text: f<field>, i<index>, s:<key>, k<signed key>.
  using Step = EncodeBudget::PathStep;
  const auto text_of = [](const std::vector<Step> &path) {
    std::string out;
    for (const auto &step : path) {
      if (!out.empty())
        out += '/';
      switch (step.selector) {
      case EncodeBudget::Selector::field_number: out += "f" + std::to_string(step.number); break;
      case EncodeBudget::Selector::list_index: out += "i" + std::to_string(step.number); break;
      case EncodeBudget::Selector::string_key: out += "s:" + std::string(step.string_value); break;
      case EncodeBudget::Selector::signed_key:
        out += "k" + std::to_string(step.signed_value);
        break;
      default: out += "?"; break;
      }
    }
    return out;
  };
  // The rule of valid_capture_path in context_receiver.cpp, which is local to that file.
  const auto valid_path = [](const google::protobuf::Descriptor *root,
                             const std::vector<Step> &path) {
    const auto *current = root;
    const FD *pending = nullptr;
    for (const auto &step : path) {
      if (step.selector == EncodeBudget::Selector::field_number) {
        if (pending) {
          if (pending->is_repeated() || pending->type() != FD::TYPE_MESSAGE)
            return false;
          current = pending->message_type();
          pending = nullptr;
        }
        if (!current)
          return false;
        pending = current->FindFieldByNumber(static_cast<int>(step.number));
        if (!pending)
          return false;
        continue;
      }
      if (!pending || !pending->is_repeated())
        return false;
      if (step.selector == EncodeBudget::Selector::list_index) {
        current = pending->type() == FD::TYPE_MESSAGE ? pending->message_type() : nullptr;
      } else {
        if (pending->type() != FD::TYPE_MESSAGE)
          return false;
        current = pending->message_type();
        const auto *key = current->FindFieldByNumber(1);
        const bool matches =
            key && ((step.selector == EncodeBudget::Selector::string_key &&
                     key->type() == FD::TYPE_STRING) ||
                    (step.selector == EncodeBudget::Selector::signed_key &&
                     (key->type() == FD::TYPE_SINT32 || key->type() == FD::TYPE_SINT64)));
        if (!matches)
          return false;
      }
      pending = nullptr;
    }
    return true;
  };
  using Count = std::pair<std::uint64_t, std::uint64_t>;
  struct Cuts {
    std::vector<std::vector<Step>> paths;
    std::vector<Count> counts;
  };
  struct Encoded {
    std::string wire;
    Cuts cuts;
    bool ok = false;
    std::size_t depth = 0;
  };
  const auto encode = [&](const auto &map, std::size_t max_items) {
    std::array<std::byte, 4096> storage{};
    BoundedProtoWriter writer(storage);
    EncodeBudget budget;
    budget.max_items = max_items;
    Encoded out;
    budget.truncation = [](void *opaque, ::tracer::compat::span<const Step> path,
                           std::uint64_t total, std::uint64_t captured) noexcept {
      auto &cuts = *static_cast<Cuts *>(opaque);
      cuts.paths.emplace_back(path.begin(), path.end());
      cuts.counts.emplace_back(total, captured);
      return true;
    };
    budget.truncation_context = &out.cuts;
    // The record that holds the map is field 1 of the root.
    check(budget.push({EncodeBudget::Selector::field_number, 1}), "path");
    out.ok = encode_value(writer, 1, map, budget);
    out.depth = budget.depth;
    const auto wire = writer.finish();
    out.wire.assign(reinterpret_cast<const char *>(wire.data()), wire.size());
    return out;
  };
  const auto root_for = [&](const char *name, google::protobuf::DescriptorPool &pool) {
    const auto built = build(name, CodecAccess::snapshot_members, SchemaMapKeys::any);
    check(bool(built), std::string(name) + ": " + built.error);
    return root_of(built, pool);
  };
  {
    // A container key is one field 1 of the entry; an empty one is still there.
    const std::map<std::vector<int>, int> vectors{{{}, 10}, {{1, 2}, 20}};
    const auto out = encode(vectors, 100);
    check(out.ok && out.depth == 0 && out.cuts.paths.empty(), "vector keys were not encoded");
    const auto entries = walk(out.wire);
    check(entries.size() == 2 && entries[0].field == 1 && entries[1].field == 1, "two entries");
    const auto first = walk(entries[0].bytes), second = walk(entries[1].bytes);
    check(numbered(first, 1).size() == 1 && numbered(first, 1)[0]->wire == 2 &&
              numbered(first, 1)[0]->bytes.empty() && numbered(first, 2).size() == 1 &&
              numbered(first, 2)[0]->number == zigzag(10),
          "the empty key is not one empty message with its value");
    check(numbered(second, 1).size() == 1 && numbered(second, 2).size() == 1 &&
              numbered(second, 2)[0]->number == zigzag(20),
          "the second entry has not one key and one value");
    const auto elements = walk(numbered(second, 1)[0]->bytes);
    check(elements.size() == 2 && elements[0].field == 1 && elements[0].number == zigzag(1) &&
              elements[1].field == 1 && elements[1].number == zigzag(2),
          "the key's elements are not the items of its message");

    // The same, one container deeper.
    const std::map<std::vector<std::vector<int>>, int> nested{{{{1}, {2, 3}}, 5}};
    const auto deep = encode(nested, 100);
    check(deep.ok && deep.depth == 0, "nested container key was not encoded");
    const auto deep_entry = walk(walk(deep.wire)[0].bytes);
    check(numbered(deep_entry, 1).size() == 1 && numbered(deep_entry, 2)[0]->number == zigzag(5),
          "the nested key is not one field");
    const auto outer = walk(numbered(deep_entry, 1)[0]->bytes);
    check(outer.size() == 2 && outer[0].field == 1 && outer[1].field == 1, "the outer elements");
    const auto inner = walk(outer[1].bytes);
    check(inner.size() == 2 && inner[0].number == zigzag(2) && inner[1].number == zigzag(3),
          "the inner elements");
  }
  {
    const std::map<double, std::vector<int>> doubles{{1.5, {7, 8}}, {2.5, {}}};
    const auto out = encode(doubles, 100);
    check(out.ok && out.depth == 0, "double keys were not encoded");
    const auto entries = walk(out.wire);
    check(entries.size() == 2, "double entries");
    const auto first = walk(entries[0].bytes), second = walk(entries[1].bytes);
    check(numbered(first, 1).size() == 1 && numbered(first, 1)[0]->wire == 1 &&
              numbered(first, 1)[0]->number == bits(1.5) && numbered(first, 2).size() == 2 &&
              numbered(first, 2)[0]->number == zigzag(7) &&
              numbered(first, 2)[1]->number == zigzag(8),
          "the first double entry");
    check(numbered(second, 1).size() == 1 && numbered(second, 1)[0]->number == bits(2.5) &&
              numbered(second, 2).empty(),
          "the second double entry");
  }
  {
    // A disengaged optional key is no field 1: the entry reads the key as null.
    const std::map<std::optional<int>, int> optionals{{std::nullopt, 1}, {5, 2}};
    const auto out = encode(optionals, 100);
    check(out.ok && out.depth == 0, "optional keys were not encoded");
    const auto entries = walk(out.wire);
    check(entries.size() == 2, "optional entries");
    const auto none = walk(entries[0].bytes), some = walk(entries[1].bytes);
    check(numbered(none, 1).empty() && numbered(none, 2).size() == 1 &&
              numbered(none, 2)[0]->number == zigzag(1),
          "the disengaged key");
    check(numbered(some, 1).size() == 1 && numbered(some, 2)[0]->number == zigzag(2),
          "the engaged key");
    const auto value = walk(numbered(some, 1)[0]->bytes);
    check(value.size() == 1 && value[0].field == 1 && value[0].number == zigzag(5),
          "the engaged key is not a message with one value");

    const std::map<std::pair<int, int>, std::vector<int>> pairs{{{1, 2}, {7, 8}}, {{3, 4}, {}}};
    const auto pair_out = encode(pairs, 100);
    check(pair_out.ok && pair_out.depth == 0, "pair keys were not encoded");
    const auto pair_entries = walk(pair_out.wire);
    check(pair_entries.size() == 2, "pair entries");
    const auto pair_first = walk(pair_entries[0].bytes), pair_second = walk(pair_entries[1].bytes);
    check(numbered(pair_first, 1).size() == 1 && numbered(pair_first, 2).size() == 2 &&
              numbered(pair_second, 1).size() == 1 && numbered(pair_second, 2).empty(),
          "pair entries have not one key");
    const auto key = walk(numbered(pair_second, 1)[0]->bytes);
    check(key.size() == 2 && key[0].field == 1 && key[0].number == zigzag(3) &&
              key[1].field == 2 && key[1].number == zigzag(4),
          "the pair key is not first and second");
  }
  // A cut is reported under a path the schema accepts. A key with a selector keeps its
  // selector; any other key is selected by the position of the entry in this capture.
  {
    google::protobuf::DescriptorPool pool;
    const std::map<double, std::vector<int>> doubles{{1.5, {1}}, {2.5, {1, 2, 3}}};
    const auto out = encode(doubles, 2);
    check(out.ok && out.cuts.paths.size() == 1 && out.cuts.counts[0] == Count{3, 2},
          "the cut inside a mapped value");
    check(text_of(out.cuts.paths[0]) == "f1/f1/i1/f2", "path of a cut in a double-keyed value: " +
                                                           text_of(out.cuts.paths[0]));
    check(valid_path(root_for("DoubleVector", pool), out.cuts.paths[0]),
          "the schema refuses the path of a cut in a double-keyed value");
  }
  {
    google::protobuf::DescriptorPool pool;
    const std::map<std::vector<int>, int> vectors{{{0}, 1}, {{1, 2, 3}, 2}};
    const auto out = encode(vectors, 2);
    check(out.ok && out.cuts.paths.size() == 1 && out.cuts.counts[0] == Count{3, 2},
          "the cut inside a container key");
    check(text_of(out.cuts.paths[0]) == "f1/f1/i1/f1/f1",
          "path of a cut in a container key: " + text_of(out.cuts.paths[0]));
    check(valid_path(root_for("VectorKey", pool), out.cuts.paths[0]),
          "the schema refuses the path of a cut in a container key");
  }
  {
    google::protobuf::DescriptorPool pool;
    const std::map<std::string, std::vector<int>> strings{{"a", {1}}, {"b", {1, 2, 3}}};
    const auto out = encode(strings, 2);
    check(out.ok && out.cuts.paths.size() == 1 && text_of(out.cuts.paths[0]) == "f1/f1/s:b/f2",
          "a string key keeps its selector");
    check(valid_path(root_for("StringVector", pool), out.cuts.paths[0]),
          "the schema refuses the path of a cut in a string-keyed value");
  }
  {
    google::protobuf::DescriptorPool pool;
    const std::map<int, std::vector<int>> numbers{{4, {1}}, {5, {1, 2, 3}}};
    const auto out = encode(numbers, 2);
    check(out.ok && out.cuts.paths.size() == 1 && text_of(out.cuts.paths[0]) == "f1/f1/k5/f2",
          "an integer key keeps its selector");
    check(valid_path(root_for("IntVector", pool), out.cuts.paths[0]),
          "the schema refuses the path of a cut in an integer-keyed value");
  }
  // A retained state keeps the scalar rule, with a reason that names the key.
  for (const char *name : {"DoubleState", "RecordState"}) {
    const auto state =
        build_state_schema(context, *record(name), family(std::string("map_keys::") + name));
    check(!state && state.error.rfind("unsupported map key type '", 0) == 0,
          std::string(name) + " was accepted: " + state.error);
  }
  check(bool(build_state_schema(context, *record("ScalarState"),
                                family("map_keys::ScalarState"))),
        "a state with a string key is no longer accepted");
}
} // namespace

// A value snapshot has no ceiling on the size of its schema: any number of fields, in one
// record or spread over members, long names, and nesting up to what the codec holds. The
// limits of a context-state schema are what they were.
void verify_wide_record_schema(const std::vector<std::string> &arguments) {
  const auto check = [](bool ok, const std::string &what) {
    if (!ok)
      throw std::runtime_error("wide record schema: " + what);
  };
  std::ostringstream text;
  text << "#include <map>\n#include <vector>\nnamespace wide {\n";
  const auto record = [&](const std::string &name, std::size_t count, const std::string &prefix,
                          const char *type = "int") {
    text << "struct " << name << " {";
    for (std::size_t i = 1; i <= count; ++i)
      text << ' ' << type << ' ' << prefix << i << ';';
    text << " };\n";
  };
  for (const auto count : {127u, 128u, 129u, 300u, 5000u, 8193u, 18999u, 19000u})
    record("W" + std::to_string(count), count, "f");
  record("PartA", 64, "a");
  record("PartB", 64, "b");
  record("PartC", 4, "c");
  text << "struct Sum135 { PartA a; PartB b; PartC c; };\n";
  text << "struct LongNames {";
  for (int i = 1; i <= 64; ++i)
    text << " int customer_account_available_balance_minor_units_in_settlement_currency_"
         << (i < 10 ? "0" : "") << i << ';';
  text << " };\n";
  record("Vectors9000", 9000, "v", "std::vector<int>");
  // D0 holds an int; Dn holds a Dn-1 by value, so Dn has n + 1 records inside it.
  text << "struct D0 { int v = 0; };\n";
  for (int i = 1; i <= 70; ++i)
    text << "struct D" << i << " { D" << i - 1 << " d; };\n";
  // A map by value takes three steps of the capture path for two levels of depth, and a map in a
  // map two for one: Qk holds a map of Qk-1, MMn holds n maps in each other.
  text << "struct Q0 { int v = 0; };\n";
  for (int i = 1; i <= 33; ++i)
    text << "struct Q" << i << " { std::map<int, Q" << i - 1 << "> m; };\n";
  for (const int n : {62, 63}) {
    text << "struct MM" << n << " { ";
    for (int i = 0; i < n; ++i)
      text << "std::map<int, ";
    text << "int";
    for (int i = 0; i < n; ++i)
      text << ">";
    text << " m; };\n";
  }
  text << "}\n";
  auto ast = clang::tooling::buildASTFromCodeWithArgs(text.str(), arguments, "wide-record-fixture.cc");
  check(ast && !ast->getDiagnostics().hasErrorOccurred(), "the fixture did not parse");
  auto &context = ast->getASTContext();
  const auto type_of = [&](const std::string &name) {
    SchemaRecordFinder finder;
    finder.name = "wide::" + name;
    finder.TraverseDecl(context.getTranslationUnitDecl());
    check(finder.record != nullptr, "fixture record missing: " + name);
    return clang::QualType(finder.record->getTypeForDecl(), 0);
  };
  // The call shape of prepare_schema in value_snapshot_codegen.cpp.
  const auto build = [&](const std::string &name, SchemaLimits limits,
                         CodecAccess access = CodecAccess::snapshot_members) {
    StateFamilyKey family;
    family.source_lineage_id[0] = 0x2f;
    family.cpp_state_type = "wide::" + name;
    family.cpp_scope_type = "tracer::EventValueSnapshot";
    return build_payload_schema(context, type_of(name), family, limits, access, {},
                                SchemaRecursion::allow, SchemaBorrowedViews::allow,
                                SchemaMapKeys::any);
  };
  const auto fields_of = [&](const SchemaResult &built) {
    google::protobuf::FileDescriptorSet files;
    check(files.ParseFromString(built.record->descriptor_set), "descriptor does not parse");
    std::size_t count = 0;
    for (const auto &file : files.file())
      for (const auto &message : file.message_type())
        count += static_cast<std::size_t>(message.field_size());
    return count;
  };
  const auto unbounded = SchemaLimits::value_snapshot();

  // Any number of fields, up to the numbers protobuf has; the wrapper adds one field.
  for (const std::size_t count : {127u, 128u, 129u, 300u, 5000u, 8193u, 18999u}) {
    const auto name = "W" + std::to_string(count);
    const auto built = build(name, unbounded);
    check(bool(built), name + " was refused: " + built.error);
    check(fields_of(built) == count + 1, name + " lost fields in its descriptor");
    check(built.record->root->fields.at(0).message->fields.size() == count,
          name + " lost fields in its schema");
  }
  // The members of three records add up; no one of them is large.
  const auto sum = build("Sum135", unbounded);
  check(bool(sum), "Sum135 was refused: " + sum.error);
  check(fields_of(sum) == 1 + 3 + 64 + 64 + 4, "Sum135 lost fields in its descriptor");
  // 64 ordinary long names make a descriptor above 4096 bytes.
  const auto names = build("LongNames", unbounded);
  check(bool(names), "LongNames was refused: " + names.error);
  check(fields_of(names) == 65 && names.record->descriptor_set.size() > 4096,
        "LongNames is not above the old descriptor limit");
  // Every container is a role, and there is no limit to them.
  const auto vectors = build("Vectors9000", unbounded);
  check(bool(vectors) && vectors.record->container_roles.size() == 9000,
        "Vectors9000 was refused or lost roles: " + vectors.error);
  auto few_roles = unbounded;
  few_roles.roles = 8192;
  const auto refused_roles = build("Vectors9000", few_roles);
  check(!refused_roles && refused_roles.error == "container role count exceeds limit",
        "the role limit is not applied when it is set: " + refused_roles.error);

  // The codec renders for the widest record, one field number per member.
  const auto codec = render_payload_codec_source(context, type_of("W5000"), CodecAccess::snapshot_members,
                                                 {}, SchemaRecursion::allow, SchemaBorrowedViews::allow,
                                                 SchemaMapKeys::any, SchemaPolicies::any, unbounded);
  check(bool(codec), "the codec of W5000 was refused: " + codec.error);
  std::size_t encoded = 0;
  for (std::size_t at = codec.source.find("encode_value(w, field_number++"); at != std::string::npos;
       at = codec.source.find("encode_value(w, field_number++", at + 1))
    ++encoded;
  check(encoded == 5000, "the codec of W5000 encodes " + std::to_string(encoded) + " members");

  // More members than protobuf numbers below 19000: a hard error that says so.
  const auto numbering = build("W19000", unbounded);
  check(!numbering && numbering.error ==
                          "record has more members than protobuf field numbers below 19000 "
                          "allow: wide::W19000",
        "W19000 was not refused for its numbering: " + numbering.error);
  const auto numbering_codec =
      render_payload_codec_source(context, type_of("W19000"), CodecAccess::snapshot_members, {},
                                  SchemaRecursion::allow, SchemaBorrowedViews::allow,
                                  SchemaMapKeys::any, SchemaPolicies::any, unbounded);
  check(!numbering_codec && numbering_codec.error == numbering.error,
        "the codec and the schema disagree about W19000: " + numbering_codec.error);

  // Nesting by value: Dn holds n + 1 records and an int, which are n + 2 levels of the capture,
  // and the capture holds 64. So D62 is the deepest type, the one at 64 levels.
  for (const int n : {16, 18, 62}) {
    const auto name = "D" + std::to_string(n);
    const auto built = build(name, unbounded);
    check(bool(built), name + " was refused: " + built.error);
    check(fields_of(built) == static_cast<std::size_t>(n) + 2, name + " lost levels");
    const auto rendered = render_payload_codec_source(
        context, type_of(name), CodecAccess::snapshot_members, {}, SchemaRecursion::allow,
        SchemaBorrowedViews::allow, SchemaMapKeys::any, SchemaPolicies::any, unbounded);
    check(bool(rendered), name + " has no codec: " + rendered.error);
  }
  const std::string depth_message =
      "schema nesting limit exceeded: a snapshot carries at most 64 nested levels";
  for (const char *name : {"D63", "D64", "D70"}) {
    const auto built = build(name, unbounded);
    check(!built && built.error == depth_message, std::string(name) + " built: " + built.error);
    const auto rendered = render_payload_codec_source(
        context, type_of(name), CodecAccess::snapshot_members, {}, SchemaRecursion::allow,
        SchemaBorrowedViews::allow, SchemaMapKeys::any, SchemaPolicies::any, unbounded);
    check(!rendered && rendered.error == depth_message,
          std::string("the codec of ") + name + " was made: " + rendered.error);
  }

  // The same levels through maps: Qk is 2k + 2 levels (k maps and their values, the root and an
  // int), MMn is n + 2. The deepest that builds is Q31 and MM62; the next is refused with the
  // nesting message. What the schema accepts the capture and the reader hold at 64 levels
  // (tests/repl_recursive_snapshots.cpp).
  for (const char *name : {"Q31", "MM62"}) {
    const auto built = build(name, unbounded);
    check(bool(built), std::string(name) + " was refused: " + built.error);
  }
  for (const char *name : {"Q32", "Q33", "MM63"}) {
    const auto built = build(name, unbounded);
    check(!built && built.error == depth_message, std::string(name) + " built: " + built.error);
  }

  // The limits of a context-state schema (public members, default limits) are what they were.
  const auto retained = build("W8193", SchemaLimits{}, CodecAccess::public_members);
  check(!retained && retained.error == "schema field limit exceeded",
        "the field limit of a state schema changed: " + retained.error);
  const auto retained_depth = build("D40", SchemaLimits{}, CodecAccess::public_members);
  check(!retained_depth && retained_depth.error == "schema nesting limit exceeded",
        "the nesting limit of a state schema changed: " + retained_depth.error);
  const auto retained_names = build("LongNames", [] {
    SchemaLimits limits;
    limits.descriptor_bytes = 4096;
    return limits;
  }(), CodecAccess::public_members);
  check(!retained_names && retained_names.error == "descriptor bundle exceeds limit",
        "the descriptor limit of a state schema changed: " + retained_names.error);
  const auto retained_count = build("W129", [] {
    SchemaLimits limits;
    limits.fields = 128;
    return limits;
  }(), CodecAccess::public_members);
  check(!retained_count && retained_count.error == "schema field limit exceeded",
        "an explicit field limit is not applied: " + retained_count.error);
}


void verify_context_schema() {
  std::ifstream fixture(TRACER_TEST_SOURCE_DIR
                        "/tests/fixtures/shared_context_nested.cpp");
  const std::string source{std::istreambuf_iterator<char>(fixture), {}};
  std::vector<std::string> arguments{"-std=c++20",
                                     "-I" TRACER_TEST_SOURCE_DIR "/include",
                                     "-I" TRACER_TEST_SOURCE_DIR "/src",
                                     "-resource-dir=" TRACER_TEST_RESOURCE_DIR};
  arguments.insert(arguments.end(), std::begin(kContextSystemArguments),
                   std::end(kContextSystemArguments));
  auto ast = clang::tooling::buildASTFromCodeWithArgs(
      "#include \"tracer/callback.hpp\"\n" + source, arguments,
      "context-schema-fixture.cc");
  if (!ast || ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("shared context schema fixture failed to parse");
  SchemaRecordFinder state_finder;
  state_finder.name = "demo::RequestState";
  state_finder.TraverseDecl(ast->getASTContext().getTranslationUnitDecl());
  const auto *state = state_finder.record;
  if (!state)
    throw std::runtime_error("shared state fixture declaration not found");
  const auto generated_codec = render_state_codec_source(*state);
  if (!generated_codec)
    throw std::runtime_error("automatic C++ codec generation failed: " +
                             generated_codec.error);
  auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
      "#include \"tracer/callback.hpp\"\n#include \"context_codec.hpp\"\n" +
          source + generated_codec.source,
      arguments, "context-codec-fixture.cc");
  if (!codec_ast || codec_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error(
        "generated recursive C++ codec did not compile in the fixture AST");
  const std::string template_source = R"cpp(
namespace schema_template {
template<class T> struct Box { T value{}; };
struct Outer { Box<int> count; Box<double> ratio; };
}
)cpp";
  auto template_ast = clang::tooling::buildASTFromCodeWithArgs(
      template_source, arguments, "template-schema-fixture.cc");
  if (!template_ast || template_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("template schema fixture failed to parse");
  SchemaRecordFinder template_finder;
  template_finder.name = "schema_template::Outer";
  template_finder.TraverseDecl(
      template_ast->getASTContext().getTranslationUnitDecl());
  if (!template_finder.record)
    throw std::runtime_error("template outer record not found");
  const auto template_type = clang::QualType(
      template_finder.record->getTypeForDecl(), 0);
  StateFamilyKey template_family;
  template_family.source_lineage_id[0] = 0x74;
  template_family.cpp_state_type = "schema_template::Outer";
  template_family.cpp_scope_type = "schema_template::Scope";
  const auto template_schema = build_payload_schema(
      template_ast->getASTContext(), template_type, template_family);
  if (!template_schema)
    throw std::runtime_error("template schema failed: " + template_schema.error);
  assert(template_schema.record->root->fields.size() == 1);
  assert(template_schema.record->root->fields[0].message);
  const auto &template_fields =
      template_schema.record->root->fields[0].message->fields;
  assert(template_fields.size() == 2);
  assert(template_fields[0].cpp_type == "schema_template::Box<int>");
  assert(template_fields[1].cpp_type == "schema_template::Box<double>");
  assert(template_fields[0].message && template_fields[1].message);
  assert(template_fields[0].message->cpp_type == template_fields[0].cpp_type);
  assert(template_fields[1].message->cpp_type == template_fields[1].cpp_type);
  assert(template_fields[0].message->full_name !=
         template_fields[1].message->full_name);
  const auto template_codec = render_payload_codec_source(
      template_ast->getASTContext(), template_type);
  if (!template_codec)
    throw std::runtime_error("template codec failed: " + template_codec.error);
  auto template_codec_ast = clang::tooling::buildASTFromCodeWithArgs(
      "#include \"context_codec.hpp\"\n" + template_source +
          template_codec.source,
      arguments, "template-codec-fixture.cc");
  if (!template_codec_ast ||
      template_codec_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("generated template codec did not compile");
  StateFamilyKey family;
  family.source_lineage_id[0] = 1;
  family.cpp_state_type = "demo::RequestState";
  family.cpp_scope_type = "demo::RequestScope";
  auto view_ast = clang::tooling::buildASTFromCodeWithArgs(R"cpp(
#include "tracer/context.hpp"
#include <string_view>
#include <vector>
struct ViewScope {};
struct DirectView : tracer::shared_state<ViewScope> { std::string_view text; };
struct Nested { std::string_view text; };
struct NestedView : tracer::shared_state<ViewScope> { Nested nested; };
struct ViewList : tracer::shared_state<ViewScope> { std::vector<std::string_view> texts; };
)cpp", arguments, "string-view-state.cc");
  if (!view_ast || view_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("string_view fixture failed to parse");
  auto &view_context = view_ast->getASTContext();
  for (const char *name : {"DirectView", "NestedView", "ViewList"}) {
    SchemaRecordFinder finder;
    finder.name = name;
    finder.TraverseDecl(view_context.getTranslationUnitDecl());
    assert(finder.record);
    StateFamilyKey view_family{family.source_lineage_id, name, "ViewScope"};
    const auto rejected = build_state_schema(view_context, *finder.record, view_family);
    if (rejected || rejected.error.find("std::string_view") == std::string::npos)
      throw std::runtime_error("expected borrowed state diagnostic: " + rejected.error);
    const auto snapshot = build_payload_schema(view_context,
        clang::QualType(finder.record->getTypeForDecl(), 0), view_family, {},
        CodecAccess::snapshot_members);
    if (!snapshot)
      throw std::runtime_error("string_view snapshot failed: " + snapshot.error);
  }
  auto schema = build_state_schema(ast->getASTContext(), *state, family);
  if (!schema)
    throw std::runtime_error("automatic schema discovery failed: " +
                             schema.error);
  if (std::find(schema.record->container_roles.begin(),
                schema.record->container_roles.end(),
                "2=vector") == schema.record->container_roles.end() ||
      std::find(schema.record->container_roles.begin(),
                schema.record->container_roles.end(),
                "3=map") == schema.record->container_roles.end())
    throw std::runtime_error(
        "canonical container role metadata was not retained");
  auto user_hash_arguments = arguments;
  user_hash_arguments.emplace_back("-isystem");
  user_hash_arguments.emplace_back(TRACER_TEST_SOURCE_DIR "/tests/fixtures");
  auto user_hash_ast = clang::tooling::buildASTFromCodeWithArgs(
      "#include \"context_user_hash_specialization.hpp\"\n",
      user_hash_arguments, "context-user-hash-fixture.cc");
  if (!user_hash_ast || user_hash_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error(
        "user specialization -isystem fixture failed to parse");
  SchemaAliasFinder user_hash_alias;
  user_hash_alias.name = "ContextSchemaUserHashPayload";
  user_hash_alias.TraverseDecl(
      user_hash_ast->getASTContext().getTranslationUnitDecl());
  if (!user_hash_alias.alias)
    throw std::runtime_error("user hash specialization alias is absent");
  const auto user_hash_type = user_hash_alias.alias->getUnderlyingType();
  StateFamilyKey user_hash_family;
  user_hash_family.source_lineage_id[0] = 0x73;
  user_hash_family.cpp_state_type =
      user_hash_type.getNonReferenceType().getCanonicalType().getAsString();
  user_hash_family.cpp_scope_type = "demo::RequestScope";
  const auto user_hash_schema = build_payload_schema(
      user_hash_ast->getASTContext(), user_hash_type, user_hash_family);
  // A generic payload is copied and decoded back into typed objects, so a user std::hash
  // specialization in a -isystem project header is rejected...
  if (user_hash_schema ||
      user_hash_schema.error.find("hash") == std::string::npos ||
      user_hash_schema.error.find("specialization") == std::string::npos) {
    throw std::runtime_error(
        "user std::hash specialization in a -isystem project header was "
        "admitted or rejected without a hash-specialization diagnostic: " +
        user_hash_schema.error);
  }
  // ...and a captured value, which is only read, admits it (issue #174).
  const auto user_hash_captured = build_payload_schema(
      user_hash_ast->getASTContext(), user_hash_type, user_hash_family, {},
      CodecAccess::public_members, {}, SchemaRecursion::reject, SchemaBorrowedViews::reject,
      SchemaMapKeys::scalar, SchemaPolicies::any);
  if (!user_hash_captured ||
      user_hash_captured.record->root->fields[0].kind != SchemaKind::unordered_set) {
    throw std::runtime_error(
        "user std::hash specialization in a -isystem project header was rejected for a "
        "captured value: " + user_hash_captured.error);
  }
  // Without a capture plan a member that the generated codec cannot spell fails the value,
  // so that code generation never produces a codec that does not compile (#182). A standard
  // record is walked first, so that what is wrong with it is what is reported.
  const std::string capture_source = R"cpp(
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>
struct WithThread { std::thread worker; };
struct WithErrorCode { int head; std::error_code code; };
struct Outer { int head; WithThread inner; };
struct WithUnnamed { struct { int x; } inner; };
struct WithUnnamedArray { struct { int x; } items[2]; };
struct TwoUnnamed { struct { int p; } first; struct { int q; } second; };
struct SharedUnnamed { struct { int s; } a, b[2]; };
class PrivateUnnamed { struct { int h; } hidden_; public: int pub; };
struct EnclosedNamed { struct { struct In { int v; } in; } outer; };
struct NestedUnnamed { struct { struct { int z; } deep; int y; } mid; };
struct AnonymousGroup { struct { int a; float b; }; int tail; };
struct HiddenAnonymous { private: struct { int hid; int bits : 3; int &ref; }; public: int vis; };
struct InAnonymous { struct { struct { int w; } deep; int k; }; int tail; };
struct PointerOnly { struct { int x; } *p; std::unique_ptr<std::remove_pointer_t<decltype(p)>> owned; };
struct Receiver : std::remove_pointer_t<decltype(PointerOnly::p)> { int w; };
struct B2 { int b; };
struct AnonBase { struct : B2 { int x; }; int tail; };
struct TwoEnums { enum E { zero_a, x = 1 }; E own = x; struct { enum E { zero_b, y = 7 } e = y; } u; };
struct TwoIn { struct In { int a; }; std::pair<In, int> p1;
               struct { struct In { double d; long l; }; std::pair<In, int> p2; } u; };
struct Shapes { struct { int x; } a, *p; std::vector<decltype(a)> v; std::pair<decltype(a), int> pr;
                std::optional<decltype(a)> o; };
struct EnumBits { int a; struct { enum E { p, q } e : 2; } u; };
struct EnumPrivateBits { int a; class { enum E { p, q }; public: E e : 2; } u; };
struct UnionOwner { union { struct { int a; } s; int i; }; int tail; };
struct UnionInUnnamed { struct { union { struct { int a; } s; int i; }; } u; };
template <class T> struct Box { T v; };
struct BoxHolder { int head; struct { int x; } a; Box<decltype(a)> b; int tail; };
struct BoxEnum { int head; struct { enum Kind { k0, k1 } kind; } f; Box<decltype(f)::Kind> b; int tail; };
struct AtomicEnum { int head; struct { enum E { e0, e1 } v; } u; std::atomic<decltype(u)::E> at; int tail; };
namespace n1 { enum E { z1, a1 }; }
namespace n2 { enum E { z2, b2, c2 }; }
struct EnumNs { struct { int x; } u; std::pair<decltype(u), n1::E> p1; std::pair<decltype(u), n2::E> p2; };
struct CvPtrs { struct { int x; } u; std::pair<decltype(u), const decltype(u) *> c1;
                std::pair<decltype(u), decltype(u) *const> c2; };
struct Ptrs { struct { int x; } a; void (*cb)(decltype(a) *); int decltype(a)::* mp; };
template <class F> struct Task { F fn; int id; };
inline auto task_lambda = [] {};
struct HoldsTask { int head; Task<decltype(task_lambda)> t; };
template <class T> struct Box2 { enum Kind { z0, k1 }; struct Inner { int i; }; T v; };
struct NestedInBox { int head; struct { int x; } u; Box2<decltype(u)>::Kind k : 2;
                     Box2<decltype(u)>::Inner in; int tail; };
template <auto V> struct Tag { int t; };
struct TagHolder { int head; struct { enum Kind { low, high } kind; } f; Tag<decltype(f)::high> tag;
                   int tail; };
struct BaseSource { struct { int x; } a; };
struct BaseBox : Box<decltype(BaseSource::a)> { int w; };
inline auto lambda_base = [] {};
struct G : decltype(lambda_base) { int active = 1; };
struct StdHash { int head; struct { int x; } a; std::hash<decltype(a)> h; int tail; };
struct FollowRecord { struct Node { int v; }; Node *plain; struct { Node *next; } inner;
                      struct { int x; } a, *pa; };
typedef struct { int y; } Named;
struct WithNamed { Named named; };
struct WithAnonymousEnumBits { enum { p, q } anon_ : 2; };
class WithPrivateType { struct Inner { int a; }; Inner inner_; public: int pub; };
struct PlainRecord { int a; };
struct JsonNames { int count; int count_; int plain; int fooBar; int foo_bar; int field_9; };
)cpp";
  auto capture_ast = clang::tooling::buildASTFromCodeWithArgs(capture_source, arguments,
                                                              "capture-install-fixture.cc");
  if (!capture_ast || capture_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("capture install fixture failed to parse");
  auto &capture_context = capture_ast->getASTContext();
  const auto capture_codec = [&](const char *name, CodecAccess access) {
    SchemaRecordFinder finder;
    finder.name = name;
    finder.TraverseDecl(capture_context.getTranslationUnitDecl());
    if (!finder.record)
      throw std::runtime_error(std::string("capture fixture record is absent: ") + name);
    return render_payload_codec_source(
        capture_context, clang::QualType(finder.record->getTypeForDecl(), 0), access);
  };
  const auto expect_codec_error = [&](const char *name, CodecAccess access, const char *message) {
    const auto result = capture_codec(name, access);
    if (result || result.error != message)
      throw std::runtime_error(std::string("expected '") + message + "' for " + name +
                               ", got '" + result.error + "'");
  };
  const char *unnamed_record = "unnamed record type cannot be captured automatically";
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    expect_codec_error("WithThread", access, "unsupported standard type: std::thread");
    expect_codec_error("Outer", access, "unsupported standard type: std::thread");
    if (access == CodecAccess::public_members)
      expect_codec_error("WithUnnamed", access, unnamed_record);
    // A record that a typedef names for linkage has a spelling, so it is still captured.
    const auto named = capture_codec("WithNamed", access);
    if (!named)
      throw std::runtime_error("typedef-named unnamed struct member was rejected: " + named.error);
  }
  // std::error_code is read through its interface (#176), not through the pointer it keeps.
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    const auto code = capture_codec("WithErrorCode", access);
    if (!code || code.source.find("struct Codec<::std::error_code>") == std::string::npos)
      throw std::runtime_error("std::error_code member has no codec: " + code.error);
  }
  // A retained state has no arrays; the unnamed record is not what it is refused for.
  if (capture_codec("WithUnnamedArray", CodecAccess::public_members))
    throw std::runtime_error("a retained state took an array of unnamed structs");
  // No source can spell the enumeration of such a bit-field.
  expect_codec_error("WithAnonymousEnumBits", CodecAccess::snapshot_members,
                     "bit-field of an unnamed enumeration cannot be captured: anon_");
  // A snapshot names an unnamed record through the member that declares it (#171).
  const auto find_record = [&](const char *name) {
    SchemaRecordFinder finder;
    finder.name = name;
    finder.TraverseDecl(capture_context.getTranslationUnitDecl());
    if (!finder.record)
      throw std::runtime_error(std::string("capture fixture record is absent: ") + name);
    return finder.record;
  };
  const auto member_type = [&](const char *owner, const char *member) {
    for (const auto *field : find_record(owner)->fields())
      if (field->getName() == member)
        return field->getType();
    throw std::runtime_error(std::string("capture fixture member is absent: ") + member);
  };
  const auto capture_schema = [&](const char *name, clang::QualType type = {}) {
    if (type.isNull())
      type = clang::QualType(find_record(name)->getTypeForDecl(), 0);
    StateFamilyKey family;
    family.source_lineage_id[0] = 0x62;
    family.cpp_state_type = name;
    family.cpp_scope_type = "tracer::EventValueSnapshot";
    return build_payload_schema(capture_context, type, family, {}, CodecAccess::snapshot_members);
  };
  // The root message of a payload schema is a wrapper that holds the value.
  const auto value_message = [](const SchemaResult &schema) {
    return schema.record->root->fields.at(0).record();
  };
  const auto find_field = [](const SchemaMessage &message, const std::string &name) {
    for (const auto &field : message.fields)
      if (field.name == name)
        return &field;
    throw std::runtime_error("schema field is absent: " + name);
  };
  const auto expect_unnamed_error = [&](const char *name) {
    const auto codec = capture_codec(name, CodecAccess::snapshot_members);
    const auto schema = capture_schema(name);
    if (codec || schema || codec.error != unnamed_record || schema.error != unnamed_record)
      throw std::runtime_error(std::string(name) + " was not refused as unnamed: '" +
                               codec.error + "' / '" + schema.error + "'");
  };
  // Every name a reader sees, with no source location in it.
  const auto expect_no_locations = [](const SchemaResult &schema) {
    std::unordered_set<const SchemaMessage *> seen;
    const auto check = [](const std::string &text) {
      if (text.find(" at ") != std::string::npos || text.find(".cc") != std::string::npos)
        throw std::runtime_error("a source location is in the schema: " + text);
    };
    std::function<void(const SchemaMessage &)> message;
    std::function<void(const SchemaField &)> field;
    field = [&](const SchemaField &item) {
      check(item.cpp_type);
      check(item.enum_name);
      if (const auto record = item.record())
        message(*record);
      if (item.value)
        field(*item.value);
      if (item.key)
        field(*item.key);
    };
    message = [&](const SchemaMessage &item) {
      if (!seen.insert(&item).second)
        return;
      check(item.cpp_type);
      for (const auto &member : item.fields)
        field(member);
      for (const auto &left_out : item.unavailable) {
        check(left_out.cpp_type);
        check(left_out.owner);
      }
    };
    message(*schema.record->root);
  };
  // The generated codecs of the records below are compiled once, together: one source holds
  // what they share (the access helpers) once, and one parse of the headers serves them all.
  // A plan that left members out of some of them serves the others, which it never saw.
  std::vector<clang::QualType> compiled_roots;
  CapturePlan shared_plan;
  SnapshotFieldSelection shared_selection;
  shared_selection.plan = &shared_plan;
  const auto compile_together = [&] {
    const auto together = render_context_codec_sources(
        capture_context, {}, compiled_roots, CodecAccess::snapshot_members, shared_selection);
    if (!together)
      throw std::runtime_error("the codecs of records with unnamed members were not generated: " +
                               together.error);
    auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + capture_source + together.source, arguments,
        "capture-unnamed-codecs-fixture.cc");
    if (!codec_ast || codec_ast->getDiagnostics().hasErrorOccurred())
      throw std::runtime_error("the codecs of records with unnamed members did not compile");
  };
  for (const char *name :
       {"WithUnnamed", "WithUnnamedArray", "TwoUnnamed", "SharedUnnamed", "PrivateUnnamed",
        "EnclosedNamed", "NestedUnnamed", "AnonymousGroup", "HiddenAnonymous", "InAnonymous", "Shapes",
        "TwoEnums", "TwoIn", "EnumBits", "EnumNs", "CvPtrs", "Ptrs"}) {
    const auto codec = capture_codec(name, CodecAccess::snapshot_members);
    if (!codec)
      throw std::runtime_error(std::string("a record with an unnamed member was not captured: ") +
                               name + ": " + codec.error);
    // Nothing in the generated code spells what has no spelling.
    for (const char *unspellable :
         {"(unnamed struct", "(unnamed class", "(anonymous struct", "(anonymous class"})
      if (codec.source.find(unspellable) != std::string::npos)
        throw std::runtime_error(std::string("generated code spells an unnamed type: ") + name);
    const auto schema = capture_schema(name);
    if (!schema)
      throw std::runtime_error(std::string("no schema for a record with an unnamed member: ") +
                               name + ": " + schema.error);
    expect_no_locations(schema);
    // The generated code compiles (below, with the others): every name it spells exists.
    compiled_roots.push_back(clang::QualType(find_record(name)->getTypeForDecl(), 0));
    // Public members keep refusing the record: a retained state is named by its own members.
    if (capture_codec(name, CodecAccess::public_members))
      throw std::runtime_error(std::string("a retained state took an unnamed member: ") + name);
  }
  {
    const auto codec = capture_codec("WithUnnamed", CodecAccess::snapshot_members);
    if (codec.source.find("MemberRecord<decltype(member(MemberTag") == std::string::npos)
      throw std::runtime_error("an unnamed member type is not named through the member");
    const auto schema = capture_schema("WithUnnamed");
    const auto inner = find_field(*value_message(schema), "inner");
    if (inner->kind != SchemaKind::message ||
        inner->record()->cpp_type != "WithUnnamed::(unnamed struct inner)" ||
        inner->record()->fields.size() != 1 || inner->record()->fields[0].name != "x")
      throw std::runtime_error("an unnamed struct member is not a message with its members");
  }
  {
    // One message each; the name of the member that declares the record tells them apart.
    const auto schema = capture_schema("TwoUnnamed");
    const auto first = find_field(*value_message(schema), "first")->record();
    const auto second = find_field(*value_message(schema), "second")->record();
    if (first->cpp_type == second->cpp_type ||
        first->cpp_type != "TwoUnnamed::(unnamed struct first)" ||
        second->cpp_type != "TwoUnnamed::(unnamed struct second)" ||
        ident_for_test(first->cpp_type) == ident_for_test(second->cpp_type))
      throw std::runtime_error("two unnamed structs of one record share a message name");
    // `struct {...} a, b[2];` is one record, named by the first declarator.
    const auto shared = capture_schema("SharedUnnamed");
    const auto *a = find_field(*value_message(shared), "a");
    const auto *b = find_field(*value_message(shared), "b");
    if (a->record() != b->value->record() || b->fixed_count != 2 ||
        a->record()->cpp_type != "SharedUnnamed::(unnamed struct a)")
      throw std::runtime_error("declarators of one unnamed struct are not one message");
  }
  {
    const auto schema = capture_schema("PrivateUnnamed");
    const auto *hidden = find_field(*value_message(schema), "hidden_");
    if (hidden->kind != SchemaKind::message || hidden->record()->fields.size() != 1)
      throw std::runtime_error("a private unnamed struct member is not described");
    const auto codec = capture_codec("PrivateUnnamed", CodecAccess::snapshot_members);
    if (codec.source.find("member(snapshot_access::Tag") == std::string::npos)
      throw std::runtime_error("a private unnamed struct member is read without the grant");
  }
  {
    const auto schema = capture_schema("EnclosedNamed");
    const auto inner = find_field(*find_field(*value_message(schema), "outer")->record(), "in");
    if (inner->record()->cpp_type != "EnclosedNamed::(unnamed struct outer)::In")
      throw std::runtime_error("a record named inside an unnamed one is called " +
                               inner->record()->cpp_type);
    const auto codec = capture_codec("EnclosedNamed", CodecAccess::snapshot_members);
    if (codec.source.find("::In>") == std::string::npos)
      throw std::runtime_error("a record inside an unnamed one is not named through it");
    const auto nested = capture_schema("NestedUnnamed");
    const auto deep = find_field(*find_field(*value_message(nested), "mid")->record(), "deep");
    if (deep->record()->cpp_type !=
        "NestedUnnamed::(unnamed struct mid)::(unnamed struct deep)")
      throw std::runtime_error("an unnamed struct in an unnamed struct is called " +
                               deep->record()->cpp_type);
  }
  {
    // An anonymous struct is a message of its own in its owner, under a field of its own.
    const auto schema = capture_schema("AnonymousGroup");
    const auto *group = find_field(*value_message(schema), "__anonymous_struct_0");
    if (group->number != 1 || group->kind != SchemaKind::message ||
        group->record()->cpp_type != "AnonymousGroup::(anonymous struct #0)" ||
        group->record()->fields.size() != 2 || group->record()->fields[0].name != "a" ||
        group->record()->fields[1].number != 2 || find_field(*value_message(schema), "tail")->number != 2)
      throw std::runtime_error("an anonymous struct is not a numbered message of its owner");
    const auto codec = capture_codec("AnonymousGroup", CodecAccess::snapshot_members);
    if (codec.source.find("anonymous_ok_") == std::string::npos ||
        codec.source.find("Codec<::AnonymousGroup::") != std::string::npos)
      throw std::runtime_error("an anonymous struct is not encoded in place by its owner");
    // An unnamed struct declared inside an anonymous struct is named through the member that
    // declares it, which is a member of the record around both.
    const auto in_anonymous = capture_schema("InAnonymous");
    const auto *around = find_field(*value_message(in_anonymous), "__anonymous_struct_0");
    if (find_field(*around->record(), "deep")->record()->cpp_type !=
        "InAnonymous::(anonymous struct #0)::(unnamed struct deep)")
      throw std::runtime_error("an unnamed struct in an anonymous struct is called " +
                               find_field(*around->record(), "deep")->record()->cpp_type);
    // The bit-field and the reference sit at their offset in the owner; the hidden struct is
    // read through the grants of the record around it.
    const auto hidden = capture_codec("HiddenAnonymous", CodecAccess::snapshot_members);
    if (hidden.source.find("member(snapshot_access::Tag") == std::string::npos ||
        hidden.source.find("snapshot_access::bit_field<int>") == std::string::npos ||
        hidden.source.find("snapshot_access::reference_address") == std::string::npos)
      throw std::runtime_error("members of a private anonymous struct are not read: " +
                               hidden.source);
  }
  {
    // An enumeration declared in a record with no plain name is a type of its own: Clang spells
    // it `S::E` like the one of the record around it, and the two must not share a descriptor.
    const auto schema = capture_schema("TwoEnums");
    const auto *own = find_field(*value_message(schema), "own");
    const auto *inner = find_field(*find_field(*value_message(schema), "u")->record(), "e");
    if (own->enum_name != "enum TwoEnums::E" ||
        inner->enum_name != "TwoEnums::(unnamed struct u)::E" ||
        own->enum_values.size() != 2 || own->enum_values[1].second != 1 ||
        inner->enum_values.size() != 2 || inner->enum_values[1].second != 7)
      throw std::runtime_error("two enumerations of one name were not told apart: " +
                               own->enum_name + " / " + inner->enum_name);
    google::protobuf::FileDescriptorSet descriptors;
    std::size_t enumerations = 0;
    if (!descriptors.ParseFromString(schema.record->descriptor_set))
      throw std::runtime_error("TwoEnums descriptor set did not parse");
    for (const auto &file : descriptors.file())
      enumerations += file.enum_type_size();
    if (enumerations != 2)
      throw std::runtime_error("two enumerations did not get two descriptor enums");
    // The same holds for a template specialization that names a record of the same name.
    const auto ins = capture_schema("TwoIn");
    const auto *first = find_field(*value_message(ins), "p1");
    const auto *second = find_field(*find_field(*value_message(ins), "u")->record(), "p2");
    if (first->cpp_type == second->cpp_type ||
        ident_for_test(first->record()->cpp_type) == ident_for_test(second->record()->cpp_type) ||
        second->cpp_type != "std::pair<TwoIn::(unnamed struct u)::In, int>")
      throw std::runtime_error("two pairs of records of one name were not told apart: " +
                               first->cpp_type + " / " + second->cpp_type);
    // Pointers, containers and standard types of an unnamed struct carry no location either.
    const auto shapes = capture_schema("Shapes");
    if (find_field(*value_message(shapes), "p")->cpp_type != "Shapes::(unnamed struct a) *" ||
        find_field(*value_message(shapes), "v")->cpp_type.find("(unnamed struct a)") ==
            std::string::npos ||
        find_field(*value_message(shapes), "pr")->cpp_type !=
            "std::pair<Shapes::(unnamed struct a), int>")
      throw std::runtime_error("a type of an unnamed struct is not spelled by it: " +
                               find_field(*value_message(shapes), "p")->cpp_type);
    // A bit-field of such an enumeration is named through the alias of the struct around it.
    const auto bits = capture_codec("EnumBits", CodecAccess::snapshot_members);
    if (!bits || bits.source.find("::E>(__builtin_addressof") == std::string::npos)
      throw std::runtime_error("the enumeration of a bit-field is not named through its record");
    // A union keeps the text of its alternatives that it always had.
    const auto union_codec = capture_codec("UnionOwner", CodecAccess::snapshot_members);
    const auto *anonymous_union =
        (*find_record("UnionOwner")->fields().begin())->getType()->getAsCXXRecordDecl();
    if (!union_codec ||
        union_codec.source.find(anonymous_union->getQualifiedNameAsString() +
                                "::(unnamed struct) s; int i") == std::string::npos)
      throw std::runtime_error("the alternatives of an anonymous union changed: " + union_codec.source);
    // A private enumeration of the unnamed struct cannot be named through its alias: the member
    // is left out on both sides, with one reason; without a plan the codec refuses the record.
    const char *unnameable =
        "bit-field of an enumeration that generated code cannot name cannot be captured: e";
    expect_codec_error("EnumPrivateBits", CodecAccess::snapshot_members, unnameable);
    CapturePlan plan;
    SnapshotFieldSelection selection;
    selection.plan = &plan;
    const auto type = clang::QualType(find_record("EnumPrivateBits")->getTypeForDecl(), 0);
    StateFamilyKey family;
    family.source_lineage_id[0] = 0x63;
    family.cpp_state_type = "EnumPrivateBits";
    family.cpp_scope_type = "tracer::EventValueSnapshot";
    const auto planned = build_payload_schema(capture_context, type, family, {},
                                              CodecAccess::snapshot_members, selection);
    if (!planned)
      throw std::runtime_error("the schema of a record with an unnameable enumeration failed: " +
                               planned.error);
    const auto &anonymous = *find_field(*value_message(planned), "u")->record();
    if (anonymous.unavailable.size() != 1 || anonymous.unavailable[0].reason != unnameable)
      throw std::runtime_error("the bit-field of an unnameable enumeration is not left out");
    const auto left_out = render_payload_codec_source(capture_context, type,
                                                      CodecAccess::snapshot_members, selection);
    if (!left_out || left_out.source.find("++field_number;") == std::string::npos)
      throw std::runtime_error("the codec does not skip the member the schema left out: " +
                               left_out.error);
    // An anonymous struct with a base: the codec walks no bases there, so neither is accepted.
    expect_unnamed_error("AnonBase");
    // A base that no member names, where members are selected and bases are not gathered, and
    // a base that is a specialization over an unnamed type: the schema refuses what the codec
    // refuses, with a plan, without one and with members selected.
    // A selected member that comes from the base is what makes it matter.
    for (const char *name : {"Receiver", "BaseBox"}) {
      SnapshotFieldSelection receiver;
      receiver.record = find_record(name);
      receiver.names = {"w", std::string(name) == "Receiver" ? "x" : "v"};
      const auto type = clang::QualType(receiver.record->getTypeForDecl(), 0);
      const auto based = render_payload_codec_source(capture_context, type,
                                                     CodecAccess::snapshot_members, receiver);
      StateFamilyKey family;
      family.source_lineage_id[0] = 0x66;
      family.cpp_state_type = name;
      family.cpp_scope_type = "tracer::EventValueSnapshot";
      const auto schema = build_payload_schema(capture_context, type, family, {},
                                               CodecAccess::snapshot_members, receiver);
      if (based || schema || based.error != unnamed_record || schema.error != unnamed_record)
        throw std::runtime_error(std::string("a base without a name was not refused: ") + name +
                                 " '" + based.error + "' / '" + schema.error + "'");
      CapturePlan plan;
      SnapshotFieldSelection planned;
      planned.plan = &plan;
      const auto partial = build_payload_schema(capture_context, type, family, {},
                                                CodecAccess::snapshot_members, planned);
      const auto partial_codec = render_payload_codec_source(
          capture_context, type, CodecAccess::snapshot_members, planned);
      if (partial || partial_codec || partial.error != unnamed_record ||
          partial_codec.error != unnamed_record)
        throw std::runtime_error(std::string("a base without a name was not refused under a plan: ") +
                                 name);
    }
    expect_unnamed_error("BaseBox");
    // Where no selected member comes from a base that no name reaches, nothing reads it and the
    // base is not named: the record is captured, and the codec spells no part of the base.
    for (const char *name : {"Receiver", "BaseBox", "G"}) {
      SnapshotFieldSelection receiver;
      receiver.record = find_record(name);
      receiver.names = {std::string(name) == "G" ? "active" : "w"};
      const auto type = clang::QualType(receiver.record->getTypeForDecl(), 0);
      StateFamilyKey family;
      family.source_lineage_id[0] = 0x68;
      family.cpp_state_type = name;
      family.cpp_scope_type = "tracer::EventValueSnapshot";
      const auto schema = build_payload_schema(capture_context, type, family, {},
                                               CodecAccess::snapshot_members, receiver);
      const auto codec = render_payload_codec_source(capture_context, type,
                                                     CodecAccess::snapshot_members, receiver);
      if (!schema || !codec || codec.source.find("(lambda") != std::string::npos ||
          codec.source.find("(unnamed") != std::string::npos ||
          codec.source.find("Box<") != std::string::npos)
        throw std::runtime_error(std::string("an unselected base was named or refused: ") + name +
                                 " '" + schema.error + "' / '" + codec.error + "'");
      if (std::string(name) == "G") {
        auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
            "#include \"context_codec.hpp\"\n" + capture_source + codec.source, arguments,
            "capture-unselected-base-fixture.cc");
        if (!codec_ast || codec_ast->getDiagnostics().hasErrorOccurred())
          throw std::runtime_error("the codec of a record with an unselected lambda base did not "
                                   "compile");
      }
    }
    // A record or enumeration declared inside a specialization over an unnamed type, and a
    // value argument of one: left out under a plan, refused without one; siblings captured.
    expect_unnamed_error("NestedInBox");
    expect_unnamed_error("TagHolder");
    const struct {
      const char *name;
      std::vector<std::pair<std::string, std::string>> left_out;
      std::vector<std::pair<std::string, std::uint32_t>> kept;
    } nested_cases[] = {
        {"NestedInBox",
         {{"k", std::string("bit-field of an enumeration that generated code cannot name cannot be "
                            "captured: k")},
          {"in", unnamed_record}},
         {{"head", 1}, {"u", 2}, {"tail", 5}}},
        {"TagHolder", {{"tag", unnamed_record}}, {{"head", 1}, {"f", 2}, {"tail", 4}}},
    };
    for (const auto &item : nested_cases) {
      auto &selection = shared_selection;
      const auto type = clang::QualType(find_record(item.name)->getTypeForDecl(), 0);
      StateFamilyKey family;
      family.source_lineage_id[0] = 0x67;
      family.cpp_state_type = item.name;
      family.cpp_scope_type = "tracer::EventValueSnapshot";
      const auto planned = build_payload_schema(capture_context, type, family, {},
                                                CodecAccess::snapshot_members, selection);
      if (!planned)
        throw std::runtime_error(std::string("no partial schema for ") + item.name + ": " +
                                 planned.error);
      const auto &message = *value_message(planned);
      if (message.unavailable.size() != item.left_out.size() ||
          message.fields.size() != item.kept.size())
        throw std::runtime_error(std::string("unexpected members left out of ") + item.name);
      for (std::size_t i = 0; i < item.left_out.size(); ++i)
        if (message.unavailable[i].name != item.left_out[i].first ||
            message.unavailable[i].reason != item.left_out[i].second)
          throw std::runtime_error(std::string("wrong reason for ") + item.left_out[i].first);
      for (const auto &[name, number] : item.kept)
        if (find_field(message, name)->number != number)
          throw std::runtime_error(std::string("a sibling was renumbered: ") + name);
      expect_no_locations(planned);
      const auto codec = render_payload_codec_source(capture_context, type,
                                                     CodecAccess::snapshot_members, selection);
      if (!codec)
        throw std::runtime_error(std::string("no partial codec for ") + item.name + ": " + codec.error);
      compiled_roots.push_back(type);
      if (std::string(item.name) == "NestedInBox") {
        // Their names carry the specialization spelled out, and no location.
        if (message.unavailable[0].cpp_type != "Box2<NestedInBox::(unnamed struct u)>::Kind" ||
            message.unavailable[1].cpp_type != "Box2<NestedInBox::(unnamed struct u)>::Inner")
          throw std::runtime_error("a type declared in a specialization is called " +
                                   message.unavailable[0].cpp_type + " / " +
                                   message.unavailable[1].cpp_type);
      }
    }
    // A standard record that is unsupported keeps its own reason.
    const auto hashed = capture_codec("StdHash", CodecAccess::snapshot_members);
    if (hashed || hashed.error.rfind("unsupported standard type", 0) != 0)
      throw std::runtime_error("a standard record lost its reason: '" + hashed.error + "'");
    compile_together();
  }
  {
    // A template specialization whose argument has no plain name, and a standard value of
    // one, cannot be spelled by generated code: the member is left out under a plan and the
    // record is refused without one, with siblings captured either way.
    expect_unnamed_error("BoxHolder");
    expect_unnamed_error("BoxEnum");
    const auto atomic = capture_codec("AtomicEnum", CodecAccess::snapshot_members);
    if (atomic || atomic.error.rfind("generated code cannot name std::atomic<", 0) != 0)
      throw std::runtime_error("a standard value of an unnamed enumeration was not refused: '" +
                               atomic.error + "'");
    for (const char *name : {"BoxHolder", "BoxEnum", "AtomicEnum"}) {
      auto &selection = shared_selection;
      const auto type = clang::QualType(find_record(name)->getTypeForDecl(), 0);
      StateFamilyKey family;
      family.source_lineage_id[0] = 0x64;
      family.cpp_state_type = name;
      family.cpp_scope_type = "tracer::EventValueSnapshot";
      const auto planned = build_payload_schema(capture_context, type, family, {},
                                                CodecAccess::snapshot_members, selection);
      if (!planned)
        throw std::runtime_error(std::string("no partial schema for ") + name + ": " + planned.error);
      const auto &message = *value_message(planned);
      const bool box = std::string(name) != "AtomicEnum";
      const std::string left_out = box ? "b" : "at";
      if (message.unavailable.size() != 1 || message.unavailable[0].name != left_out ||
          (box ? message.unavailable[0].reason != unnamed_record
               : message.unavailable[0].reason.rfind("generated code cannot name", 0) != 0) ||
          find_field(message, "head")->number != 1 || find_field(message, "tail")->number != 4)
        throw std::runtime_error(std::string("the member that cannot be named was not left out: ") +
                                 name);
      const auto codec = render_payload_codec_source(capture_context, type,
                                                     CodecAccess::snapshot_members, selection);
      if (!codec)
        throw std::runtime_error(std::string("no partial codec for ") + name + ": " + codec.error);
      compiled_roots.push_back(type);
    }
    // Enumerations of one name in two namespaces: two messages, two sets of enumerators.
    const auto spaces = capture_schema("EnumNs");
    const auto *first = find_field(*value_message(spaces), "p1");
    const auto *second = find_field(*value_message(spaces), "p2");
    if (first->cpp_type == second->cpp_type ||
        ident_for_test(first->record()->cpp_type) == ident_for_test(second->record()->cpp_type) ||
        find_field(*first->record(), "second")->enum_values.size() != 2 ||
        find_field(*second->record(), "second")->enum_values.size() != 3)
      throw std::runtime_error("enumerations of two namespaces were not told apart: " +
                               first->cpp_type + " / " + second->cpp_type);
    // The pointer's own qualifiers sit after the `*`.
    const auto cv = capture_schema("CvPtrs");
    const auto &c1 = find_field(*value_message(cv), "c1")->cpp_type;
    const auto &c2 = find_field(*value_message(cv), "c2")->cpp_type;
    if (c1 == c2 || c1.find("const CvPtrs::(unnamed struct u) *") == std::string::npos ||
        c2.find("CvPtrs::(unnamed struct u) *const") == std::string::npos)
      throw std::runtime_error("pointer qualifiers are not told apart: " + c1 + " / " + c2);
    // A function pointer and a member pointer to an unnamed struct carry no location.
    expect_no_locations(capture_schema("Ptrs"));
    // The alternatives of a union in an unnamed struct have no location either.
    const auto union_in = capture_codec("UnionInUnnamed", CodecAccess::snapshot_members);
    if (!union_in ||
        union_in.source.find("UnionInUnnamed::(unnamed struct u)::(anonymous union #0)::(unnamed "
                             "struct) s; int i") == std::string::npos ||
        union_in.source.find("union at ") != std::string::npos)
      throw std::runtime_error("the alternatives of a union in an unnamed struct are wrong: " +
                               union_in.source);
  }
  {
    // A closure type keeps the text it always had.
    const auto task_type = member_type("HoldsTask", "t");
    clang::PrintingPolicy policy(capture_context.getLangOpts());
    policy.SuppressTagKeyword = true;
    const auto task_name = task_type.getCanonicalType().getAsString(policy);
    const auto *task = task_type->getAsCXXRecordDecl();
    const auto lambda_name =
        (*task->fields().begin())->getType().getCanonicalType().getAsString(policy);
    CapturePlan plan;
    SnapshotFieldSelection selection;
    selection.plan = &plan;
    StateFamilyKey family;
    family.source_lineage_id[0] = 0x65;
    family.cpp_state_type = "HoldsTask";
    family.cpp_scope_type = "tracer::EventValueSnapshot";
    const auto planned = build_payload_schema(
        capture_context, clang::QualType(find_record("HoldsTask")->getTypeForDecl(), 0), family, {},
        CodecAccess::snapshot_members, selection);
    if (!planned)
      throw std::runtime_error("the schema of a record with a closure failed: " + planned.error);
    const auto *held = find_field(*value_message(planned), "t");
    if (held->cpp_type != task_name || held->record()->cpp_type != task_name ||
        held->record()->unavailable.size() != 1 ||
        held->record()->unavailable[0].cpp_type != lambda_name ||
        lambda_name.find("(lambda") == std::string::npos)
      throw std::runtime_error("a closure type is not spelled as it was: " + task_name + " / " +
                               lambda_name);
  }
  {
    // A path through, or to, a record with no plain name is not followed.
    const auto *follow = find_record("FollowRecord");
    std::vector<::tracer::snapshot_members::Step> steps;
    if (!::tracer::snapshot_members::resolve(follow, "plain", steps) ||
        ::tracer::snapshot_members::resolve(follow, "inner.next", steps) ||
        !::tracer::snapshot_members::names_unnamed_record(follow, "inner.next") ||
        ::tracer::snapshot_members::names_unnamed_record(follow, "plain") ||
        ::tracer::snapshot_members::names_unnamed_record(follow, "nothing") ||
        !::tracer::snapshot_members::names_unnamed_record(follow, "pa") ||
        ::tracer::snapshot_members::classify(member_type("FollowRecord", "pa")) !=
            ::tracer::snapshot_members::Referent::other)
      throw std::runtime_error("followed paths through unnamed structs are not told apart");
  }
  // No member names the record, or the value is of the unnamed type itself: nothing in
  // generated code can spell it.
  expect_unnamed_error("PointerOnly");
  {
    const auto codec = [&] {
      return render_payload_codec_source(capture_context, member_type("WithUnnamed", "inner"),
                                         CodecAccess::snapshot_members);
    }();
    const auto schema = capture_schema("WithUnnamed::inner", member_type("WithUnnamed", "inner"));
    if (codec || schema || codec.error != unnamed_record || schema.error != unnamed_record)
      throw std::runtime_error("a value of an unnamed type was not refused: '" + codec.error +
                               "' / '" + schema.error + "'");
  }
  // A type only its class can name is reached through an alias; one anyone can name is not.
  const auto private_codec = capture_codec("WithPrivateType", CodecAccess::snapshot_members);
  if (!private_codec || private_codec.source.find("GrantType<") == std::string::npos)
    throw std::runtime_error("a private nested type was not named through an alias: " +
                             private_codec.error);
  const auto plain_codec = capture_codec("PlainRecord", CodecAccess::snapshot_members);
  if (!plain_codec || plain_codec.source.find("GrantType<") != std::string::npos)
    throw std::runtime_error("an accessible type was named through an alias: " + plain_codec.error);
  {
    // A snapshot field keeps its own name unless another one conflicts with it in JSON or
    // the name looks like a generated one; those are numbered, with the name as json_name.
    SchemaRecordFinder finder;
    finder.name = "JsonNames";
    finder.TraverseDecl(capture_context.getTranslationUnitDecl());
    if (!finder.record)
      throw std::runtime_error("JsonNames fixture record is absent");
    StateFamilyKey family;
    family.source_lineage_id[0] = 0x61;
    family.cpp_state_type = "JsonNames";
    family.cpp_scope_type = "tracer::EventValueSnapshot";
    const auto names = build_payload_schema(
        capture_context, clang::QualType(finder.record->getTypeForDecl(), 0), family, {},
        CodecAccess::snapshot_members);
    if (!names)
      throw std::runtime_error("JsonNames schema failed: " + names.error);
    google::protobuf::FileDescriptorSet descriptors;
    if (!descriptors.ParseFromString(names.record->descriptor_set))
      throw std::runtime_error("JsonNames descriptor set did not parse");
    google::protobuf::DescriptorPool names_pool;
    for (const auto &file : descriptors.file())
      if (!names_pool.BuildFile(file))
        throw std::runtime_error("JsonNames descriptors failed validation");
    std::size_t checked = 0;
    for (const auto &file : descriptors.file())
      for (const auto &message : file.message_type()) {
        if (message.field_size() != 6)
          continue;
        ++checked;
        for (const auto &field : message.field()) {
          const bool alone = field.json_name().empty();
          const auto &wanted = alone ? field.name() : field.json_name();
          const bool unique = wanted == "plain";
          if (alone != unique || (!alone && field.name() != "field_" + std::to_string(field.number())))
            throw std::runtime_error("wrong name for snapshot field " + wanted + ": " +
                                     field.name() + " / " + field.json_name());
        }
      }
    if (checked != 1)
      throw std::runtime_error("JsonNames message not found in the descriptor");
  }
  google::protobuf::DescriptorPool pool;
  google::protobuf::FileDescriptorSet definitions;
  if (!definitions.ParseFromString(schema.record->descriptor_set))
    throw std::runtime_error("descriptor set did not parse");
  for (const auto &f : definitions.file())
    if (!pool.BuildFile(f))
      throw std::runtime_error(
          "generated recursive descriptors failed validation");
  const auto *root = pool.FindMessageTypeByName(schema.record->root_type);
  if (!root || root->field_count() != 4)
    throw std::runtime_error("root descriptor lost fixture fields");
  std::shared_ptr<const SchemaRecord> schema_ref = schema.record;
  const std::array<std::string_view, 2> nested_path{"items", "sku"};
  const auto query = query_field_path(
      ::tracer::compat::span<const std::shared_ptr<const SchemaRecord>>(&schema_ref, 1),
      nested_path);
  if (query.size() != 1 || !query[0].present ||
      query[0].kind != SchemaKind::string)
    throw std::runtime_error("recursive cross-revision field query failed");
  StateFamilyKey int_family;
  int_family.source_lineage_id[0] = 0x71;
  int_family.cpp_state_type = "int";
  int_family.cpp_scope_type = "demo::RequestScope";
  auto int_payload = build_payload_schema(
      ast->getASTContext(), ast->getASTContext().IntTy, int_family);
  if (!int_payload || int_payload.record->root->fields.size() != 1 ||
      int_payload.record->root->fields[0].name != "value" ||
      int_payload.record->root->fields[0].kind != SchemaKind::signed_integer)
    throw std::runtime_error("generic scalar payload wrapper schema failed");
  auto generic_payload_ref =
      std::shared_ptr<const SchemaRecord>(int_payload.record);
  const std::array<std::string_view, 1> generic_value_path{"value"};
  const auto generic_query = query_field_path(
      ::tracer::compat::span<const std::shared_ptr<const SchemaRecord>>(&generic_payload_ref, 1),
      generic_value_path);
  if (generic_query.size() != 1 || !generic_query[0].present ||
      generic_query[0].cpp_type != "int")
    throw std::runtime_error("generic payload original-type query failed");
  const auto request_id_type = state->field_begin()->getType();
  StateFamilyKey string_family;
  string_family.source_lineage_id[0] = 0x72;
  string_family.cpp_state_type =
      request_id_type.getNonReferenceType().getCanonicalType().getAsString();
  string_family.cpp_scope_type = "demo::RequestScope";
  auto string_payload = build_payload_schema(ast->getASTContext(),
                                             request_id_type, string_family);
  if (!string_payload ||
      string_payload.record->root->fields[0].kind != SchemaKind::string)
    throw std::runtime_error("generic string payload wrapper schema failed: " +
                             string_payload.error);

  const std::string extended_source =
      "#include <array>\n#include <cstddef>\n#include <deque>\n"
      "#include <functional>\n#include <list>\n#include <optional>\n"
      "#include <set>\n#include <string>\n#include <unordered_map>\n"
      "#include <unordered_set>\n#include <vector>\n" +
      source + R"cpp(
namespace extended {
struct Scope {};
enum class Mode { zero=0, active=1 };
struct Nested { Mode mode; std::array<double,2> fixed; };
struct ContainerState : shared_state<Scope> {
  std::deque<std::list<std::string>> queues;
  std::set<int> ids;
  std::unordered_set<bool> flags;
  std::unordered_map<std::string,std::unordered_map<unsigned,std::optional<Nested>>> values;
};
}
namespace unsupported_schema {
struct Scope {};
struct ReverseLess { bool operator()(int,int) const; };
struct ReverseState : shared_state<Scope> { std::set<int,ReverseLess> values; };
template<class T> struct Allocator { using value_type=T; Allocator()=default; template<class U> Allocator(const Allocator<U>&){} T* allocate(std::size_t); void deallocate(T*,std::size_t); };
struct AllocatorState : shared_state<Scope> { std::vector<int,Allocator<int>> values; };
struct HashRecord {};
struct LessRecord {};
enum class EqualRecord { value };
}
namespace std {
template<> struct hash<unsupported_schema::HashRecord> { size_t operator()(const unsupported_schema::HashRecord&) const noexcept { return 1; } };
template<> struct less<unsupported_schema::LessRecord> { bool operator()(const unsupported_schema::LessRecord&,const unsupported_schema::LessRecord&) const noexcept { return false; } };
template<> struct equal_to<unsupported_schema::EqualRecord> { bool operator()(const unsupported_schema::EqualRecord&,const unsupported_schema::EqualRecord&) const noexcept { return true; } };
}
namespace unsupported_schema {
struct HashState : shared_state<Scope> { std::unordered_set<HashRecord> values; };
struct LessState : shared_state<Scope> { std::set<LessRecord> values; };
struct EqualState : shared_state<Scope> { std::unordered_map<EqualRecord,int> values; };
}
)cpp";
  auto extended_ast = clang::tooling::buildASTFromCodeWithArgs(
      "#include \"tracer/callback.hpp\"\n" + extended_source, arguments,
      "context-schema-extended.cc");
  if (!extended_ast || extended_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("extended container fixture failed to parse");
  SchemaRecordFinder container_finder;
  container_finder.name = "extended::ContainerState";
  container_finder.TraverseDecl(
      extended_ast->getASTContext().getTranslationUnitDecl());
  const auto *container_state = container_finder.record;
  if (!container_state)
    throw std::runtime_error("extended container state declaration not found");
  StateFamilyKey extended_family;
  extended_family.source_lineage_id[0] = 2;
  extended_family.cpp_state_type = "extended::ContainerState";
  extended_family.cpp_scope_type = "extended::Scope";
  auto extended_schema = build_state_schema(extended_ast->getASTContext(),
                                            *container_state, extended_family);
  if (!extended_schema)
    throw std::runtime_error("extended standard container schema rejected: " +
                             extended_schema.error);
  auto extended_codec = render_state_codec_source(*container_state);
  if (!extended_codec)
    throw std::runtime_error("extended recursive codec generation failed: " +
                             extended_codec.error);
  auto extended_codec_ast = clang::tooling::buildASTFromCodeWithArgs(
      "#include \"tracer/callback.hpp\"\n#include \"context_codec.hpp\"\n" +
          extended_source + extended_codec.source,
      arguments, "context-codec-extended.cc");
  if (!extended_codec_ast ||
      extended_codec_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("extended generated codec did not parse");
  google::protobuf::FileDescriptorSet extended_set;
  if (!extended_set.ParseFromString(extended_schema.record->descriptor_set))
    throw std::runtime_error("extended descriptor bytes malformed");
  google::protobuf::DescriptorPool extended_pool;
  for (const auto &f : extended_set.file())
    if (!extended_pool.BuildFile(f))
      throw std::runtime_error("nested container descriptors invalid");
  for (const auto *name :
       {"unsupported_schema::ReverseState",
        "unsupported_schema::AllocatorState", "unsupported_schema::HashState",
        "unsupported_schema::LessState", "unsupported_schema::EqualState"}) {
    SchemaRecordFinder bad_finder;
    bad_finder.name = name;
    bad_finder.TraverseDecl(
        extended_ast->getASTContext().getTranslationUnitDecl());
    if (!bad_finder.record)
      throw std::runtime_error(
          "unsupported-specialization fixture declaration missing");
    StateFamilyKey bad_family;
    bad_family.source_lineage_id[0] = 9;
    bad_family.cpp_state_type = name;
    bad_family.cpp_scope_type = "unsupported_schema::Scope";
    auto rejected = build_state_schema(extended_ast->getASTContext(),
                                       *bad_finder.record, bad_family);
    if (rejected)
      throw std::runtime_error(
          "custom standard-library specialization was accepted: " +
          std::string(name));
    // A state is decoded into typed objects, so it keeps these restrictions, with their
    // texts, although a captured payload of the same types is admitted (issue #174).
    const std::string expected =
        std::string(name) == "unsupported_schema::AllocatorState"
            ? "unsupported container allocator: values"
            : std::string(name) == "unsupported_schema::EqualState"
                  ? "unsupported map hash/equality/allocator: values"
                  : "unsupported comparator/hash/equality specialization: values";
    if (rejected.error != expected)
      throw std::runtime_error("state restriction text changed for " + std::string(name) +
                               ": " + rejected.error);
  }

  // Values the wire format has no scalar for (issue #181): a payload keeps them in a
  // defined form on both codec access policies, and a retained state still refuses the
  // ones it must not hold.
  const std::string abi_source = R"cpp(
#include "tracer/context.hpp"
#include <cstddef>
#include <mutex>
#include <vector>
namespace abi_schema {
struct Scope {};
struct Key { int a; int b; int f(int); };
union Number { int i; float f; };
enum class Big : unsigned long long { small = 1, also_small = 1, large = 1ull << 40, top = ~0ull };
enum class Low : long long { low = -9223372036854775807LL - 1 };
enum class Top32 : unsigned { top = 0xffffffffu };
enum class Wide : long { a = 1 };
enum Small { one = 1 };
struct All {
  int tag;
  Number named;
  union { int i; float f; };
  union { long l; char c[8]; } unnamed;
  long double extended;
  __int128 wide;
  unsigned __int128 uwide;
  Big big;
  Low low;
  Top32 top;
  Wide w;
  Small small;
  int Key::*data;
  int (Key::*function)(int);
  std::nullptr_t null;
  volatile int counter;
  std::vector<Number> numbers;
};
struct Locked { std::mutex lock; };
struct UnionState : tracer::shared_state<Scope> { Number number; };
struct MemberPointerState : tracer::shared_state<Scope> { int Key::*data; };
struct LongDoubleState : tracer::shared_state<Scope> { long double value; };
struct WideState : tracer::shared_state<Scope> { __int128 wide; Big big; };
}
)cpp";
  auto abi_ast = clang::tooling::buildASTFromCodeWithArgs(abi_source, arguments,
                                                          "abi-schema-fixture.cc");
  if (!abi_ast || abi_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("ABI value fixture failed to parse");
  auto &abi_context = abi_ast->getASTContext();
  const auto abi_record = [&](const char *name) {
    SchemaRecordFinder finder;
    finder.name = name;
    finder.TraverseDecl(abi_context.getTranslationUnitDecl());
    if (!finder.record)
      throw std::runtime_error(std::string("ABI value fixture record missing: ") + name);
    return finder.record;
  };
  const auto abi_check = [](bool ok, const std::string &what) {
    if (!ok)
      throw std::runtime_error("ABI value schema: " + what);
  };
  const auto abi_family = [](const char *type) {
    StateFamilyKey key;
    key.source_lineage_id[0] = 0x18;
    key.cpp_state_type = type;
    key.cpp_scope_type = "abi_schema::Scope";
    return key;
  };
  const auto *all = abi_record("abi_schema::All");
  const auto all_type = clang::QualType(all->getTypeForDecl(), 0);
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    const auto built = build_payload_schema(abi_context, all_type,
                                            abi_family("abi_schema::All"), {}, access);
    abi_check(bool(built), "payload rejected: " + built.error);
    const auto &members = built.record->root->fields[0].message->fields;
    const auto member = [&](const char *name) -> const SchemaField & {
      const auto found = std::find_if(members.begin(), members.end(),
                                      [&](const auto &f) { return f.name == name; });
      abi_check(found != members.end(), std::string("field missing: ") + name);
      return *found;
    };
    const auto parts = [&](const char *name, const char *type,
                           std::initializer_list<std::pair<const char *, SchemaKind>> expected) {
      const auto &field = member(name);
      abi_check(field.kind == SchemaKind::message && field.message &&
                    field.message->cpp_type == type &&
                    field.message->fields.size() == expected.size(),
                std::string("wrong form of ") + name + ": " +
                    (field.message ? field.message->cpp_type : "not a message"));
      std::size_t index = 0;
      for (const auto &[part, kind] : expected) {
        const auto &actual = field.message->fields[index++];
        abi_check(actual.name == part && actual.kind == kind && actual.number == index,
                  std::string("wrong part of ") + name + ": " + part);
      }
    };
    const std::initializer_list<std::pair<const char *, SchemaKind>> opaque = {
        {"bytes", SchemaKind::bytes},
        {"size", SchemaKind::unsigned_integer},
        {"active_member", SchemaKind::string},
        {"alternatives", SchemaKind::string}};
    parts("named", "abi_schema::Number", opaque);
    parts("__anonymous_union_0", "abi_schema::All::(anonymous union)", opaque);
    parts("unnamed", "abi_schema::All::(unnamed union)", opaque);
    parts("extended", "long double",
          {{"format", SchemaKind::string}, {"bytes", SchemaKind::bytes}});
    parts("wide", "__int128",
          {{"low", SchemaKind::unsigned_integer}, {"high", SchemaKind::signed_integer}});
    parts("uwide", "unsigned __int128",
          {{"low", SchemaKind::unsigned_integer}, {"high", SchemaKind::unsigned_integer}});
    parts("data", "int abi_schema::Key::*",
          {{"abi", SchemaKind::string},
           {"null", SchemaKind::boolean},
           {"offset", SchemaKind::signed_integer}});
    parts("function", "int (abi_schema::Key::*)(int)",
          {{"abi", SchemaKind::string},
           {"null", SchemaKind::boolean},
           {"is_virtual", SchemaKind::boolean},
           {"address", SchemaKind::unsigned_integer},
           {"vtable_offset", SchemaKind::unsigned_integer},
           {"this_adjustment", SchemaKind::signed_integer}});
    parts("null", "std::nullptr_t", {{"null", SchemaKind::boolean}});
    abi_check(member("counter").kind == SchemaKind::signed_integer &&
                  member("counter").bit_width == 32,
              "volatile int is not a 32-bit integer");
    const auto wide_enum = [&](const char *name, const char *type, bool is_unsigned,
                               unsigned width) {
      const auto &field = member(name);
      abi_check(field.kind == SchemaKind::enumeration && field.enum_wide &&
                    field.enum_unsigned == is_unsigned && field.bit_width == width &&
                    field.enum_name == type,
                std::string("wrong wide enumeration: ") + name);
    };
    wide_enum("big", "abi_schema::Big", true, 64);
    wide_enum("low", "abi_schema::Low", false, 64);
    wide_enum("top", "abi_schema::Top32", true, 32);
    wide_enum("w", "abi_schema::Wide", false, 64);
    abi_check(!member("small").enum_wide, "a narrow enumeration became wide");
    google::protobuf::FileDescriptorSet abi_set;
    abi_check(abi_set.ParseFromString(built.record->descriptor_set), "descriptor malformed");
    google::protobuf::DescriptorPool abi_pool;
    for (const auto &f : abi_set.file())
      abi_check(abi_pool.BuildFile(f) != nullptr, "descriptor rejected by a pool");
    const auto *all_message = abi_pool.FindMessageTypeByName(
        "tracer.generated.state." + ident_for_test("abi_schema::All"));
    abi_check(all_message != nullptr, "record message missing from the descriptor");
    const auto wire = [&](const char *name) {
      for (int i = 0; i < all_message->field_count(); ++i) {
        const auto *f = all_message->field(i);
        if (f->name() == name || (f->has_json_name() && f->json_name() == name))
          return f;
      }
      throw std::runtime_error(std::string("ABI value schema: wire field missing: ") + name);
    };
    using Wire = google::protobuf::FieldDescriptor;
    abi_check(wire("big")->type() == Wire::TYPE_UINT64 &&
                  wire("low")->type() == Wire::TYPE_INT64 &&
                  wire("top")->type() == Wire::TYPE_UINT32 &&
                  wire("w")->type() == Wire::TYPE_INT64 &&
                  wire("small")->type() == Wire::TYPE_ENUM,
              "enumeration wire types");
    abi_check(wire("named")->message_type()->FindFieldByNumber(1)->type() == Wire::TYPE_BYTES,
              "union bytes are not a bytes field");
    std::vector<std::string> enumerators;
    std::string enum_type;
    const auto &options = wire("big")->options().unknown_fields();
    for (int i = 0; i < options.field_count(); ++i) {
      if (options.field(i).number() == kEnumTypeOption)
        enum_type = options.field(i).length_delimited();
      if (options.field(i).number() == kEnumeratorOption)
        enumerators.push_back(options.field(i).length_delimited());
    }
    abi_check(enum_type == "abi_schema::Big" &&
                  enumerators == std::vector<std::string>{"small=1", "also_small=1",
                                                          "large=1099511627776",
                                                          "top=18446744073709551615"},
              "wide enumeration metadata");
    abi_check(wire("small")->options().unknown_fields().empty(),
              "a narrow enumeration carries wide metadata");
    const auto codec = render_payload_codec_source(abi_context, all_type, access);
    abi_check(bool(codec), "codec generation failed: " + codec.error);
    abi_check(codec.source.find("UnionAlternatives<::abi_schema::Number>") != std::string::npos &&
                  codec.source.find("text = \"int i; float f\";") != std::string::npos &&
                  codec.source.find(", 8, \"long l; char[8] c\", budget)") != std::string::npos &&
                  codec.source.find("encode_union(") != std::string::npos,
              "codec does not encode the unions as their bytes");
    auto abi_codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + abi_source + codec.source, arguments,
        "abi-codec-fixture.cc");
    abi_check(abi_codec_ast && !abi_codec_ast->getDiagnostics().hasErrorOccurred(),
              "generated codec did not compile");
    // A class of the standard library without a codec is refused where the schema is
    // built, not when the generated code is compiled.
    const auto locked = build_payload_schema(
        abi_context, clang::QualType(abi_record("abi_schema::Locked")->getTypeForDecl(), 0),
        abi_family("abi_schema::Locked"), {}, access);
    abi_check(!locked &&
                  locked.error.find("unsupported standard type: std::mutex") != std::string::npos,
              "std::mutex member: " + locked.error);
  }
  const std::pair<const char *, const char *> refused_states[] = {
      {"abi_schema::UnionState", "union state layout is unsupported"},
      {"abi_schema::MemberPointerState", "unsupported member-pointer field: data"},
      {"abi_schema::LongDoubleState", "unsupported field type 'long double': value"}};
  for (const auto &[name, reason] : refused_states) {
    const auto rejected = build_state_schema(abi_context, *abi_record(name), abi_family(name));
    abi_check(!rejected && rejected.error.find(reason) != std::string::npos,
              std::string("state expected '") + reason + "', got '" + rejected.error + "'");
  }
  // A state keeps a 128-bit integer and a wide enumeration whole too.
  const auto wide_state = build_state_schema(abi_context, *abi_record("abi_schema::WideState"),
                                             abi_family("abi_schema::WideState"));
  abi_check(bool(wide_state), "wide state rejected: " + wide_state.error);
  abi_check(wide_state.record->root->fields[0].message &&
                wide_state.record->root->fields[0].message->cpp_type == "__int128" &&
                wide_state.record->root->fields[1].enum_wide,
            "wide state lost its exact forms");

  // Wide strings and views (issue #177): a record of the code units, the same on both codec
  // access policies, and a reason that names the member for what is not captured.
  const std::string wide_source = R"cpp(
#include "tracer/context.hpp"
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>
namespace wide_schema {
struct Scope {};
template <class T> struct Traits : std::char_traits<T> {};
template <class T> struct Allocator : std::allocator<T> {};
struct Owned {
  int tag;
  std::wstring w;
  std::u16string u16;
  std::u32string u32;
  std::string narrow;
};
struct Views {
  std::wstring_view w;
  std::u16string_view u16;
  std::u32string_view u32;
  std::string_view narrow;
};
struct Containers {
  std::vector<std::u16string> items;
  std::optional<std::wstring> maybe;
  std::set<std::u32string> ordered;
  std::unordered_set<std::u16string> hashed;
  std::array<std::wstring, 2> fixed;
  std::map<int, std::u16string> by_number;
  std::unordered_map<int, std::wstring> hashed_by_number;
};
struct Wrapped {
  std::pair<int, std::u16string> pair;
  std::tuple<std::wstring, int> tuple;
  std::variant<int, std::u32string> variant;
  std::unique_ptr<std::u16string> owned;
  std::shared_ptr<std::wstring> shared;
};
struct WideKey { std::map<std::u16string, int> by_text; };
struct HashedViews { std::unordered_set<std::u16string_view> views; };
struct WideState : tracer::shared_state<Scope> { std::u16string text; };
struct ViewState : tracer::shared_state<Scope> { std::u16string_view text; };
struct NarrowState : tracer::shared_state<Scope> { std::string text; };
struct AllocatorString { std::basic_string<char, std::char_traits<char>, Allocator<char>> text; };
struct AllocatorWideString {
  std::basic_string<char16_t, std::char_traits<char16_t>, Allocator<char16_t>> text;
};
struct Allocated {
  std::basic_string<char, std::char_traits<char>, Allocator<char>> narrow;
  std::basic_string<char16_t, std::char_traits<char16_t>, Allocator<char16_t>> wide;
};
struct TraitsString { std::basic_string<char, Traits<char>> text; };
struct TraitsWideString { std::basic_string<wchar_t, Traits<wchar_t>> text; };
struct UnsignedString { std::basic_string<unsigned char> text; };
struct TraitsView { std::basic_string_view<char, Traits<char>> text; };
struct TraitsWideView { std::basic_string_view<char16_t, Traits<char16_t>> text; };
struct UnsignedView { std::basic_string_view<unsigned char> text; };
struct PartialTraits { int keep = 1; std::basic_string<char, Traits<char>> text; };
template <class T> struct FancyPointer {
  T *raw = nullptr;
  T &operator*() const { return *raw; }
};
template <class T> struct FancyAllocator : std::allocator<T> {
  using pointer = FancyPointer<T>;
};
template <class T> struct DerivedFancyAllocator : FancyAllocator<T> {};
struct FancyAllocatorString {
  std::basic_string<char, std::char_traits<char>, FancyAllocator<char>> text;
};
struct DerivedFancyAllocatorString {
  std::basic_string<char, std::char_traits<char>, DerivedFancyAllocator<char>> text;
};
}
)cpp";
  auto wide_ast = clang::tooling::buildASTFromCodeWithArgs(wide_source, arguments,
                                                           "wide-schema-fixture.cc");
  if (!wide_ast || wide_ast->getDiagnostics().hasErrorOccurred())
    throw std::runtime_error("wide string fixture failed to parse");
  auto &wide_context = wide_ast->getASTContext();
  const auto wide_check = [](bool ok, const std::string &what) {
    if (!ok)
      throw std::runtime_error("wide string schema: " + what);
  };
  const auto wide_record = [&](const char *name) {
    SchemaRecordFinder finder;
    finder.name = std::string("wide_schema::") + name;
    finder.TraverseDecl(wide_context.getTranslationUnitDecl());
    wide_check(finder.record != nullptr, std::string("fixture record missing: ") + name);
    return finder.record;
  };
  const auto wide_family = [](const std::string &type) {
    StateFamilyKey key;
    key.source_lineage_id[0] = 0x77;
    key.cpp_state_type = type;
    key.cpp_scope_type = "wide_schema::Scope";
    return key;
  };
  const auto wide_type = [&](const char *name) {
    return clang::QualType(wide_record(name)->getTypeForDecl(), 0);
  };
  const auto wide_build = [&](const char *name, CodecAccess access,
                              SchemaBorrowedViews views = SchemaBorrowedViews::reject,
                              CapturePlan *plan = nullptr,
                              SchemaPolicies policies = SchemaPolicies::standard) {
    SnapshotFieldSelection selection;
    selection.plan = plan;
    return build_payload_schema(wide_context, wide_type(name),
                                wide_family(std::string("wide_schema::") + name), {}, access,
                                selection, SchemaRecursion::reject, views,
                                SchemaMapKeys::scalar, policies);
  };
  const auto wide_fields = [&](const SchemaResult &built) -> const std::vector<SchemaField> & {
    return built.record->root->fields[0].message->fields;
  };
  const auto wide_named = [&](const std::vector<SchemaField> &fields, const char *name)
      -> const SchemaField & {
    const auto found = std::find_if(fields.begin(), fields.end(),
                                    [&](const auto &f) { return f.name == name; });
    wide_check(found != fields.end(), std::string("field missing: ") + name);
    return *found;
  };
  // The four parts of a wide string, whichever way it is held.
  const auto wide_form = [&](const SchemaField &field, const char *type) {
    wide_check(field.kind == SchemaKind::message && field.message &&
                   field.message->cpp_type == type && field.message->fields.size() == 4,
               std::string("wrong form of ") + field.name + ": " +
                   (field.message ? field.message->cpp_type : "not a message"));
    const std::pair<const char *, SchemaKind> parts[] = {
        {"encoding", SchemaKind::string},
        {"unit_bytes", SchemaKind::unsigned_integer},
        {"units", SchemaKind::bytes},
        {"size", SchemaKind::unsigned_integer}};
    for (std::size_t i = 0; i < 4; ++i) {
      const auto &part = field.message->fields[i];
      wide_check(part.name == parts[i].first && part.kind == parts[i].second &&
                     part.number == i + 1,
                 std::string("wrong part of ") + field.name + ": " + part.name);
    }
  };
  const auto wide_compiles = [&](const char *name, CodecAccess access, SchemaBorrowedViews views,
                                 SchemaPolicies policies = SchemaPolicies::standard) {
    SnapshotFieldSelection selection;
    const auto codec = render_payload_codec_source(wide_context, wide_type(name), access,
                                                   selection, SchemaRecursion::reject, views,
                                                   SchemaMapKeys::scalar, policies);
    wide_check(bool(codec), std::string("codec generation failed for ") + name + ": " +
                                codec.error);
    auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
        "#include \"context_codec.hpp\"\n" + wide_source + codec.source, arguments,
        "wide-codec-fixture.cc");
    wide_check(codec_ast && !codec_ast->getDiagnostics().hasErrorOccurred(),
               std::string("generated codec did not compile for ") + name);
  };
  const auto wide_error = [&](const char *name, CodecAccess access,
                              SchemaBorrowedViews views = SchemaBorrowedViews::allow,
                              SchemaPolicies policies = SchemaPolicies::standard) {
    const auto built = wide_build(name, access, views, nullptr, policies);
    wide_check(!built, std::string(name) + " was accepted");
    return built.error;
  };
  const auto wide_expect = [&](const std::string &error, const std::string &text,
                               const char *what) {
    wide_check(error.find(text) != std::string::npos,
               std::string(what) + ": expected '" + text + "', got '" + error + "'");
  };
  for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
    const auto owned = wide_build("Owned", access);
    wide_check(bool(owned), "owned strings rejected: " + owned.error);
    wide_form(wide_named(wide_fields(owned), "w"), "std::wstring");
    wide_form(wide_named(wide_fields(owned), "u16"), "std::u16string");
    wide_form(wide_named(wide_fields(owned), "u32"), "std::u32string");
    wide_check(wide_named(wide_fields(owned), "narrow").kind == SchemaKind::string,
               "a narrow string is not a plain string any more");
    wide_compiles("Owned", access, SchemaBorrowedViews::reject);
    // A view is borrowed storage: a retained payload refuses it, a value snapshot (which
    // is encoded while the call is live) admits it.
    const auto views = wide_build("Views", access, SchemaBorrowedViews::allow);
    wide_check(bool(views), "views rejected when allowed: " + views.error);
    wide_form(wide_named(wide_fields(views), "w"), "std::wstring_view");
    wide_form(wide_named(wide_fields(views), "u16"), "std::u16string_view");
    wide_form(wide_named(wide_fields(views), "u32"), "std::u32string_view");
    wide_check(wide_named(wide_fields(views), "narrow").kind == SchemaKind::string,
               "a narrow view is not a plain string any more");
    wide_compiles("Views", access, SchemaBorrowedViews::allow);
    if (access == CodecAccess::public_members)
      wide_expect(wide_error("Views", access, SchemaBorrowedViews::reject),
                  "unsupported shared state member w: std::string_view refers to borrowed storage",
                  "a view without the switch on public access");
    else
      wide_check(bool(wide_build("Views", access, SchemaBorrowedViews::reject)),
                 "a snapshot refuses views");
    // The same holds for what holds strings.
    const auto containers = wide_build("Containers", access);
    wide_check(bool(containers), "containers of wide strings rejected: " + containers.error);
    const auto &held = wide_fields(containers);
    const auto element = [&](const char *name, const char *type) {
      const auto &field = wide_named(held, name);
      wide_check(field.value != nullptr, std::string(name) + " has no element");
      wide_form(*field.value, type);
    };
    element("items", "std::u16string");
    element("maybe", "std::wstring");
    element("ordered", "std::u32string");
    element("hashed", "std::u16string");
    element("fixed", "std::wstring");
    wide_form(*wide_named(held, "by_number").value, "std::u16string");
    wide_form(*wide_named(held, "hashed_by_number").value, "std::wstring");
    wide_check(wide_named(held, "hashed").kind == SchemaKind::unordered_set,
               "an unordered_set of wide strings is not a set");
    wide_compiles("Containers", access, SchemaBorrowedViews::reject);
    // A retained payload keys a map by a scalar; a value snapshot takes a wide string too.
    wide_expect(wide_error("WideKey", access, SchemaBorrowedViews::allow),
                "unsupported map key type 'std::u16string' (a retained context value keys a map "
                "by an integer, bool, enumeration or std::string): by_text",
                "a wide string map key");
    {
      SnapshotFieldSelection selection;
      const auto keyed = build_payload_schema(
          wide_context, wide_type("WideKey"), wide_family("wide_schema::WideKey"), {}, access,
          selection, SchemaRecursion::reject, SchemaBorrowedViews::allow, SchemaMapKeys::any);
      wide_check(bool(keyed), "a wide string map key was refused with the switch: " + keyed.error);
      const auto &by_text = wide_named(wide_fields(keyed), "by_text");
      wide_check(by_text.kind == SchemaKind::map && by_text.key != nullptr,
                 "the wide string key lost its map");
      wide_form(*by_text.key, "std::u16string");
    }
    wide_expect(wide_error("TraitsString", access),
                "unsupported string traits 'wide_schema::Traits<char>' (only std::char_traits is "
                "captured): text",
                "custom traits");
    wide_expect(wide_error("TraitsWideString", access),
                "unsupported string traits 'wide_schema::Traits<wchar_t>' (only std::char_traits "
                "is captured): text",
                "custom wide traits");
    // A generic payload is copied and decoded, so it keeps the standard allocator.
    wide_expect(wide_error("AllocatorString", access),
                "unsupported string allocator 'wide_schema::Allocator<char>' (only std::allocator "
                "is captured): text",
                "custom allocator");
    wide_expect(wide_error("AllocatorWideString", access),
                "unsupported string allocator 'wide_schema::Allocator<char16_t>' (only "
                "std::allocator is captured): text",
                "custom wide allocator");
    // A captured value is only read, so the allocator is never called and any is captured
    // (issue #174).
    const auto any = SchemaPolicies::any;
    const auto allocator_string = wide_build("AllocatorString", access,
                                             SchemaBorrowedViews::reject, nullptr, any);
    wide_check(bool(allocator_string), "custom allocator string rejected: " + allocator_string.error);
    wide_check(wide_named(wide_fields(allocator_string), "text").kind == SchemaKind::string,
               "a narrow string with a custom allocator is not a plain string");
    const auto allocator_wide = wide_build("AllocatorWideString", access,
                                           SchemaBorrowedViews::reject, nullptr, any);
    wide_check(bool(allocator_wide), "custom allocator wide string rejected: " +
                                         allocator_wide.error);
    wide_form(wide_named(wide_fields(allocator_wide), "text"), "std::u16string");
    wide_compiles("Allocated", access, SchemaBorrowedViews::reject, any);
    // An allocator whose pointer is a class: the characters could not be read through it.
    wide_expect(wide_error("FancyAllocatorString", access, SchemaBorrowedViews::allow, any),
                "unsupported string allocator 'wide_schema::FancyAllocator<char>': it stores the "
                "pointer type 'wide_schema::FancyPointer<char>', and the characters are read "
                "only through an ordinary pointer: text",
                "a string allocator with a class pointer type");
    // A pointer declared by a base of the allocator counts, as std::allocator_traits sees it.
    wide_expect(wide_error("DerivedFancyAllocatorString", access, SchemaBorrowedViews::allow, any),
                "unsupported string allocator 'wide_schema::DerivedFancyAllocator<char>': it "
                "stores the pointer type 'wide_schema::FancyPointer<char>', and the characters "
                "are read only through an ordinary pointer: text",
                "a string allocator whose base declares a class pointer type");
    wide_expect(wide_error("UnsignedString", access),
                "unsupported string character type 'unsigned char' (char, wchar_t, char16_t and "
                "char32_t are captured): text",
                "an unsigned char string");
    wide_expect(wide_error("TraitsView", access),
                "unsupported string_view traits (only std::char_traits is captured): text",
                "custom view traits");
    wide_expect(wide_error("TraitsWideView", access),
                "unsupported string_view traits (only std::char_traits is captured): text",
                "custom wide view traits");
    wide_expect(wide_error("UnsignedView", access),
                "unsupported string character type 'unsigned char' (char, wchar_t, char16_t and "
                "char32_t are captured): text",
                "an unsigned char view");
    // A capture plan leaves the member out with the same reason and keeps the rest.
    CapturePlan plan;
    const auto partial = wide_build("PartialTraits", access, SchemaBorrowedViews::allow, &plan);
    wide_check(bool(partial), "plan rejected custom traits: " + partial.error);
    const auto &partial_message = *partial.record->root->fields[0].message;
    wide_check(partial_message.fields.size() == 1 && partial_message.fields[0].name == "keep" &&
                   partial_message.unavailable.size() == 1 &&
                   partial_message.unavailable[0].name == "text" &&
                   partial_message.unavailable[0].number == 2 &&
                   partial_message.unavailable[0].reason.find("unsupported string traits") !=
                       std::string::npos &&
                   partial_message.unavailable[0].reason.find(": text") != std::string::npos,
               "the member with custom traits is not left out with its reason");
  }
  // The elements of a snapshot that need its access policy.
  const auto wrapped = wide_build("Wrapped", CodecAccess::snapshot_members);
  wide_check(bool(wrapped), "wrapped wide strings rejected: " + wrapped.error);
  const auto &wrapped_fields = wide_fields(wrapped);
  wide_form(wide_named(wrapped_fields, "pair").message->fields[1], "std::u16string");
  wide_form(wide_named(wrapped_fields, "tuple").message->fields[0], "std::wstring");
  wide_check(wide_named(wrapped_fields, "variant").message->fields[2].value != nullptr,
             "the variant lost its alternative");
  wide_form(*wide_named(wrapped_fields, "variant").message->fields[2].value, "std::u32string");
  wide_form(*wide_named(wrapped_fields, "owned").message->fields[1].value, "std::u16string");
  wide_form(*wide_named(wrapped_fields, "shared").message->fields[1].value, "std::wstring");
  wide_compiles("Wrapped", CodecAccess::snapshot_members, SchemaBorrowedViews::reject);
  // Views inside a hash set have the hash of the standard view, so they are admitted too.
  const auto hashed_views = wide_build("HashedViews", CodecAccess::snapshot_members);
  wide_check(bool(hashed_views), "an unordered_set of views rejected: " + hashed_views.error);
  // A retained state holds neither: a wide string has no state form, a view borrows.
  const auto wide_state_schema = build_state_schema(wide_context, *wide_record("WideState"),
                                             wide_family("wide_schema::WideState"));
  wide_check(!wide_state_schema, "a wide string state member was accepted");
  wide_expect(wide_state_schema.error, "wide string state member is unsupported: text",
              "a wide string in a state");
  const auto view_state_schema = build_state_schema(wide_context, *wide_record("ViewState"),
                                             wide_family("wide_schema::ViewState"));
  wide_check(!view_state_schema, "a view state member was accepted");
  wide_expect(view_state_schema.error,
              "unsupported shared state member text: std::string_view refers to borrowed storage",
              "a view in a state");
  wide_check(bool(build_state_schema(wide_context, *wide_record("NarrowState"),
                                     wide_family("wide_schema::NarrowState"))),
             "a narrow string state member is no longer accepted");

  // A captured container is only iterated and a captured string or pointer is only read, so
  // its allocator, comparator, hash, equality or deleter is never called and any is admitted
  // (issue #174). A retained state is decoded into typed objects and keeps the standard ones.
  {
    const std::string policy_source = R"cpp(
#include "tracer/context.hpp"
#include <cstddef>
#include <deque>
#include <forward_list>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <queue>
#include <set>
#include <stack>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace policy_schema {
struct Scope {};
struct Key {
  int a = 1;
  int b = 2;
  bool operator<(const Key &o) const { return a < o.a; }
  bool operator==(const Key &o) const { return a == o.a; }
};
struct KeyHash { std::size_t operator()(const Key &k) const { return k.a * 31u + k.b; } };
struct KeyLess { bool operator()(const Key &l, const Key &r) const { return l < r; } };
struct TextHash { std::size_t operator()(const std::string &s) const { return s.size(); } };
struct NoDefaultLess {
  explicit NoDefaultLess(int bias) : bias(bias) {}
  bool operator()(int l, int r) const { return l + bias < r; }
  int bias;
};
struct Key2 {
  int a = 1;
  bool operator==(const Key2 &o) const { return a == o.a; }
};
}
namespace std {
template <> struct hash<policy_schema::Key2> {
  size_t operator()(const policy_schema::Key2 &k) const noexcept { return k.a; }
};
}
namespace policy_schema {
template <class T> struct Alloc {
  using value_type = T;
  Alloc() = default;
  template <class U> Alloc(const Alloc<U> &) {}
  T *allocate(std::size_t n) { return std::allocator<T>().allocate(n); }
  void deallocate(T *p, std::size_t n) { std::allocator<T>().deallocate(p, n); }
  template <class U> bool operator==(const Alloc<U> &) const { return true; }
  template <class U> bool operator!=(const Alloc<U> &) const { return false; }
};
struct IntDeleter { void operator()(int *p) const { delete p; } };
struct NoDefaultDeleter {
  explicit NoDefaultDeleter(int) {}
  void operator()(int *p) const { delete p; }
};
// What a deleter names `pointer`: the same ordinary pointer, a pointer to another type, or a
// class (a fancy pointer), declared by the deleter or by a base of it.
struct SamePointerDeleter {
  using pointer = int *;
  void operator()(int *p) const { delete p; }
};
struct OtherPointerDeleter {
  using pointer = long *;
  void operator()(long *p) const { delete p; }
};
// A pointer that is a class, as a shared-memory allocator has.
template <class T> struct FancyPointer {
  T *raw = nullptr;
  FancyPointer() = default;
  FancyPointer(std::nullptr_t) {}
  explicit FancyPointer(T *p) : raw(p) {}
  T &operator*() const { return *raw; }
  FancyPointer &operator++() { ++raw; return *this; }
  std::ptrdiff_t operator-(const FancyPointer &o) const { return raw - o.raw; }
  bool operator==(const FancyPointer &o) const { return raw == o.raw; }
  bool operator!=(const FancyPointer &o) const { return raw != o.raw; }
};
struct ClassPointerDeleter {
  using pointer = FancyPointer<int>;
  void operator()(FancyPointer<int>) const {}
};
struct DerivedClassPointerDeleter : ClassPointerDeleter {};
template <class T> struct FancyAllocator : std::allocator<T> {
  using pointer = FancyPointer<T>;
};
// An allocator that is a plain class, not a class template specialization.
struct CharAllocator {
  using value_type = char;
  using pointer = FancyPointer<char>;
  template <class U> struct rebind { using other = CharAllocator; };
  pointer allocate(std::size_t);
  void deallocate(pointer, std::size_t);
};
struct PlainAllocatorString {
  std::basic_string<char, std::char_traits<char>, CharAllocator> m;
};
struct SetFnPtr { std::set<int, bool (*)(int, int)> m; };
struct SetGreater { std::set<int, std::greater<int>> m; };
struct SetKeyLess { std::set<Key, KeyLess> m; };
struct SetNoDefault { std::set<int, NoDefaultLess> m; };
struct MapGreater { std::map<int, int, std::greater<int>> m; };
struct MapTransparent { std::map<std::string, int, std::less<>> m; };
struct USetKeyHash { std::unordered_set<Key, KeyHash> m; };
struct USetUserHash { std::unordered_set<Key2> m; };
struct USetFnHash { std::unordered_set<int, std::size_t (*)(int)> m; };
struct UMapTextHash { std::unordered_map<std::string, int, TextHash> m; };
struct VectorAlloc { std::vector<int, Alloc<int>> m; };
struct DequeAlloc { std::deque<int, Alloc<int>> m; };
struct ListAlloc { std::list<int, Alloc<int>> m; };
struct SetAlloc { std::set<int, std::less<int>, Alloc<int>> m; };
struct MapAlloc { std::map<int, int, std::less<int>, Alloc<std::pair<const int, int>>> m; };
struct UMapAlloc {
  std::unordered_map<int, int, std::hash<int>, std::equal_to<int>,
                     Alloc<std::pair<const int, int>>> m;
};
struct VectorFancyAllocator { std::vector<int, FancyAllocator<int>> m; };
// The containers of issue #175 take the same policies.
struct MultisetFnPtr { std::multiset<int, bool (*)(int, int)> m; };
struct MultimapGreater { std::multimap<int, int, std::greater<int>> m; };
struct UMultisetKeyHash { std::unordered_multiset<Key, KeyHash> m; };
struct UMultimapTextHash { std::unordered_multimap<std::string, int, TextHash> m; };
struct ForwardAlloc { std::forward_list<int, Alloc<int>> m; };
struct StackAlloc { std::stack<int, std::vector<int, Alloc<int>>> m; };
struct StringAlloc { std::basic_string<char, std::char_traits<char>, Alloc<char>> m; };
struct WideStringAlloc {
  std::basic_string<wchar_t, std::char_traits<wchar_t>, Alloc<wchar_t>> m;
};
struct FancyString {
  std::basic_string<char, std::char_traits<char>, FancyAllocator<char>> m;
};
struct UniqueDeleter { std::unique_ptr<int, IntDeleter> m; };
struct UniqueNoDefault { std::unique_ptr<int, NoDefaultDeleter> m; };
struct UniqueFnPtr { std::unique_ptr<int, void (*)(int *)> m; };
struct UniqueRefDeleter { std::unique_ptr<int, IntDeleter &> m; };
struct UniqueSamePointer { std::unique_ptr<int, SamePointerDeleter> m; };
struct UniqueOtherPointer { std::unique_ptr<long, OtherPointerDeleter> m; };
struct UniqueWrongPointer { std::unique_ptr<int, OtherPointerDeleter> m; };
struct UniqueClassPointer { std::unique_ptr<int, ClassPointerDeleter> m; };
struct UniqueInheritedPointer { std::unique_ptr<int, DerivedClassPointerDeleter> m; };
struct AllPolicies {
  std::set<int, bool (*)(int, int)> set_function;
  std::set<int, std::greater<int>> set_greater;
  std::set<Key, KeyLess> set_functor;
  std::set<int, NoDefaultLess> set_no_default;
  std::map<int, int, std::greater<int>> map_greater;
  std::map<std::string, int, std::less<>> map_transparent;
  std::unordered_set<Key, KeyHash> hash_functor;
  std::unordered_set<Key2> hash_specialization;
  std::unordered_set<int, std::size_t (*)(int)> hash_function;
  std::unordered_map<std::string, int, TextHash> map_hash;
  std::vector<int, Alloc<int>> vector;
  std::deque<int, Alloc<int>> deque;
  std::list<int, Alloc<int>> list;
  std::set<int, std::less<int>, Alloc<int>> set;
  std::map<int, int, std::less<int>, Alloc<std::pair<const int, int>>> map;
  std::unordered_map<int, int, std::hash<int>, std::equal_to<int>,
                     Alloc<std::pair<const int, int>>> unordered_map;
  std::vector<int, FancyAllocator<int>> vector_fancy;
  std::multiset<int, bool (*)(int, int)> multiset_function;
  std::multimap<int, int, std::greater<int>> multimap_greater;
  std::unordered_multiset<Key, KeyHash> hash_multiset;
  std::unordered_multimap<std::string, int, TextHash> hash_multimap;
  std::forward_list<int, Alloc<int>> forward;
  std::stack<int, std::vector<int, Alloc<int>>> stack;
  std::basic_string<char, std::char_traits<char>, Alloc<char>> string;
  std::basic_string<wchar_t, std::char_traits<wchar_t>, Alloc<wchar_t>> wide_string;
};
struct AllPointers {
  std::unique_ptr<int, IntDeleter> deleter;
  std::unique_ptr<int, NoDefaultDeleter> no_default;
  std::unique_ptr<int, void (*)(int *)> function;
  std::unique_ptr<int, IntDeleter &> reference;
  std::unique_ptr<int, SamePointerDeleter> same_pointer;
  std::unique_ptr<long, OtherPointerDeleter> other_pointer;
};
struct StateSetFnPtr : tracer::shared_state<Scope> { std::set<int, bool (*)(int, int)> m; };
}
)cpp";
    auto policy_ast = clang::tooling::buildASTFromCodeWithArgs(
        policy_source, arguments,
        "policy-schema-fixture.cc");
    if (!policy_ast || policy_ast->getDiagnostics().hasErrorOccurred())
      throw std::runtime_error("container policy fixture failed to parse");
    auto &policy_context = policy_ast->getASTContext();
    const auto policy_check = [](bool ok, const std::string &what) {
      if (!ok)
        throw std::runtime_error("container policy schema: " + what);
    };
    const auto policy_record = [&](const char *name) {
      SchemaRecordFinder finder;
      finder.name = std::string("policy_schema::") + name;
      finder.TraverseDecl(policy_context.getTranslationUnitDecl());
      policy_check(finder.record != nullptr, std::string("fixture record missing: ") + name);
      return finder.record;
    };
    const auto policy_family = [](const std::string &type) {
      StateFamilyKey key;
      key.source_lineage_id[0] = 0x74;
      key.cpp_state_type = type;
      key.cpp_scope_type = "policy_schema::Scope";
      return key;
    };
    const auto policy_type = [&](const char *name) {
      return clang::QualType(policy_record(name)->getTypeForDecl(), 0);
    };
    const auto policy_build = [&](const char *name, CodecAccess access,
                                  SchemaPolicies policies = SchemaPolicies::any) {
      return build_payload_schema(policy_context, policy_type(name),
                                  policy_family(std::string("policy_schema::") + name), {},
                                  access, {}, SchemaRecursion::reject, SchemaBorrowedViews::reject,
                                  SchemaMapKeys::scalar, policies);
    };
    const auto policy_member = [&](const SchemaResult &built) -> const SchemaField & {
      const auto &fields = built.record->root->fields[0].message->fields;
      policy_check(fields.size() == 1 && fields[0].name == "m", "the member m is missing");
      return fields[0];
    };
    const auto policy_compiles = [&](const char *name, CodecAccess access) {
      SnapshotFieldSelection selection;
      const auto codec = render_payload_codec_source(policy_context, policy_type(name), access,
                                                     selection, SchemaRecursion::reject,
                                                     SchemaBorrowedViews::reject,
                                                     SchemaMapKeys::scalar, SchemaPolicies::any);
      policy_check(bool(codec), std::string("codec generation failed for ") + name + ": " +
                                    codec.error);
      auto codec_ast = clang::tooling::buildASTFromCodeWithArgs(
          "#include \"context_codec.hpp\"\n" + policy_source +
              codec.source,
          arguments, "policy-codec-fixture.cc");
      policy_check(codec_ast && !codec_ast->getDiagnostics().hasErrorOccurred(),
                   std::string("generated codec did not compile for ") + name);
    };
    const auto policy_admitted = [&](const char *name, CodecAccess access, SchemaKind kind) {
      const auto built = policy_build(name, access);
      policy_check(bool(built), std::string(name) + " rejected: " + built.error);
      policy_check(policy_member(built).kind == kind, std::string(name) + " has the wrong kind");
    };
    const auto policy_rejected = [&](const char *name, CodecAccess access,
                                     const std::string &text) {
      const auto built = policy_build(name, access);
      policy_check(!built, std::string(name) + " was accepted");
      policy_check(built.error == text,
                   std::string(name) + ": expected '" + text + "', got '" + built.error + "'");
    };
    for (const auto access : {CodecAccess::public_members, CodecAccess::snapshot_members}) {
      policy_admitted("SetFnPtr", access, SchemaKind::set);
      policy_admitted("SetGreater", access, SchemaKind::set);
      policy_admitted("SetKeyLess", access, SchemaKind::set);
      policy_admitted("SetNoDefault", access, SchemaKind::set);
      policy_admitted("MapGreater", access, SchemaKind::map);
      policy_admitted("MapTransparent", access, SchemaKind::map);
      policy_admitted("USetKeyHash", access, SchemaKind::unordered_set);
      policy_admitted("USetUserHash", access, SchemaKind::unordered_set);
      policy_admitted("USetFnHash", access, SchemaKind::unordered_set);
      policy_admitted("UMapTextHash", access, SchemaKind::unordered_map);
      policy_admitted("VectorAlloc", access, SchemaKind::vector);
      policy_admitted("DequeAlloc", access, SchemaKind::deque);
      policy_admitted("ListAlloc", access, SchemaKind::list);
      policy_admitted("SetAlloc", access, SchemaKind::set);
      policy_admitted("MapAlloc", access, SchemaKind::map);
      policy_admitted("UMapAlloc", access, SchemaKind::unordered_map);
      policy_admitted("MultisetFnPtr", access, SchemaKind::multiset);
      policy_admitted("MultimapGreater", access, SchemaKind::multimap);
      policy_admitted("UMultisetKeyHash", access, SchemaKind::unordered_multiset);
      policy_admitted("UMultimapTextHash", access, SchemaKind::unordered_multimap);
      policy_admitted("ForwardAlloc", access, SchemaKind::forward_list);
      policy_admitted("StackAlloc", access, SchemaKind::stack);
      // The storage of a vector is only read in checked mode; the schema admits the vector.
      policy_admitted("VectorFancyAllocator", access, SchemaKind::vector);
      policy_admitted("StringAlloc", access, SchemaKind::string);
      const auto wide = policy_build("WideStringAlloc", access);
      policy_check(bool(wide), "a wide string with a custom allocator rejected: " + wide.error);
      policy_check(policy_member(wide).kind == SchemaKind::message &&
                       policy_member(wide).message->cpp_type == "std::wstring" &&
                       policy_member(wide).message->fields.size() == 4,
                   "a wide string with a custom allocator is not the wide record");
      // One generated codec reads every admitted policy: a codec is a full compile.
      policy_compiles("AllPolicies", access);
      policy_rejected(
          "FancyString", access,
          "unsupported string allocator 'policy_schema::FancyAllocator<char>': it stores the "
          "pointer type 'policy_schema::FancyPointer<char>', and the characters are read only through "
          "an ordinary pointer: m");
    }
    policy_rejected(
        "PlainAllocatorString", CodecAccess::public_members,
        "unsupported string allocator 'policy_schema::CharAllocator': it stores the pointer type "
        "'policy_schema::FancyPointer<char>', and the characters are read only through an "
        "ordinary pointer: m");
    // A smart pointer is only captured under the snapshot access policy.
    for (const char *name :
         {"UniqueDeleter", "UniqueNoDefault", "UniqueFnPtr", "UniqueRefDeleter",
          "UniqueSamePointer"}) {
      const auto built = policy_build(name, CodecAccess::snapshot_members);
      policy_check(bool(built), std::string(name) + " rejected: " + built.error);
      const auto &member = policy_member(built);
      policy_check(member.kind == SchemaKind::message && member.message &&
                       member.message->fields.size() == 4 &&
                       member.message->fields[0].name == "address" &&
                       member.message->fields[1].name == "value",
                   std::string(name) + " is not an address and a value");
    }
    policy_compiles("AllPointers", CodecAccess::snapshot_members);
    policy_admitted("UniqueOtherPointer", CodecAccess::snapshot_members, SchemaKind::message);
    policy_rejected(
        "UniqueWrongPointer", CodecAccess::snapshot_members,
        "std::unique_ptr deleter 'policy_schema::OtherPointerDeleter' stores the pointer type "
        "'long *' (only an ordinary pointer to the owned type is captured): m");
    policy_rejected(
        "UniqueClassPointer", CodecAccess::snapshot_members,
        "std::unique_ptr deleter 'policy_schema::ClassPointerDeleter' stores the pointer type "
        "'policy_schema::FancyPointer<int>' (only an ordinary pointer to the owned type is "
        "captured): m");
    policy_rejected(
        "UniqueInheritedPointer", CodecAccess::snapshot_members,
        "std::unique_ptr deleter 'policy_schema::DerivedClassPointerDeleter' stores the pointer "
        "type 'policy_schema::FancyPointer<int>' (only an ordinary pointer to the owned type is "
        "captured): m");
    // A generic payload is copied and decoded inside the target, where the policies of the
    // program would run: by default it keeps the standard ones, with the old texts.
    const auto standard_only = [&](const char *name, CodecAccess access, const std::string &text) {
      const auto built = policy_build(name, access, SchemaPolicies::standard);
      policy_check(!built && built.error == text,
                   std::string(name) + " in a generic payload: '" + built.error + "'");
    };
    standard_only("VectorAlloc", CodecAccess::public_members,
                  "unsupported container allocator: m");
    standard_only("SetFnPtr", CodecAccess::public_members,
                  "unsupported comparator/hash/equality specialization: m");
    standard_only("MapGreater", CodecAccess::public_members,
                  "unsupported map comparator/allocator: m");
    standard_only("MultisetFnPtr", CodecAccess::public_members,
                  "unsupported comparator/hash/equality specialization: m");
    standard_only("MultimapGreater", CodecAccess::public_members,
                  "unsupported map comparator/allocator: m");
    standard_only("ForwardAlloc", CodecAccess::public_members,
                  "unsupported container allocator: m");
    standard_only("StackAlloc", CodecAccess::public_members,
                  "unsupported adaptor container 'std::vector<int, policy_schema::Alloc<int>>': m");
    standard_only("USetUserHash", CodecAccess::public_members,
                  "unsupported comparator/hash/equality specialization: m");
    standard_only("StringAlloc", CodecAccess::public_members,
                  "unsupported string allocator 'policy_schema::Alloc<char>' (only std::allocator "
                  "is captured): m");
    standard_only("UniqueDeleter", CodecAccess::snapshot_members,
                  "smart pointer snapshot requires std::default_delete: m");
    // A retained state keeps its restrictions, with their texts.
    const auto state_policy = build_state_schema(
        policy_context, *policy_record("StateSetFnPtr"),
        policy_family("policy_schema::StateSetFnPtr"));
    policy_check(!state_policy && state_policy.error ==
                                      "unsupported comparator/hash/equality specialization: m",
                 "a state with a function-pointer comparator: " + state_policy.error);
  }

  std::array<std::byte, 1024> storage{};
  BoundedProtoWriter writer(storage);
  EncodeBudget budget;
  struct TruncationCheck {
    bool called = false, has_key = false;
    std::uint64_t total = 0, captured = 0;
    std::uint32_t field = 0;
  } trunc;
  budget.max_items = 1;
  budget.truncation = [](void* opaque, ::tracer::compat::span<const EncodeBudget::PathStep> path,
                         std::uint64_t total, std::uint64_t captured) noexcept {
    auto &c = *static_cast<TruncationCheck *>(opaque);
    c.called = true;
    c.total = total;
    c.captured = captured;
    if (!path.empty() &&
        path.back().selector == EncodeBudget::Selector::field_number)
      c.field = static_cast<std::uint32_t>(path.back().number);
    for (const auto &step : path)
      if (step.selector == EncodeBudget::Selector::string_key &&
          step.string_value == "billing")
        c.has_key = true;
    return true;
  };
  budget.truncation_context = &trunc;
  std::vector<std::string> names{"a", "b"};
  assert(encode_value(writer, 1, std::uint32_t{17}, budget));
  assert(encode_value(writer, 2, names, budget));
  assert(trunc.called && trunc.total == 2 && trunc.captured == 1 &&
         trunc.field == 2);
  std::map<std::string, std::vector<int>> nested{{"billing", {3, 4}}};
  assert(encode_value(writer, 3, nested, budget));
  assert(trunc.has_key && trunc.total == 2 && trunc.captured == 1);
  // A string key with an allocator of its own names the key too, so the cut value keeps a
  // path the receiver can read.
  trunc.has_key = false;
  std::map<AllocatedKey, std::vector<int>> allocated_keys{{AllocatedKey("billing"), {3, 4}}};
  assert(encode_value(writer, 4, allocated_keys, budget));
  assert(trunc.has_key && trunc.total == 2 && trunc.captured == 1);
  auto wire = writer.finish();
  assert(!wire.empty());

  google::protobuf::FileDescriptorSet set;
  auto *file = set.add_file();
  file->set_name("fixture.proto");
  file->set_package("fixture");
  file->set_syntax("proto3");
  auto *message = file->add_message_type();
  message->set_name("State");
  auto *field = message->add_field();
  field->set_name("value");
  field->set_number(1);
  field->set_label(google::protobuf::FieldDescriptorProto::LABEL_OPTIONAL);
  field->set_type(google::protobuf::FieldDescriptorProto::TYPE_UINT32);
  auto ledger = std::make_shared<ReceiverLedger>();
  StateFamilyKey receiver_family;
  receiver_family.source_lineage_id[0] = 7;
  receiver_family.cpp_state_type = "fixture::State";
  receiver_family.cpp_scope_type = "fixture::Scope";
  ContextReceiver receiver(ledger);
  assert(receiver.register_schema(1, set, "fixture.State", receiver_family));
  auto changed = set;
  changed.mutable_file(0)->mutable_message_type(0)->mutable_field(0)->set_type(
      google::protobuf::FieldDescriptorProto::TYPE_STRING);
  assert(
      !receiver.register_schema(1, changed, "fixture.State", receiver_family));
  auto role_ledger = std::make_shared<ReceiverLedger>();
  ContextReceiver invalid_roles(role_ledger);
  const std::array<std::string, 1> scalar_role{"1=map"};
  assert(!invalid_roles.register_schema(1, set, "fixture.State",
                                        receiver_family, nullptr, scalar_role));
  auto repeated_set = set;
  auto *repeated_root = repeated_set.mutable_file(0)->mutable_message_type(0);
  repeated_root->mutable_field(0)->set_label(
      google::protobuf::FieldDescriptorProto::LABEL_REPEATED);
  auto *second_repeated = repeated_root->add_field();
  second_repeated->set_name("names");
  second_repeated->set_number(2);
  second_repeated->set_label(
      google::protobuf::FieldDescriptorProto::LABEL_REPEATED);
  second_repeated->set_type(
      google::protobuf::FieldDescriptorProto::TYPE_STRING);
  ContextReceiver role_validation(std::make_shared<ReceiverLedger>());
  assert(!role_validation.register_schema(20, repeated_set, "fixture.State",
                                          receiver_family));
  const std::array<std::string, 2> ordered_roles{"1=vector", "2=list"};
  assert(role_validation.register_schema(21, repeated_set, "fixture.State",
                                         receiver_family, nullptr,
                                         ordered_roles));
  ContextReceiver bad_role_validation(std::make_shared<ReceiverLedger>());
  const std::array<std::string, 1> incomplete_roles{"1=vector"};
  assert(!bad_role_validation.register_schema(22, repeated_set, "fixture.State",
                                              receiver_family, nullptr,
                                              incomplete_roles));
  const std::array<std::string, 2> unordered_roles{"2=list", "1=vector"};
  assert(!bad_role_validation.register_schema(23, repeated_set, "fixture.State",
                                              receiver_family, nullptr,
                                              unordered_roles));
  const std::array<std::string, 2> duplicate_target_roles{"1=list", "1=vector"};
  assert(!bad_role_validation.register_schema(24, repeated_set, "fixture.State",
                                              receiver_family, nullptr,
                                              duplicate_target_roles));
  StateFamilyKey boundary_a = receiver_family;
  boundary_a.cpp_state_type = "ab";
  boundary_a.cpp_scope_type = "c";
  StateFamilyKey boundary_b = receiver_family;
  boundary_b.cpp_state_type = "a";
  boundary_b.cpp_scope_type = "bc";
  assert(compute_schema_revision_id("descriptor", boundary_a, "root", {}) !=
         compute_schema_revision_id("descriptor", boundary_b, "root", {}));
  const auto schema_charge = ledger->retained_schema_bytes();
  std::byte payload[]{std::byte{0x08}, std::byte{0x2a}};
  auto decoded = receiver.decode(1, payload);
  assert(decoded && decoded->schema());
  std::byte unknown_field[]{std::byte{0x10}, std::byte{0x01}};
  assert(!receiver.decode(1, unknown_field));
  receiver.close_epoch();
  assert(decoded->message()->GetDescriptor()->full_name() == "fixture.State");
  assert(ledger->retained_schema_bytes() == schema_charge);
  decoded.reset();
  assert(ledger->retained_schema_bytes() == 0);
  auto legacy_ledger = std::make_shared<ReceiverLedger>();
  ContextReceiver legacy_a(legacy_ledger), legacy_b(legacy_ledger);
  assert(legacy_a.register_legacy_schema(1, set, "fixture.State"));
  assert(legacy_b.register_legacy_schema(1, set, "fixture.State"));
  auto legacy_state_a = legacy_a.decode(1, payload);
  auto legacy_state_b = legacy_b.decode(1, payload);
  assert(legacy_state_a && legacy_state_b &&
         legacy_state_a->schema()->family != legacy_state_b->schema()->family);
  auto batch_ledger = std::make_shared<ReceiverLedger>();
  ContextReceiver batch_receiver(batch_ledger);
  std::array<SchemaRegistration, 2> batch;
  batch[0].id = 10;
  batch[0].descriptor_set = set;
  batch[0].root = "fixture.State";
  batch[0].family = receiver_family;
  batch[1] = batch[0];
  batch[1].id = 11;
  batch[1].container_roles = {"1=map"};
  assert(!batch_receiver.register_schema_set(batch));
  assert(batch_receiver.schema_count() == 0 &&
         batch_ledger->retained_schema_bytes() == 0);
  batch[1].container_roles.clear();
  assert(batch_receiver.register_schema_set(batch));
  assert(batch_receiver.schema_count() == 2);
  batch_receiver.close_epoch();
  assert(batch_ledger->retained_schema_bytes() == 0);
  verify_recursive_schema(arguments);
  verify_standard_value_schema(arguments);
  verify_standard_container_schema(arguments);
  verify_map_key_schema(arguments);
  verify_context_schema_roundtrip();
  verify_partial_schema(arguments);
  verify_repeated_base_schema(arguments);
  verify_wide_record_schema(arguments);
}
} // namespace tracer::context_engine

void verify_context_schema() {
  tracer::context_engine::verify_context_schema();
}
