#include "value_snapshot_codegen.hpp"
#include "context_paths.hpp"
#include "context_schema.hpp"
#include "tracer.pb.h"
#include "prepared_contract.hpp"
#include "prepared_types.hpp"
#include "snapshot_encoder.hpp"
#include "snapshot_limits.hpp"
#include "snapshot_members.hpp"
#include "bounded_proto.hpp"
#include "value_snapshot_storage.hpp"

#include <clang/AST/ASTContext.h>
#include <clang/AST/CXXInheritance.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/Mangle.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/Type.h>
#include <clang/AST/VTableBuilder.h>
#include <clang/Basic/TargetInfo.h>
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <google/protobuf/descriptor.pb.h>
#include <limits>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>

namespace tracer {
// --snapshot-depth is bounded by the messages the writer nests (the protobuf parser of the REPL
// reads 100) and by the capture path and the reader, which are sized for it.
static_assert(kMaxSnapshotDepth == context_engine::max_capture_depth,
              "the --snapshot-depth maximum is the capture depth of the codec");
// The reader of a payload (object_snapshot.cpp) refuses one above the largest slice.
static_assert(max_snapshot_bytes == kMaxSliceBytes,
              "the storage of a snapshot payload is the largest slice");

namespace {
std::string literal(const std::string &text) {
  std::ostringstream out;
  out << '"';
  for (unsigned char byte : text)
    out << '\\' << std::oct << std::setw(3) << std::setfill('0')
        << unsigned(byte);
  out << '"';
  return out.str();
}
std::string message_name(const std::string &name) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (unsigned char byte : name) {
    hash ^= byte;
    hash *= 1099511628211ULL;
  }
  std::ostringstream out;
  out << "M_" << std::hex << hash;
  return out.str();
}
clang::QualType alias(clang::ASTContext &ast, llvm::StringRef namespace_name,
                      llvm::StringRef alias_name) {
  for (const auto *decl : ast.getTranslationUnitDecl()->decls()) {
    const auto *space = llvm::dyn_cast<clang::NamespaceDecl>(decl);
    if (!space || space->getName() != namespace_name)
      continue;
    for (const auto *member : space->decls()) {
      const auto *alias = llvm::dyn_cast<clang::TypeAliasDecl>(member);
      if (alias && alias->getName() == alias_name)
        return alias->getUnderlyingType();
    }
  }
  return {};
}
clang::QualType tracer_alias(clang::ASTContext &ast, llvm::StringRef name) {
  return alias(ast, "tracer", name);
}
clang::QualType prepared_alias(clang::ASTContext &ast, llvm::StringRef name) {
  return alias(ast, "tracer_prepared", name);
}
bool supports_itanium_dynamic_rtti(clang::ASTContext &ast) {
  const auto &target = ast.getTargetInfo();
  const auto *vtable = llvm::dyn_cast<clang::ItaniumVTableContext>(
      ast.getVTableContext());
  return ast.getLangOpts().RTTI &&
         (target.getTriple().getArch() == llvm::Triple::x86_64 || target.getTriple().isAArch64()) &&
         target.getTriple().isOSLinux() && target.isLittleEndian() &&
         target.getPointerWidth(clang::LangAS::Default) == 64 &&
         target.getLongWidth() == 64 && target.getCXXABI().isItaniumFamily() &&
         vtable && !vtable->isRelativeLayout();
}
std::string itanium_rtti_type_name(clang::ASTContext &ast,
                                   clang::QualType type) {
  auto mangler = std::unique_ptr<clang::MangleContext>(
      ast.createMangleContext());
  std::string name;
  llvm::raw_string_ostream out(name);
  mangler->mangleCXXRTTIName(type.getCanonicalType(), out);
  out.flush();
  llvm::StringRef rtti_name(name);
  if (rtti_name.consume_front("_ZTS"))
    return rtti_name.str();
  return {};
}
// Why the codecs cannot read a value of `type`; empty when they can.
// With `shallow` the members and bases of a record that is not in std are not
// walked: capture plans check each member as the schema builder reaches it.
std::string codec_type_problem(clang::QualType type,
                               std::set<const clang::CXXRecordDecl *> &seen,
                               const context_engine::SnapshotFieldSelection &selection,
                               const clang::CXXRecordDecl *root = nullptr,
                               bool shallow = false) {
  if (const auto *array = type->getAsArrayTypeUnsafe())
    return codec_type_problem(array->getElementType(), seen, selection, nullptr, shallow);
  const auto object = type.getNonReferenceType();
  // A volatile scalar is loaded once, as its declared type. Class storage has no such load.
  if (object.isVolatileQualified() && !object->isScalarType())
    return "volatile class storage cannot be captured: " + object.getAsString();
  const auto *record = object->getAsCXXRecordDecl();
  if (!record || !seen.insert(record->getCanonicalDecl()).second)
    return {};
  // A union is captured as its bytes; no member of it is read.
  if (record->isUnion())
    return {};
  // A standard value type is read through its adapter: neither its members nor its
  // template arguments (the type a std::reference_wrapper refers to) are read.
  if (context_engine::has_standard_value_adapter(object))
    return {};
  // The any codec reads the active payload through the public interface.
  if (record->isInStdNamespace() && record->getName() == "any")
    return {};
  if (const auto *special =
          llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record)) {
    const auto name =
        special->getSpecializedTemplate()->getQualifiedNameAsString();
    const auto &args = special->getTemplateArgs();
    // A string is judged by the schema builder, whose reason names the member.
    const auto primary = special->getSpecializedTemplate()->getName();
    if (name.rfind("std::", 0) == 0 &&
        (primary == "unique_ptr" || primary == "shared_ptr" || primary == "weak_ptr")) {
      const auto pointee = args[0].getAsType();
      if (primary == "weak_ptr" || !pointee->isObjectType() || pointee->isArrayType() ||
          pointee->isIncompleteType() || pointee.isVolatileQualified())
        return {};
      return codec_type_problem(pointee, seen, selection, nullptr, shallow);
    }
    if (name.rfind("std::", 0) == 0) {
      const auto problem = [&](auto &&check, const clang::TemplateArgument &argument) -> std::string {
        if (argument.getKind() == clang::TemplateArgument::Pack) {
          for (const auto &item : argument.pack_elements())
            if (auto reason = check(check, item); !reason.empty())
              return reason;
          return {};
        }
        return argument.getKind() != clang::TemplateArgument::Type
                   ? std::string()
                   : codec_type_problem(argument.getAsType(), seen, selection, nullptr, shallow);
      };
      // The comparator, hash, equality and allocator of a container are never captured: only
      // the element, or the key and the mapped type, are walked.
      std::size_t captured = args.size();
      if (primary == "vector" || primary == "deque" || primary == "list" ||
          primary == "forward_list" || primary == "set" || primary == "multiset" ||
          primary == "unordered_set" || primary == "unordered_multiset" ||
          primary == "basic_string" || primary == "basic_string_view")
        captured = 1;
      else if (primary == "map" || primary == "multimap" || primary == "unordered_map" ||
               primary == "unordered_multimap" || primary == "priority_queue")
        captured = 2;
      for (const auto &argument : args.asArray().take_front(captured))
        if (auto reason = problem(problem, argument); !reason.empty())
          return reason;
      return {};
    }
  }
  record = record->getDefinition();
  if (!record)
    return shallow ? std::string() : "incomplete type: " + type.getAsString();
  if (shallow)
    return {};
  if (!root)
    root = record;
  const auto *plan = selection.plan;
  for (const auto *member : record->fields())
    if (selection.includes(root, *member) && !(plan && plan->reason(*member)))
      if (auto reason = codec_type_problem(member->getType(), seen, selection); !reason.empty())
        return reason;
  for (const auto &base : record->bases())
    if (auto reason = codec_type_problem(base.getType(), seen, selection, root); !reason.empty())
      return reason;
  return {};
}
// A member some record of a schema leaves out, with the record's message name.
struct UnavailableRow {
  std::string record_type, record_cpp_type;
  context_engine::SchemaUnavailable member;
};
std::string schema_bytes(const context_engine::SchemaRecord &schema,
                         std::vector<std::string> &types,
                         std::vector<UnavailableRow> *unavailable = nullptr) {
  google::protobuf::FileDescriptorSet files;
  if (!files.ParseFromString(schema.descriptor_set))
    return {};
  std::map<std::string, std::string> names;
  std::map<std::string, const context_engine::SchemaMessage *> named;
  std::set<const context_engine::SchemaMessage *> visited;
  std::function<void(const context_engine::SchemaField &)> field;
  std::function<void(const context_engine::SchemaMessage &)> message;
  message = [&](const auto &value) {
    if (!visited.insert(&value).second)
      return;
    names[message_name(value.cpp_type)] = value.cpp_type;
    named[message_name(value.cpp_type)] = &value;
    for (const auto &item : value.fields)
      field(item);
  };
  field = [&](const auto &value) {
    if (value.message)
      message(*value.message);
    if (value.value)
      field(*value.value);
    if (value.key)
      field(*value.key);
  };
  message(*schema.root);
  for (auto &file : *files.mutable_file()) {
    for (auto &record : *file.mutable_message_type()) {
      const auto found = names.find(record.name());
      if (found != names.end()) {
        types.push_back(file.package() + "." + record.name() + "=" +
                        found->second);
        if (unavailable)
          for (const auto &item : named[record.name()]->unavailable)
            unavailable->push_back({file.package() + "." + record.name(), found->second, item});
      }
      for (auto &member : *record.mutable_field()) {
        // std::string owns arbitrary bytes, including invalid UTF-8. The codec
        // has the same length-delimited wire form for protobuf bytes/string.
        if (member.type() ==
                google::protobuf::FieldDescriptorProto::TYPE_STRING &&
            !(record.options().map_entry() && member.number() == 1))
          member.set_type(google::protobuf::FieldDescriptorProto::TYPE_BYTES);
      }
    }
  }
  return files.SerializeAsString();
}
} // namespace

namespace {
// Whether a record leaves something in the event: a field that is not a record
// message, a record that omits nothing, or one that itself captures something.
// A field that refers back to a record being described (`message` is null) holds
// data of its own, and the walk follows owned messages only, so it ends.
bool captures_something(const context_engine::SchemaMessage &message) {
  for (const auto &field : message.fields)
    if (field.kind != context_engine::SchemaKind::message || !field.message ||
        field.message->unavailable.empty() || captures_something(*field.message))
      return true;
  return false;
}
// The reason of the first member, in declaration order, a record that captures
// nothing leaves out.
std::string first_unavailable_reason(const context_engine::SchemaMessage &message) {
  std::map<std::uint32_t, std::string> reasons;
  for (const auto &member : message.unavailable)
    reasons.emplace(member.number, member.reason);
  for (const auto &field : message.fields)
    if (field.message && !field.message->unavailable.empty())
      if (auto reason = first_unavailable_reason(*field.message); !reason.empty())
        reasons.emplace(field.number, std::move(reason));
  return reasons.empty() ? std::string{} : reasons.begin()->second;
}

// Why the record a header declares is not laid out as the target's debug data describes
// it; empty when they agree. Debug data that describes no member (an opaque record) says
// nothing here: such a record was accepted by its size and alignment when the probe was
// resolved. Only what decides where capture reads is compared.
std::string layout_mismatch(clang::ASTContext &ast, const clang::CXXRecordDecl *declared,
                            const clangtracer::v1::DebugInfo &expected,
                            const std::string &path) {
  const auto *record = declared ? declared->getDefinition() : nullptr;
  if (expected.record_is_opaque() || (!expected.fields_size() && !expected.bases_size()) ||
      !record || record->isDependentType())
    return {};
  if (record->isUnion() != expected.record_is_union())
    return path + (record->isUnion() ? " is a union in the header and not in the target"
                                     : " is not a union in the header but is in the target");
  const auto &layout = ast.getASTRecordLayout(record);
  const auto size = static_cast<std::uint64_t>(layout.getSize().getQuantity());
  if (size != expected.record_size())
    return path + " is " + std::to_string(size) + " bytes in the header and " +
           std::to_string(expected.record_size()) + " in the target";
  if (record->getNumVBases() != 0)
    return path + " has virtual bases in the header";
  if (record->getNumBases() != static_cast<unsigned>(expected.bases_size()))
    return path + " has " + std::to_string(record->getNumBases()) + " base classes in the header and " +
           std::to_string(expected.bases_size()) + " in the target";
  int base_index = 0;
  for (const auto &base : record->bases()) {
    const auto &wanted = expected.bases(base_index++);
    const auto *base_record = base.getType()->getAsCXXRecordDecl();
    const auto where = path + " base " + wanted.record().record_name();
    if (!base_record)
      return where + " is not a class in the header";
    const auto offset = static_cast<std::uint64_t>(layout.getBaseClassOffset(base_record).getQuantity());
    if (offset != wanted.byte_offset())
      return where + " is at offset " + std::to_string(offset) + " in the header and " +
             std::to_string(wanted.byte_offset()) + " in the target";
    if (auto reason = layout_mismatch(ast, base_record, wanted.record(), where); !reason.empty())
      return reason;
  }
  std::vector<const clang::FieldDecl *> fields;
  for (const auto *field : record->fields())
    if (!field->isUnnamedBitField())
      fields.push_back(field);
  if (fields.size() != static_cast<std::size_t>(expected.fields_size()))
    return path + " has " + std::to_string(fields.size()) + " data members in the header and " +
           std::to_string(expected.fields_size()) + " in the target";
  for (std::size_t i = 0; i < fields.size(); ++i) {
    const auto *field = fields[i];
    const auto &wanted = expected.fields(static_cast<int>(i));
    const auto where = "member " + path + "::" + wanted.name();
    if (field->getNameAsString() != wanted.name())
      return where + " is named '" + field->getNameAsString() + "' in the header";
    const auto offset = layout.getFieldOffset(field->getFieldIndex());
    const auto wanted_offset = wanted.bit_size() ? wanted.bit_offset() : wanted.byte_offset() * 8;
    if (offset != wanted_offset)
      return where + " is at bit " + std::to_string(offset) + " in the header and at bit " +
             std::to_string(wanted_offset) + " in the target";
    if (field->isBitField() != (wanted.bit_size() != 0) ||
        (field->isBitField() && field->getBitWidthValue() != wanted.bit_size()))
      return where + " is " +
             (field->isBitField() ? std::to_string(field->getBitWidthValue()) + " bits wide"
                                  : std::string("not a bit-field")) +
             " in the header and " +
             (wanted.bit_size() ? std::to_string(wanted.bit_size()) + " bits wide"
                                : std::string("not a bit-field")) +
             " in the target";
    const auto bits = ast.getTypeSize(field->getType());
    if (bits != wanted.byte_size() * 8)
      return where + " is " + std::to_string(bits) + " bits in the header and " +
             std::to_string(wanted.byte_size() * 8) + " in the target";
    if (wanted.has_record()) {
      auto type = field->getType();
      while (const auto *array = ast.getAsArrayType(type))
        type = array->getElementType();
      const auto *element = type->getAsCXXRecordDecl();
      if (!element)
        return where + " is not a class in the header";
      if (auto reason = layout_mismatch(ast, element, wanted.record(), path + "::" + wanted.name());
          !reason.empty())
        return reason;
    }
  }
  return {};
}

ValueSnapshotCode make_code(clang::ASTContext &ast,
                            const clangtracer::v1::ProbeSpec &spec, bool follow_members,
                            context_engine::CapturePlan *plan,
                            const std::string &capture_unavailable) {
  ValueSnapshotCode code;
  const auto snapshot_encoders = tracer::find_snapshot_encoders(ast);
  code.has_custom_encoder = snapshot_encoders.requested;
  code.error = snapshot_encoders.error;
  if (!spec.has_debug_info()) {
    if (snapshot_encoders.requested && code.error.empty())
      code.error = "tracer_snapshot::encode requires a prepared result snapshot";
    return code;
  }
  const auto signature = tracer_alias(ast, "ResolvedSignature");
  if (signature.isNull()) {
    if (snapshot_encoders.requested && code.error.empty())
      code.error = "tracer_snapshot::encode requires a prepared callable signature";
    return code;
  }
  const auto *function = signature->getAs<clang::FunctionProtoType>();
  if (!function) {
    if (snapshot_encoders.requested && code.error.empty())
      code.error = "tracer_snapshot::encode requires a function result";
    return code;
  }
  enum class Role { argument, result, receiver };
  struct SnapshotProjection {
    clang::QualType type;
    clang::QualType payload_type;
    std::string cpp_type;
    std::string payload_cpp_type;
    std::string rtti_name;
    context_engine::SchemaResult schema;
    std::string error;
    bool custom_encoder = false;
  };
  struct FollowedMember {
    const clang::FieldDecl *field = nullptr;
    std::string name; // Member path: "field", "nested.field" or "owned.*.field".
    std::size_t accessor_id = 0;
    std::vector<SnapshotProjection> projections;
    bool polymorphic = false;
    bool automatic = false;
    snapshot_members::Referent kind = snapshot_members::Referent::record;
    bool erased_any = false;
  };
  struct Entry {
    unsigned index;
    Role role;
    bool result_pointee;
    clang::QualType type;
    std::string cpp_type;
    context_engine::SchemaResult schema;
    std::string error;
    std::vector<SnapshotProjection> dynamic_projections;
    std::vector<FollowedMember> members;
  };
  std::vector<Entry> entries;
  const auto &info = spec.debug_info();
  const bool report_unavailable = spec.snapshot_report_unavailable();
  context_engine::SnapshotFieldSelection selection;
  selection.plan = plan;
  if (plan) {
    // Members a record is captured without, by what the codecs cannot encode.
    plan->reject = [](clang::QualType type) -> std::string {
      std::set<const clang::CXXRecordDecl *> seen;
      const auto problem = codec_type_problem(type, seen, {}, nullptr, true);
      return problem.empty() ? problem : problem + " in snapshot";
    };
  }
  if (report_unavailable && !spec.snapshot_receiver_fields().empty()) {
    const auto receiver = tracer_alias(ast, "ResolvedTarget");
    selection.record = receiver.isNull() ? nullptr : receiver->getAsCXXRecordDecl();
    for (const auto &path : spec.snapshot_receiver_fields()) {
      auto name = std::string_view(path).substr(0, path.find_first_of(".["));
      if (const auto qualifier = name.rfind("::"); qualifier != std::string_view::npos)
        name.remove_prefix(qualifier + 2);
      selection.names.emplace_back(name);
    }
  }
  // Automatic capture reads a value the way the target laid it out, on every route:
  // private members, bit-fields, arrays, pointers and the standard types that have
  // a snapshot form. The public-member rules are those of State<T> schemas.
  const bool typed_prepared = tracer::prepared::is_typed_version(spec.prepared().format_version());
  const auto access = context_engine::CodecAccess::snapshot_members;
  const auto prepare_schema = [&](Entry &entry, clang::QualType type,
                                  bool is_volatile,
                                  llvm::StringRef error_subject) {
    context_engine::StateFamilyKey family;
    family.source_lineage_id[0] = 1;
    if (const auto *record = type->getAsCXXRecordDecl();
        record && !llvm::isa<clang::ClassTemplateSpecializationDecl>(record)) {
      // The type's spelling, which the schema is keyed by. It names an unnamed owner by
      // the typedef that names it for linkage; a qualified declaration name does not.
      clang::PrintingPolicy policy(ast.getLangOpts());
      policy.SuppressTagKeyword = true;
      family.cpp_state_type =
          tracer::prepared::record_type(ast, record).getCanonicalType().getAsString(policy);
    } else {
      family.cpp_state_type = type.getAsString();
    }
    family.cpp_scope_type = "tracer::EventValueSnapshot";
    // The size of a value is bounded when it is captured, by the byte, element and depth
    // options, not by its type: the schema has no ceiling of its own, and the validation
    // of the codec uses the same limits as the descriptor. A record may contain itself (a
    // tree or list node) for the same reason.
    const auto limits = context_engine::SchemaLimits::value_snapshot();
    entry.schema = context_engine::build_payload_schema(
        ast, type, std::move(family), limits, access, selection,
        context_engine::SchemaRecursion::allow, context_engine::SchemaBorrowedViews::allow,
        context_engine::SchemaMapKeys::any, context_engine::SchemaPolicies::any);
    const auto codec = context_engine::render_payload_codec_source(
        ast, type, access, selection, context_engine::SchemaRecursion::allow,
        context_engine::SchemaBorrowedViews::allow, context_engine::SchemaMapKeys::any,
        context_engine::SchemaPolicies::any, limits);
    if (!entry.schema)
      entry.error = entry.schema.error;
    else if (!codec)
      entry.error = codec.error;
    // A value that captures nothing stays unsupported, with the reason of its
    // first member; one that captures something is partial.
    if (plan && entry.schema && !captures_something(*entry.schema.record->root))
      entry.error = first_unavailable_reason(*entry.schema.record->root);
    std::set<const clang::CXXRecordDecl *> seen;
    if (const auto problem = codec_type_problem(type, seen, selection); !problem.empty())
      entry.error = problem + " in " + error_subject.str();
    if (is_volatile)
      entry.error = "volatile values cannot be snapshotted automatically";
    if (entry.schema) {
      google::protobuf::FileDescriptorSet descriptors;
      descriptors.ParseFromString(entry.schema.record->descriptor_set);
      for (const auto &file : descriptors.file())
        for (const auto &message : file.message_type())
          for (const auto &field : message.field())
            if (field.options().uninterpreted_option_size())
              entry.error = "snapshot field name cannot be represented by this schema";
    }
  };
  const auto add = [&](unsigned index, Role role, clang::QualType type,
                       bool result_pointee = false) {
    const bool is_volatile = type.getNonReferenceType().isVolatileQualified();
    type = type.getNonReferenceType().getUnqualifiedType().getCanonicalType();
    if (!result_pointee && (type->isPointerType() || type->isVoidType()))
      return;
    clang::PrintingPolicy policy(ast.getLangOpts());
    policy.SuppressTagKeyword = true;
    Entry entry{};
    entry.index = index;
    entry.role = role;
    entry.result_pointee = result_pointee;
    entry.type = type;
    entry.cpp_type = type.getAsString(policy);
    if (result_pointee) {
      const auto *record = type->getAsCXXRecordDecl();
      if (!record || !record->getDefinition()) {
        entry.error = "return-pointee snapshots require a complete record type";
        entries.push_back(std::move(entry));
        return;
      }
      if (!info.has_result_object_type()) {
        entry.error =
            "return-pointee snapshots require recovered pointee record metadata";
        entries.push_back(std::move(entry));
        return;
      }
    }
    prepare_schema(entry, type, is_volatile, "snapshot");
    // A header is accepted for a record by size and alignment where the target's layout is
    // rich, so check that it puts the members where the target does before reading them.
    if (!typed_prepared && entry.error.empty()) {
      const clangtracer::v1::DebugInfo *described = nullptr;
      if (role == Role::argument) {
        if (index < unsigned(info.arguments_size()) && info.arguments(int(index)).has_object_type())
          described = &info.arguments(int(index)).object_type();
      } else if (role == Role::result && info.has_result_object_type()) {
        described = &info.result_object_type();
      }
      if (const auto *record = described ? type->getAsCXXRecordDecl() : nullptr)
        if (const auto reason = layout_mismatch(ast, record, *described, entry.cpp_type);
            !reason.empty())
          entry.error = "the header's layout of " + entry.cpp_type +
                        " does not match the target's debug data: " + reason;
    }
    entries.push_back(std::move(entry));
  };
  clang::PrintingPolicy snapshot_policy(ast.getLangOpts());
  snapshot_policy.SuppressTagKeyword = true;
  const auto make_projection = [&](clang::QualType type,
                                   const clangtracer::v1::DebugInfo &metadata,
                                   clang::QualType static_type,
                                   bool dynamic) {
    SnapshotProjection projection;
    if (type.isNull()) {
      projection.error = "prepared snapshot type alias is unavailable";
      return projection;
    }
    projection.type = type.getCanonicalType().getUnqualifiedType();
    projection.cpp_type = type.getAsString(snapshot_policy);
    const auto *record = type->getAsCXXRecordDecl();
    record = record ? record->getDefinition() : nullptr;
    if (!record || record->isUnion() || record->isAbstract()) {
      projection.error = "prepared snapshot type is not a complete concrete record";
      return projection;
    }
    clangtracer::v1::DebugInfo actual_layout;
    tracer::prepared::describe_record(ast, *record, actual_layout);
    if (actual_layout.SerializeAsString() != metadata.SerializeAsString()) {
      projection.error = "prepared snapshot record layout does not match metadata";
      return projection;
    }
    const auto *base = static_type->getAsCXXRecordDecl();
    base = base ? base->getDefinition() : nullptr;
    if (!base) {
      projection.error = "snapshot pointer does not point to a complete record";
      return projection;
    }
    if (record->getCanonicalDecl() != base->getCanonicalDecl()) {
      if (!dynamic || !base->isPolymorphic()) {
        projection.error = "prepared snapshot type does not match its static pointee";
        return projection;
      }
      clang::CXXBasePaths paths;
      if (!record->isDerivedFrom(base, paths) ||
          paths.isAmbiguous(ast.getCanonicalType(tracer::prepared::record_type(ast, base)))) {
        projection.error = "prepared snapshot type is not an unambiguous derived pointee";
        return projection;
      }
      const bool public_path = std::any_of(
          paths.begin(), paths.end(), [](const auto &path) {
            return path.Access == clang::AS_public;
          });
      if (!public_path) {
        projection.error = "prepared snapshot type has no public base path";
        return projection;
      }
      projection.rtti_name = itanium_rtti_type_name(ast, type);
      if (projection.rtti_name.empty()) {
        projection.error = "cannot mangle prepared snapshot RTTI type";
        return projection;
      }
      if (!supports_itanium_dynamic_rtti(ast)) {
        projection.error = "runtime snapshot dispatch is unavailable for this target ABI";
        return projection;
      }
    } else if (dynamic && base->isPolymorphic()) {
      projection.rtti_name = itanium_rtti_type_name(ast, type);
      if (projection.rtti_name.empty() ||
          !supports_itanium_dynamic_rtti(ast)) {
        projection.error = "runtime snapshot dispatch is unavailable for this target ABI";
        return projection;
      }
    }
    projection.payload_type = projection.type;
    projection.payload_cpp_type = projection.cpp_type;
    for (const auto &encoder : snapshot_encoders.encoders) {
      if (encoder.input.getCanonicalType().getUnqualifiedType() ==
          projection.type) {
        projection.custom_encoder = true;
        projection.payload_type = encoder.output.getCanonicalType();
        projection.payload_cpp_type =
            encoder.output.getAsString(snapshot_policy);
        break;
      }
    }
    std::set<const clang::CXXRecordDecl *> seen;
    if (const auto problem = codec_type_problem(projection.payload_type, seen, selection);
        !problem.empty()) {
      projection.error = problem + " in prepared snapshot payload";
      return projection;
    }
    Entry schema_entry{};
    schema_entry.cpp_type = projection.payload_cpp_type;
    prepare_schema(schema_entry, projection.payload_type, false,
                   "prepared snapshot payload");
    projection.schema = std::move(schema_entry.schema);
    projection.error = std::move(schema_entry.error);
    return projection;
  };
  const auto registry_type = [&](unsigned index) {
    return prepared_alias(ast, "SnapshotType" + std::to_string(index));
  };
  const auto record_metadata = [&](unsigned type_index)
      -> const clangtracer::v1::DebugInfo * {
    if (type_index >= static_cast<unsigned>(spec.prepared().snapshot_types_size()))
      return nullptr;
    return &spec.prepared().snapshot_types(static_cast<int>(type_index));
  };
  // The matching prepared policy for a record, after confirming its layout.
  const auto find_policy = [&](const clang::CXXRecordDecl *static_record)
      -> const clangtracer::v1::PreparedSnapshotRecord * {
    static_record = static_record ? static_record->getDefinition() : nullptr;
    if (!static_record)
      return nullptr;
    for (const auto &policy : spec.prepared().snapshot_records()) {
      const auto *metadata = record_metadata(policy.type_index());
      const auto alias_type = registry_type(policy.type_index());
      const auto *candidate = alias_type.isNull()
                                  ? nullptr
                                  : alias_type->getAsCXXRecordDecl();
      candidate = candidate ? candidate->getDefinition() : nullptr;
      if (!metadata || !candidate ||
          candidate->getCanonicalDecl() != static_record->getCanonicalDecl())
        continue;
      clangtracer::v1::DebugInfo actual_root_layout;
      tracer::prepared::describe_record(ast, *static_record, actual_root_layout);
      if (actual_root_layout.SerializeAsString() != metadata->SerializeAsString())
        continue;
      return &policy;
    }
    return nullptr;
  };
  // std::string_view reads a captured C string without allocating; std::string
  // is the fallback when the former is not in the translation unit.
  const auto text_type = [&]() -> clang::QualType {
    clang::QualType fallback;
    for (const auto *decl : ast.getTranslationUnitDecl()->decls()) {
      const auto *space = llvm::dyn_cast<clang::NamespaceDecl>(decl);
      if (!space || space->getName() != "std")
        continue;
      for (const auto *member : space->decls())
        if (const auto *alias = llvm::dyn_cast<clang::TypedefNameDecl>(member)) {
          if (alias->getName() == "string_view")
            return alias->getUnderlyingType();
          if (alias->getName() == "string")
            fallback = alias->getUnderlyingType();
        }
    }
    return fallback;
  };
  const auto make_leaf_projection = [&](clang::QualType type, const std::string &cpp_type) {
    SnapshotProjection projection;
    if (type.isNull()) {
      projection.error = "snapshot value type is unavailable";
      return projection;
    }
    projection.type = type.getCanonicalType().getUnqualifiedType();
    projection.payload_type = projection.type;
    projection.cpp_type = cpp_type;
    projection.payload_cpp_type = cpp_type;
    Entry schema_entry{};
    schema_entry.cpp_type = cpp_type;
    prepare_schema(schema_entry, projection.payload_type, false, "snapshot value");
    projection.schema = std::move(schema_entry.schema);
    projection.error = std::move(schema_entry.error);
    return projection;
  };
  const auto add_member_policy = [&](const clang::CXXRecordDecl *static_record,
                                     const auto &member_policy, bool automatic,
                                     std::vector<FollowedMember> &out) {
    std::vector<snapshot_members::Step> steps;
    const auto *field = member_policy.erased_any()
        ? snapshot_members::find(static_record, member_policy.field())
        : snapshot_members::resolve(static_record, member_policy.field(), steps) ? steps.back().field : nullptr;
    if (!field || field->getType().isVolatileQualified())
      return;
    // The snapshot is stored beside the field, inside the record that owns it.
    const auto *container = llvm::cast<clang::CXXRecordDecl>(field->getParent());
    const auto output_name = field->getNameAsString() + "_snapshot";
    // The decoded record carries the fields of every base, whatever its access.
    std::vector<const clang::FieldDecl *> container_fields;
    const auto gather = [&](auto &&self, const clang::CXXRecordDecl *record) -> void {
      record = record ? record->getDefinition() : nullptr;
      if (!record)
        return;
      for (const auto &base : record->bases())
        self(self, base.getType()->getAsCXXRecordDecl());
      for (const auto *decl : record->fields())
        container_fields.push_back(decl);
    };
    gather(gather, container);
    if (std::any_of(container_fields.begin(), container_fields.end(), [&](const auto *decl) {
          return decl->getNameAsString() == output_name;
        }))
      return;
    FollowedMember followed;
    followed.field = field;
    followed.name = member_policy.field();
    followed.automatic = automatic;
    const auto kind = snapshot_members::classify(field->getType());
    followed.kind = kind;
    if (member_policy.erased_any()) {
      const auto *erased = field->getType()->getAsCXXRecordDecl();
      if (automatic || !erased || erased->getQualifiedNameAsString() != "std::any")
        return;
      followed.erased_any = true;
      for (const auto index : member_policy.dynamic_types())
        if (const auto *layout = record_metadata(index)) {
          const auto payload = registry_type(index);
          if (!payload.isNull()) {
            auto projection = make_projection(payload, *layout, payload, false);
            if (projection.error.empty())
              followed.projections.push_back(std::move(projection));
          }
        }
    } else if (kind == snapshot_members::Referent::text) {
      const auto type = text_type();
      auto projection = make_leaf_projection(
          type, type.isNull() ? "" : type.getCanonicalType().getAsString(snapshot_policy));
      if (projection.error.empty())
        followed.projections.push_back(std::move(projection));
    } else if (kind == snapshot_members::Referent::scalar) {
      const auto type = snapshot_members::referent(field->getType())
                            .getUnqualifiedType().getCanonicalType();
      auto projection = make_leaf_projection(type, type.getAsString(snapshot_policy));
      if (projection.error.empty())
        followed.projections.push_back(std::move(projection));
    } else if (kind == snapshot_members::Referent::record) {
      auto base_type = snapshot_members::referent(field->getType())
                           .getUnqualifiedType().getCanonicalType();
      const auto *base_record = base_type->getAsCXXRecordDecl();
      base_record = base_record ? base_record->getDefinition() : nullptr;
      if (!base_record)
        return;
      followed.polymorphic = base_record->isPolymorphic();
      if (automatic && !followed.polymorphic && !snapshot_members::checked_safe(base_type))
        return;
      for (const auto index : member_policy.dynamic_types()) {
        const auto *layout = record_metadata(index);
        if (!layout)
          continue;
        auto projection = make_projection(registry_type(index), *layout, base_type,
                                          followed.polymorphic);
        if (projection.error.empty())
          followed.projections.push_back(std::move(projection));
      }
      if (!followed.polymorphic && followed.projections.empty()) {
        // Non-polymorphic policies contain the static pointee in the registry.
        const auto index = member_policy.dynamic_types_size()
                               ? member_policy.dynamic_types(0)
                               : std::numeric_limits<unsigned>::max();
        if (const auto *layout = record_metadata(index)) {
          auto projection = make_projection(registry_type(index), *layout, base_type, false);
          if (projection.error.empty())
            followed.projections.push_back(std::move(projection));
        }
      }
    }
    // A custom encoder runs user code, which an object that was only checked
    // readable must not meet: automatic following needs RTTI evidence.
    if (automatic && !followed.polymorphic &&
        std::any_of(followed.projections.begin(), followed.projections.end(),
                    [](const auto &projection) { return projection.custom_encoder; }))
      return;
    if (!followed.projections.empty())
      out.push_back(std::move(followed));
  };
  // The members a record's prepared policy selects. An explicit policy
  // replaces the automatic members.
  const auto members_of = [&](const clang::CXXRecordDecl *record,
                              std::vector<FollowedMember> &out) {
    const auto *policy = find_policy(record);
    if (!policy)
      return;
    const auto *definition = record->getDefinition();
    for (const auto &member_policy : policy->members())
      add_member_policy(definition, member_policy, false, out);
    if (policy->members().empty())
      for (const auto &member_policy : policy->automatic_members())
        add_member_policy(definition, member_policy, true, out);
  };
  const auto configure_record_policy = [&](Entry &entry) {
    const auto *static_record = entry.type->getAsCXXRecordDecl();
    static_record = static_record ? static_record->getDefinition() : nullptr;
    const auto *policy = find_policy(static_record);
    if (!policy)
      return;
    if (entry.result_pointee) {
      for (const auto index : policy->dynamic_types()) {
        if (const auto *layout = record_metadata(index)) {
          auto projection = make_projection(registry_type(index), *layout,
                                            entry.type, true);
          if (projection.error.empty())
            entry.dynamic_projections.push_back(std::move(projection));
        }
      }
    }
    members_of(static_record, entry.members);
  };
  const auto configure_legacy_result = [&](Entry &entry) {
    if (spec.prepared().has_snapshot_return_type()) {
      const auto type = prepared_alias(ast, "SnapshotReturn");
      auto projection = make_projection(type, spec.prepared().snapshot_return_type(),
                                        entry.type, true);
      if (projection.error.empty())
        entry.dynamic_projections.push_back(std::move(projection));
    }
    const auto member_name = spec.prepared().snapshot_return_member();
    if (member_name.empty())
      return;
    const auto *root = entry.type->getAsCXXRecordDecl();
    root = root ? root->getDefinition() : nullptr;
    if (!root)
      return;
    const clang::FieldDecl *field = nullptr;
    for (const auto *decl : root->fields())
      if (decl->getNameAsString() == member_name) {
        field = decl;
        break;
      }
    if (!field || !field->getType()->isPointerType() ||
        field->getType().isVolatileQualified() ||
        field->getType()->getPointeeType().isVolatileQualified())
      return;
    FollowedMember followed;
    followed.field = field;
    followed.name = member_name;
    const auto base_type = field->getType()->getPointeeType()
                               .getUnqualifiedType().getCanonicalType();
    const auto *base = base_type->getAsCXXRecordDecl();
    base = base ? base->getDefinition() : nullptr;
    followed.polymorphic = base && base->isPolymorphic();
    const auto count = spec.prepared().snapshot_return_types_size();
    for (int i = 0; i < count; ++i) {
      const auto type = prepared_alias(ast, "SnapshotReturn" + std::to_string(i));
      auto projection = make_projection(type,
          spec.prepared().snapshot_return_types(i), base_type,
          followed.polymorphic);
      if (projection.error.empty())
        followed.projections.push_back(std::move(projection));
    }
    if (count == 0 && spec.prepared().has_snapshot_return_type()) {
      auto projection = make_projection(prepared_alias(ast, "SnapshotReturn"),
          spec.prepared().snapshot_return_type(), base_type,
          followed.polymorphic);
      if (projection.error.empty())
        followed.projections.push_back(std::move(projection));
    }
    if (!followed.projections.empty())
      entry.members.push_back(std::move(followed));
  };
  bool custom_encoder_matched = false;
  for (int i = 0; i < info.arguments_size() &&
                  unsigned(i) < function->getNumParams();
       ++i) {
    const auto &argument = info.arguments(i);
    if (argument.is_reference() || argument.is_object_value())
      add(unsigned(i), Role::argument, function->getParamType(unsigned(i)));
  }
  if (info.result_is_reference() || info.result_is_object_value()) {
    add(0, Role::result, function->getReturnType());
  } else if (spec.snapshot_return_pointee() && function->getReturnType()->isPointerType()) {
    add(0, Role::result, function->getReturnType()->getPointeeType(), true);
  }
  if (typed_prepared && spec.signature().kind() == clangtracer::v1::METHOD) {
    const auto receiver = tracer_alias(ast, "ResolvedTarget");
    // A method can destroy its receiver. Both events retain the owned
    // entry snapshot instead of accessing the object after the call.
    if (!receiver.isNull())
      add(0, Role::receiver, receiver);
  }
  if (!capture_unavailable.empty())
    for (auto &entry : entries)
      if (entry.error.empty())
        entry.error = capture_unavailable;
  for (auto &entry : entries) {
    if (entry.error.empty()) {
      configure_record_policy(entry);
      if (entry.role == Role::receiver && selection.record) {
        entry.members.erase(std::remove_if(entry.members.begin(), entry.members.end(), [&](const auto &member) {
          const auto projection = member.name + "_snapshot";
          return std::find(selection.names.begin(), selection.names.end(), member.name) == selection.names.end() &&
                 std::find(selection.names.begin(), selection.names.end(), projection) == selection.names.end();
        }), entry.members.end());
      }
      if (entry.result_pointee) {
        if (entry.dynamic_projections.empty() &&
            spec.prepared().has_snapshot_return_type())
          configure_legacy_result(entry);
      } else if (entry.role == Role::result &&
                 !spec.prepared().snapshot_return_member().empty()) {
        configure_legacy_result(entry);
      }
      for (const auto &member : entry.members)
        for (const auto &projection : member.projections)
          custom_encoder_matched |= projection.custom_encoder;
      for (const auto &projection : entry.dynamic_projections)
        custom_encoder_matched |= projection.custom_encoder;
    }
  }
  // Followed members form a tree: the members of a record, then the members
  // of each pointee layout they may capture, to a fixed depth.
  struct Node {
    int parent = -1;
    std::size_t via = 0; // The parent's projection this node continues from.
    unsigned depth = 1;
    std::size_t entry = 0;
    FollowedMember member;
    const clang::CXXRecordDecl *container = nullptr;
    std::size_t accessor_id = 0;
    std::size_t slot = 0;
    std::size_t children = 0;
    std::string cut_note; // Set when a limit left this node's own members out.
  };
  std::vector<Node> nodes;
  const auto add_node = [&](int parent, std::size_t via, unsigned depth, std::size_t entry,
                            FollowedMember member, const clang::CXXRecordDecl *container) {
    Node node;
    node.parent = parent;
    node.via = via;
    node.depth = depth;
    node.entry = entry;
    node.member = std::move(member);
    node.container = container;
    nodes.push_back(std::move(node));
  };
  auto limits = tracer::resolve_limits(
      spec.prepared().has_snapshot_limits() ? &spec.prepared().snapshot_limits() : nullptr,
      spec.has_snapshot_limits() ? &spec.snapshot_limits() : nullptr);
  if (report_unavailable) {
    const auto capture_bytes = spec.snapshot_max_bytes() ? spec.snapshot_max_bytes() : kDefaultSliceBytes;
    limits.slice_bytes = std::max(limits.slice_bytes, std::min<std::uint32_t>(capture_bytes, kMaxSliceBytes));
    limits.arena_bytes = std::max(limits.arena_bytes, 2 * limits.slice_bytes);
    if (spec.snapshot_max_items())
      limits.vector_elements = spec.snapshot_max_items();
    if (spec.snapshot_max_string_bytes())
      limits.string_bytes = spec.snapshot_max_string_bytes();
  }
  const unsigned follow_depth = limits.follow_depth;
  const std::size_t max_nodes = limits.follow_members;
  for (std::size_t e = 0; follow_members && max_nodes && follow_depth && e < entries.size(); ++e) {
    if (!entries[e].error.empty())
      continue;
    const auto *container = entries[e].type->getAsCXXRecordDecl();
    container = container ? container->getDefinition() : nullptr;
    for (const auto &member : entries[e].members)
      add_node(-1, 0, 1, e, member, container);
  }
  // Members the policy names come first, then the automatic ones; the total
  // for one probe is capped (about 160 bytes of wrapper stack each).
  std::stable_partition(nodes.begin(), nodes.end(),
                        [](const auto &node) { return !node.member.automatic; });
  // Members dropped here are counted per probe argument and reported on its root.
  std::map<std::size_t, std::size_t> dropped_at_entry;
  for (std::size_t n = max_nodes; n < nodes.size(); ++n)
    ++dropped_at_entry[nodes[n].entry];
  if (nodes.size() > max_nodes)
    nodes.resize(max_nodes);
  for (std::size_t n = 0; n < nodes.size(); ++n) {
    for (std::size_t j = 0; j < nodes[n].member.projections.size(); ++j) {
      const auto projection = nodes[n].member.projections[j];
      const auto *record = projection.type.isNull() ? nullptr : projection.type->getAsCXXRecordDecl();
      record = record ? record->getDefinition() : nullptr;
      if (!record || projection.custom_encoder || !projection.error.empty())
        continue;
      std::vector<FollowedMember> deeper;
      members_of(record, deeper);
      if (deeper.empty())
        continue;
      if (nodes[n].depth >= follow_depth) {
        nodes[n].cut_note = "its pointer members were not followed: raise --follow-depth";
        continue;
      }
      for (auto &member : deeper) {
        if (nodes.size() >= max_nodes) {
          nodes[n].cut_note = "some of its pointer members were not followed: raise --follow-members";
          break;
        }
        add_node(static_cast<int>(n), j, nodes[n].depth + 1, nodes[n].entry,
                 std::move(member), record);
      }
    }
  }
  {
    std::map<std::pair<int, std::size_t>, std::size_t> siblings;
    for (auto &node : nodes) {
      node.slot = siblings[{node.parent, node.parent < 0 ? node.entry : 0}]++;
      if (node.parent >= 0)
        ++nodes[static_cast<std::size_t>(node.parent)].children;
      for (const auto &projection : node.member.projections)
        custom_encoder_matched |= projection.custom_encoder;
    }
  }
  if (snapshot_encoders.requested && code.error.empty() &&
      !custom_encoder_matched)
    code.error = "tracer_snapshot::encode input does not match a selected snapshot type";
  if (entries.empty())
    return code;
  std::string scope = R"(
extern "C" void tracer_snapshot_configure(unsigned, unsigned, unsigned, unsigned) noexcept;
extern "C" std::size_t tracer_snapshot_mark() noexcept;
extern "C" void tracer_snapshot_reset(std::size_t) noexcept;
extern "C" std::byte* tracer_snapshot_storage(std::size_t*, std::size_t) noexcept;
extern "C" void tracer_snapshot_commit(std::size_t,std::size_t) noexcept;
extern "C" bool tracer_snapshot_readable(const void*, std::size_t, std::size_t) noexcept;
extern "C" const char* tracer_snapshot_read_cstring(const char*, std::size_t, std::size_t*) noexcept;
extern "C" const char* tracer_snapshot_copy_bytes(const void*, std::size_t) noexcept;
extern "C" bool tracer_snapshot_is_scratch(const void*, std::size_t) noexcept;
extern "C" std::byte* tracer_snapshot_storage_limited(std::size_t*, std::size_t) noexcept;
namespace tracer_snapshot_detail {
struct Scope { std::size_t mark = (tracer_snapshot_configure(@ARENA@u, @SLICE@u, @MEMBERS@u, @DEPTH@u), tracer_snapshot_mark()); bool active=true;
  void release() noexcept { if(active){tracer_snapshot_reset(mark); active=false;} }
  ~Scope(){release();} };
}
)";
  scope.replace(scope.find("@ARENA@"), 7, std::to_string(limits.arena_bytes));
  scope.replace(scope.find("@SLICE@"), 7, std::to_string(limits.slice_bytes));
  scope.replace(scope.find("@MEMBERS@"), 9, std::to_string(limits.follow_members));
  // The root counts as a level of the event's snapshot nesting.
  scope.replace(scope.find("@DEPTH@"), 7, std::to_string(limits.follow_depth + 1));
  code.scope = "tracer_snapshot_detail::Scope snapshot_scope;\n";
  code.storage = code.scope;
  std::vector<clang::QualType> types;
  std::vector<context_engine::SnapshotMemberAccessor> member_accessors;
  for (auto &entry : entries)
    if (entry.error.empty()) {
      types.push_back(entry.type);
      for (const auto &projection : entry.dynamic_projections)
        if (projection.error.empty())
          types.push_back(projection.payload_type);
    }
  for (auto &node : nodes) {
    node.accessor_id = member_accessors.size();
    member_accessors.push_back({node.container, node.member.name, node.member.erased_any});
    for (const auto &projection : node.member.projections)
      if (projection.error.empty())
        types.push_back(projection.payload_type);
  }
  if (!types.empty()) {
    const auto codecs = member_accessors.empty()
        ? context_engine::render_context_codec_sources(
              ast, {}, types, access, selection, context_engine::SchemaRecursion::allow)
        : context_engine::render_snapshot_member_accessors(
              ast, types, member_accessors, access, selection,
              context_engine::SchemaRecursion::allow);
    if (!codecs) {
      for (auto &entry : entries)
        if (entry.error.empty())
          entry.error = codecs.error;
      if (snapshot_encoders.requested && code.error.empty())
        code.error = "tracer_snapshot::encode codec generation failed: " +
                     codecs.error;
      types.clear();
      nodes.clear();
    } else {
      try {
        const auto root = context_header_directory();
        if (root.find_first_of("\"\\\r\n") != std::string::npos)
          throw std::runtime_error(
              "unsupported snapshot support header directory");
        code.declarations = "\n#include \"" + root +
                            "/context_codec.hpp\"\n#include \"" + root +
                            "/bounded_proto.cpp\"\n" + codecs.source;
      } catch (const std::exception &error) {
        for (auto &entry : entries)
          if (entry.error.empty())
            entry.error = error.what();
        if (snapshot_encoders.requested && code.error.empty())
          code.error = "tracer_snapshot::encode support generation failed: " +
                       std::string(error.what());
        types.clear();
        nodes.clear();
      }
    }
  }
  code.declarations = scope + code.declarations;
  code.has_automatic_capture =
      std::any_of(entries.begin(), entries.end(),
                  [](const auto &entry) { return entry.error.empty(); });
  const bool has_dynamic_capture =
      std::any_of(entries.begin(), entries.end(), [](const auto &entry) {
        return entry.error.empty() && !entry.dynamic_projections.empty();
      }) ||
      std::any_of(nodes.begin(), nodes.end(), [](const auto &node) {
        return node.member.polymorphic && !node.member.automatic &&
               !node.member.projections.empty();
      });
  code.has_followed_members = !nodes.empty();
  // Test-only switch: makes the code that follows members fail to compile so the
  // fallback that drops them can be exercised.
  if (code.has_followed_members && std::getenv("TRACER_TEST_BREAK_FOLLOWED_MEMBERS"))
    code.declarations += "\nstatic_assert(false, \"TRACER_TEST_BREAK_FOLLOWED_MEMBERS\");\n";
  {
    // The members the code leaves out, one line per member of each captured root.
    std::set<std::string> noted;
    const auto note = [&](const std::string &label, const context_engine::SchemaResult &schema) {
      if (!schema)
        return;
      std::vector<std::string> record_types;
      std::vector<UnavailableRow> rows;
      (void)schema_bytes(*schema.record, record_types, &rows);
      for (const auto &row : rows) {
        code.has_omitted_members = true;
        // The record that declares the member, which is not always the one captured.
        const auto &name = row.member.name;
        const auto at = name.rfind("::");
        const auto plain = at == std::string::npos ? name : name.substr(at + 2);
        const auto line = label + ": member " + row.member.owner + "::" + plain +
            " of type " + row.member.cpp_type + " is not captured: " + row.member.reason;
        if (noted.insert(line).second)
          code.notes.push_back(line);
      }
    };
    for (const auto &entry : entries) {
      if (!entry.error.empty())
        continue;
      const auto label = (entry.role == Role::receiver ? std::string("receiver")
                          : entry.role == Role::result ? std::string("result")
                                                       : "argument " + std::to_string(entry.index)) +
                         " (" + entry.cpp_type + ")";
      note(label, entry.schema);
      for (const auto &projection : entry.dynamic_projections)
        if (projection.error.empty())
          note(label + " as " + projection.cpp_type, projection.schema);
    }
    for (const auto &node : nodes) {
      const auto &entry = entries[node.entry];
      const auto label = (entry.role == Role::receiver ? std::string("receiver")
                          : entry.role == Role::result ? std::string("result")
                                                       : "argument " + std::to_string(entry.index)) +
                         " (" + entry.cpp_type + ") followed member " + node.member.name;
      for (const auto &projection : node.member.projections)
        if (projection.error.empty())
          note(label + " as " + projection.cpp_type, projection.schema);
    }
  }
  // Test-only switch: makes the code that captures partial records fail to compile
  // so the fallback to the whole-record capture can be exercised.
  if (code.has_omitted_members && std::getenv("TRACER_TEST_BREAK_PARTIAL_CAPTURE"))
    code.declarations += "\nstatic_assert(false, \"TRACER_TEST_BREAK_PARTIAL_CAPTURE\");\n";
  // Test-only switch: makes any capture code fail to compile so the fallback that reports the
  // captured values as unsupported can be exercised.
  if (code.has_automatic_capture && std::getenv("TRACER_TEST_BREAK_CAPTURE"))
    code.declarations += "\nstatic_assert(false, \"TRACER_TEST_BREAK_CAPTURE\");\n";
  const bool has_automatic_capture =
      std::any_of(nodes.begin(), nodes.end(), [](const auto &node) {
        return node.member.polymorphic && !node.member.projections.empty();
      });
  const bool has_custom_encoder =
      std::any_of(entries.begin(), entries.end(), [](const auto &entry) {
        return entry.error.empty() &&
               std::any_of(entry.dynamic_projections.begin(),
                           entry.dynamic_projections.end(), [](const auto &p) {
                             return p.error.empty() && p.custom_encoder;
                           });
      }) ||
      std::any_of(nodes.begin(), nodes.end(), [](const auto &node) {
        return std::any_of(node.member.projections.begin(),
                           node.member.projections.end(), [](const auto &p) {
                             return p.error.empty() && p.custom_encoder;
                           });
      });
  if (!types.empty()) {
    const auto bound = [](std::uint32_t value, std::size_t fallback, std::size_t limit) {
      return std::to_string(value ? std::min<std::size_t>(value, limit) : fallback);
    };
    // The limit on a string counts the bytes of its storage, whatever the character type.
    const auto strings = bound(spec.snapshot_max_string_bytes(), 4096, max_snapshot_bytes);
    code.declarations += "\nnamespace tracer_snapshot_detail {\n"
        "constexpr std::size_t snapshot_items=" + bound(spec.snapshot_max_items(), 4096, context_engine::max_capture_items) + ";\n"
        "constexpr std::size_t snapshot_strings=" + strings + ";\n"
        "constexpr const char* string_budget_detail=\"snapshot exceeds string budget: a string holds more than " + strings + " bytes" +
        (report_unavailable ? ": raise --max-string-bytes" : "") + "\";\n"
        "constexpr std::size_t snapshot_depth=" + bound(spec.snapshot_max_depth(), limits.snapshot_depth, context_engine::max_capture_depth) + ";\n"
        "constexpr const char* byte_budget_detail=\"snapshot exceeds byte budget: " +
        std::string(report_unavailable ? "raise --max-snapshot-bytes" : "raise --snapshot-slice (and --snapshot-arena)") + "\";\n"
        "constexpr const char* traversal_budget_detail=\"snapshot exceeds traversal budget: " +
        std::string(report_unavailable ? "raise --max-snapshot-bytes" : "raise --snapshot-slice (and --snapshot-arena)") + "\";\n"
        "constexpr const char* depth_budget_detail=\"snapshot exceeds depth budget: " +
        std::string(report_unavailable ? "raise --max-depth" : "raise --snapshot-depth") + "\";\n"
        "constexpr std::size_t snapshot_bytes=" + bound(spec.snapshot_max_bytes(), max_snapshot_bytes, max_snapshot_bytes) + ";\n"
        "}\n";
    // The note of a snapshot that left the pointee of a smart pointer out at a
    // limit. The pointer itself says which limit (its `omitted` field); the note
    // names the option that raises it where there is one.
    code.declarations += std::string("\nnamespace tracer_snapshot_detail {\n"
        "inline const char* pointee_cut_note(const char* reason) noexcept {\n"
        "  switch(reason[0]){\n") +
        (report_unavailable
             ? "  case 'd': return \"objects owned by smart pointers were left out at the depth limit (their pointers say omitted: depth): raise --max-depth\";\n"
               "  case 'b': return \"objects owned by smart pointers did not fit the snapshot and were left out (their pointers say omitted: bytes): raise --max-snapshot-bytes\";\n"
               "  case 'e': return \"objects owned by smart pointers were left out at the element limit (their pointers say omitted: elements): raise --max-elements\";\n"
               "  default: return \"objects owned by smart pointers hold a string above the limit and were left out (their pointers say omitted: string): raise --max-string-bytes\";\n"
             : "  case 'd': return \"objects owned by smart pointers were left out at the snapshot depth limit (their pointers say omitted: depth): raise --snapshot-depth\";\n"
               "  case 'b': return \"objects owned by smart pointers did not fit the snapshot payload and were left out (their pointers say omitted: bytes): raise --snapshot-slice or --snapshot-arena\";\n"
               "  case 'e': return \"objects owned by smart pointers were left out at the snapshot element limit (their pointers say omitted: elements)\";\n"
               "  default: return \"objects owned by smart pointers hold a string above the snapshot string limit and were left out (their pointers say omitted: string)\";\n") +
        "  }\n}\n"
        "inline const char* member_pointee_cut_note(const char* reason) noexcept {\n"
        "  switch(reason[0]){\n"
        "  case 'd': return \"objects owned by smart pointers were left out at the snapshot depth limit (their pointers say omitted: depth): raise --snapshot-depth\";\n"
        "  case 'b': return \"objects owned by smart pointers did not fit the snapshot payload and were left out (their pointers say omitted: bytes): raise --snapshot-slice or --snapshot-arena\";\n"
        "  case 'e': return \"objects owned by smart pointers were left out at the element limit (their pointers say omitted: elements): raise --vector-elements\";\n"
        "  default: return \"objects owned by smart pointers hold a string above the limit and were left out (their pointers say omitted: string): raise --string-bytes\";\n"
        "  }\n}\n}\n";
    code.declarations += R"(
namespace tracer_snapshot_detail {
template<class T> void encode(tracer::ValueSnapshot& snapshot, const T& value) noexcept {
  const auto mark=tracer_snapshot_mark();
  std::size_t capacity = 0;
  std::byte* storage = tracer_snapshot_storage(&capacity,snapshot_bytes);
  tracer::context_engine::CaptureLimits limits;
  limits.bytes=capacity; limits.string_bytes=snapshot_strings;
  limits.depth=snapshot_depth; limits.items=snapshot_items; limits.item_cap=snapshot_items;
)";
    // The traversal budget follows the bytes, which are an option, so a wide value runs out
    // of bytes before it runs out of visits.
    code.declarations += "  limits.visits=std::max(limits.visits,capacity);\n";
    code.declarations += R"(
  tracer::context_engine::BoundedProtoWriter writer({storage,capacity},limits);
  tracer::context_engine::EncodeBudget budget;
  budget.max_items=snapshot_items;
  // The objects that smart pointers own are captured once per snapshot.
  tracer::context_engine::EncodeBudget::PointerGraph pointer_graph(snapshot_items);
  budget.pointer_graph=&pointer_graph;
)";
    if (report_unavailable)
      code.declarations += "  budget.item_cap=snapshot_items;\n";
    // The depth and traversal budgets of the codec are the writer's.
    code.declarations += "  budget.limits=limits;\n";
    code.declarations += R"(
  const bool ok=tracer::context_engine::encode_root(writer,value,budget);
  auto bytes=writer.finish();
  if(ok && writer.status()==tracer::context_engine::CaptureStatus::ok){
    snapshot.status=tracer::ValueSnapshot::Complete; snapshot.payload=bytes.data();
    snapshot.payload_size=bytes.size(); tracer_snapshot_commit(mark,bytes.size());
    if(budget.pointee_cut) snapshot.detail=pointee_cut_note(budget.pointee_cut);
  }else{
    tracer_snapshot_reset(mark);
    snapshot.status=tracer::ValueSnapshot::LimitExceeded;
    using Status=tracer::context_engine::CaptureStatus;
    switch(writer.status()){
    case Status::bytes_exceeded: snapshot.detail=byte_budget_detail; break;
    case Status::items_exceeded: snapshot.detail="snapshot exceeds element budget"; break;
    case Status::string_exceeded: snapshot.detail=string_budget_detail; break;
    case Status::depth_exceeded: snapshot.detail=depth_budget_detail; break;
    case Status::visits_exceeded: snapshot.detail=traversal_budget_detail; break;
    case Status::work_exceeded: snapshot.detail="snapshot exceeds encoding work budget"; break;
    default:
      snapshot.detail=budget.limit_hit==tracer::context_engine::EncodeBudget::Limit::depth ? depth_budget_detail
          : budget.limit_hit==tracer::context_engine::EncodeBudget::Limit::traversal ? traversal_budget_detail
          : budget.failure ? budget.failure : "snapshot exceeds capture budget";
      break;
    }
  }
}
// A followed member comes from a pointer the target may have left stale: its
// out-of-line storage is read through checked primitives, and it may only use
// the thread's storage down to `reserve`, which stays for the roots still to come.
template<class T> void encode_member(tracer::ValueSnapshot& snapshot, const T& value, std::size_t reserve,
                                      std::size_t string_bytes, std::size_t max_items, std::size_t max_checks) noexcept {
  const auto mark=tracer_snapshot_mark();
  std::size_t capacity = 0;
  std::byte* storage = tracer_snapshot_storage_limited(&capacity, reserve);
  if(capacity == 0){ tracer_snapshot_reset(mark); snapshot.status=tracer::ValueSnapshot::LimitExceeded; snapshot.detail="no snapshot storage was left for a followed member: raise --snapshot-arena or lower --snapshot-reserve"; return; }
  tracer::context_engine::CaptureLimits limits;
  limits.bytes=capacity; limits.string_bytes=string_bytes;
  limits.items=4*max_items+1024; limits.visits=4*max_items+1024; limits.depth=snapshot_depth;
  tracer::context_engine::BoundedProtoWriter writer({storage,capacity},limits);
  tracer::context_engine::EncodeBudget budget; budget.max_items=max_items; budget.item_cap=max_items;
  budget.string_cap=string_bytes;
  budget.limits.items=limits.items; budget.limits.visits=limits.visits; budget.limits.depth=limits.depth;
  budget.copy=&tracer_snapshot_copy_bytes; budget.readable=&tracer_snapshot_readable; budget.in_scratch=&tracer_snapshot_is_scratch; budget.max_checks=max_checks;
  tracer::context_engine::EncodeBudget::PointerGraph pointer_graph(limits.items);
  budget.pointer_graph=&pointer_graph;
  const bool ok=tracer::context_engine::encode_root(writer,value,budget);
  auto bytes=writer.finish();
  if(ok && writer.status()==tracer::context_engine::CaptureStatus::ok){
    snapshot.status=tracer::ValueSnapshot::Complete; snapshot.payload=bytes.data();
    snapshot.payload_size=bytes.size(); tracer_snapshot_commit(mark,bytes.size());
    if(budget.truncated) snapshot.detail=budget.cut;
    else if(budget.pointee_cut) snapshot.detail=member_pointee_cut_note(budget.pointee_cut);
  }else{
    tracer_snapshot_reset(mark); snapshot.status=tracer::ValueSnapshot::LimitExceeded;
    snapshot.detail = budget.cut ? budget.cut
        : writer.status()==tracer::context_engine::CaptureStatus::bytes_exceeded ? "a followed member does not fit the snapshot payload: raise --snapshot-slice or --snapshot-arena"
        : writer.status()==tracer::context_engine::CaptureStatus::string_exceeded ? "a string in a followed member is longer than the limit: raise --string-bytes"
        : (writer.status()==tracer::context_engine::CaptureStatus::items_exceeded || writer.status()==tracer::context_engine::CaptureStatus::visits_exceeded || writer.status()==tracer::context_engine::CaptureStatus::invalid_cap) ? "a followed member holds more elements than the limits allow: raise --vector-elements"
        : "a followed member could not be captured within the limits";
  }
}

}
)";
  }
  if (has_custom_encoder)
    code.declarations += R"(
#include <cerrno>
#include <type_traits>
extern "C" bool tracer_callback_lifecycle_enter(unsigned long long) noexcept;
extern "C" void tracer_callback_lifecycle_leave() noexcept;
namespace tracer_snapshot_detail {
struct SnapshotEncoderScope {
  int saved_errno=errno;
  bool active=false;
  explicit SnapshotEncoderScope(unsigned long long probe) noexcept
      : active(tracer_callback_lifecycle_enter(probe)) {}
  SnapshotEncoderScope(const SnapshotEncoderScope&)=delete;
  ~SnapshotEncoderScope() noexcept {
    if(active) tracer_callback_lifecycle_leave();
    errno=saved_errno;
  }
  explicit operator bool() const noexcept { return active; }
};
}
)";
  if (has_dynamic_capture)
    code.declarations += R"(
#include <cstring>
#include <cstdint>
#include <typeinfo>
namespace tracer_snapshot_detail {
template<class T> bool has_itanium_rtti(const T* object) noexcept {
  const void* vtable=nullptr;
  std::memcpy(&vtable, static_cast<const void*>(object), sizeof(vtable));
  if(!vtable) return false;
  const auto address=reinterpret_cast<std::uintptr_t>(vtable);
  if(address < sizeof(void*)) return false;
  const std::type_info* rtti=nullptr;
  std::memcpy(&rtti, reinterpret_cast<const void*>(address-sizeof(void*)), sizeof(rtti));
  return rtti != nullptr;
}
}
)";
  if (std::any_of(nodes.begin(), nodes.end(), [](const auto &node) { return node.member.erased_any; }))
    code.declarations += "#include <any>\n";
  if (has_automatic_capture || report_unavailable)
    code.declarations += R"(
#include <cstddef>
extern "C" bool tracer_snapshot_read_rtti(const void*, const void**, const char**) noexcept;
extern "C" bool tracer_snapshot_rtti_matches(const char*, const char*, std::size_t, const void*, const void*, std::size_t, std::size_t) noexcept;
)";
  if (report_unavailable) {
    code.declarations += R"(
#include <cstddef>
#include <cstdint>
extern "C" bool tracer_snapshot_read_rtti_provider(const void*, const void**, const char**, const void**, const void**) noexcept;
extern "C" bool tracer_snapshot_readable(const void*, std::size_t, std::size_t) noexcept;
namespace tracer_snapshot_detail {
inline bool verified_rtti_storage(const void* address, std::size_t size) noexcept {
  const auto value=reinterpret_cast<std::uintptr_t>(address);
)";
    for (const auto &range : spec.snapshot_rtti_ranges())
      if (range.begin() && range.end() > range.begin())
        code.declarations += "  if(value>=" + std::to_string(range.begin()) +
            "ULL && value<" + std::to_string(range.end()) + "ULL && size<=" +
            std::to_string(range.end()) + "ULL-value) return true;\n";
    code.declarations += R"(  return false;
}
inline bool verified_vtable(const void* address) noexcept {
  const auto value=reinterpret_cast<std::uintptr_t>(address);
  return value>=2*sizeof(void*) && verified_rtti_storage(
      reinterpret_cast<const void*>(value-2*sizeof(void*)),3*sizeof(void*));
}
}
)";
  }
  const auto entry_id = [](const Entry &entry) {
    return entry.role == Role::receiver ? std::string("receiver")
           : entry.role == Role::result ? std::string("result")
                                        : "arg" + std::to_string(entry.index);
  };
  const auto entry_root = [](const Entry &entry) {
    return entry.result_pointee
        ? std::string("*result_pointee")
        : entry.role == Role::receiver
              ? std::string("*reinterpret_cast<const tracer::ResolvedTarget*>(ctx.object_address)")
              : entry.role == Role::result
                    ? std::string("tracer::Call(ctx).result()")
                    : "tracer::Call(ctx).argument<" + std::to_string(entry.index) + ">()";
  };
  // Set while a followed member is emitted: its payload is then encoded with
  // the checked primitives and leaves this much storage for the roots.
  long member_reserve = -1;
  const auto emit_payload = [&](std::string &body, const std::string &id,
                                const context_engine::SchemaResult &schema,
                                const std::string &snapshot,
                                const std::string &value_expr,
                                const std::string &suffix,
                                const std::string &cpp_type) {
    std::vector<std::string> record_types;
    std::vector<UnavailableRow> unavailable;
    const auto bytes = schema_bytes(*schema.record, record_types, &unavailable);
    body += snapshot + ".cpp_type=" + literal(cpp_type) + ";\n";
    body += snapshot + ".root_type=" + literal(schema.record->root_type) +
            "; " + snapshot + ".descriptor=" + literal(bytes) +
            "; " + snapshot + ".descriptor_size=" +
            std::to_string(bytes.size()) + ";\n";
    if (!schema.record->container_roles.empty()) {
      body += "static const char* const roles_" + id + suffix + "[]={";
      for (const auto &role : schema.record->container_roles)
        body += literal(role) + ",";
      body += "}; " + snapshot + ".container_roles=roles_" + id + suffix +
              "; " + snapshot + ".container_role_count=" +
              std::to_string(schema.record->container_roles.size()) + ";\n";
    }
    if (!record_types.empty()) {
      body += "static const char* const types_" + id + suffix + "[]={";
      for (const auto &type : record_types)
        body += literal(type) + ",";
      body += "}; " + snapshot + ".record_types=types_" + id + suffix +
              "; " + snapshot + ".record_type_count=" +
              std::to_string(record_types.size()) + ";\n";
    }
    if (!unavailable.empty()) {
      // Members the capture code leaves out: static, unlike a limit's note in `detail`.
      const auto table = "unavailable_" + id + suffix;
      body += "static const tracer::ValueSnapshotUnavailable " + table + "[]={";
      for (const auto &row : unavailable)
        body += "{" + literal(row.record_type) + "," + literal(row.member.name) + "," +
                literal(row.member.cpp_type) + "," + literal(row.member.reason) + "," +
                std::to_string(row.member.number) + "u},";
      body += "}; " + snapshot + ".unavailable=" + table + "; " + snapshot +
              ".unavailable_count=" + std::to_string(unavailable.size()) + ";\n";
    }
    if (member_reserve >= 0)
      body += "tracer_snapshot_detail::encode_member(" + snapshot + "," + value_expr + "," +
              std::to_string(member_reserve) + "," + std::to_string(limits.string_bytes) + "," +
              std::to_string(limits.vector_elements) + "," + std::to_string(limits.checked_reads) +
              ");\n";
    else
      body += "tracer_snapshot_detail::encode(" + snapshot + "," + value_expr + ");\n";
    if (!unavailable.empty())
      body += "if(" + snapshot + ".status==tracer::ValueSnapshot::Complete) " + snapshot +
              ".status=tracer::ValueSnapshot::Partial;\n";
  };
  const auto emit_projection = [&](std::string &body, const std::string &id,
                                   const Entry &entry,
                                   const SnapshotProjection &projection,
                                   const std::string &snapshot,
                                   const std::string &value_expr,
                                   const std::string &suffix,
                                   bool fallback_root) {
    if (!projection.error.empty()) {
      body += snapshot + ".status=tracer::ValueSnapshot::Unsupported; " +
              snapshot + ".detail=" + literal(projection.error) + ";\n";
      return;
    }
    if (projection.custom_encoder) {
      const auto output = "snapshot_projection_" + id + suffix;
      body += "if(tracer_snapshot_detail::SnapshotEncoderScope encoder_scope{tracer::Call(ctx).probe_id()}){\n"
              "static_assert(std::is_nothrow_destructible_v<" +
              projection.payload_cpp_type +
              ">, \"Snapshot encoder output must be noexcept destructible\");\n"
              "auto " + output + "=::tracer_snapshot::encode(" +
              value_expr + ");\n";
      emit_payload(body, id, projection.schema, snapshot, output, suffix,
                   projection.cpp_type);
      if (fallback_root) {
        body += "}else{\n";
        emit_payload(body, id, entry.schema, snapshot, entry_root(entry),
                     suffix + "_fallback", entry.cpp_type);
        body += "}\n";
      } else {
        body += "}\n";
      }
    } else {
      emit_payload(body, id, projection.schema, snapshot, value_expr, suffix,
                   projection.cpp_type);
    }
  };

  // Level-one members of each entry; deeper members hang off captured ones.
  std::map<std::size_t, std::size_t> top_members;
  for (const auto &node : nodes)
    if (node.parent < 0)
      ++top_members[node.entry];

  // The variables later phases and the dispatch after the call still read.
  const auto declare_node = [&](std::string &body, std::size_t index) {
    const auto &node = nodes[index];
    const auto nid = entry_id(entries[node.entry]) + "_n" + std::to_string(index);
    body += "const void* nptr_" + nid + "=nullptr; int nsel_" + nid + "=-1;\n";
    if (node.children)
      body += "tracer::ValueSnapshot nsnaps_" + nid + "[" + std::to_string(node.children) + "]{};\n"
              "tracer::ValueSnapshotMember nmembers_" + nid + "[" + std::to_string(node.children) + "]{};\n"
              "std::size_t ncount_" + nid + "=0;\n";
  };
  // One followed member: read the pointer or reference, skip links that lead
  // back to an object already captured above it, then capture the layout the
  // pointee turns out to have. Nothing is dereferenced before it is checked.
  const auto emit_node = [&](std::string &body, std::size_t index, bool declare = true) {
    const auto &node = nodes[index];
    // Members captured at entry leave half of the thread's storage for the
    // results and nested calls that are encoded later.
    member_reserve = entries[node.entry].role == Role::result ? 0 : limits.member_reserve;
    const auto &entry = entries[node.entry];
    const auto &member = node.member;
    const auto id = entry_id(entry);
    const auto nid = id + "_n" + std::to_string(index);
    std::string snapshots, members_array, count, parent_value, condition = "true";
    std::vector<std::string> avoided;
    const auto root = entry_root(entry);
    const auto graph = "child_graph_" + id;
    if (node.parent < 0) {
      snapshots = "child_snapshots_" + id;
      members_array = "child_members_" + id;
      count = "child_member_count_" + id;
      parent_value = root;
    } else {
      const auto parent = static_cast<std::size_t>(node.parent);
      const auto pid = id + "_n" + std::to_string(parent);
      snapshots = "nsnaps_" + pid;
      members_array = "nmembers_" + pid;
      count = "ncount_" + pid;
      const auto &chosen = nodes[parent].member.projections[node.via];
      parent_value = "(*static_cast<const " + chosen.cpp_type + "*>(nptr_" + pid + "))";
      condition = "nsel_" + pid + "==" + std::to_string(node.via) + " && nptr_" + pid;
    }
    for (auto ancestor = node.parent; ancestor >= 0;
         ancestor = nodes[static_cast<std::size_t>(ancestor)].parent)
      avoided.push_back("nptr_" + id + "_n" + std::to_string(ancestor));
    avoided.push_back("static_cast<const void*>(__builtin_addressof(" + root + "))");
    const auto child = snapshots + "[" + std::to_string(node.slot) + "]";
    const auto pointer = "pointer_" + nid;
    const auto helper = "tracer::context_engine::snapshot_access::snapshot_member_" +
                        std::to_string(node.accessor_id);
    if (declare)
      declare_node(body, index);
    std::string distinct;
    for (const auto &address : avoided)
      distinct += " && static_cast<const void*>(" + pointer + ")!=" + address;
    const auto suffix_of = [&](std::size_t i) {
      return "_member_" + std::to_string(node.accessor_id) + "_" + std::to_string(index) +
             "_" + std::to_string(i);
    };
    const auto deduplicate = [&](const std::string &selected) {
      if (report_unavailable)
        body += "if(" + graph + ".admit(reinterpret_cast<std::uintptr_t>(" + selected + "))){\n";
    };
    const auto end_deduplication = [&] {
      if (report_unavailable)
        body += "}\n";
    };
    const auto attach = [&](const std::string &selected, std::size_t i) {
      const auto name = literal(snapshot_members::wire_path(member.name));
      const auto note = node.cut_note.empty()
          ? std::string() : child + ".detail=" + literal(node.cut_note) + ";\n";
      body += "if(" + child + ".status==tracer::ValueSnapshot::Complete||" + child +
              ".status==tracer::ValueSnapshot::Partial){\n" + note +
              members_array + "[" + count + "]={" + name + ",&" + child +
              "}; ++" + count + "; nptr_" + nid + "=" + selected + "; nsel_" + nid +
              "=" + std::to_string(i) + ";\n}else if(" + child + ".detail){\n" +
              members_array + "[" + count + "]={" + name + ",&" + child + "}; ++" + count +
              ";\n}\n";
    };
    if (member.erased_any) {
      const auto erased = "erased_" + nid;
      body += "if(" + condition + "){\nconst auto& " + erased + "=" + helper + "(" + parent_value + ");\n";
      for (std::size_t i = 0; i < member.projections.size(); ++i) {
        const auto &projection = member.projections[i];
        body += "if(const auto* " + pointer + "=std::any_cast<" + projection.cpp_type + ">(&" + erased +
                "); " + pointer + " && tracer_snapshot_readable(" + pointer + ",sizeof(*" + pointer +
                "),alignof(" + projection.cpp_type + "))){\n";
        deduplicate(pointer);
        emit_projection(body, id, entry, projection, child, "*" + pointer, suffix_of(i), false);
        body += "nptr_" + nid + "=" + pointer + "; nsel_" + nid + "=" + std::to_string(i) + ";\n";
        end_deduplication();
        body += "}\n";
      }
      if (report_unavailable)
        body += "if(" + child + ".status!=tracer::ValueSnapshot::Complete && " + child +
                ".status!=tracer::ValueSnapshot::Partial && !" + child +
                ".detail) " + child + ".detail=\"unregistered std::any payload\";\n";
      const auto name = literal(snapshot_members::wire_path(member.name));
      body += "if(" + child + ".status==tracer::ValueSnapshot::Complete || " + child +
              ".status==tracer::ValueSnapshot::Partial || " + child + ".detail){\n" +
              members_array + "[" + count + "]={" + name + ",&" + child + "}; ++" + count + ";\n}\n}\n";
      member_reserve = -1;
      return;
    }
    body += "if(" + condition + "){\nauto " + pointer + "=" + helper + "(" +
            parent_value + ");\nif(" + pointer + distinct + "){\n";
    if (member.kind == snapshot_members::Referent::text) {
      // The text is staged in thread-local scratch, not on the wrapper's stack.
      // 4000 bytes keep the tag and length within the writer's 4096-byte slice.
      const auto &projection = member.projections.front();
      const auto cap = std::to_string(limits.string_bytes);
      body += "std::size_t text_size_" + nid + "=0;\n"
              "if(const char* text_" + nid + "=tracer_snapshot_read_cstring(reinterpret_cast<const char*>(" +
              pointer + ")," + cap + "u+1,&text_size_" + nid + ")){\n"
              "const bool cut_" + nid + "=text_size_" + nid + ">" + cap + "u; if(cut_" + nid + ") text_size_" +
              nid + "=" + cap + "u;\n" + projection.cpp_type + " view_" + nid +
              "(text_" + nid + ",text_size_" + nid + ");\n";
      emit_projection(body, id, entry, projection, child, "view_" + nid, suffix_of(0), false);
      body += "if(cut_" + nid + ") " + child + ".detail=" +
                          literal("a C string was shortened: raise --string-bytes (and --snapshot-slice, which also bounds it)") + ";\n";
      attach("nullptr", 0);
      body += "}\n";
    } else if (member.kind == snapshot_members::Referent::scalar) {
      const auto &projection = member.projections.front();
      body += "if(tracer_snapshot_readable(static_cast<const void*>(" + pointer +
              "),sizeof(*" + pointer + "),alignof(decltype(*" + pointer + ")))){\n";
      deduplicate(pointer);
      emit_projection(body, id, entry, projection, child, "*" + pointer, suffix_of(0), false);
      attach("nullptr", 0);
      end_deduplication();
      body += "}\n";
    } else if (!member.polymorphic) {
      // Without RTTI the static layout cannot be confirmed, so only the
      // readability of the whole object is checked.
      const auto &projection = member.projections.front();
      body += "if(tracer_snapshot_readable(static_cast<const void*>(" + pointer +
              "),sizeof(" + projection.cpp_type + "),alignof(" + projection.cpp_type + "))){\n";
      deduplicate(pointer);
      emit_projection(body, id, entry, projection, child, "*" + pointer, suffix_of(0), false);
      attach("static_cast<const void*>(" + pointer + ")", 0);
      end_deduplication();
      body += "}\n";
    } else {
      // A polymorphic pointee is captured only when its RTTI matches.
      const auto complete = "automatic_complete_" + nid;
      const auto type_name = "automatic_type_name_" + nid;
      body += "const void* " + complete + "=nullptr; const char* " + type_name + "=nullptr;\n";
      if (report_unavailable) {
        const auto provider = "rtti_provider_" + nid;
        const auto table = "rtti_table_" + nid;
        body += "const void* " + provider + "=nullptr; const void* " + table + "=nullptr;\n"
                "if(tracer_snapshot_read_rtti_provider(" + pointer + ",&" + complete + ",&" +
                type_name + ",&" + provider + ",&" + table +
                ") && tracer_snapshot_detail::verified_rtti_storage(" + provider +
                ",2*sizeof(void*)) && tracer_snapshot_detail::verified_vtable(" + table + ")){\n";
      } else {
        body += "if(tracer_snapshot_read_rtti(" + pointer + ",&" + complete + ",&" + type_name + ")){\n";
      }
      bool first = true;
      for (std::size_t i = 0; i < member.projections.size(); ++i) {
        const auto &projection = member.projections[i];
        if (projection.rtti_name.empty())
          continue;
        body += first ? "if(" : "else if(";
        if (report_unavailable)
          body += "tracer_snapshot_detail::verified_rtti_storage(" + type_name + "," +
                  std::to_string(projection.rtti_name.size() + 2) + ") && ";
        body += "tracer_snapshot_rtti_matches(" + type_name + "," +
                literal(projection.rtti_name) + "," +
                std::to_string(projection.rtti_name.size()) + "," + complete +
                ",static_cast<const void*>(" + pointer + "),sizeof(" +
                projection.cpp_type + "),alignof(" + projection.cpp_type + "))){\n";
        deduplicate(complete);
        emit_projection(body, id, entry, projection, child,
                        "*static_cast<const " + projection.cpp_type + "*>(" + complete + ")",
                        suffix_of(i), false);
        attach(complete, i);
        end_deduplication();
        body += "}\n";
        first = false;
      }
      body += "}\n";
    }
    body += "}\n";
    if (report_unavailable) {
      const auto name = literal(snapshot_members::wire_path(member.name));
      body += "if(nsel_" + nid + "<0 && !" + child + ".detail){\n" + child +
              ".detail=\"pointee type, provider, alias or readable storage unavailable\";\n" +
              members_array + "[" + count + "]={" + name + ",&" + child + "}; ++" + count + ";\n}\n";
    }
    body += "}\n";
    member_reserve = -1;
  };
  // Point each parent snapshot at the children that were attached to it.
  const auto link_members = [&](std::string &body, const std::vector<std::size_t> &selected_nodes,
                                const Entry *entry_only) {
    for (const auto n : selected_nodes) {
      const auto &node = nodes[n];
      if (!node.children)
        continue;
      const auto id = entry_id(entries[node.entry]);
      const auto nid = id + "_n" + std::to_string(n);
      const auto slot = (node.parent < 0 ? "child_snapshots_" + id
                                          : "nsnaps_" + id + "_n" + std::to_string(node.parent)) +
                        "[" + std::to_string(node.slot) + "]";
      body += slot + ".members=nmembers_" + nid + "; " + slot + ".member_count=ncount_" + nid + ";\n";
    }
    (void)entry_only;
  };
  const auto link_roots = [&](std::string &body, std::size_t entry_index) {
    if (!top_members.count(entry_index))
      return;
    const auto id = entry_id(entries[entry_index]);
    body += "snapshot_" + id + ".members=child_members_" + id + "; snapshot_" + id +
            ".member_count=child_member_count_" + id + ";\n";
  };

  for (std::size_t entry_index = 0; entry_index < entries.size(); ++entry_index) {
    const auto &entry = entries[entry_index];
    const bool receiver = entry.role == Role::receiver;
    const bool result = entry.role == Role::result;
    const auto id = entry_id(entry);
    const auto slot = receiver ? "ctx.receiver_snapshot"
                               : result ? "ctx.result.snapshot"
                                        : "ctx.arguments[" + std::to_string(entry.index) + "].snapshot";
    auto &body = receiver ? code.receiver : result ? code.result : code.arguments;
    auto &storage = receiver ? code.receiver_storage
                             : result ? code.result_storage : code.argument_storage;
    const std::string snapshot_storage = "tracer::ValueSnapshot snapshot_" + id + ";\n";
    storage += snapshot_storage;
    code.storage += snapshot_storage;
    if (top_members.count(entry_index))
      storage += "tracer::ValueSnapshot child_snapshots_" + id + "[" +
              std::to_string(top_members[entry_index]) + "]{};\n"
              "tracer::ValueSnapshotMember child_members_" + id + "[" +
              std::to_string(top_members[entry_index]) + "]{};\n"
              "std::size_t child_member_count_" + id + "=0;\n";
    if (top_members.count(entry_index))
      code.storage += "tracer::ValueSnapshot child_snapshots_" + id + "[" +
              std::to_string(top_members[entry_index]) + "]{};\n"
              "tracer::ValueSnapshotMember child_members_" + id + "[" +
              std::to_string(top_members[entry_index]) + "]{};\n"
              "std::size_t child_member_count_" + id + "=0;\n";
    if (report_unavailable && top_members.count(entry_index))
      body += "tracer::context_engine::EncodeBudget::PointerGraph child_graph_" + id +
              "(tracer_snapshot_detail::snapshot_items);\n";
    if (entry.result_pointee) {
      // These are read again after the block closes, when the call returns.
      for (std::size_t n = 0; n < nodes.size(); ++n)
        if (nodes[n].entry == entry_index)
          declare_node(body, n);
      body += "if (auto *result_pointee=tracer::Call(ctx).result()) {\n";
    }
    body += slot + "=&snapshot_" + id + ";\n";
    if (!entry.error.empty()) {
      body += "snapshot_" + id +
              ".cpp_type=" + literal(entry.cpp_type) +
              "; snapshot_" + id +
              ".status=tracer::ValueSnapshot::Unsupported; snapshot_" + id +
              ".detail=" + literal(entry.error) + ";\n";
      if (entry.result_pointee)
        body += "}\n";
      continue;
    }
    const auto expr = entry_root(entry);
    const auto payload = [&](const context_engine::SchemaResult &schema,
                             const std::string &snapshot, const std::string &value_expr,
                             const std::string &suffix, const std::string &cpp_type) {
      emit_payload(body, id, schema, snapshot, value_expr, suffix, cpp_type);
    };
    const auto projection_of = [&](const SnapshotProjection &projection,
                                   const std::string &snapshot, const std::string &value_expr,
                                   const std::string &suffix, bool fallback_root) {
      emit_projection(body, id, entry, projection, snapshot, value_expr, suffix, fallback_root);
    };

    // Keep null pointer results address-only. Non-null unknown dynamic types
    // retain the prior static-pointee snapshot behavior.
    if (entry.result_pointee) {
      if (entry.dynamic_projections.empty()) {
        payload(entry.schema, "snapshot_" + id, expr, "", entry.cpp_type);
      } else {
        const bool runtime_dispatch = std::any_of(
            entry.dynamic_projections.begin(), entry.dynamic_projections.end(),
            [](const auto &p) { return !p.rtti_name.empty(); });
        if (!runtime_dispatch) {
          const auto &projection = entry.dynamic_projections.front();
          projection_of(projection, "snapshot_" + id, expr, "_root_static", false);
        } else {
        bool first = true;
        for (std::size_t i = 0; i < entry.dynamic_projections.size(); ++i) {
          const auto &projection = entry.dynamic_projections[i];
          if (projection.rtti_name.empty())
            continue;
          body += first ? "if(" : "else if(";
          body += "tracer_snapshot_detail::has_itanium_rtti(result_pointee) && std::strcmp(typeid(*result_pointee).name()," +
                  literal(projection.rtti_name) + ")==0){\n";
          const auto actual = "*static_cast<const " + projection.cpp_type +
                              "*>(dynamic_cast<const void*>(result_pointee))";
          projection_of(projection, "snapshot_" + id, actual,
                        "_root_" + std::to_string(i), true);
          body += "}\n";
          first = false;
        }
        if (first) {
          payload(entry.schema, "snapshot_" + id, expr, "", entry.cpp_type);
        } else {
          body += "else{\n";
          payload(entry.schema, "snapshot_" + id, expr, "_root_fallback", entry.cpp_type);
          body += "}\n";
        }
        }
      }
    } else {
      payload(entry.schema, "snapshot_" + id, expr, "", entry.cpp_type);
    }

    if (const auto dropped = dropped_at_entry.find(entry_index); dropped != dropped_at_entry.end())
      body += "if(snapshot_" + id + ".status==tracer::ValueSnapshot::Complete||snapshot_" + id +
              ".status==tracer::ValueSnapshot::Partial) snapshot_" + id +
              ".detail=" +
              literal(std::to_string(dropped->second) +
                      " pointer members were not followed: raise --follow-members") + ";\n";
    if (entry.result_pointee) {
      // The pointee only exists inside this block, so its members are captured here.
      std::vector<std::size_t> own;
      for (std::size_t n = 0; n < nodes.size(); ++n)
        if (nodes[n].entry == entry_index)
          own.push_back(n);
      for (const auto n : own)
        emit_node(body, n, false);
      link_members(body, own, &entry);
      link_roots(body, entry_index);
      body += "}\n";
    }
  }
  // Every root has its share of the thread's snapshot storage before any
  // followed member is encoded, shallowest members first. A member that no
  // longer fits stays address-only; a root is never given up for one.
  for (const auto role : {Role::argument, Role::receiver, Role::result}) {
    std::vector<std::size_t> selected_nodes;
    for (std::size_t n = 0; n < nodes.size(); ++n) {
      const auto &entry = entries[nodes[n].entry];
      if (!entry.result_pointee && entry.role == role)
        selected_nodes.push_back(n);
    }
    auto &deferred = role == Role::receiver ? code.receiver
                   : role == Role::result ? code.result : code.arguments;
    for (const auto n : selected_nodes)
      emit_node(deferred, n);
    link_members(deferred, selected_nodes, nullptr);
    for (std::size_t e = 0; e < entries.size(); ++e)
      if (!entries[e].result_pointee && entries[e].role == role)
        link_roots(deferred, e);
  }
  return code;
}
} // namespace

ValueSnapshotCode
make_value_snapshot_code(clang::ASTContext &ast,
                         const clangtracer::v1::ProbeSpec &spec, bool extended,
                         const std::string &capture_unavailable) {
  if (!extended || !capture_unavailable.empty())
    return make_code(ast, spec, false, nullptr, capture_unavailable);
  // One plan covers every schema and codec of the probe. A member left out
  // after an earlier schema kept it makes the run start over; the omitted
  // set only grows, so this ends.
  context_engine::CapturePlan plan;
  for (;;) {
    plan.conflict = false;
    plan.described.clear();
    auto code = make_code(ast, spec, true, &plan, {});
    if (!plan.conflict)
      return code;
  }
}
} // namespace tracer
