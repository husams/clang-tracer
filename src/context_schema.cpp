#include "context_schema.hpp"
#include "snapshot_members.hpp"
#include "bounded_proto.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <limits>
#include <map>
#include <numeric>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include <clang/AST/ASTContext.h>
#include <clang/AST/CXXInheritance.h>
#include <clang/AST/DeclCXX.h>
#include <clang/AST/DeclTemplate.h>
#include <clang/AST/RecordLayout.h>
#include <clang/AST/Type.h>
#include <clang/Basic/SourceManager.h>
#include <clang/Basic/TargetInfo.h>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>
#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>

#include "tracer/compat.hpp"

namespace tracer::context_engine {
namespace {
using FD = google::protobuf::FieldDescriptorProto;
using MP = google::protobuf::DescriptorProto;
using FP = google::protobuf::FileDescriptorProto;
using FDS = google::protobuf::FileDescriptorSet;

std::string record_spelling(const clang::CXXRecordDecl *record) {
  clang::PrintingPolicy policy(record->getASTContext().getLangOpts());
  policy.SuppressTagKeyword = true;
#if LLVM_VERSION_MAJOR >= 22
  return clang::QualType(record->getASTContext().getCanonicalTagType(record).getTypePtr(), 0)
#else
  return clang::QualType(record->getTypeForDecl(), 0)
#endif
      .getCanonicalType().getAsString(policy);
}

constexpr const char *kUnnamedRecord = "unnamed record type cannot be captured automatically";

// A record with neither a name nor a typedef name for linkage.
bool unnamed_tag(const clang::TagDecl *tag) {
  return !tag->getIdentifier() && !tag->getTypedefNameForAnonDecl();
}

// Generated code has to spell the record's name. A record, or one of the records enclosing
// it, that has neither an identifier nor a typedef name for linkage has no such spelling.
bool unnamable_record(const clang::CXXRecordDecl *record) {
  return !::tracer::snapshot_members::plain_named(record);
}

const clang::CXXRecordDecl *defined(const clang::CXXRecordDecl *record) {
  return record && record->hasDefinition() ? record->getDefinition() : record;
}

// The first member, in declaration order, whose type is the unnamed record (through array
// extents and qualifiers): the declaration that gives the record its only handle. A name,
// not a bit-field and not a reference, so that `&Owner::member` is a pointer to member.
const clang::FieldDecl *naming_member(const clang::CXXRecordDecl *record) {
  const auto *owner = defined(llvm::dyn_cast<clang::CXXRecordDecl>(record->getDeclContext()));
  if (!owner)
    return nullptr;
  auto &ast = record->getASTContext();
  for (const auto *field : owner->fields()) {
    if (!field->getIdentifier() || field->isBitField())
      continue;
    auto type = field->getType();
    while (const auto *array = ast.getAsArrayType(type))
      type = array->getElementType();
    const auto *held = type->getAsCXXRecordDecl();
    if (held && held->getCanonicalDecl() == record->getCanonicalDecl())
      return field;
  }
  return nullptr;
}

// The record an anonymous struct or union member is, or null for any other member.
const clang::CXXRecordDecl *anonymous_member(const clang::FieldDecl *field) {
  if (!field->isAnonymousStructOrUnion())
    return nullptr;
  return defined(field->getType()->getAsCXXRecordDecl());
}

// A member whose type is an anonymous struct (a GNU extension): its members are members of
// the record that holds it.
const clang::CXXRecordDecl *anonymous_struct_member(const clang::FieldDecl *field) {
  const auto *record = anonymous_member(field);
  return record && !record->isUnion() ? record : nullptr;
}

// Which anonymous struct (or union) of its owner the record is, counting from 0 in
// declaration order: the number of `__anonymous_struct_N` and `__anonymous_union_N`.
unsigned anonymous_index(const clang::CXXRecordDecl *record) {
  const auto *owner = defined(llvm::dyn_cast<clang::CXXRecordDecl>(record->getDeclContext()));
  unsigned index = 0;
  if (owner)
    for (const auto *field : owner->fields())
      if (const auto *held = anonymous_member(field); held && held->isUnion() == record->isUnion()) {
        if (held->getCanonicalDecl() == record->getCanonicalDecl())
          return index;
        ++index;
      }
  return index;
}

// Whether a union is declared in a record that is a struct or class without a plain name: a
// union that no earlier version could capture, so its name has no location to keep.
bool routed_union(const clang::CXXRecordDecl *record) {
  for (const auto *context = record->getDeclContext();
       context && llvm::isa<clang::RecordDecl>(context); context = context->getParent())
    if (const auto *tag = llvm::cast<clang::RecordDecl>(context);
        !tag->isUnion() && unnamed_tag(tag))
      return true;
  return false;
}

bool in_unnameable_specialization(const clang::CXXRecordDecl *record);

// Whether the record is spelled by the structured name. An unnamed union that sits in no
// unnamed struct keeps the spelling it always had, and so does everything it is part of.
bool needs_structured(const clang::CXXRecordDecl *record) {
  // A closure type keeps the text Clang gives it, `(lambda at file:line)`, as it always had.
  return (unnamable_record(record) && !record->isLambda() &&
          !(record->isUnion() && !routed_union(record))) ||
         in_unnameable_specialization(record);
}

bool mentions_unnamable(clang::QualType type);

// Whether a class template specialization has a template argument that names a record with no
// plain name, or an enumeration declared in one: a type argument, the type of a value
// argument, or the entity a declaration argument refers to.
bool mentions_unnamable_arguments(const clang::ClassTemplateSpecializationDecl *special) {
  const auto mentions = [](const auto &self, const clang::TemplateArgument &argument) -> bool {
    switch (argument.getKind()) {
    case clang::TemplateArgument::Type:
      return mentions_unnamable(argument.getAsType());
    case clang::TemplateArgument::Integral:
      return mentions_unnamable(argument.getIntegralType());
    case clang::TemplateArgument::NullPtr:
      return mentions_unnamable(argument.getNullPtrType());
    case clang::TemplateArgument::Declaration: {
      if (mentions_unnamable(argument.getParamTypeForDecl()))
        return true;
      const auto *scope = llvm::dyn_cast<clang::CXXRecordDecl>(
          argument.getAsDecl()->getDeclContext());
      return scope && needs_structured(scope);
    }
#if LLVM_VERSION_MAJOR >= 18
    case clang::TemplateArgument::StructuralValue:
      return mentions_unnamable(argument.getStructuralValueType());
#endif
    case clang::TemplateArgument::Pack:
      for (const auto &element : argument.pack_elements())
        if (self(self, element))
          return true;
      return false;
    default:
      return false;
    }
  };
  for (const auto &argument : special->getTemplateArgs().asArray())
    if (mentions(mentions, argument))
      return true;
  return false;
}

// Whether the record is, or is declared inside, a class template specialization whose
// arguments mention a record or enumeration with no plain name. Such a record has a plain
// name for Clang, but the code that names it has to name the specialization first.
bool in_unnameable_specialization(const clang::CXXRecordDecl *record) {
  for (const clang::DeclContext *context = record;
       context && llvm::isa<clang::RecordDecl>(context); context = context->getParent())
    if (const auto *special = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(context);
        special && mentions_unnamable_arguments(special))
      return true;
  return false;
}

// Whether the spelling of a type, or of a type it is built from, needs the structured name:
// Clang's own spelling of a record with no plain name carries a file and line, and for an
// enumeration declared in one it leaves the unnamed scope out, so `S::E` would be two types.
bool mentions_unnamable(clang::QualType type) {
  type = type.getCanonicalType();
  while (!type.isNull()) {
    if (type->isPointerType() || type->isReferenceType())
      type = type->getPointeeType().getCanonicalType();
    else if (const auto *array = type->getAsArrayTypeUnsafe())
      type = array->getElementType().getCanonicalType();
    else
      break;
  }
  if (type.isNull())
    return false;
  // `needs_structured` looks at the arguments of the record and of the records around it, once.
  if (const auto *record = type->getAsCXXRecordDecl())
    return needs_structured(record);
  if (const auto *enumeration = type->getAs<clang::EnumType>())
    if (const auto *scope =
            llvm::dyn_cast<clang::CXXRecordDecl>(enumeration->getDecl()->getDeclContext()))
      return needs_structured(scope);
  return false;
}

std::string type_spelling(clang::QualType type);

// `std::pair<In, int>`: the template and each argument, spelled so that two types that
// differ in an unnamed scope differ in the text and no location is in it.
std::string template_spelling(const clang::ClassTemplateSpecializationDecl *special) {
  clang::PrintingPolicy policy(special->getASTContext().getLangOpts());
  policy.SuppressTagKeyword = true;
  policy.AnonymousTagLocations = false;
  std::string result = special->getSpecializedTemplate()->getQualifiedNameAsString() + "<";
  const auto spell = [&](const auto &self, const clang::TemplateArgument &argument,
                         bool &first) -> void {
    if (argument.getKind() == clang::TemplateArgument::Pack) {
      for (const auto &element : argument.pack_elements())
        self(self, element, first);
      return;
    }
    result += first ? "" : ", ";
    first = false;
    if (argument.getKind() == clang::TemplateArgument::Type) {
      result += type_spelling(argument.getAsType());
    } else if (argument.getKind() == clang::TemplateArgument::Integral) {
      llvm::SmallString<32> digits;
      argument.getAsIntegral().toString(digits);
      result += digits.str().str();
    } else {
      llvm::raw_string_ostream out(result);
      argument.print(policy, out, true);
    }
  };
  bool first = true;
  for (const auto &argument : special->getTemplateArgs().asArray())
    spell(spell, argument, first);
  return result + ">";
}

// The name a reader sees for a record, as the schema and the errors spell it. Where a plain
// name exists it is that name. An unnamed record is `<owner>::(unnamed struct <member>)`,
// named by the member that declares it, and an anonymous struct is `<owner>::(anonymous
// struct #N)`: Clang's own spelling carries the file and line of the declaration, which
// differ between a header and a prepared adapter and say nothing to a reader. A template
// specialization whose arguments name such a record is spelled argument by argument.
std::string display_spelling(const clang::CXXRecordDecl *record) {
  if (!needs_structured(record))
    return record_spelling(record);
  if (const auto *special = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record);
      special && mentions_unnamable_arguments(special))
    return template_spelling(special);
  std::string scope;
  if (const auto *context = record->getDeclContext(); llvm::isa<clang::CXXRecordDecl>(context))
    scope = display_spelling(llvm::cast<clang::CXXRecordDecl>(context)) + "::";
  else if (const auto *owner = llvm::dyn_cast<clang::NamedDecl>(context))
    scope = owner->getQualifiedNameAsString() + "::";
  if (!unnamed_tag(record))
    return scope + (record->getIdentifier() ? record->getName().str()
                                            : record->getTypedefNameForAnonDecl()->getName().str());
  const auto kind = record->getKindName().str();
  if (record->isAnonymousStructOrUnion())
    return scope + "(anonymous " + kind + " #" + std::to_string(anonymous_index(record)) + ")";
  const auto *member = naming_member(record);
  return scope + "(unnamed " + kind + (member ? " " + member->getName().str() : "") + ")";
}

// The spelling of an enumeration declared in a record with no plain name: the scope Clang
// drops from its own spelling, then the name; an unnamed one by its first enumerator.
std::string enumeration_spelling(const clang::EnumDecl *enumeration) {
  std::string scope;
  if (const auto *record = llvm::dyn_cast<clang::CXXRecordDecl>(enumeration->getDeclContext()))
    scope = display_spelling(record) + "::";
  if (enumeration->getIdentifier())
    return scope + enumeration->getName().str();
  if (const auto *alias = enumeration->getTypedefNameForAnonDecl())
    return scope + alias->getName().str();
  const auto first = enumeration->enumerators().begin();
  return scope + "(unnamed enum" +
         (first != enumeration->enumerators().end() ? " " + first->getName().str() : "") + ")";
}

// What a type that mentions no record with no plain name has always been called: a record by
// its spelling, any other type as Clang prints its canonical form. A type that is neither an
// enumeration nor a record carries no file and line where it has an unnamed type in it that
// is not a member scope (a function or member pointer type).
std::string plain_spelling(clang::QualType type) {
  type = type.getCanonicalType();
  // Called for a type that mentions no record without a plain name: nothing to look for again.
  if (const auto *record = type->getAsCXXRecordDecl())
    return record_spelling(record);
  if (type->isEnumeralType())
    return type.getAsString();
  clang::PrintingPolicy policy{clang::LangOptions()};
  policy.AnonymousTagLocations = false;
  return type.getAsString(policy);
}

// A type that mentions a record with no plain name, spelled without any file and line, by the
// rules of a declarator: `T *const`, `T (*)[2]`, `T &`. Whatever part of it mentions no such
// record is spelled by `plain_spelling`, as it always was.
std::string declarator_spelling(clang::QualType type, const std::string &declarator) {
  type = type.getCanonicalType();
  const auto join = [&](const std::string &base) {
    return declarator.empty() ? base : base + " " + declarator;
  };
  if (!mentions_unnamable(type))
    return join(plain_spelling(type));
  const auto qualifiers = [](clang::QualType t) {
    return std::string(t.isConstQualified() ? "const" : "") +
           (t.isConstQualified() && t.isVolatileQualified() ? " " : "") +
           (t.isVolatileQualified() ? "volatile" : "");
  };
  if (type->isPointerType())
    return declarator_spelling(type->getPointeeType(),
                               "*" + qualifiers(type) + declarator);
  if (type->isReferenceType())
    return declarator_spelling(type->getPointeeType(),
                               (type->isRValueReferenceType() ? "&&" : "&") + declarator);
  if (const auto *array = llvm::dyn_cast<clang::ConstantArrayType>(type.getTypePtr()))
    return declarator_spelling(
        array->getElementType(),
        (!declarator.empty() && (declarator[0] == '*' || declarator[0] == '&')
             ? "(" + declarator + ")"
             : declarator) +
            "[" + std::to_string(array->getSize().getLimitedValue()) + "]");
  const auto prefix = qualifiers(type) + (qualifiers(type).empty() ? "" : " ");
  type = type.getUnqualifiedType();
  if (const auto *record = type->getAsCXXRecordDecl())
    return join(prefix + display_spelling(record));
  if (const auto *enumeration = type->getAs<clang::EnumType>())
    return join(prefix + enumeration_spelling(enumeration->getDecl()));
  return join(prefix + plain_spelling(type));
}

std::string type_spelling(clang::QualType type) { return declarator_spelling(type, ""); }

// How generated code reaches the type of a record that has no plain qualified name, or is
// declared inside one that has none. Both the schema and the code generator follow it, so
// that the schema never accepts a record the codec cannot name.
struct RecordRoute {
  bool ok = false;
  // The unnamed record the name starts from; null where the record has a plain name.
  const clang::CXXRecordDecl *origin = nullptr;
  // The records named `origin::A::B`, from `A` down to the record.
  std::vector<const clang::CXXRecordDecl *> path;
  // `origin` is the type of this member of `host`, which is not itself an anonymous struct.
  const clang::FieldDecl *member = nullptr;
  const clang::CXXRecordDecl *host = nullptr;
  // `origin` is an anonymous struct: its owner encodes it in place and it has no codec.
  bool in_place = false;
};

RecordRoute record_route(const clang::CXXRecordDecl *record) {
  RecordRoute route;
  record = defined(record);
  // A class template specialization is spelled by the code that names it, argument by
  // argument, and an argument that is a record or enumeration with no plain name has no
  // spelling there.
  if (in_unnameable_specialization(record))
    return route;
  if (!unnamable_record(record)) {
    route.ok = true;
    return route;
  }
  // A union is captured as bytes; it has no codec to name.
  if (record->isUnion())
    return route;
  const clang::CXXRecordDecl *origin = record;
  while (origin && !unnamed_tag(origin)) {
    const auto access = origin->getIdentifier()
                            ? origin->getAccess()
                            : origin->getTypedefNameForAnonDecl()->getAccess();
    if (access != clang::AS_public || llvm::isa<clang::ClassTemplateSpecializationDecl>(origin) ||
        origin->getDescribedClassTemplate())
      return route;
    route.path.insert(route.path.begin(), origin);
    origin = llvm::dyn_cast<clang::CXXRecordDecl>(origin->getDeclContext());
  }
  if (!origin)
    return route;
  origin = defined(origin);
  route.origin = origin;
  const auto *host = llvm::dyn_cast<clang::CXXRecordDecl>(origin->getDeclContext());
  if (origin->isAnonymousStructOrUnion()) {
    // A record declared inside an anonymous struct has no name to spell, and the codec walks
    // the members of an anonymous struct but not its bases.
    if (!route.path.empty() || origin->isUnion() || origin->getNumBases() != 0)
      return route;
    route.in_place = true;
  } else {
    route.member = naming_member(origin);
    if (!route.member)
      return route;
  }
  // The members of an anonymous struct are members of the record around it.
  while (host && host->isAnonymousStructOrUnion())
    host = llvm::dyn_cast<clang::CXXRecordDecl>(host->getDeclContext());
  host = defined(host);
  if (!host || host->isUnion())
    return route;
  const auto outer = record_route(host);
  if (!outer.ok || outer.in_place)
    return route;
  route.host = host;
  route.ok = true;
  return route;
}

// Whether generated code can name an enumeration declared in a record with no plain name
// (as the type of a bit-field): through the alias of the record around it, when the
// enumeration is public there.
bool enumeration_nameable(const clang::EnumDecl *enumeration) {
  const auto *scope = llvm::dyn_cast<clang::CXXRecordDecl>(enumeration->getDeclContext());
  if (!scope || !(unnamable_record(scope) || in_unnameable_specialization(scope)))
    return true;
  const auto route = record_route(scope);
  const auto access = enumeration->getIdentifier()
                          ? enumeration->getAccess()
                          : enumeration->getTypedefNameForAnonDecl()
                                ? enumeration->getTypedefNameForAnonDecl()->getAccess()
                                : clang::AS_none;
  return route.ok && !route.in_place && access == clang::AS_public;
}

std::string canonical(clang::QualType t) {
  t = t.getCanonicalType();
  if (mentions_unnamable(t))
    return type_spelling(t);
  return plain_spelling(t);
}

// A bit-field of an enumeration that generated code cannot name: it is declared in a record
// with no plain name and no alias of that record reaches it. The schema and the codec both
// leave the member out for this reason.
constexpr const char *kUnnameableBitFieldEnum =
    "bit-field of an enumeration that generated code cannot name cannot be captured: ";

bool bit_field_enumeration_nameable(clang::QualType type) {
  const auto *tag = type.getCanonicalType()->getAsTagDecl();
  const auto *enumeration = llvm::dyn_cast_or_null<clang::EnumDecl>(tag);
  return !enumeration || enumeration_nameable(enumeration);
}

// A bit-field of an enumeration that has neither a name nor a typedef name: no source can
// spell its type.
bool unnamed_enumeration(clang::QualType type) {
  const auto *tag = type.getCanonicalType()->getAsTagDecl();
  const auto *enumeration = llvm::dyn_cast_or_null<clang::EnumDecl>(tag);
  return enumeration && !enumeration->getIdentifier() && !enumeration->getTypedefNameForAnonDecl();
}

bool names_inaccessible_tag(clang::QualType type);

// Whether a tag cannot be named from namespace scope: it, or a class that encloses it, is a
// private or protected member, or a template argument of one of them is such a tag.
bool inaccessible_tag(const clang::TagDecl *tag) {
  for (const clang::Decl *decl = tag; decl;) {
    auto access = decl->getAccess();
    if (const auto *special = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(decl)) {
      access = special->getSpecializedTemplate()->getAccess();
      for (const auto &argument : special->getTemplateArgs().asArray()) {
        if (argument.getKind() == clang::TemplateArgument::Type &&
            names_inaccessible_tag(argument.getAsType()))
          return true;
        if (argument.getKind() == clang::TemplateArgument::Pack)
          for (const auto &element : argument.pack_elements())
            if (element.getKind() == clang::TemplateArgument::Type &&
                names_inaccessible_tag(element.getAsType()))
              return true;
      }
    } else if (const auto *named = llvm::dyn_cast<clang::TagDecl>(decl);
               named && !named->getIdentifier() && named->getTypedefNameForAnonDecl()) {
      access = named->getTypedefNameForAnonDecl()->getAccess();
    }
    if (access == clang::AS_private || access == clang::AS_protected)
      return true;
    decl = llvm::dyn_cast<clang::CXXRecordDecl>(decl->getDeclContext());
  }
  return false;
}

// Whether spelling the type needs a tag that is not accessible.
bool names_inaccessible_tag(clang::QualType type) {
  type = type.getCanonicalType();
  while (!type.isNull()) {
    if (type->isPointerType() || type->isReferenceType())
      type = type->getPointeeType().getCanonicalType();
    else if (const auto *array = type->getAsArrayTypeUnsafe())
      type = array->getElementType().getCanonicalType();
    else
      break;
  }
  if (type.isNull())
    return false;
  const auto *tag = type->getAsTagDecl();
  return tag && inaccessible_tag(tag);
}

std::string canonical_with_template_arguments(clang::QualType type) {
  if (type.isNull()) {
    return {};
  }
  type = type.getNonReferenceType().getCanonicalType();
  const auto *record = type->getAsCXXRecordDecl();
  if (record && llvm::isa<clang::ClassTemplateSpecializationDecl>(record)) {
    return type.getAsString();
  }
  return canonical(type);
}

// The type of a value that is captured is spelled by the generated code, so it needs a
// spelling: no unnamed record is its own type, or is named by it (a template argument).
// Only the members of a record are reached through the member that declares an unnamed type.
bool unspellable_payload(clang::QualType payload) {
  if (payload.isNull())
    return false;
  const auto type = payload.getNonReferenceType().getCanonicalType();
  if (const auto *record = type->getAsCXXRecordDecl();
      record && (unnamable_record(record) || in_unnameable_specialization(record)))
    return true;
  const auto text = type.getAsString();
  for (const char *unnamed :
       {"(unnamed struct", "(unnamed class", "(anonymous struct", "(anonymous class"})
    if (text.find(unnamed) != std::string::npos)
      return true;
  return false;
}

std::string without_std_inline_namespace(std::string s) {
  for (const std::string prefix : {"std::__1::", "std::__cxx11::"}) {
    std::size_t p = 0;
    while ((p = s.find(prefix, p)) != std::string::npos) {
      s.replace(p, prefix.size(), "std::");
    }
  }
  return s;
}

bool physical_standard_library_header(clang::ASTContext &ast,
                                      clang::SourceLocation location) {
  if (location.isInvalid())
    return false;
  auto &source = ast.getSourceManager();
  location = source.getSpellingLoc(location);
  const auto filename = source.getFilename(location);
  if (filename.empty())
    return false;
  llvm::SmallString<256> physical;
  if (llvm::sys::fs::real_path(filename, physical))
    return false;
  const llvm::StringRef path(physical);
  if (path.find("/include/c++/") == llvm::StringRef::npos)
    return false;
  llvm::StringRef roots(TRACER_CONTEXT_SYSTEM_ROOTS);
  while (!roots.empty()) {
    const auto pair = roots.split('|');
    roots = pair.second;
    if (pair.first.empty())
      continue;
    llvm::SmallString<256> canonical_root;
    if (!llvm::sys::fs::real_path(pair.first, canonical_root) &&
        ::tracer::compat::starts_with(path, llvm::StringRef(canonical_root).str() + "/")) {
      return true;
    }
  }
  return false;
}

const clang::ClassTemplateSpecializationDecl *spec(clang::QualType t) {
  if (t.isNull())
    return nullptr;
  return llvm::dyn_cast_or_null<clang::ClassTemplateSpecializationDecl>(
      t.getNonReferenceType()->getAsCXXRecordDecl());
}

std::string template_name(const clang::ClassTemplateSpecializationDecl *s) {
  return s ? without_std_inline_namespace(
                 s->getSpecializedTemplate()->getQualifiedNameAsString())
           : "";
}

clang::QualType arg(const clang::ClassTemplateSpecializationDecl *s,
                    unsigned i) {
  return s && i < s->getTemplateArgs().size() &&
                 s->getTemplateArgs()[i].getKind() ==
                     clang::TemplateArgument::Type
             ? s->getTemplateArgs()[i].getAsType()
             : clang::QualType{};
}

bool owning_snapshot_pointer(const std::string &name) {
  return name == "std::unique_ptr" || name == "std::shared_ptr";
}

bool snapshot_pointee(clang::QualType type) {
  return !type.isNull() && type->isObjectType() && !type->isArrayType() &&
         !type->isIncompleteType() && !type.isVolatileQualified();
}

SchemaField snapshot_scalar(std::string name, std::uint32_t number,
                            SchemaKind kind, unsigned width) {
  SchemaField field;
  field.name = std::move(name);
  field.number = number;
  field.kind = kind;
  field.bit_width = width;
  return field;
}

// How a string of this character type is captured: `char` as a plain string, the other
// character types the codec knows as a record of code units, anything else not at all.
enum class StringUnit { unsupported, narrow, wide };

StringUnit string_unit(clang::QualType character) {
  if (character.isNull())
    return StringUnit::unsupported;
  const auto *builtin = character.getCanonicalType()->getAs<clang::BuiltinType>();
  if (!builtin)
    return StringUnit::unsupported;
  switch (builtin->getKind()) {
  case clang::BuiltinType::Char_S:
  case clang::BuiltinType::Char_U:
    return StringUnit::narrow;
  case clang::BuiltinType::WChar_S:
  case clang::BuiltinType::WChar_U:
  case clang::BuiltinType::Char16:
  case clang::BuiltinType::Char32:
    return StringUnit::wide;
  default:
    return StringUnit::unsupported;
  }
}

// The name a reader sees for a captured wide string or view.
std::string wide_string_spelling(clang::QualType character, bool view) {
  const auto kind = character.getCanonicalType()->castAs<clang::BuiltinType>()->getKind();
  const char *name = kind == clang::BuiltinType::Char16   ? "std::u16string"
                     : kind == clang::BuiltinType::Char32 ? "std::u32string"
                                                          : "std::wstring";
  return view ? std::string(name) + "_view" : std::string(name);
}

bool wide_string_field(const SchemaField &field) {
  if (field.kind != SchemaKind::message || !field.message)
    return false;
  const auto &name = field.message->cpp_type;
  return name == "std::wstring" || name == "std::u16string" || name == "std::u32string" ||
         name == "std::wstring_view" || name == "std::u16string_view" ||
         name == "std::u32string_view";
}

// The spelling a union's snapshot message is keyed by, and of an unnamed record among a
// union's members. An unnamed record has no name, and the source location Clang prints for
// it differs between a header and a prepared adapter.
std::string union_spelling(const clang::CXXRecordDecl *record) {
  if (record->getIdentifier() || record->getTypedefNameForAnonDecl())
    return display_spelling(record);
  std::string scope;
  // The name keeps the text it has always had, except in an unnamed struct (or a union in
  // one), which is captured since the member that declares it reaches it.
  if (const auto *owner = llvm::dyn_cast<clang::CXXRecordDecl>(record->getDeclContext());
      owner && needs_structured(owner))
    scope = display_spelling(owner) + "::";
  else if (const auto *named = llvm::dyn_cast<clang::NamedDecl>(record->getDeclContext()))
    scope = named->getQualifiedNameAsString() + "::";
  return scope + (record->isAnonymousStructOrUnion() ? "(anonymous " : "(unnamed ") +
         record->getKindName().str() + ")";
}

// A union that generated code can name. Any other union is encoded where it is a member.
bool nameable_union(const clang::CXXRecordDecl *record) {
  return (record->getIdentifier() || record->getTypedefNameForAnonDecl()) &&
         record_spelling(record).find('(') == std::string::npos;
}

// The members of a union in declaration order, as "type name; type name".
std::string union_alternatives(const clang::CXXRecordDecl *record) {
  clang::PrintingPolicy policy(record->getASTContext().getLangOpts());
  policy.SuppressTagKeyword = true;
  policy.AnonymousTagLocations = false;
  std::string result;
  for (const auto *field : record->fields()) {
    if (field->isUnnamedBitField())
      continue;
    const auto *unnamed = field->getType()->getAsCXXRecordDecl();
    auto text = unnamed && !unnamed->getIdentifier() && !unnamed->getTypedefNameForAnonDecl()
                    ? union_spelling(unnamed)
                    : field->getType().getCanonicalType().getAsString(policy);
    if (!field->getName().empty())
      text += " " + field->getNameAsString();
    if (field->isBitField())
      text += " : " + std::to_string(field->getBitWidthValue());
    result += (result.empty() ? "" : "; ") + text;
  }
  return result;
}

std::string string_literal(const std::string &text) {
  std::string result = "\"";
  for (const char c : text) {
    if (c == '\\' || c == '"')
      result += '\\';
    result += c;
  }
  return result + '"';
}

// `int shop::Order::*`, `int (shop::Order::*)(int) const`. Clang drops the namespace of the
// class when it prints a canonical member pointer type.
std::string member_pointer_spelling(clang::ASTContext &ast, clang::QualType type) {
  const auto *pointer = type->castAs<clang::MemberPointerType>();
  clang::PrintingPolicy policy(ast.getLangOpts());
  policy.SuppressTagKeyword = true;
  policy.AnonymousTagLocations = false;
  std::string result;
  llvm::raw_string_ostream out(result);
  pointer->getPointeeType().getCanonicalType().print(
      out, policy, display_spelling(pointer->getMostRecentCXXRecordDecl()) + "::*");
  return result;
}

// A `tracer::state<T>` or `tracer::shared_state<T>` base marks a state family; it holds no state.
bool state_marker(clang::QualType type) {
  if (const auto *s = spec(type)) {
    const auto name = template_name(s);
    return name == "tracer::state" || name == "tracer::shared_state";
  }
  return false;
}

bool system_default_specialization(clang::ASTContext &ast,
                                   const clang::ClassTemplateSpecializationDecl *s) {
  if (!s) {
    return false;
  }
  // A QualType's RecordType can retain an earlier forward declaration of a
  // specialization (often created while parsing the standard container
  // header).  In particular, looking only at that declaration can report
  // TSK_Undeclared/TSK_ImplicitInstantiation even when the program later
  // provides an explicit specialization in a project header.  Make the
  // admission decision from the most recent definition when one exists.
  if (const auto *definition =
          llvm::dyn_cast_or_null<clang::ClassTemplateSpecializationDecl>(
              s->getDefinition())) {
    s = definition;
  }
  const auto kind = s->getSpecializationKind();
  const auto *primary = s->getSpecializedTemplate();
  if (!primary ||
      !physical_standard_library_header(ast, primary->getLocation()))
    return false;
  if (kind == clang::TSK_ImplicitInstantiation) {
    return true;
  }
  if (kind == clang::TSK_Undeclared) {
    return true;
  }
  if (kind == clang::TSK_ExplicitSpecialization ||
      kind == clang::TSK_ExplicitInstantiationDeclaration ||
      kind == clang::TSK_ExplicitInstantiationDefinition) {
    return physical_standard_library_header(ast, s->getLocation());
  }
  return false;
}

// `Base` of `ns::Outer::Base<ns::T>`: the spelling without the scope that encloses it.
std::string unscoped_spelling(const clang::CXXRecordDecl *record) {
  auto text = record_spelling(record);
  const auto head = text.substr(0, text.find('<'));
  const auto scope = head.rfind("::");
  return scope == std::string::npos ? text : text.substr(scope + 2);
}

// The subobjects of a record, which the schema and the codec both walk in the same order so
// that their running field numbers agree. A non-virtual base is a subobject each time it
// occurs. A virtual base is one shared subobject, taken the first time it is reached.
// Bases come in declaration order, depth first, then the record's own fields.
struct SubobjectWalk {
  // The bases leading from the root to the subobject being walked.
  std::vector<const clang::CXXRecordDecl *> path;

  explicit SubobjectWalk(const clang::CXXRecordDecl *root) {
    count(root);
    virtual_bases.clear();
  }

  // False for a virtual base that was already taken.
  bool take(const clang::CXXBaseSpecifier &base, const clang::CXXRecordDecl *record) {
    return !base.isVirtual() || virtual_bases.insert(record).second;
  }

  // What names the fields of the subobject at `path` apart from those of the other subobjects
  // of its record: the bases leading to it, `ns::Left::Base`. Empty when it is the only one.
  std::string qualifier() const {
    if (path.empty() || counts.at(path.back()) < 2)
      return {};
    auto result = record_spelling(path.front());
    for (std::size_t i = 1; i < path.size(); ++i)
      result += "::" + unscoped_spelling(path[i]);
    return result;
  }

private:
  std::unordered_set<const clang::CXXRecordDecl *> virtual_bases;
  std::unordered_map<const clang::CXXRecordDecl *, std::size_t> counts;

  void count(const clang::CXXRecordDecl *record) {
    if (!record || !record->hasDefinition())
      return;
    record = record->getDefinition();
    ++counts[record];
    for (const auto &base : record->bases()) {
      const auto *base_record = base.getType()->getAsCXXRecordDecl();
      if (state_marker(base.getType()) || !base_record || !base_record->hasDefinition())
        continue;
      base_record = base_record->getDefinition();
      if (take(base, base_record))
        count(base_record);
    }
  }
};

// The qualified name of a declaration without the inline namespaces a standard library
// puts in it: std::chrono::_V2::system_clock is std::chrono::system_clock. Empty for a
// declaration that is not in namespaces and classes only.
std::string plain_qualified_name(const clang::NamedDecl *decl) {
  if (!decl)
    return {};
  std::string name = decl->getNameAsString();
  for (const auto *context = decl->getDeclContext(); context && !context->isTranslationUnit();
       context = context->getParent()) {
    if (const auto *space = llvm::dyn_cast<clang::NamespaceDecl>(context)) {
      if (space->isAnonymousNamespace())
        return {};
      if (!space->isInline())
        name = space->getNameAsString() + "::" + name;
    } else if (const auto *record = llvm::dyn_cast<clang::RecordDecl>(context)) {
      if (!record->getIdentifier())
        return {};
      name = record->getNameAsString() + "::" + name;
    } else if (!llvm::isa<clang::LinkageSpecDecl>(context) &&
               !llvm::isa<clang::ExportDecl>(context)) {
      return {};
    }
  }
  return name;
}

// A value type of the standard library that capture reads through its public interface
// instead of walking its private members (issue #176). What each one is captured as is
// described once, here: the schema builder and the codec generator both follow it.
struct StandardValue {
  enum class Kind {
    none,
    duration,          // count, period_num, period_den
    time_point,        // clock, time_since_epoch
    complex,           // real, imag
    bitset,            // size, bytes and, up to 64 bits, value
    atomic,            // the value one relaxed load returns
    reference_wrapper, // the address of the object referred to
    function,          // empty, signature, target_type
    error_code,        // value, category, category_address
    exception_ptr,     // null
    thread_id,         // bytes, is_thread
    path               // the native string
  };
  Kind kind = Kind::none;
  // Why a value of this type is not captured; the type is still one of the above.
  std::string error;
  // The public name of the type, and the spelling generated code names it by.
  std::string name, spelling;
  const clang::CXXRecordDecl *record = nullptr;
  // The representation of a duration, the duration of a time point, the component of a
  // complex number, the type an atomic loads.
  clang::QualType inner;
  std::int64_t period_num = 0, period_den = 0;
  std::uint64_t bits = 0;
  // The clock of a time point, the signature of a function wrapper.
  std::string label;
  explicit operator bool() const { return kind != Kind::none; }
};

StandardValue standard_value_of(clang::QualType type) {
  StandardValue value;
  if (type.isNull())
    return value;
  const auto *record = type->getAsCXXRecordDecl();
  if (!record)
    return value;
  auto &ast = record->getASTContext();
  const auto *special = llvm::dyn_cast<clang::ClassTemplateSpecializationDecl>(record);
  const auto name = special ? plain_qualified_name(special->getSpecializedTemplate())
                            : plain_qualified_name(record);
  using Kind = StandardValue::Kind;
  static const std::pair<const char *, Kind> templates[] = {
      {"std::chrono::duration", Kind::duration},
      {"std::chrono::time_point", Kind::time_point},
      {"std::complex", Kind::complex},
      {"std::bitset", Kind::bitset},
      {"std::atomic", Kind::atomic},
      {"std::reference_wrapper", Kind::reference_wrapper},
      {"std::function", Kind::function}};
  // libstdc++ declares std::exception_ptr in std::__exception_ptr and libc++ names
  // std::thread::id std::__thread_id.
  static const std::pair<const char *, Kind> records[] = {
      {"std::error_code", Kind::error_code},
      {"std::error_condition", Kind::error_code},
      {"std::exception_ptr", Kind::exception_ptr},
      {"std::__exception_ptr::exception_ptr", Kind::exception_ptr},
      {"std::thread::id", Kind::thread_id},
      {"std::__thread_id", Kind::thread_id},
      {"std::filesystem::path", Kind::path},
      {"std::experimental::filesystem::path", Kind::path}};
  Kind kind = Kind::none;
  if (special) {
    for (const auto &[known, known_kind] : templates)
      if (name == known)
        kind = known_kind;
  } else {
    for (const auto &[known, known_kind] : records)
      if (name == known)
        kind = known_kind;
  }
  // A matching name is not enough: the declaration has to come from the headers of the
  // toolchain's standard library, and a specialization must not be the program's own.
  if (kind == Kind::none ||
      (special ? !system_default_specialization(ast, special)
               : !physical_standard_library_header(ast, record->getLocation())))
    return value;
  value.kind = kind;
  value.record = record;
  clang::PrintingPolicy policy(ast.getLangOpts());
  policy.SuppressTagKeyword = true;
  // A name that is an error text has no file and line in it; the check below still finds it.
  policy.AnonymousTagLocations = false;
  const auto unqualified = type.getCanonicalType().getUnqualifiedType();
  value.spelling = "::" + unqualified.getAsString(policy);
  value.name = special ? unqualified.getAsString(policy)
               : name == "std::__exception_ptr::exception_ptr" ? "std::exception_ptr"
               : name == "std::__thread_id"                    ? "std::thread::id"
                                                               : name;
  if (!record->hasDefinition()) {
    value.error = "incomplete standard type " + value.name;
    return value;
  }
  // Generated code names the type: a lambda or an unnamed type among its arguments cannot be.
  for (const char *unnamable : {"(lambda", "(unnamed", "(anonymous"})
    if (value.spelling.find(unnamable) != std::string::npos) {
      value.error = "generated code cannot name " + value.name;
      return value;
    }
  // Clang leaves the unnamed scope of an enumeration out of the spelling.
  if (mentions_unnamable(type)) {
    value.error = "generated code cannot name " + value.name;
    return value;
  }
  switch (kind) {
  case Kind::duration: {
    const auto rep = arg(special, 0);
    const auto *period = spec(arg(special, 1));
    if (rep.isNull() || !rep->isArithmeticType() || !period ||
        plain_qualified_name(period->getSpecializedTemplate()) != "std::ratio" ||
        !system_default_specialization(ast, period) || period->getTemplateArgs().size() != 2 ||
        period->getTemplateArgs()[0].getKind() != clang::TemplateArgument::Integral ||
        period->getTemplateArgs()[1].getKind() != clang::TemplateArgument::Integral) {
      value.error = "std::chrono::duration needs an arithmetic representation and a std::ratio "
                    "period";
      return value;
    }
    value.inner = rep;
    value.period_num = period->getTemplateArgs()[0].getAsIntegral().getSExtValue();
    value.period_den = period->getTemplateArgs()[1].getAsIntegral().getSExtValue();
    return value;
  }
  case Kind::time_point: {
    const auto clock = arg(special, 0), duration = arg(special, 1);
    const auto inner = standard_value_of(duration);
    if (clock.isNull() || inner.kind != Kind::duration) {
      value.error = "std::chrono::time_point needs a clock and a std::chrono::duration";
      return value;
    }
    if (!inner.error.empty()) {
      value.error = inner.error;
      return value;
    }
    // The clock is part of the value: a steady-clock time is not a wall-clock time.
    const auto *clock_record = clock->getAsCXXRecordDecl();
    const auto clock_name = clock_record ? plain_qualified_name(clock_record) : std::string{};
    value.label = clock_name.rfind("std::", 0) == 0 &&
                          physical_standard_library_header(ast, clock_record->getLocation())
                      ? clock_name
                      : clock.getCanonicalType().getAsString(policy);
    value.inner = duration;
    return value;
  }
  case Kind::complex:
    value.inner = arg(special, 0);
    if (value.inner.isNull() || !value.inner->isRealFloatingType())
      value.error = "std::complex needs a floating-point component";
    return value;
  case Kind::bitset: {
    if (special->getTemplateArgs().size() != 1 ||
        special->getTemplateArgs()[0].getKind() != clang::TemplateArgument::Integral) {
      value.error = "std::bitset needs a size";
      return value;
    }
    value.bits = special->getTemplateArgs()[0].getAsIntegral().getZExtValue();
    // The bits are read where the object stores them, so that no copy of any size is made
    // in the target: words of an unsigned type, the least significant first. That is the
    // layout of libstdc++ and of libc++; anything else is not read.
    std::vector<const clang::FieldDecl *> members;
    std::function<void(const clang::CXXRecordDecl *)> collect =
        [&](const clang::CXXRecordDecl *owner) {
          owner = owner ? owner->getDefinition() : nullptr;
          if (!owner)
            return;
          for (const auto &base : owner->bases())
            collect(base.getType()->getAsCXXRecordDecl());
          for (const auto *member : owner->fields())
            members.push_back(member);
        };
    collect(record);
    bool words = ast.getTargetInfo().isLittleEndian() && ast.getCharWidth() == 8 &&
                 ast.getTypeSize(type) >= value.bits;
    if (words && value.bits) {
      words = members.size() == 1;
      if (words) {
        auto word = members[0]->getType().getCanonicalType();
        if (const auto *array = ast.getAsConstantArrayType(word))
          word = array->getElementType().getCanonicalType();
        words = word->isUnsignedIntegerType() && !word->isBooleanType() &&
                !members[0]->isBitField() &&
                ast.getTypeSize(members[0]->getType()) == ast.getTypeSize(type);
      }
    }
    if (!words)
      value.error = "the layout of std::bitset is not one capture can read";
    return value;
  }
  case Kind::atomic: {
    value.inner = arg(special, 0);
    // One load, and only where it is a single instruction: an atomic that is not lock-free
    // loads under a lock of the target, which capture never takes.
    const auto loaded = value.inner.isNull() ? clang::QualType{} : value.inner.getCanonicalType();
    const bool scalar =
        !loaded.isNull() && !loaded.isVolatileQualified() &&
        (loaded->isIntegralOrEnumerationType() || loaded->isPointerType() ||
         loaded->isSpecificBuiltinType(clang::BuiltinType::Float) ||
         loaded->isSpecificBuiltinType(clang::BuiltinType::Double)) &&
        !loaded->isBitIntType();
    const auto width = scalar ? ast.getTypeSize(loaded) : 0;
    if (!scalar || !width || (width & (width - 1)) != 0 ||
        width > ast.getTargetInfo().getMaxAtomicInlineWidth())
      value.error = "std::atomic is loaded only where it holds a lock-free scalar";
    return value;
  }
  case Kind::function: {
    const auto signature = arg(special, 0);
    if (signature.isNull() || !signature->isFunctionType()) {
      value.error = "std::function needs a function type";
      return value;
    }
    value.label = signature.getCanonicalType().getAsString(policy);
    return value;
  }
  case Kind::path:
    // The native string of a path is a std::string everywhere but on Windows.
    if (ast.getTargetInfo().getTriple().isOSWindows())
      value.error = "std::filesystem::path is captured only where its native string is narrow";
    return value;
  case Kind::reference_wrapper:
  case Kind::error_code:
  case Kind::exception_ptr:
  case Kind::thread_id:
  case Kind::none:
    return value;
  }
  return value;
}

// The Codec<T> specialization of one standard value type. The body uses the public
// interface of the type only, through inline members: it calls no code of the target, takes
// no lock and allocates nothing. The helpers are in context_codec.hpp (standard_value).
// `type_name` is the name generated code gives the type: its spelling, or an alias when a
// template argument cannot be named from namespace scope.
std::string standard_value_codec(const StandardValue &value, const std::string &type_name) {
  using Kind = StandardValue::Kind;
  std::string body;
  switch (value.kind) {
  case Kind::duration:
    body = "return standard_value::duration(w, f, v, b);";
    break;
  case Kind::time_point:
    body = "return standard_value::time_point(w, f, v, " + string_literal(value.label) + ", b);";
    break;
  case Kind::complex:
    body = "return standard_value::complex(w, f, v, b);";
    break;
  case Kind::bitset:
    body = "return standard_value::bitset(w, f, __builtin_addressof(v), " +
           std::to_string(value.bits) + "ULL);";
    break;
  case Kind::atomic:
    // One relaxed load of the live object. A copy of its bytes would not be a load.
    body = "return standard_value::loaded(w, f, v.load(::std::memory_order_relaxed), b);";
    break;
  case Kind::reference_wrapper:
    body = "return w.u64(f, reinterpret_cast<::std::uintptr_t>(__builtin_addressof(v.get())));";
    break;
  case Kind::function:
    // Whether a target is stored is read; the target is never called, and neither is the
    // manager function target_type() would call.
    body = "return standard_value::function(w, f, !static_cast<bool>(v), " +
           string_literal(value.label) + ");";
    break;
  case Kind::error_code:
    // The category is identified by its address. name() and message() are virtual and can
    // run code of the program, so they are not called; the two categories of the library
    // are recognised by address.
    body = "return standard_value::error(w, f, v.value(), __builtin_addressof(v.category()), "
           "__builtin_addressof(::std::generic_category()), "
           "__builtin_addressof(::std::system_category()));";
    break;
  case Kind::exception_ptr:
    body = "return standard_value::exception(w, f, !static_cast<bool>(v));";
    break;
  case Kind::thread_id:
    body = "return standard_value::thread_id(w, f, __builtin_addressof(v), sizeof(v), !(v == " +
           value.spelling + "()));";
    break;
  case Kind::path:
    body = "return Codec<::std::string>::write(w, f, v.native(), b);";
    break;
  case Kind::none:
    return {};
  }
  return "template <> struct Codec<" + type_name + "> {\n"
         " static bool write(BoundedProtoWriter& w, std::uint32_t f, const " + type_name +
         "& v, [[maybe_unused]] EncodeBudget& b) noexcept {\n  " + body + "\n }\n};\n";
}

// Whether members of the base are captured. Where members of the receiver are selected, a
// base from which none is selected is not read at all, so nothing needs to name it.
bool base_selected(const SnapshotFieldSelection *selection, const clang::CXXRecordDecl *root,
                   const clang::CXXRecordDecl *base) {
  if (!selection || !selection->record || !root ||
      root->getCanonicalDecl() != selection->record->getCanonicalDecl())
    return true;
  base = defined(base);
  if (!base)
    return true;
  for (const auto *field : base->fields())
    if (selection->includes(root, *field))
      return true;
  for (const auto &inner : base->bases()) {
    if (state_marker(inner.getType()))
      continue;
    if (base_selected(selection, root, inner.getType()->getAsCXXRecordDecl()))
      return true;
  }
  return false;
}

struct Builder {
  clang::ASTContext &ast;
  SchemaLimits limits;
  FDS files;
  FP *file = nullptr;
  // Records being described, with the message each one is filling in.
  std::unordered_map<const clang::CXXRecordDecl *, std::shared_ptr<SchemaMessage>>
      active;
  std::unordered_map<const clang::CXXRecordDecl *,
                     std::shared_ptr<const SchemaMessage>>
      cache;
  std::size_t fields = 0, messages = 0;
  std::string error;
  // Set next to the errors a capture plan can never recover from: limits and
  // structural errors fail the whole value.
  bool hard_error = false;
  bool snapshot = false;
  // A payload is copied out once, so it may hold values that a retained state may not:
  // unions, member pointers, std::nullptr_t, long double and wide strings.
  bool payload = false;
  // The container, string and unique_ptr policies a value may have (SchemaPolicies::any).
  bool any_policies = false;
  bool recursion = false;
  // A std::basic_string_view is admitted without the snapshot access policy.
  bool borrowed_views = false;
  // A map may be keyed by any capturable type, not only by a scalar.
  bool any_map_key = false;
  const SnapshotFieldSelection *selection = nullptr;
  // Plan mode only: a standard record is walked as it always was, so that its
  // reason is the one the all-or-nothing capture reports.
  bool strict = false;
  // Plan mode only: an error the codec generator would report for the record
  // being built. It is raised when nothing else failed first.
  std::string deferred;

  CapturePlan *plan() const {
    return selection && !strict ? selection->plan : nullptr;
  }

  // No capture plan at all, and not inside the walk that a plan makes for a standard record.
  bool all_or_nothing() const { return !strict && !(selection && selection->plan); }

  // Why capture leaves a member out before it is described, or empty.
  std::string omission(CapturePlan &capture, const clang::CXXRecordDecl &owner,
                       const clang::FieldDecl &field) {
    if (const auto *known = capture.reason(field))
      return *known;
    const auto name = field.getNameAsString();
    if (!snapshot) {
      if (field.isBitField())
        return "bit-field state member unsupported";
      auto access = field.getAccess();
      if (access == clang::AS_none)
        access = owner.isStruct() ? clang::AS_public : clang::AS_private;
      if (access != clang::AS_public)
        return "non-public member cannot be automatically serialized: " + name;
    } else if (field.isBitField()) {
      const auto width = std::min<std::uint64_t>(field.getBitWidthValue(),
                                                 ast.getTypeSize(field.getType()));
      if (!width || width > 64)
        return "unsupported snapshot bit-field width: " + name;
      if (unnamed_enumeration(field.getType()))
        return "bit-field of an unnamed enumeration cannot be captured: " + name;
      if (!bit_field_enumeration_nameable(field.getType()))
        return kUnnameableBitFieldEnum + name;
    }
    return capture.reject ? capture.reject(field.getType()) : std::string{};
  }

  void leave_out(CapturePlan &capture, const clang::CXXRecordDecl &owner,
                 const std::string &qualifier, const clang::FieldDecl &field,
                 SchemaMessage &out, std::uint32_t number, std::string reason) {
    SchemaUnavailable item;
    item.name = field.getNameAsString();
    if (item.name.empty()) {
      const auto *record = field.getType()->getAsCXXRecordDecl();
      item.name = field.isBitField() ? "(unnamed bit-field)"
                  : !record          ? "(unnamed member)"
                  : record->isUnion() ? "(anonymous union)"
                                      : "(anonymous struct)";
    }
    item.owner = qualifier.empty() ? display_spelling(&owner) : qualifier;
    item.cpp_type = canonical(field.getType());
    item.number = number;
    item.reason = reason;
    capture.omit(field, std::move(reason));
    out.unavailable.push_back(std::move(item));
  }

  // Gives each member left out of a finished message its final name: unique among
  // the fields and the members left out. Done once the whole message is known,
  // because a member that comes later can take the name of an earlier one.
  static void name_unavailable(SchemaMessage &message) {
    if (message.unavailable.empty())
      return;
    const auto unnamed = [](const std::string &name) { return !name.empty() && name[0] == '('; };
    const auto plain = [](const std::string &name) {
      const auto at = name.rfind("::");
      return at == std::string::npos ? name : name.substr(at + 2);
    };
    // A member left out that shares its name with another member is told apart by
    // its owner; a captured member keeps the name it already has.
    std::map<std::string, std::size_t> uses;
    for (const auto &field : message.fields)
      ++uses[plain(field.name)];
    for (const auto &item : message.unavailable)
      ++uses[item.name];
    for (auto &item : message.unavailable)
      if (!unnamed(item.name) && uses[item.name] > 1)
        item.name = item.owner + "::" + item.name;
    // Unnamed members have nothing but a description to tell them apart: add the number.
    std::map<std::string, std::size_t> names;
    for (const auto &field : message.fields)
      ++names[field.name];
    for (const auto &item : message.unavailable)
      ++names[item.name];
    for (auto &item : message.unavailable)
      if (names[item.name] > 1)
        item.name = unnamed(item.name)
                        ? item.name.substr(0, item.name.size() - 1) + " #" +
                              std::to_string(item.number) + ")"
                        : item.name + " #" + std::to_string(item.number);
  }

  // Names a captured member, leaving the prior ones as they were; false after an error.
  // A member of a base that the record holds more than once is named by its path.
  bool append_field(const std::string &owner, const std::string &qualifier,
                    SchemaMessage &out, SchemaField sf,
                    std::unordered_map<std::string, std::pair<std::size_t, std::string>> &owners) {
    if (!qualifier.empty())
      sf.name = qualifier + "::" + sf.name;
    if (snapshot && qualifier.empty()) {
      const auto [it, inserted] = owners.try_emplace(sf.name, out.fields.size(), owner);
      if (!inserted) {
        auto &first = out.fields[it->second.first];
        if (first.name == sf.name)
          first.name = it->second.second + "::" + first.name;
        sf.name = owner + "::" + sf.name;
      }
    } else if (std::any_of(
            out.fields.begin(), out.fields.end(),
            [&](const auto &prior) { return prior.name == sf.name; })) {
      error = "ambiguous inherited state member: " + sf.name;
      hard_error = true;
      return false;
    }
    out.fields.push_back(std::move(sf));
    if (++fields > limits.fields) {
      error = "schema field limit exceeded";
      hard_error = true;
      return false;
    }
    return true;
  }

  // A value the wire format has no scalar for, as a record of named parts.
  std::shared_ptr<SchemaMessage> parts(std::string cpp_type) {
    auto record = std::make_shared<SchemaMessage>();
    record->cpp_type = std::move(cpp_type);
    record->full_name = record->cpp_type;
    return record;
  }

  // A record that may refer back to itself. Standard-library records are not
  // captured through their private layout (std::filesystem::path holds paths).
  bool may_recur(const clang::CXXRecordDecl *record) const {
    return recursion && record->getQualifiedNameAsString().rfind("std::", 0) != 0;
  }

  bool system_default_specialization(
      const clang::ClassTemplateSpecializationDecl *s) const {
    return context_engine::system_default_specialization(ast, s);
  }

  void collect_fields(const clang::CXXRecordDecl *r, SchemaMessage &out,
                      unsigned depth, std::uint32_t &id, SubobjectWalk &walk,
                      std::unordered_map<std::string, std::pair<std::size_t, std::string>> &owners,
                      const clang::CXXRecordDecl *root) {
    if (!r || !r->hasDefinition() || !error.empty()) {
      return;
    }
    r = r->getDefinition();
    if (r->isUnion()) {
      error =
          "union state layout is unsupported: " + r->getQualifiedNameAsString();
      return;
    }
    for (const auto &base : r->bases()) {
      auto bt = base.getType();
      if (state_marker(bt)) {
        continue;
      }
      auto *br = bt->getAsCXXRecordDecl();
      if (plan() && deferred.empty()) {
        if (!br || !br->hasDefinition())
          deferred = "unsupported state base class";
        else if (!snapshot && base.getAccessSpecifier() != clang::AS_public &&
                 !(base.getAccessSpecifier() == clang::AS_none && r->isStruct()))
          deferred = "non-public state base is unsupported by automatic codec generation";
      }
      // The codec names each base it casts to: one that no name reaches is refused here too.
      if (snapshot && (plan() || all_or_nothing()) && deferred.empty() && br &&
          br->hasDefinition() && base_selected(selection, root, br) && !record_route(br).ok)
        deferred = kUnnamedRecord;
      if (br && br->hasDefinition()) {
        br = br->getDefinition();
        if (walk.take(base, br)) {
          walk.path.push_back(br);
          collect_fields(br, out, depth, id, walk, owners, root);
          walk.path.pop_back();
        }
      }
    }
    const auto qualifier = walk.qualifier();
    // What names the record where two members share a name; spelled once, not for each member.
    const auto owner_name = snapshot && qualifier.empty() ? display_spelling(r) : std::string{};
    unsigned anonymous_unions = 0, anonymous_structs = 0;
    for (const auto *f : r->fields()) {
      if (selection && !selection->includes(root, *f))
        continue;
      if (snapshot && f->isUnnamedBitField())
        continue;
      auto *capture = plan();
      if (!capture && f->isBitField() && !snapshot) {
        error = "bit-field state member unsupported";
        return;
      }
      // Protobuf keeps 19000 to 19999 for itself, so a record has numbers for 18999 members.
      if (id >= google::protobuf::FieldDescriptor::kFirstReservedNumber) {
        error = "record has more members than protobuf field numbers below " +
                std::to_string(google::protobuf::FieldDescriptor::kFirstReservedNumber) +
                " allow: " + r->getQualifiedNameAsString();
        hard_error = true;
        return;
      }
      // A member left out keeps its number, so the codec can skip the same one.
      const auto number = id++;
      auto field_name = f->getNameAsString();
      // The members of an anonymous union are not fields of the record: the union is.
      if (field_name.empty() && f->isAnonymousStructOrUnion()) {
        // A snapshot encodes an anonymous struct as a message of its own, whose members are
        // those of the record around it.
        if (f->getType()->isUnionType())
          field_name = "__anonymous_union_" + std::to_string(anonymous_unions++);
        else if (snapshot)
          field_name = "__anonymous_struct_" + std::to_string(anonymous_structs++);
      }
      auto reason = capture ? omission(*capture, *r, *f) : std::string{};
      SchemaField sf;
      if (reason.empty()) {
        const auto saved_fields = fields, saved_messages = messages;
        sf = describe(f->getType(), field_name, number, depth);
        if (!error.empty()) {
          if (!capture || hard_error)
            return;
          reason = std::move(error);
          error.clear();
          fields = saved_fields;
          messages = saved_messages;
        }
      }
      if (!reason.empty()) {
        leave_out(*capture, *r, qualifier, *f, out, number, std::move(reason));
        continue;
      }
      if (capture)
        capture->described.insert(f);
      if (!append_field(owner_name, qualifier, out, std::move(sf), owners))
        return;
    }
  }

  // A standard value type as the parts its adapter captures; see StandardValue. The codec
  // is standard_value_codec with the helpers of context_codec.hpp.
  void describe_standard(const StandardValue &value, const std::string &name, unsigned depth,
                         SchemaField &out) {
    using Kind = StandardValue::Kind;
    out.cpp_type = value.name;
    if (!value.error.empty()) {
      error = value.error + ": " + name;
      return;
    }
    const unsigned pointer_width = ast.getTypeSize(ast.VoidPtrTy);
    const auto record = [&](std::vector<SchemaField> fields) {
      auto message = parts(value.name);
      message->fields = std::move(fields);
      out.kind = SchemaKind::message;
      out.message = std::move(message);
    };
    switch (value.kind) {
    case Kind::duration: {
      auto count = describe(value.inner, "count", 1, depth + 1);
      if (error.empty())
        record({std::move(count),
                snapshot_scalar("period_num", 2, SchemaKind::signed_integer, 64),
                snapshot_scalar("period_den", 3, SchemaKind::signed_integer, 64)});
      return;
    }
    case Kind::time_point: {
      auto since_epoch = describe(value.inner, "time_since_epoch", 2, depth + 1);
      if (error.empty())
        record({snapshot_scalar("clock", 1, SchemaKind::string, 0), std::move(since_epoch)});
      return;
    }
    case Kind::complex: {
      auto real = describe(value.inner, "real", 1, depth + 1);
      auto imag = describe(value.inner, "imag", 2, depth + 1);
      if (error.empty())
        record({std::move(real), std::move(imag)});
      return;
    }
    case Kind::bitset: {
      // `bytes` holds bit i in bit i % 8 of byte i / 8.
      std::vector<SchemaField> fields{
          snapshot_scalar("size", 1, SchemaKind::unsigned_integer, 64),
          snapshot_scalar("bytes", 2, SchemaKind::bytes, 0)};
      if (value.bits <= 64)
        fields.push_back(snapshot_scalar("value", 3, SchemaKind::unsigned_integer, 64));
      record(std::move(fields));
      return;
    }
    case Kind::atomic:
      if (value.inner->isPointerType()) {
        out.kind = SchemaKind::unsigned_integer;
        out.bit_width = pointer_width;
      } else {
        out = describe(value.inner, name, out.number, depth);
        out.cpp_type = value.name;
      }
      return;
    case Kind::reference_wrapper:
      out.kind = SchemaKind::unsigned_integer;
      out.bit_width = pointer_width;
      return;
    case Kind::function:
      record({snapshot_scalar("empty", 1, SchemaKind::boolean, 1),
              snapshot_scalar("signature", 2, SchemaKind::string, 0),
              snapshot_scalar("target_type", 3, SchemaKind::string, 0)});
      return;
    case Kind::error_code:
      record({snapshot_scalar("value", 1, SchemaKind::signed_integer, 32),
              snapshot_scalar("category", 2, SchemaKind::string, 0),
              snapshot_scalar("category_address", 3, SchemaKind::unsigned_integer, 64)});
      return;
    case Kind::exception_ptr:
      record({snapshot_scalar("null", 1, SchemaKind::boolean, 1)});
      return;
    case Kind::thread_id:
      record({snapshot_scalar("bytes", 1, SchemaKind::bytes, 0),
              snapshot_scalar("is_thread", 2, SchemaKind::boolean, 1)});
      return;
    case Kind::path:
      out.kind = SchemaKind::string;
      return;
    case Kind::none:
      return;
    }
  }

  std::string proto_name(clang::QualType t) {
    if (const auto *r = t->getAsCXXRecordDecl()) {
      return r->getQualifiedNameAsString();
    }
    return canonical(t);
  }

  // The type that an allocator or a deleter record names `pointer`, looked up in the record
  // and its bases as std::allocator_traits and std::unique_ptr look it up; null when it
  // declares none.
  clang::QualType declared_pointer_type(const clang::CXXRecordDecl *record) {
    record = record ? record->getDefinition() : nullptr;
    if (!record)
      return {};
    for (const auto *decl : record->decls()) {
      const auto *type = llvm::dyn_cast<clang::TypeDecl>(decl);
      if (type && !type->isImplicit() && type->getIdentifier() &&
          type->getName() == "pointer") {
        return ast.getTypeDeclType(type);
      }
    }
    for (const auto &base : record->bases()) {
      const auto found = declared_pointer_type(base.getType()->getAsCXXRecordDecl());
      if (!found.isNull())
        return found;
    }
    return {};
  }

  // A type as an error text spells it.
  static std::string spelling(clang::QualType type) {
    return type.isNull() ? std::string("?") : without_std_inline_namespace(canonical(type));
  }

  static std::string unsupported_character(clang::QualType character, const std::string &name) {
    return "unsupported string character type '" + spelling(character) +
           "' (char, wchar_t, char16_t and char32_t are captured): " + name;
  }

  // The field of a string or a view whose traits and allocator are already checked: a plain
  // string for `char`, a record of code units for the wide character types.
  SchemaField string_field(SchemaField out, clang::QualType character, bool view,
                           const std::string &name) {
    const auto unit = string_unit(character);
    if (unit == StringUnit::unsupported) {
      error = unsupported_character(character, name);
      return out;
    }
    if (unit == StringUnit::narrow) {
      out.kind = SchemaKind::string;
      return out;
    }
    if (!payload) {
      error = "wide string state member is unsupported: " + name;
      return out;
    }
    // The code units as stored, with the width and byte order that name them. Matches
    // Codec<std::basic_string<C>> and Codec<std::basic_string_view<C>>.
    auto text = parts(wide_string_spelling(character, view));
    text->fields.push_back(snapshot_scalar("encoding", 1, SchemaKind::string, 0));
    text->fields.push_back(snapshot_scalar("unit_bytes", 2, SchemaKind::unsigned_integer, 64));
    text->fields.push_back(snapshot_scalar("units", 3, SchemaKind::bytes, 0));
    text->fields.push_back(snapshot_scalar("size", 4, SchemaKind::unsigned_integer, 64));
    out.kind = SchemaKind::message;
    out.message = std::move(text);
    return out;
  }

  // A standard container. A retained state or payload takes only the default allocator,
  // comparator, hash and equality predicate; a captured value (`any_policies`) takes any.
  // Fills in `out`, or sets `error`.
  SchemaField describe_container(const StandardContainer &container,
                                 const clang::ClassTemplateSpecializationDecl *s,
                                 SchemaField out, const std::string &name, unsigned depth) {
    const auto tn = std::string(container.name);
    const auto a = arg(s, 0), b = arg(s, 1);
    const bool map = container.shape == ContainerShape::map;
    if (s->getTemplateArgs().size() != container.arguments) {
      error = std::string(map ? "unsupported map specialization: "
                              : "unsupported standard container specialization: ") +
              name;
      return out;
    }
    const auto template_argument = [&](const clang::ClassTemplateSpecializationDecl *owner,
                                       int index) {
      return spec(owner->getTemplateArgs()[static_cast<unsigned>(index)].getAsType());
    };
    // std::allocator of `value`.
    const auto default_allocator = [&](const clang::ClassTemplateSpecializationDecl *owner,
                                       int index, clang::QualType value) {
      const auto *allocator = template_argument(owner, index);
      return allocator && template_name(allocator) == "std::allocator" &&
             system_default_specialization(allocator) &&
             arg(allocator, 0).getCanonicalType() == value.getCanonicalType();
    };
    // std::allocator of std::pair<const key, value>.
    const auto default_pair_allocator = [&](int index) {
      const auto *allocator = template_argument(s, index);
      if (!allocator || template_name(allocator) != "std::allocator" ||
          !system_default_specialization(allocator))
        return false;
      const auto *pair = spec(arg(allocator, 0));
      return pair && template_name(pair) == "std::pair" && system_default_specialization(pair) &&
             pair->getTemplateArgs().size() == 2 && arg(pair, 0).isConstQualified() &&
             arg(pair, 0).getCanonicalType().getUnqualifiedType() ==
                 a.getCanonicalType().getUnqualifiedType() &&
             arg(pair, 1).getCanonicalType() == b.getCanonicalType();
    };
    // A std::less, std::hash or std::equal_to of the key or element.
    const auto default_unary = [&](int index, const char *expected) {
      const auto *specialization = template_argument(s, index);
      return specialization && template_name(specialization) == expected &&
             system_default_specialization(specialization) &&
             arg(specialization, 0).getCanonicalType() == a.getCanonicalType();
    };
    out.kind = container.kind;
    out.repeated = true;
    if (container.shape == ContainerShape::adaptor) {
      // The adaptor is captured as the container it holds, which is its storage as it is.
      const auto *held = template_argument(s, 1);
      const auto *held_container = held ? standard_container(template_name(held)) : nullptr;
      if (!held_container || held_container->shape != ContainerShape::sequence ||
          !(container.containers & container_bit(held_container->kind)) ||
          !system_default_specialization(held) ||
          held->getTemplateArgs().size() != held_container->arguments ||
          arg(held, 0).getCanonicalType() != a.getCanonicalType() ||
          (!any_policies && !default_allocator(held, held_container->allocator, a))) {
        error = "unsupported adaptor container '" + spelling(b) + "': " + name;
        return out;
      }
      out.underlying = held_container->kind;
      out.value = std::make_shared<SchemaField>(describe(a, name + "[]", 1, depth + 1));
      return out;
    }
    if (map) {
      const bool ordered = container.hash == StandardContainer::none;
      if (!any_policies &&
          (ordered ? (!default_unary(container.comparator, "std::less") ||
                      !default_pair_allocator(container.allocator))
                   : (!default_unary(container.hash, "std::hash") ||
                      !default_unary(container.equal, "std::equal_to") ||
                      !default_pair_allocator(container.allocator)))) {
        error = std::string(ordered ? "unsupported map comparator/allocator: "
                                    : "unsupported map hash/equality/allocator: ") +
                name;
        return out;
      }
      auto key_field = describe(a, name + "{key}", 1, depth + 1);
      if (!error.empty())
        return out;
      // A retained payload identifies an entry by a scalar key; a value snapshot only
      // reads the entries back, so it takes any key that can be captured.
      if (!any_map_key && key_field.kind != SchemaKind::boolean &&
          key_field.kind != SchemaKind::signed_integer &&
          key_field.kind != SchemaKind::unsigned_integer &&
          key_field.kind != SchemaKind::enumeration && key_field.kind != SchemaKind::string) {
        // A wide string is named as a reader sees it.
        error = "unsupported map key type '" +
                (wide_string_field(key_field) ? key_field.message->cpp_type : spelling(a)) +
                "' (a retained context value keys a map by an integer, bool, enumeration or "
                "std::string): " + name;
        return out;
      }
      out.key = std::make_shared<SchemaField>(std::move(key_field));
      out.value = std::make_shared<SchemaField>(describe(b, name + "{value}", 2, depth + 1));
      return out;
    }
    // A retained state admits only the standard default allocator, comparator, hash and
    // equality. A captured value is only iterated: no policy is called, so any is admitted.
    if (!any_policies &&
        ((container.allocator != StandardContainer::none &&
          !default_allocator(s, container.allocator, a)) ||
         (container.comparator != StandardContainer::none &&
          !default_unary(container.comparator, "std::less")) ||
         (container.hash != StandardContainer::none &&
          (!default_unary(container.hash, "std::hash") ||
           !default_unary(container.equal, "std::equal_to"))))) {
      error = container.allocator != StandardContainer::none &&
                      !default_allocator(s, container.allocator, a)
                  ? "unsupported container allocator: " + name
                  : "unsupported comparator/hash/equality specialization: " + name;
      return out;
    }
    if (container.kind == SchemaKind::array &&
        s->getTemplateArgs()[1].getKind() == clang::TemplateArgument::Integral)
      out.fixed_count = s->getTemplateArgs()[1].getAsIntegral().getZExtValue();
    auto element = describe(a, name + "[]", 1, depth + 1);
    if (!error.empty())
      return out;
    // The hash of a standard string is the standard one.
    if (!any_policies && container.hash != StandardContainer::none &&
        element.kind == SchemaKind::message && !wide_string_field(element)) {
      error = tn.substr(5) + " custom element hash is unsupported: " + name;
      return out;
    }
    out.value = std::make_shared<SchemaField>(std::move(element));
    return out;
  }

  SchemaField describe(clang::QualType t, const std::string &name,
                       std::uint32_t number, unsigned depth) {
    SchemaField out;
    out.name = name;
    out.cpp_type = canonical(t);
    out.number = number;
    if (depth > limits.depth) {
      // The root is level 1 and depth 0, and the scalar at the bottom is a level too.
      error = snapshot ? "schema nesting limit exceeded: a snapshot carries at most " +
                             std::to_string(limits.depth + 1) + " nested levels"
                       : "schema nesting limit exceeded";
      hard_error = true;
      return out;
    }
    if (t->isBooleanType()) {
      out.kind = SchemaKind::boolean;
      out.bit_width = 1;
      return out;
    }
    if (t->isEnumeralType()) {
      out.kind = SchemaKind::enumeration;
      out.enum_name = proto_name(t);
      const auto width = ast.getTypeSize(t);
      if (width > 64) {
        error = "enumeration wider than 64 bits is unsupported: " + name;
        return out;
      }
      out.enum_unsigned = t->isUnsignedIntegerOrEnumerationType();
      // What decides the form is what the object can hold, not only what is named: an
      // underlying type wider than 32 bits stores values no protobuf enum number can.
      out.enum_wide = width > 32;
      if (const auto *e = t->getAs<clang::EnumType>()->getDecl()) {
        for (const auto *v : e->enumerators()) {
          const auto &initial = v->getInitVal();
          const auto value = initial.isUnsigned()
                                 ? static_cast<std::int64_t>(initial.getZExtValue())
                                 : initial.getSExtValue();
          if (initial.isUnsigned() ? initial.getZExtValue() > INT32_MAX
                                   : (value < INT32_MIN || value > INT32_MAX))
            out.enum_wide = true;
          out.enum_values.emplace_back(v->getNameAsString(), value);
        }
        // The name a reader sees; a narrow enumeration's only keys its protobuf enum. One
        // declared in a record with no plain name keeps the structured name of its scope.
        if (out.enum_wide && !mentions_unnamable(t)) {
          const auto *alias = e->getIdentifier() ? nullptr : e->getTypedefNameForAnonDecl();
          out.enum_name = alias ? alias->getQualifiedNameAsString()
                                : e->getQualifiedNameAsString();
        }
      }
      if (out.enum_wide)
        out.bit_width = width;
      return out;
    }
    if (t->isIntegerType()) {
      if (snapshot && t->isBitIntType()) {
        error = "bit-precise integer is unsupported in a snapshot: " + name;
        return out;
      }
      const auto width = ast.getTypeSize(t);
      if (width > 64) {
        const bool is_unsigned = t->isSpecificBuiltinType(clang::BuiltinType::UInt128);
        if (!is_unsigned && !t->isSpecificBuiltinType(clang::BuiltinType::Int128)) {
          error = "unsupported integer width (" + std::to_string(width) + " bits): " + name;
          return out;
        }
        // Two 64-bit halves, value = high * 2^64 + low. The high half carries the sign.
        // Matches Codec<__int128> and Codec<unsigned __int128>.
        auto halves = parts(is_unsigned ? "unsigned __int128" : "__int128");
        halves->fields.push_back(snapshot_scalar("low", 1, SchemaKind::unsigned_integer, 64));
        halves->fields.push_back(snapshot_scalar(
            "high", 2, is_unsigned ? SchemaKind::unsigned_integer : SchemaKind::signed_integer,
            64));
        out.kind = SchemaKind::message;
        out.message = std::move(halves);
        return out;
      }
      out.kind = t->isUnsignedIntegerType() ? SchemaKind::unsigned_integer
                                            : SchemaKind::signed_integer;
      out.bit_width = width;
      return out;
    }
    if (t->isSpecificBuiltinType(clang::BuiltinType::Float)) {
      out.kind = SchemaKind::float32;
      return out;
    }
    if (t->isSpecificBuiltinType(clang::BuiltinType::Double)) {
      out.kind = SchemaKind::float64;
      return out;
    }
    if (payload && t->isSpecificBuiltinType(clang::BuiltinType::LongDouble)) {
      const auto &format = ast.getFloatTypeSemantics(t);
      if (&format != &llvm::APFloat::x87DoubleExtended() &&
          &format != &llvm::APFloat::IEEEquad() && &format != &llvm::APFloat::IEEEdouble() &&
          &format != &llvm::APFloat::PPCDoubleDouble()) {
        error = "unsupported long double format: " + name;
        return out;
      }
      // The value's bytes in the named format, least significant first, without the
      // padding of its storage. Matches Codec<long double>.
      auto value = parts("long double");
      value->fields.push_back(snapshot_scalar("format", 1, SchemaKind::string, 0));
      value->fields.push_back(snapshot_scalar("bytes", 2, SchemaKind::bytes, 0));
      out.kind = SchemaKind::message;
      out.message = std::move(value);
      return out;
    }
    if (payload && t->isNullPtrType()) {
      // Matches Codec<std::nullptr_t>.
      auto marker = parts("std::nullptr_t");
      marker->fields.push_back(snapshot_scalar("null", 1, SchemaKind::boolean, 1));
      out.kind = SchemaKind::message;
      out.message = std::move(marker);
      return out;
    }
    if (payload && t->isMemberPointerType()) {
      if (!ast.getTargetInfo().getCXXABI().isItaniumFamily()) {
        error = "member pointer capture requires the Itanium C++ ABI: " + name;
        return out;
      }
      // The parts the ABI gives a member pointer, never an address to follow. Matches
      // Codec<M C::*>.
      auto pointer = parts(member_pointer_spelling(ast, t));
      pointer->fields.push_back(snapshot_scalar("abi", 1, SchemaKind::string, 0));
      pointer->fields.push_back(snapshot_scalar("null", 2, SchemaKind::boolean, 1));
      if (t->isMemberFunctionPointerType()) {
        pointer->fields.push_back(snapshot_scalar("is_virtual", 3, SchemaKind::boolean, 1));
        pointer->fields.push_back(
            snapshot_scalar("address", 4, SchemaKind::unsigned_integer, 64));
        pointer->fields.push_back(
            snapshot_scalar("vtable_offset", 5, SchemaKind::unsigned_integer, 64));
        pointer->fields.push_back(
            snapshot_scalar("this_adjustment", 6, SchemaKind::signed_integer, 64));
      } else {
        pointer->fields.push_back(snapshot_scalar("offset", 3, SchemaKind::signed_integer, 64));
      }
      out.kind = SchemaKind::message;
      out.message = std::move(pointer);
      return out;
    }
    if (snapshot && (t->isPointerType() || t->isReferenceType())) {
      // A reference member is captured as the address it stores.
      out.kind = SchemaKind::unsigned_integer;
      out.bit_width = ast.getTypeSize(ast.VoidPtrTy);
      return out;
    }
    if (snapshot) {
      if (const auto *array = ast.getAsConstantArrayType(t)) {
        out.kind = SchemaKind::array;
        out.repeated = true;
        out.fixed_count = array->getSize().getLimitedValue();
        out.value = std::make_shared<SchemaField>(
            describe(array->getElementType(), name + "[]", 1, depth + 1));
        return out;
      }
    }
    if (t->isMemberPointerType()) {
      error = "unsupported member-pointer field: " + name;
      return out;
    }
    if (t->isPointerType() || t->isReferenceType()) {
      error = "unsupported pointer/reference field: " + name;
      return out;
    }
    auto *s = spec(t);
    const auto tn = template_name(s);
    if (s && tn.rfind("std::", 0) == 0 && !system_default_specialization(s)) {
      error =
          "user-defined standard-library specialization is unsupported: " + tn;
      return out;
    }
    if (payload) {
      if (const auto standard = standard_value_of(t)) {
        describe_standard(standard, name, depth, out);
        return out;
      }
    }
    if (snapshot && (owning_snapshot_pointer(tn) || tn == "std::weak_ptr" ||
                     tn == "std::variant")) {
      auto record = std::make_shared<SchemaMessage>();
      record->cpp_type = out.cpp_type;
      record->full_name = record->cpp_type;
      const auto add_optional = [&](clang::QualType type, std::string field) {
        SchemaField optional;
        optional.name = std::move(field);
        optional.number = record->fields.size() + 1;
        optional.kind = SchemaKind::optional;
        optional.optional = true;
        optional.value = std::make_shared<SchemaField>(
            describe(type, optional.name, 1, depth + 1));
        record->fields.push_back(std::move(optional));
      };
      if (tn == "std::variant") {
        record->fields.push_back(snapshot_scalar("index", 1, SchemaKind::unsigned_integer, 64));
        for (const auto &element : s->getTemplateArgs()[0].pack_elements()) {
          if (!error.empty())
            break;
          add_optional(element.getAsType(),
                       "alternative_" + std::to_string(record->fields.size() - 1));
        }
      } else if (tn == "std::weak_ptr") {
        record->fields.push_back(snapshot_scalar("expired", 1, SchemaKind::boolean, 1));
      } else {
        if (tn == "std::unique_ptr" && !any_policies) {
          const auto *deleter = spec(arg(s, 1));
          if (template_name(deleter) != "std::default_delete" ||
              !system_default_specialization(deleter) ||
              arg(deleter, 0).getCanonicalType() != arg(s, 0).getCanonicalType()) {
            error = "smart pointer snapshot requires std::default_delete: " + name;
            return out;
          }
        } else if (tn == "std::unique_ptr") {
          // A captured pointer is read, never released, so no deleter is called and any
          // deleter is admitted: a class, a reference to one or a function pointer. Only a
          // deleter that changes the stored pointer type is out, because the capture reads
          // an ordinary pointer to the owned type.
          const auto owned = arg(s, 0);
          const auto *array = ast.getAsArrayType(owned);
          const auto element = array ? array->getElementType() : owned;
          const auto deleter = arg(s, 1);
          const auto stored = declared_pointer_type(
              deleter.isNull() ? nullptr : deleter.getNonReferenceType()->getAsCXXRecordDecl());
          if (!stored.isNull() &&
              stored.getCanonicalType() != ast.getPointerType(element).getCanonicalType()) {
            error = "std::unique_ptr deleter '" + spelling(deleter) +
                    "' stores the pointer type '" + spelling(stored) +
                    "' (only an ordinary pointer to the owned type is captured): " + name;
            return out;
          }
        }
        record->fields.push_back(snapshot_scalar("address", 1, SchemaKind::unsigned_integer, 64));
        if (snapshot_pointee(arg(s, 0)))
          add_optional(arg(s, 0), "value");
        record->fields.push_back(snapshot_scalar("suppressed", 3, SchemaKind::boolean, 1));
        // Why an owned object has no copy here: "alias", "cycle" or the limit
        // that left it out (encode_snapshot_pointer in context_codec.hpp).
        record->fields.push_back(snapshot_scalar("omitted", 4, SchemaKind::string, 0));
      }
      out.kind = SchemaKind::message;
      out.message = std::move(record);
      return out;
    }
    if ((snapshot || payload) && tn.empty()) {
      const auto *record = t->getAsCXXRecordDecl();
      const auto standard = record ? without_std_inline_namespace(record->getQualifiedNameAsString())
                                   : std::string{};
      if ((standard == "std::monostate" || standard == "std::any") &&
          physical_standard_library_header(ast, record->getLocation())) {
        auto message = std::make_shared<SchemaMessage>();
        message->cpp_type = out.cpp_type;
        message->full_name = message->cpp_type;
        if (standard == "std::any") {
          // Matches the tagged payload encoded by Codec<std::any>.
          message->fields.push_back(snapshot_scalar("kind", 1, SchemaKind::string, 0));
          const auto add_optional = [&](const char *name, std::uint32_t number,
                                        SchemaKind kind, unsigned width) {
            SchemaField field;
            field.name = name;
            field.number = number;
            field.kind = SchemaKind::optional;
            field.optional = true;
            field.value = std::make_shared<SchemaField>(
                snapshot_scalar(name, 1, kind, width));
            message->fields.push_back(std::move(field));
          };
          add_optional("int_value", 2, SchemaKind::signed_integer, 32);
          add_optional("bool_value", 3, SchemaKind::boolean, 1);
          add_optional("string_value", 4, SchemaKind::string, 0);
          add_optional("type_name", 5, SchemaKind::string, 0);
          // The arithmetic payloads other than int and bool; `kind` names the type.
          add_optional("signed_value", 6, SchemaKind::signed_integer, 64);
          add_optional("unsigned_value", 7, SchemaKind::unsigned_integer, 64);
          add_optional("float_value", 8, SchemaKind::float64, 0);
        }
        out.kind = SchemaKind::message;
        out.message = std::move(message);
        return out;
      }
    }
    if (snapshot && (tn == "std::pair" || tn == "std::tuple")) {
      auto record = std::make_shared<SchemaMessage>();
      record->cpp_type = out.cpp_type;
      record->full_name = record->cpp_type;
      const auto add = [&](clang::QualType type, const std::string &field) {
        record->fields.push_back(describe(type, field, record->fields.size() + 1,
                                          depth + 1));
      };
      if (tn == "std::pair") {
        add(arg(s, 0), "first");
        add(arg(s, 1), "second");
      } else {
        for (const auto &element : s->getTemplateArgs()[0].pack_elements())
          add(element.getAsType(), "item_" + std::to_string(record->fields.size()));
      }
      out.kind = SchemaKind::message;
      out.message = std::move(record);
      return out;
    }
    if (tn == "std::basic_string_view") {
      if (!snapshot && !borrowed_views) {
        error = "unsupported shared state member " + name +
                ": std::string_view refers to borrowed storage";
        return out;
      }
      const auto *traits = spec(arg(s, 1));
      if (!traits || template_name(traits) != "std::char_traits" ||
          !system_default_specialization(traits)) {
        error = "unsupported string_view traits (only std::char_traits is captured): " + name;
        return out;
      }
      return string_field(std::move(out), arg(s, 0), true, name);
    }
    if (tn == "std::basic_string") {
      if (s->getTemplateArgs().size() != 3) {
        error = "unsupported string specialization: " + name;
        return out;
      }
      const auto character = arg(s, 0);
      if (string_unit(character) == StringUnit::unsupported) {
        error = unsupported_character(character, name);
        return out;
      }
      const auto *traits = spec(arg(s, 1));
      if (!traits || template_name(traits) != "std::char_traits" ||
          !system_default_specialization(traits)) {
        error = "unsupported string traits '" + spelling(arg(s, 1)) +
                "' (only std::char_traits is captured): " + name;
        return out;
      }
      const auto *allocator = spec(arg(s, 2));
      if (!any_policies && (!allocator || template_name(allocator) != "std::allocator" ||
                       !system_default_specialization(allocator))) {
        error = "unsupported string allocator '" + spelling(arg(s, 2)) +
                "' (only std::allocator is captured): " + name;
        return out;
      }
      // A captured string is only read, so the allocator is never called and any allocator
      // is admitted. The characters are read through an ordinary pointer, though.
      if (any_policies) {
        // The allocator need not be a class template specialization: take its record from
        // the type argument.
        const auto allocator_type = arg(s, 2);
        const auto stored = declared_pointer_type(
            allocator_type.isNull() ? nullptr : allocator_type->getAsCXXRecordDecl());
        if (!stored.isNull() && !stored.getCanonicalType()->isPointerType()) {
          error = "unsupported string allocator '" + spelling(arg(s, 2)) +
                  "': it stores the pointer type '" + spelling(stored) +
                  "', and the characters are read only through an ordinary pointer: " + name;
          return out;
        }
      }
      return string_field(std::move(out), character, false, name);
    }
    if (s) {
      if (tn == "std::optional") {
        out.kind = SchemaKind::optional;
        out.optional = true;
        out.value =
            std::make_shared<SchemaField>(describe(arg(s, 0), name, 1, depth + 1));
        return out;
      }
      if (const auto *container = standard_container(tn)) {
        if (container->payload_only && !payload) {
          error = "unsupported shared state member " + name + ": " + tn +
                  " is captured in value snapshots and context payloads only";
          return out;
        }
        return describe_container(*container, s, std::move(out), name, depth);
      }
      if (tn.rfind("std::", 0) == 0) {
        error = "unsupported standard type/specialization: " + tn;
        return out;
      }
    }
    auto *r = t->getAsCXXRecordDecl();
    if (!r || !r->hasDefinition()) {
      // An unnamed type is named without the file and line that declare it.
      clang::PrintingPolicy policy(ast.getLangOpts());
      policy.AnonymousTagLocations = false;
      error = std::string(r ? "incomplete type '" : "unsupported field type '") +
              (r ? canonical(t) : t.getCanonicalType().getAsString(policy)) + "': " + name;
      return out;
    }
    const auto record_name = r->getQualifiedNameAsString();
    if (plan() && record_name.rfind("std::", 0) == 0) {
      // The codec generator emits nothing for a standard record, so the value
      // could not be encoded. Walk it as the all-or-nothing capture does first:
      // that reports what is really wrong with it, such as a union.
      // The walk only looks for a reason: a limit it meets is not the value's.
      const bool outer = strict, outer_hard = hard_error;
      const auto saved_fields = fields, saved_messages = messages;
      strict = true;
      (void)message(r->getDefinition(), depth + 1);
      strict = outer;
      const bool limit = hard_error;
      fields = saved_fields;
      messages = saved_messages;
      hard_error = outer_hard;
      if (limit || error.empty())
        error = "unsupported standard type: " + without_std_inline_namespace(record_name);
      return out;
    }
    if (all_or_nothing() && record_name.rfind("std::", 0) == 0 &&
        (snapshot || (record_name != "std::monostate" && record_name != "std::any"))) {
      // The same holds without a plan: a standard record that nothing is wrong with
      // would pass here and then fail to compile as a generated codec.
      (void)message(r->getDefinition(), depth + 1);
      if (error.empty())
        error = "unsupported standard type: " + without_std_inline_namespace(record_name);
      return out;
    }
    out.kind = SchemaKind::message;
    r = r->getDefinition();
    if (payload && r->isUnion()) {
      // Which member is active is not stored in a union, so none is read: the object
      // representation is kept whole. Matches encode_union.
      auto opaque = parts(union_spelling(r));
      opaque->fields.push_back(snapshot_scalar("bytes", 1, SchemaKind::bytes, 0));
      opaque->fields.push_back(snapshot_scalar("size", 2, SchemaKind::unsigned_integer, 64));
      opaque->fields.push_back(snapshot_scalar("active_member", 3, SchemaKind::string, 0));
      opaque->fields.push_back(snapshot_scalar("alternatives", 4, SchemaKind::string, 0));
      out.message = std::move(opaque);
      return out;
    }
    if (const auto open = active.find(r); open != active.end() && may_recur(r)) {
      // The record contains itself: refer back to the message being described
      // instead of describing it again.
      out.recursive = open->second;
      return out;
    }
    out.message = message(r, depth + 1);
    return out;
  }

  std::shared_ptr<const SchemaMessage> message(const clang::CXXRecordDecl *r,
                                               unsigned depth) {
    auto result = std::make_shared<SchemaMessage>();
    result->cpp_type = display_spelling(r);
    result->full_name = result->cpp_type;
    if (auto i = cache.find(r); i != cache.end()) {
      return i->second;
    }
    if (active.count(r)) {
      error =
          "recursive/cyclic state schema is unsupported: " + result->cpp_type;
      return result;
    }
    if (++messages > limits.messages) {
      error = "schema message limit exceeded";
      hard_error = true;
      return result;
    }
    active.emplace(r, result);
    auto outer_deferred = std::move(deferred);
    deferred.clear();
    if (plan() || all_or_nothing()) {
      // What the codec generator would reject for this record; reported only
      // when the walk finds nothing wrong first.
      // A snapshot reaches an unnamed record through the member that declares it, where
      // generated code can; the record must be one the code generator can name.
      // A standard record is judged by its own reason when it is unsupported anyway.
      if (snapshot ? !r->isInStdNamespace() && !record_route(r).ok
                   : r->getDeclName().isEmpty() && !r->getTypedefNameForAnonDecl())
        deferred = kUnnamedRecord;
      else if (plan() && r->getDescribedClassTemplate())
        deferred = "anonymous or primary-template state class cannot receive an "
                   "automatic codec";
    }
    std::uint32_t id = 1;
    SubobjectWalk walk(r);
    std::unordered_map<std::string, std::pair<std::size_t, std::string>> owners;
    collect_fields(r, *result, depth, id, walk, owners, r);
    if (error.empty() && !deferred.empty())
      error = std::move(deferred);
    deferred = std::move(outer_deferred);
    if (error.empty())
      name_unavailable(*result);
    active.erase(r);
    // A record that failed is not cached: a later member of its type must fail too.
    if (error.empty())
      cache.emplace(r, result);
    return result;
  }
};

std::string ident(std::string_view text) {
  std::uint64_t h = 1469598103934665603ULL;
  for (unsigned char c : text) {
    h ^= c;
    h *= 1099511628211ULL;
  }
  std::ostringstream out;
  out << "M_" << std::hex << h;
  return out.str();
}

struct DescriptorEmitter {
  FP &file;
  bool snapshot = false;
  std::unordered_set<std::string> emitted_messages, emitted_enums;

  std::string full(std::string_view n) {
    return "." + file.package() + "." + std::string(n);
  }

  std::string message_name(std::string_view cpp) { return ident(cpp); }

  void role(FD *, const std::string &) {}

  void enum_def(const SchemaField &f) {
    const auto name = ident(f.enum_name);
    if (!emitted_enums.insert(name).second) {
      return;
    }
    auto *e = file.add_enum_type();
    e->set_name(name);
    if (f.enum_values.empty()) {
      auto *v = e->add_value();
      v->set_name("UNSPECIFIED");
      v->set_number(0);
      return;
    }
    e->mutable_options()->set_allow_alias(true);
    if (std::none_of(f.enum_values.begin(), f.enum_values.end(),
                     [](const auto &v) { return v.second == 0; })) {
      auto *x = e->add_value();
      x->set_name("UNSPECIFIED");
      x->set_number(0);
    }
    for (const auto &[n, v] : f.enum_values) {
      auto *x = e->add_value();
      std::string value_name = name + "_" + n;
      for (auto &c : value_name) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_') {
          c = '_';
        }
      }
      x->set_name(std::move(value_name));
      x->set_number(static_cast<std::int32_t>(v));
    }
  }

  // See kEnumTypeOption.
  static void describe_wide_enum(const SchemaField &f, FD *out) {
    auto *unknown = out->mutable_options()->mutable_unknown_fields();
    unknown->AddLengthDelimited(kEnumTypeOption, f.enum_name);
    for (const auto &[name, value] : f.enum_values)
      unknown->AddLengthDelimited(
          kEnumeratorOption,
          name + "=" + (f.enum_unsigned ? std::to_string(static_cast<std::uint64_t>(value))
                                        : std::to_string(value)));
  }

  std::string type(const SchemaField &f, const std::string &path) {
    switch (f.kind) {
    case SchemaKind::boolean:
      return "bool";
    case SchemaKind::signed_integer:
      return f.bit_width <= 32 ? "sint32" : "sint64";
    case SchemaKind::unsigned_integer:
      return f.bit_width <= 32 ? "uint32" : "uint64";
    case SchemaKind::float32:
      return "float";
    case SchemaKind::float64:
      return "double";
    case SchemaKind::string:
      return "string";
    case SchemaKind::bytes:
      return "bytes";
    case SchemaKind::enumeration:
      // The codec writes an enumeration as the varint of its sign-extended value, which
      // is the encoding of int64 and of the unsigned types, not sint64's ZigZag.
      if (f.enum_wide)
        return f.enum_unsigned ? (f.bit_width <= 32 ? "uint32" : "uint64") : "int64";
      enum_def(f);
      return "enum:" + full(ident(f.enum_name));
    case SchemaKind::message: {
      // A message is emitted once by name, so a record that contains itself
      // names its own descriptor.
      const auto record = f.record();
      emit(*record);
      return full(message_name(record->cpp_type));
    }
    case SchemaKind::optional: {
      const auto n = ident(path + "_optional");
      if (emitted_messages.insert(n).second) {
        auto *m = file.add_message_type();
        m->set_name(n);
        auto *x = m->add_field();
        x->set_name("value");
        x->set_number(1);
        x->set_label(f.value->repeated ? FD::LABEL_REPEATED
                                       : FD::LABEL_OPTIONAL);
        set_type(*f.value, path + "_value", x);
        role(x, "optional_value");
      }
      return full(n);
    }
    default:
      break;
    }
    if (const auto *container = standard_container(f.kind)) {
      if (container->shape == ContainerShape::map) {
        // A repeated message, not a protobuf map: a multimap keeps its duplicate keys.
        const auto n = ident(path + "_entry");
        if (emitted_messages.insert(n).second) {
          auto *m = file.add_message_type();
          m->set_name(n);
          auto *k = m->add_field();
          k->set_name("key");
          k->set_number(1);
          k->set_label(FD::LABEL_OPTIONAL);
          if (f.key->repeated) {
            // A container key is one field: a message that holds the elements, as for a
            // container inside a container.
            k->set_type(FD::TYPE_MESSAGE);
            k->set_type_name(full(container_wrapper(*f.key, path + "_key")));
          } else {
            set_type(*f.key, path + "_key", k);
          }
          auto *v = m->add_field();
          v->set_name("value");
          v->set_number(2);
          v->set_label(f.value->repeated ? FD::LABEL_REPEATED : FD::LABEL_OPTIONAL);
          set_type(*f.value, path + "_value", v);
        }
        return full(n);
      }
      if (f.value && standard_container(f.value->kind))
        return full(container_wrapper(*f.value, path + "_nested"));
      return type(*f.value, path + "_element");
    }
    return "bytes";
  }

  std::string container_wrapper(const SchemaField &container,
                                const std::string &path) {
    const auto name = ident(path + "_container");
    if (emitted_messages.insert(name).second) {
      auto *m = file.add_message_type();
      m->set_name(name);
      auto *x = m->add_field();
      x->set_name("items");
      x->set_number(1);
      x->set_label(FD::LABEL_REPEATED);
      set_type(container, path + "_items", x);
      role(x, "nested_container_items");
    }
    return name;
  }

  void set_type(const SchemaField &f, const std::string &path, FD *out) {
    const auto t = type(f, path);
    if (f.kind == SchemaKind::enumeration && f.enum_wide)
      describe_wide_enum(f, out);
    if (t == "bool") {
      out->set_type(FD::TYPE_BOOL);
    } else if (t == "sint32") {
      out->set_type(FD::TYPE_SINT32);
    } else if (t == "sint64") {
      out->set_type(FD::TYPE_SINT64);
    } else if (t == "int64") {
      out->set_type(FD::TYPE_INT64);
    } else if (t == "uint32") {
      out->set_type(FD::TYPE_UINT32);
    } else if (t == "uint64") {
      out->set_type(FD::TYPE_UINT64);
    } else if (t == "float") {
      out->set_type(FD::TYPE_FLOAT);
    } else if (t == "double") {
      out->set_type(FD::TYPE_DOUBLE);
    } else if (t == "string") {
      out->set_type(FD::TYPE_STRING);
    } else if (t.rfind("enum:", 0) == 0) {
      out->set_type(FD::TYPE_ENUM);
      out->set_type_name(t.substr(5));
    } else if (!t.empty() && t[0] == '.') {
      out->set_type(FD::TYPE_MESSAGE);
      out->set_type_name(t);
    } else {
      out->set_type(FD::TYPE_BYTES);
    }
  }

  void emit(const SchemaMessage &m) {
    const auto name = message_name(m.cpp_type);
    if (!emitted_messages.insert(name).second) {
      return;
    }
    auto *out = file.add_message_type();
    out->set_name(name);
    // Protobuf rejects two fields whose names are equal once lowercased and stripped of
    // underscores (their JSON names conflict), so a snapshot field keeps its own name only
    // when it is alone in that sense.
    const auto json_key = [](const std::string &field_name) {
      std::string key;
      for (const unsigned char c : field_name)
        if (c != '_')
          key += static_cast<char>(std::tolower(c));
      return key;
    };
    std::unordered_map<std::string, std::size_t> json_keys;
    if (snapshot)
      for (const auto &f : m.fields)
        ++json_keys[json_key(f.name)];
    for (const auto &f : m.fields) {
      auto *x = out->add_field();
      const bool simple =
          !f.name.empty() &&
          std::all_of(
              f.name.begin(), f.name.end(),
              [](unsigned char c) { return std::isalnum(c) || c == '_'; }) &&
          !std::isdigit(static_cast<unsigned char>(f.name.front()));
      // A snapshot name that looks like a generated one would collide with it.
      const bool own_name =
          simple &&
          (!snapshot ||
           (json_keys[json_key(f.name)] == 1 &&
            !(f.name.rfind("field_", 0) == 0 && f.name.size() > 6 &&
              std::all_of(f.name.begin() + 6, f.name.end(),
                          [](unsigned char c) { return std::isdigit(c); }))));
      x->set_name(own_name ? f.name : "field_" + std::to_string(f.number));
      if (!own_name)
        x->set_json_name(f.name);
      x->set_number(f.number);
      x->set_label(f.repeated ? FD::LABEL_REPEATED : FD::LABEL_OPTIONAL);
      set_type(f, m.cpp_type + "." + f.name, x);
      if (const auto text = container_role(f); !text.empty())
        role(x, text);
    }
  }
};
} // namespace

namespace {
std::size_t
schema_tree_bytes(const std::shared_ptr<const SchemaMessage> &root) {
  std::unordered_set<const SchemaMessage *> messages;
  std::unordered_set<const SchemaField *> fields;
  std::size_t total = 0;
  std::function<void(const SchemaMessage *)> visit_message;
  std::function<void(const SchemaField *)> visit_field;
  visit_field = [&](const SchemaField *f) {
    if (!f || !fields.insert(f).second) {
      return;
    }
    total +=
        sizeof(SchemaField) + f->name.size() + f->cpp_type.size() +
        f->enum_name.size() +
        f->enum_values.size() * sizeof(std::pair<std::string, std::int64_t>);
    for (const auto &v : f->enum_values) {
      total += v.first.size();
    }
    visit_message(f->message.get());
    visit_field(f->key.get());
    visit_field(f->value.get());
  };
  visit_message = [&](const SchemaMessage *m) {
    if (!m || !messages.insert(m).second) {
      return;
    }
    total += sizeof(SchemaMessage) + m->cpp_type.size() + m->full_name.size();
    for (const auto &f : m->fields) {
      visit_field(&f);
    }
    for (const auto &item : m->unavailable) {
      total += sizeof(SchemaUnavailable) + item.name.size() +
               item.cpp_type.size() + item.reason.size() + item.owner.size();
    }
  };
  visit_message(root.get());
  return total;
}
} // namespace

namespace {
void hash_length_prefixed(std::uint64_t &hash, std::string_view value) {
  const auto size = static_cast<std::uint64_t>(value.size());
  for (unsigned i = 0; i < 8; ++i) {
    hash ^= static_cast<unsigned char>(size >> (i * 8));
    hash *= 1099511628211ULL;
  }
  for (const unsigned char byte : value) {
    hash ^= byte;
    hash *= 1099511628211ULL;
  }
}
} // namespace

namespace {
// Container roles are keyed by the path of field numbers from the root. A
// record that contains itself has no longest path, so its roles are listed
// once, under the path of its outermost occurrence: the walk stops where it
// meets a message that is already open on the path, and a reader that meets
// the message again continues from the path of the open one.
bool collect_container_roles(const SchemaMessage &root, std::vector<std::string> &roles,
                             std::string &error, std::size_t max_roles) {
  std::unordered_set<std::string> open;
  std::function<void(const SchemaField &, const std::string &)> collect_roles;
  std::function<void(const SchemaMessage &, const std::string &)>
      collect_message;
  collect_message = [&](const SchemaMessage &m, const std::string &prefix) {
    if (!error.empty() || !open.insert(m.cpp_type).second)
      return;
    for (const auto &field : m.fields) {
      const auto path = prefix.empty()
                            ? std::to_string(field.number)
                            : prefix + "." + std::to_string(field.number);
      collect_roles(field, path);
    }
    open.erase(m.cpp_type);
  };
  collect_roles = [&](const SchemaField &field, const std::string &path) {
    if (!error.empty())
      return;
    const auto role = container_role(field);
    if (!role.empty()) {
      roles.push_back(path + "=" + role);
      if (roles.size() > max_roles) {
        error = "container role count exceeds limit";
        return;
      }
    }
    if (const auto record = field.record()) {
      collect_message(*record, path);
    }
    if (field.value) {
      collect_roles(*field.value, path + "/value");
    }
    if (field.key) {
      collect_roles(*field.key, path + "/key");
    }
  };
  collect_message(root, "");
  if (!error.empty())
    return false;
  std::sort(roles.begin(), roles.end());
  if (std::adjacent_find(roles.begin(), roles.end()) != roles.end()) {
    error = "duplicate generated container role";
    return false;
  }
  return true;
}
} // namespace

std::string compute_schema_revision_id(std::string_view descriptor_bytes,
                                       const StateFamilyKey& family, std::string_view root_type,
                                       ::tracer::compat::span<const std::string> container_roles) {
  std::uint64_t hash = 1469598103934665603ULL;
  hash_length_prefixed(hash, "clang-tracer-context-schema-revision-v1");
  hash_length_prefixed(hash, descriptor_bytes);
  hash_length_prefixed(
      hash, std::string_view(
                reinterpret_cast<const char *>(family.source_lineage_id.data()),
                family.source_lineage_id.size()));
  hash_length_prefixed(hash, family.cpp_state_type);
  hash_length_prefixed(hash, family.cpp_scope_type);
  hash_length_prefixed(hash, root_type);
  hash_length_prefixed(hash, std::to_string(container_roles.size()));
  for (const auto &role : container_roles) {
    hash_length_prefixed(hash, role);
  }
  std::ostringstream identity;
  identity << std::hex << hash;
  return identity.str();
}

SchemaRecord::SchemaRecord(StateFamilyKey f, std::string root, std::string rev,
                           std::string desc,
                           std::shared_ptr<const SchemaMessage> m,
                           std::vector<std::string> roles)
    : family(std::move(f)), root_type(std::move(root)),
      revision_id(std::move(rev)), descriptor_set(std::move(desc)),
      container_roles(std::move(roles)), root(std::move(m)),
      accounted_bytes(
          sizeof(SchemaRecord) + descriptor_set.size() +
          family.cpp_state_type.size() + family.cpp_scope_type.size() +
          root_type.size() + revision_id.size() + sizeof(StateFamilyKey) +
          schema_tree_bytes(this->root) +
          std::accumulate(container_roles.begin(), container_roles.end(),
                          std::size_t{},
                          [](auto n, const auto &s) { return n + s.size(); })) {
}

// `payloads` are the types captured that are not state records: a standard value type among
// them, or inside one of them, needs its codec although no record holds it.
static CodecSourceResult
render_codec_sources(::tracer::compat::span<const clang::CXXRecordDecl* const> roots,
                     ::tracer::compat::span<const clang::QualType> payloads,
                     CodecAccess access_policy, const SnapshotFieldSelection &selection,
                     SchemaRecursion recursion) {
  const bool snapshot = access_policy == CodecAccess::snapshot_members;
  CodecSourceResult result;
  std::vector<const clang::CXXRecordDecl *> records, unions;
  std::vector<StandardValue> standard_values;
  std::unordered_set<std::string> standard_done;
  std::unordered_set<const clang::CXXRecordDecl *> done, active;
  std::function<void(clang::QualType)> gather_type;
  std::function<void(const clang::CXXRecordDecl *)> gather_record;
  gather_type = [&](clang::QualType t) {
    if (snapshot) {
      if (const auto *array = t->getAsArrayTypeUnsafe()) {
        gather_type(array->getElementType());
        return;
      }
    }
    if (const auto standard = standard_value_of(t)) {
      // One codec for each type, after the codec of the duration a time point holds.
      if (standard.error.empty() && standard_done.insert(standard.spelling).second) {
        if (standard.kind == StandardValue::Kind::time_point)
          gather_type(standard.inner);
        standard_values.push_back(standard);
      }
      return;
    }
    if (auto *s = spec(t)) {
      auto n = template_name(s);
      if (n == "std::optional") {
        gather_type(arg(s, 0));
        return;
      }
      // An element, or a key and a value; an adaptor holds the container of the element.
      if (const auto *container = standard_container(n)) {
        gather_type(arg(s, 0));
        if (container->shape == ContainerShape::map)
          gather_type(arg(s, 1));
        return;
      }
      if (snapshot && owning_snapshot_pointer(n) && snapshot_pointee(arg(s, 0))) {
        gather_type(arg(s, 0));
        return;
      }
      if (snapshot && (n == "std::tuple" || n == "std::variant")) {
        for (const auto &element : s->getTemplateArgs()[0].pack_elements())
          gather_type(element.getAsType());
        return;
      }
      if (snapshot && n == "std::pair") {
        gather_type(arg(s, 0));
        gather_type(arg(s, 1));
        return;
      }
      if (n.rfind("std::", 0) == 0) {
        return;
      }
    }
    auto *r = t->getAsCXXRecordDecl();
    if (r && r->hasDefinition() &&
        r->getQualifiedNameAsString().rfind("std::", 0) != 0) {
      gather_record(r->getDefinition());
    }
  };
  // The members of an anonymous struct are gathered with those of the record that holds it.
  const auto gather_anonymous = [&](const auto &self, const clang::CXXRecordDecl *anonymous) -> void {
    for (const auto *f : anonymous->fields()) {
      if (!selection.includes(anonymous, *f) || (selection.plan && selection.plan->reason(*f)))
        continue;
      if (const auto *inner = anonymous_struct_member(f))
        self(self, inner);
      else
        gather_type(f->getType());
    }
  };
  gather_record = [&](const clang::CXXRecordDecl *r) {
    if (!r || !r->hasDefinition() || done.count(r)) {
      return;
    }
    r = r->getDefinition();
    if (r->isUnion()) {
      // A union is opaque: its members are not visited and it has no field codec.
      if (nameable_union(r) && done.insert(r).second)
        unions.push_back(r);
      return;
    }
    if (active.count(r)) {
      // A record that contains itself is gathered once; its codec calls itself.
      if (recursion != SchemaRecursion::allow)
        result.error = "recursive codec type is unsupported";
      return;
    }
    if (r->getDescribedClassTemplate() || (!snapshot && unnamable_record(r))) {
      result.error = "anonymous or primary-template state class cannot receive "
                     "an automatic codec";
      return;
    }
    // A snapshot names an unnamed record by a member that declares it (see RecordRoute); an
    // anonymous struct has no codec of its own and is gathered by its owner.
    if (snapshot) {
      const auto route = record_route(r);
      if (!route.ok || route.in_place) {
        result.error = kUnnamedRecord;
        return;
      }
    }
    active.insert(r);
    for (const auto &base : r->bases()) {
      auto bt = base.getType();
      if (state_marker(bt)) {
        continue;
      }
      auto *br = bt->getAsCXXRecordDecl();
      if (!br || !br->hasDefinition()) {
        result.error = "unsupported state base class";
        return;
      }
      if (!snapshot && base.getAccessSpecifier() != clang::AS_public &&
          !(base.getAccessSpecifier() == clang::AS_none && r->isStruct())) {
        result.error = "non-public state base is unsupported by automatic "
                       "codec generation";
        return;
      }
      if (!snapshot || !selection.record)
        gather_record(br->getDefinition());
    }
    const auto gather_members = [&](const auto &self, const clang::CXXRecordDecl *owner) -> void {
      for (const auto *f : owner->fields()) {
        if (!selection.includes(r, *f) || (selection.plan && selection.plan->reason(*f)))
          continue;
        if (snapshot)
          if (const auto *anonymous = anonymous_struct_member(f)) {
            gather_anonymous(gather_anonymous, anonymous);
            continue;
          }
        gather_type(f->getType());
      }
      if (snapshot && selection.record)
        for (const auto &base : owner->bases()) {
          const auto *record = base.getType()->getAsCXXRecordDecl();
          if (!state_marker(base.getType()) && record && record->hasDefinition())
            self(self, record->getDefinition());
        }
    };
    gather_members(gather_members, r);
    active.erase(r);
    done.insert(r);
    records.push_back(r);
  };
  for (const auto *root : roots) {
    gather_record(root);
  }
  for (const auto &payload : payloads) {
    if (!payload.isNull())
      gather_type(payload.getNonReferenceType());
  }
  if (!result.error.empty()) {
    return result;
  }
  std::ostringstream source;
  source << "namespace tracer::context_engine {\n";
  // A tag that the generated code cannot name, because it is a private or protected member
  // of a class, is named through an alias that an explicit instantiation obtains: access is
  // not checked there, as it is not for the member the Grant instantiations name.
  std::unordered_map<const clang::TagDecl *, std::string> aliases;
  bool grant_type_emitted = false;
  const auto spell = [&](const clang::TagDecl *tag, const std::string &spelling) {
    if (!snapshot || !inaccessible_tag(tag))
      return "::" + spelling;
    const auto [found, inserted] = aliases.emplace(tag->getCanonicalDecl(), std::string{});
    if (inserted) {
      const auto number = std::to_string(aliases.size() - 1);
      found->second = "::tracer::context_engine::snapshot_access::Type" + number;
      source << "namespace snapshot_access {\n";
      if (!grant_type_emitted) {
        grant_type_emitted = true;
        source << "template<class Tag, class T> struct GrantType {\n"
                  "  friend constexpr auto granted_type(Tag) { return static_cast<T*>(nullptr); }\n"
                  "};\n";
      }
      source << "struct TypeTag" << number << " { friend constexpr auto granted_type(TypeTag"
             << number << "); };\n"
             << "template struct GrantType<TypeTag" << number << ", ::" << spelling << ">;\n"
             << "using Type" << number << " = std::remove_pointer_t<decltype(granted_type(TypeTag"
             << number << "{}))>;\n}\n";
    }
    return found->second;
  };
  // A record with no plain name is named through an alias: the type of a member that
  // declares it, which a pointer to that member gives without any access check, as it does
  // for the private members the Grant instantiations name. A record declared inside such a
  // record is named through its alias: `Alias::Inner`.
  std::function<std::string(const clang::CXXRecordDecl *)> record_name;
  const auto member_alias = [&](const clang::CXXRecordDecl *origin, const RecordRoute &route) {
    const auto [found, inserted] = aliases.emplace(origin->getCanonicalDecl(), std::string{});
    if (!inserted)
      return found->second;
    const auto number = std::to_string(aliases.size() - 1);
    const auto key = origin->getCanonicalDecl();
    // The record that holds the member is named first: its alias is written before this one.
    const auto host = record_name(route.host);
    source << "namespace snapshot_access {\n"
           << "struct MemberTag" << number << " { friend constexpr auto member(MemberTag" << number
           << "); };\n"
           << "template struct Grant<MemberTag" << number << ", &" << host
           << "::" << route.member->getNameAsString() << ">;\n"
           << "using MemberType" << number << " = MemberRecord<decltype(member(MemberTag" << number
           << "{}))>::type;\n}\n";
    return aliases[key] = "::tracer::context_engine::snapshot_access::MemberType" + number;
  };
  record_name = [&](const clang::CXXRecordDecl *record) -> std::string {
    if (snapshot && (unnamable_record(record) || in_unnameable_specialization(record))) {
      const auto route = record_route(record);
      if (!route.ok || route.in_place) {
        // A base that no member names is not gathered when members are selected.
        if (result.error.empty())
          result.error = kUnnamedRecord;
        return "::tracer::context_engine::snapshot_access::Unnamed";
      }
      auto name = member_alias(route.origin, route);
      for (const auto *step : route.path)
        name += "::" + (step->getIdentifier() ? step->getName().str()
                                              : step->getTypedefNameForAnonDecl()->getName().str());
      return name;
    }
    return spell(record, record_spelling(record));
  };
  if (snapshot) {
    // Before any alias or codec: the aliases of unnamed records are obtained through Grant.
    source << "namespace snapshot_access {\n"
              "template<class Tag, auto Member> struct Grant {\n"
              "  friend constexpr auto member(Tag) { return Member; }\n"
              "};\n"
              "template<class M> struct MemberRecord;\n"
              "template<class C, class T> struct MemberRecord<T C::*> {\n"
              "  using type = std::remove_cv_t<std::remove_all_extents_t<T>>;\n"
              "};\n"
              "template<class T> T bit_field(const void* object, unsigned offset, unsigned width) {\n"
              "  const auto* bytes = static_cast<const unsigned char*>(object);\n"
              "  std::uint64_t bits = 0;\n"
              "  for (unsigned i = 0; i < width; ++i)\n"
              "    bits |= std::uint64_t((bytes[(offset+i)/8] >> ((offset+i)%8)) & 1) << i;\n"
              "  if constexpr (std::is_enum_v<T>) {\n"
              "    return static_cast<T>(bit_field<std::underlying_type_t<T>>(object, offset, width));\n"
              "  } else if constexpr (std::is_signed_v<T>) {\n"
              "    const auto sign = std::uint64_t(1) << (width-1);\n"
              "    return static_cast<T>(static_cast<std::int64_t>((bits ^ sign) - sign));\n"
              "  } else { return static_cast<T>(bits); }\n"
              "}\n"
              "inline std::uint64_t reference_address(const void* object, std::size_t offset) {\n"
              "  std::uint64_t address = 0;\n"
              "  __builtin_memcpy(&address, static_cast<const unsigned char*>(object) + offset, sizeof(address));\n"
              "  return address;\n"
              "}\n"
              "template<class T> const T* reference_target(const void* object, std::size_t offset) {\n"
              "  return reinterpret_cast<const T*>(static_cast<std::uintptr_t>(reference_address(object, offset)));\n"
              "}\n}\n";
  }
  for (const auto &value : standard_values)
    source << standard_value_codec(value, spell(value.record, value.spelling.substr(2)));
  for (const auto *record : unions) {
    const auto type_name = record_name(record);
    source << "template <> struct UnionAlternatives<" << type_name << "> {\n"
           << " static constexpr const char *text = "
           << string_literal(union_alternatives(record)) << ";\n};\n";
  }
  std::size_t next_tag = 0;
  // Every codec is declared before any is defined: the codec of a record that
  // contains itself, or of records that contain each other, calls a codec whose
  // definition comes later, and a template that names it must find the
  // specialization, not instantiate the scalar primary.
  for (const auto *record : records) {
    const auto type_name = record_name(record);
    source << "template <> struct Codec<" << type_name << "> {\n"
           << " static bool write_fields(BoundedProtoWriter& w, const " << type_name
           << "& value, EncodeBudget& budget, std::uint32_t& field_number) noexcept;\n"
           << " static bool write(BoundedProtoWriter& w, std::uint32_t field, const "
           << type_name << "& value, EncodeBudget& budget) noexcept;\n};\n";
  }
  for (const auto *record : records) {
    const auto type_name = record_name(record);
    std::ostringstream fields;
    SubobjectWalk walk(record);
    std::size_t next_counter = 0;
    // `r` is the record `object` is an object of, whose name reaches the members; `holder`
    // is the record whose members are written: `r`, or an anonymous struct inside it, whose
    // members are members of `r` but whose layout starts `base_bits` into it and which is a
    // message of its own, numbered by `counter`. `hidden`: the anonymous struct is declared
    // non-public in its owner, so its members are, whatever their own access says.
    const auto emit_fields = [&](auto &&emit, const clang::CXXRecordDecl *r,
                                 const clang::CXXRecordDecl *holder, const std::string &object,
                                 const std::string &counter, std::uint64_t base_bits, bool hidden,
                                 std::ostringstream &out) -> void {
      r = r->getDefinition();
      holder = holder->getDefinition();
      const bool anonymous_holder = holder != r;
      if (!anonymous_holder)
        for (const auto &base : r->bases()) {
          if (state_marker(base.getType()))
            continue;
          const auto *br = base.getType()->getAsCXXRecordDecl()->getDefinition();
          if (!walk.take(base, br))
            continue;
          // No member of it is selected: nothing is read from it and nothing has to name it.
          if (!base_selected(&selection, record, br))
            continue;
          const auto base_name = record_name(br);
          if (!result.error.empty())
            return;
          // Snapshot access: an otherwise valid derived-to-base reference conversion can
          // ignore base access with the explicit cast syntax.
          emit(emit, br, br,
               snapshot ? "((const " + base_name + "&)" + object + ")"
                        : "static_cast<const " + base_name + "&>(" + object + ")",
               counter, 0, false, out);
        }
      auto &ast = r->getASTContext();
      const auto member_bits = [&](const clang::FieldDecl *field) {
        return base_bits + ast.getASTRecordLayout(holder).getFieldOffset(field->getFieldIndex());
      };
      for (const auto *field : holder->fields()) {
        if (!selection.includes(anonymous_holder ? holder : record, *field))
          continue;
        if (snapshot && field->isUnnamedBitField())
          continue;
        if (selection.plan && selection.plan->reason(*field)) {
          // Left out of the descriptor, but its number stays reserved.
          out << "  ++" << counter << ";\n";
          continue;
        }
        auto access = field->getAccess();
        if (access == clang::AS_none)
          access = holder->isStruct() ? clang::AS_public : clang::AS_private;
        if (const auto *anonymous = snapshot ? anonymous_struct_member(field) : nullptr) {
          // Encoded in place as a message of its own, the way encode_value and Codec::write
          // would: the budget level and the path step of the field, then the message.
          const auto id = std::to_string(next_counter++);
          out << "  {\n    const std::uint32_t anonymous_field_" << id << " = " << counter
              << "++;\n    if (!budget.enter()) return false;\n"
              << "    const auto anonymous_saved_" << id << " = budget.path_size;\n"
              << "    if (!budget.push({EncodeBudget::Selector::field_number, anonymous_field_" << id
              << "})) { budget.leave(); return false; }\n"
              << "    bool anonymous_ok_" << id << " = !(budget.max_items > budget.item_cap) && "
              << "w.begin_message(anonymous_field_" << id << ");\n"
              << "    if (anonymous_ok_" << id << ") {\n"
              << "    std::uint32_t field_number_" << id << " = 1;\n    anonymous_ok_" << id
              << " = [&]() noexcept -> bool {\n";
          emit(emit, r, anonymous, object, "field_number_" + id, member_bits(field),
               hidden || access != clang::AS_public, out);
          if (!result.error.empty())
            return;
          out << "      return true;\n    }();\n    anonymous_ok_" << id
              << " = w.end_message() && anonymous_ok_" << id << ";\n    }\n"
              << "    budget.pop(anonymous_saved_" << id << ");\n    budget.leave();\n"
              << "    if (!anonymous_ok_" << id << ") return false;\n  }\n";
          continue;
        }
        if (hidden)
          access = clang::AS_private;
        const auto name = field->getNameAsString();
        if (field->isBitField() && field->getType().isVolatileQualified()) {
          result.error = "volatile bit-field cannot be captured: " + name;
          return;
        }
        const auto *member_union = field->getType()->getAsCXXRecordDecl();
        member_union = member_union ? member_union->getDefinition() : nullptr;
        if (member_union && member_union->isUnion() && !nameable_union(member_union)) {
          // No expression names the type of an unnamed union, and an anonymous one has
          // no member name either: its bytes are read at its offset in the owner.
          out << "  if (!encode_union(w, " << counter
              << "++, static_cast<const unsigned char*>("
                 "static_cast<const void*>(__builtin_addressof(" << object << "))) + "
              << member_bits(field) / ast.getCharWidth()
              << ", " << ast.getTypeSizeInChars(field->getType()).getQuantity() << ", "
              << string_literal(union_alternatives(member_union))
              << ", budget)) return false;\n";
          continue;
        }
        std::string expression = object + "." + name;
        if (snapshot && field->isBitField()) {
          const auto width = std::min<std::uint64_t>(field->getBitWidthValue(),
                                                     ast.getTypeSize(field->getType()));
          if (!width || width > 64) {
            result.error = "unsupported snapshot bit-field width: " + name;
            return;
          }
          if (unnamed_enumeration(field->getType())) {
            result.error = "bit-field of an unnamed enumeration cannot be captured: " + name;
            return;
          }
          if (!bit_field_enumeration_nameable(field->getType())) {
            result.error = kUnnameableBitFieldEnum + name;
            return;
          }
          // The type as C++ spells it: bool, not _Bool; an enumeration through a name the
          // generated code can use.
          clang::PrintingPolicy policy(ast.getLangOpts());
          policy.SuppressTagKeyword = true;
          const auto bit_type = field->getType().getCanonicalType().getUnqualifiedType();
          const auto bit_spelling = bit_type.getAsString(policy);
          const auto *bit_enum = llvm::dyn_cast_or_null<clang::EnumDecl>(bit_type->getAsTagDecl());
          // An enumeration declared in a record with no plain name is named through that
          // record's alias.
          const auto *enum_scope =
              bit_enum ? llvm::dyn_cast<clang::CXXRecordDecl>(bit_enum->getDeclContext()) : nullptr;
          const auto enum_name =
              enum_scope && unnamable_record(enum_scope)
                  ? record_name(enum_scope) + "::" +
                        (bit_enum->getIdentifier()
                             ? bit_enum->getName().str()
                             : bit_enum->getTypedefNameForAnonDecl()->getName().str())
                  : bit_enum ? spell(bit_enum, bit_spelling) : bit_spelling;
          expression = "snapshot_access::bit_field<" + enum_name +
                       ">(__builtin_addressof(" + object + "), " +
                       std::to_string(member_bits(field)) +
                       ", " + std::to_string(width) + ")";
        } else if (snapshot && field->getType()->isReferenceType()) {
          expression = "snapshot_access::reference_address(__builtin_addressof(" + object + "), " +
                       std::to_string(member_bits(field) / ast.getCharWidth()) + ")";
        } else if (access != clang::AS_public) {
          if (!snapshot || field->getType()->isReferenceType()) {
            result.error = "non-public member cannot be automatically serialized: " + name;
            return;
          }
          const auto tag = "Tag" + std::to_string(next_tag++);
          // Access is checked on uses of the resulting pointer. The
          // explicit instantiation itself can name a private member. A member of an
          // anonymous struct is named through the record around it.
          source << "namespace snapshot_access {\nstruct " << tag
                 << " { friend constexpr auto member(" << tag << "); };\n"
                 << "template struct Grant<" << tag << ", &"
                 << (snapshot && (unnamable_record(r) || in_unnameable_specialization(r))
                         ? record_name(r)
                         : "::" + record_spelling(r))
                 << "::" << name << ">;\n}\n";
          expression = object + ".*member(snapshot_access::" + tag + "{})";
        }
        out << "  if (!encode_value(w, " << counter << "++, " << expression
            << ", budget)) return false;\n";
      }
    };
    emit_fields(emit_fields, record, record, "value", "field_number", 0, false, fields);
    if (!result.error.empty())
      return result;
    source << "inline bool Codec<" << type_name
           << ">::write_fields(BoundedProtoWriter& w, const " << type_name
           << "& value, EncodeBudget& budget, std::uint32_t& field_number) "
              "noexcept {\n" << fields.str();
    source << "  return true;\n}\n"
           << "inline bool Codec<" << type_name
           << ">::write(BoundedProtoWriter& w, std::uint32_t field, const "
           << type_name << "& value, EncodeBudget& budget) noexcept {\n"
           << "  if (budget.max_items > budget.item_cap || !w.begin_message(field)) "
              "return false; std::uint32_t field_number=1; const bool "
              "ok=write_fields(w,value,budget,field_number); return "
              "w.end_message() && ok;\n}\n";
  }
  source << "}\n";
  result.source = source.str();
  return result;
}

CodecSourceResult
render_state_codec_sources(::tracer::compat::span<const clang::CXXRecordDecl* const> roots,
                           CodecAccess access_policy, const SnapshotFieldSelection &selection,
                           SchemaRecursion recursion) {
  return render_codec_sources(roots, {}, access_policy, selection, recursion);
}

CodecSourceResult render_state_codec_source(const clang::CXXRecordDecl &root) {
  const clang::CXXRecordDecl *roots[] = {&root};
  return render_state_codec_sources(roots);
}

CodecSourceResult
render_context_codec_sources(clang::ASTContext& ast,
                             ::tracer::compat::span<const clang::CXXRecordDecl* const> state_roots,
                             ::tracer::compat::span<const clang::QualType> payload_roots,
                             CodecAccess access_policy, const SnapshotFieldSelection &selection,
                             SchemaRecursion recursion) {
  std::vector<const clang::CXXRecordDecl *> roots(state_roots.begin(),
                                                  state_roots.end());
  std::unordered_set<const clang::CXXRecordDecl *> seen(roots.begin(),
                                                        roots.end());
  std::function<void(clang::QualType)> visit = [&](clang::QualType type) {
    if (type.isNull()) {
      return;
    }
    if (const auto *array = ast.getAsArrayType(type)) {
      visit(array->getElementType());
      return;
    }
    if (const auto *special = spec(type)) {
      const auto name = template_name(special);
      if (name == "std::optional") {
        visit(arg(special, 0));
        return;
      }
      if (const auto *container = standard_container(name)) {
        visit(arg(special, 0));
        if (container->shape == ContainerShape::map)
          visit(arg(special, 1));
        return;
      }
      if (access_policy == CodecAccess::snapshot_members && owning_snapshot_pointer(name) &&
          snapshot_pointee(arg(special, 0))) {
        visit(arg(special, 0));
        return;
      }
      if (access_policy == CodecAccess::snapshot_members &&
          (name == "std::tuple" || name == "std::variant")) {
        for (const auto &element : special->getTemplateArgs()[0].pack_elements())
          visit(element.getAsType());
        return;
      }
      if (access_policy == CodecAccess::snapshot_members && name == "std::pair") {
        visit(arg(special, 0));
        visit(arg(special, 1));
        return;
      }
      if (name.rfind("std::", 0) == 0) {
        return;
      }
    }
    const auto *record = type->getAsCXXRecordDecl();
    if (!record || !record->hasDefinition() ||
        record->getQualifiedNameAsString().rfind("std::", 0) == 0) {
      return;
    }
    record = record->getDefinition();
    if (seen.insert(record).second) {
      roots.push_back(record);
    }
  };
  for (const auto payload : payload_roots) {
    visit(payload);
  }
  return render_codec_sources(roots, payload_roots, access_policy, selection, recursion);
}

CodecSourceResult render_snapshot_member_accessors(
    clang::ASTContext &ast,
    ::tracer::compat::span<const clang::QualType> payload_roots,
    ::tracer::compat::span<const SnapshotMemberAccessor> members,
    CodecAccess access_policy, const SnapshotFieldSelection &selection,
    SchemaRecursion recursion) {
  CodecSourceResult result;
  if (access_policy != CodecAccess::snapshot_members || members.empty()) {
    result.error = "followed snapshot fields require snapshot member access";
    return result;
  }
  result = render_context_codec_sources(ast, {}, payload_roots, access_policy, selection,
                                        recursion);
  if (!result)
    return result;
  result.source += "\nnamespace tracer::context_engine::snapshot_access {\n";
  for (std::size_t i = 0; i < members.size(); ++i) {
    const auto &accessor = members[i];
    if (accessor.erased_any) {
      const auto *field = ::tracer::snapshot_members::find(accessor.root_type, accessor.member_name);
      const auto *record = field ? field->getType()->getAsCXXRecordDecl() : nullptr;
      if (!record || record->getQualifiedNameAsString() != "std::any" ||
          !::tracer::snapshot_members::plain_named(
              llvm::cast<clang::CXXRecordDecl>(field->getParent()))) {
        result.error = "erased snapshot member is not std::any";
        result.source.clear();
        return result;
      }
      const auto id = std::to_string(i);
      const auto owner = record_spelling(llvm::cast<clang::CXXRecordDecl>(field->getParent()));
      const auto tag = "AnyMemberTag" + id;
      result.source += "struct " + tag + " { friend constexpr auto member(" + tag + "); };\n"
          "template struct Grant<" + tag + ", &::" + owner + "::" +
          field->getNameAsString() + ">;\n"
          "template<class T> const auto& snapshot_member_" + id +
          "(const T& value) { return ((const ::" + owner + "&)value).*member(" + tag + "{}); }\n";
      continue;
    }
    std::vector<::tracer::snapshot_members::Step> steps;
    if (!::tracer::snapshot_members::resolve(accessor.root_type, accessor.member_name, steps)) {
      result.error = "followed snapshot field is not a raw pointer or reference member path "
                     "of records that have a name";
      result.source.clear();
      return result;
    }
    const auto *final_field = steps.back().field;
    const auto referent = ::tracer::snapshot_members::referent(final_field->getType())
                              .getUnqualifiedType().getCanonicalType();
    const auto *referent_record = ::tracer::snapshot_members::referent_record(final_field->getType());
    // Generated code spells the record the pointer refers to.
    if (referent_record && !::tracer::snapshot_members::plain_named(referent_record)) {
      result.error = "followed snapshot field refers to a record that has no name";
      result.source.clear();
      return result;
    }
    const auto referent_name = referent_record ? "::" + record_spelling(referent_record)
                                                   : referent.getAsString(clang::PrintingPolicy(ast.getLangOpts()));
    // Each hop reads one member through the same private-member grant used by
    // the field codecs. The cast ignores base access.
    std::string body, current = "value";
    for (std::size_t k = 0; k < steps.size(); ++k) {
      const auto *field = steps[k].field;
      const auto *owner = llvm::cast<clang::CXXRecordDecl>(field->getParent());
      const auto object = "((const ::" + record_spelling(owner) + "&)" + current + ")";
      const auto hop = std::to_string(i) + "_" + std::to_string(k);
      if (field->getType()->isReferenceType()) {
        auto &context = owner->getASTContext();
        body += "  return reference_target<" + referent_name + ">(__builtin_addressof(" + object +
                "), " +
                std::to_string(context.getASTRecordLayout(owner).getFieldOffset(field->getFieldIndex()) /
                               context.getCharWidth()) + ");\n";
        break;
      }
      const auto tag = "FollowMemberTag" + hop;
      result.source += "struct " + tag + " { friend constexpr auto member(" + tag + "); };\n"
                       "template struct Grant<" + tag + ", &::" + record_spelling(owner) + "::" +
                       field->getNameAsString() + ">;\n";
      const auto value = "hop" + hop;
      body += "  auto&& " + value + " = " + object + ".*member(" + tag + "{});\n";
      if (k + 1 == steps.size()) {
        body += "  return static_cast<const " + referent_name + "*>(" + value + ");\n";
      } else if (steps[k].deref) {
        const auto pointer = "owned" + hop;
        body += "  const auto* " + pointer + " = " + value + ".get();\n"
                "  if (!" + pointer + " || !tracer_snapshot_readable(" + pointer + ", sizeof(*" +
                pointer + "), alignof(std::remove_reference_t<decltype(*" + pointer +
                ")>))) return nullptr;\n";
        current = "(*" + pointer + ")";
      } else {
        current = value;
      }
    }
    result.source += "template<class T> const " + referent_name + "* snapshot_member_" +
                     std::to_string(i) + "(const T& value) {\n" + body + "}\n";
  }
  result.source += "}\n";
  return result;
}

CodecSourceResult render_payload_codec_source(clang::ASTContext &ast,
                                              clang::QualType payload,
                                              CodecAccess access_policy, const SnapshotFieldSelection &selection,
                                              SchemaRecursion recursion,
                                              SchemaBorrowedViews borrowed_views,
                                              SchemaMapKeys map_keys,
                                              SchemaPolicies policies, SchemaLimits limits) {
  CodecSourceResult result;
  const auto type = payload.getCanonicalType().getAsString();
  if (type.empty()) {
    result.error = "generic payload type has no canonical spelling";
    return result;
  }
  if (access_policy == CodecAccess::snapshot_members && unspellable_payload(payload)) {
    result.error = kUnnamedRecord;
    return result;
  }
  Builder validator{ast, limits};
  validator.snapshot = access_policy == CodecAccess::snapshot_members;
  validator.payload = true;
  validator.recursion = recursion == SchemaRecursion::allow;
  validator.borrowed_views = borrowed_views == SchemaBorrowedViews::allow;
  validator.any_map_key = map_keys == SchemaMapKeys::any;
  validator.any_policies = policies == SchemaPolicies::any;
  validator.selection = &selection;
  (void)validator.describe(payload, "value", 1, 0);
  if (!validator.error.empty()) {
    result.error = std::move(validator.error);
    return result;
  }
  const clang::QualType payload_roots[] = {payload};
  const auto generated =
      render_context_codec_sources(ast, {}, payload_roots, access_policy, selection, recursion);
  if (!generated) {
    result.error = generated.error;
    return result;
  }
  std::ostringstream source;
  source << generated.source << '\n';
  source << "namespace tracer::context_engine {\ninline bool "
            "encode_generic_payload_root(BoundedProtoWriter& writer, const "
         << type
         << "& payload, EncodeBudget& budget) noexcept { return "
            "encode_value(writer, 1, payload, budget); }\n}\n";
  result.source = source.str();
  return result;
}

std::vector<RevisionField>
query_field_path(::tracer::compat::span<const std::shared_ptr<const SchemaRecord>> revisions,
                 ::tracer::compat::span<const std::string_view> path) {
  std::vector<RevisionField> out;
  out.reserve(revisions.size());
  const StateFamilyKey *family = nullptr;
  for (const auto &r : revisions) {
    if (r) {
      family = &r->family;
      break;
    }
  }
  for (const auto &r : revisions) {
    RevisionField result;
    if (!r || path.empty()) {
      out.push_back(std::move(result));
      continue;
    }
    result.revision_id = r->revision_id;
    if (family && !(r->family == *family)) {
      result.family_matches = false;
      out.push_back(std::move(result));
      continue;
    }
    const SchemaMessage *message = r->root.get();
    const SchemaField *field = nullptr;
    bool valid = true;
    for (std::size_t i = 0; i < path.size(); ++i) {
      if (!message) {
        valid = false;
        break;
      }
      auto f = std::find_if(message->fields.begin(), message->fields.end(),
                            [&](const auto &x) { return x.name == path[i]; });
      if (f == message->fields.end()) {
        valid = false;
        break;
      }
      field = &*f;
      if (i + 1 < path.size()) {
        const SchemaField *nested = field;
        if (nested->kind == SchemaKind::optional || standard_container(nested->kind))
          nested = nested->value.get();
        if (!nested || nested->kind != SchemaKind::message) {
          valid = false;
          break;
        }
        // The revision owns every message, including one referred back to.
        message = nested->record().get();
      }
    }
    if (valid && field) {
      result.present = true;
      result.kind = field->kind;
      result.cpp_type = field->cpp_type;
      result.optional = field->optional;
      result.repeated = field->repeated;
    }
    out.push_back(std::move(result));
  }
  return out;
}

SchemaResult build_state_schema(clang::ASTContext &ast,
                                const clang::CXXRecordDecl &decl,
                                StateFamilyKey family, SchemaLimits limits) {
  SchemaResult result;
  if (family.cpp_state_type.size() > limits.name_bytes ||
      family.cpp_scope_type.size() > limits.name_bytes) {
    result.error = "state-family type name exceeds limit";
    return result;
  }
  if (std::none_of(family.source_lineage_id.begin(),
                   family.source_lineage_id.end(),
                   [](auto b) { return b != 0; })) {
    result.error = "state-family source lineage UUID is missing";
    return result;
  }
  if (family.cpp_state_type != decl.getQualifiedNameAsString()) {
    result.error = "state-family C++ state type does not match its declaration";
    return result;
  }
  std::unordered_set<const clang::CXXRecordDecl *> seen_scopes;
  std::unordered_set<std::string> scopes;
  std::function<void(const clang::CXXRecordDecl *)> find_scope =
      [&](const clang::CXXRecordDecl *r) {
        if (!r || !seen_scopes.insert(r).second) {
          return;
        }
        for (const auto &base : r->bases()) {
          auto bt = base.getType();
          if (const auto *sp = spec(bt)) {
            auto n = template_name(sp);
            if (n == "tracer::state" || n == "tracer::shared_state") {
              auto t = arg(sp, 0);
              if (!t.isNull()) {
                scopes.insert(canonical(t));
              }
              continue;
            }
          }
          if (auto *br = bt->getAsCXXRecordDecl(); br && br->hasDefinition()) {
            find_scope(br);
          }
        }
      };
  find_scope(&decl);
  if (scopes.size() != 1 || *scopes.begin() != family.cpp_scope_type) {
    std::ostringstream message;
    message << "state-family scope type does not match its marker (expected '"
            << family.cpp_scope_type << "', found ";
    if (scopes.empty()) {
      message << "none";
    } else {
      bool first = true;
      for (const auto &scope : scopes) {
        if (!first) {
          message << ", ";
        }
        message << '\'' << scope << '\'';
        first = false;
      }
    }
    message << ')';
    result.error = message.str();
    return result;
  }
  Builder b{ast, limits};
  auto *f = b.files.add_file();
  f->set_name("state_schema.proto");
  f->set_package("tracer.generated.state");
  f->set_syntax("proto3");
  b.file = f;
  auto root = b.message(decl.getDefinition(), 0);
  if (!b.error.empty()) {
    result.error = std::move(b.error);
    return result;
  }
  std::vector<std::string> roles;
  if (!collect_container_roles(*root, roles, result.error, limits.roles))
    return result;
  DescriptorEmitter emitter{*f};
  emitter.emit(*root);
  const auto root_name = emitter.message_name(root->cpp_type);
  const auto root_full_name = "tracer.generated.state." + root_name;
  std::size_t message_count = 0, field_count = 0;
  for (const auto &file : b.files.file()) {
    if (static_cast<std::size_t>(b.files.file_size()) > limits.files) {
      result.error = "descriptor file limit exceeded";
      return result;
    }
    for (const auto &m : file.message_type()) {
      ++message_count;
      field_count += m.field_size();
    }
  }
  if (message_count > limits.messages || field_count > limits.fields) {
    result.error = "generated descriptor count limit exceeded";
    return result;
  }
  std::string bytes;
  if (!b.files.SerializeToString(&bytes)) {
    result.error = "descriptor serialization failed";
    return result;
  }
  if (bytes.size() > limits.descriptor_bytes) {
    result.error = "descriptor bundle exceeds limit";
    return result;
  }
  google::protobuf::DescriptorPool validation_pool;
  for (const auto &file : b.files.file()) {
    if (!validation_pool.BuildFile(file)) {
      result.error = "generated descriptor is invalid";
      return result;
    }
  }
  if (!validation_pool.FindMessageTypeByName(root_full_name)) {
    result.error = "generated root descriptor is missing";
    return result;
  }
  const auto id =
      compute_schema_revision_id(bytes, family, root_full_name, roles);
  result.record = std::make_shared<const SchemaRecord>(
      std::move(family), root_full_name, id, std::move(bytes), std::move(root),
      std::move(roles));
  return result;
}

namespace {
SchemaResult build_payload_schema_impl(clang::ASTContext &ast,
                                       clang::QualType payload,
                                       StateFamilyKey family,
                                       SchemaLimits limits,
                                       CodecAccess access_policy, const SnapshotFieldSelection &selection,
                                       SchemaRecursion recursion,
                                       SchemaBorrowedViews borrowed_views,
                                       SchemaMapKeys map_keys,
                                       SchemaPolicies policies) {
  SchemaResult result;
  const auto payload_type = canonical_with_template_arguments(payload);
  if (payload.isNull() || payload_type.empty()) {
    result.error = "generic payload type is empty";
    return result;
  }
  if (access_policy == CodecAccess::snapshot_members && unspellable_payload(payload)) {
    result.error = kUnnamedRecord;
    return result;
  }
  if (family.cpp_state_type != payload_type) {
    result.error = "payload family type does not match canonical payload type";
    return result;
  }
  if (family.cpp_state_type.size() > limits.name_bytes ||
      family.cpp_scope_type.empty() ||
      family.cpp_scope_type.size() > limits.name_bytes) {
    result.error = "payload family name is missing or exceeds limit";
    return result;
  }
  if (std::none_of(family.source_lineage_id.begin(),
                   family.source_lineage_id.end(),
                   [](auto b) { return b != 0; })) {
    result.error = "payload family source lineage UUID is missing";
    return result;
  }
  Builder b{ast, limits};
  b.snapshot = access_policy == CodecAccess::snapshot_members;
  b.payload = true;
  b.recursion = recursion == SchemaRecursion::allow;
  b.borrowed_views = borrowed_views == SchemaBorrowedViews::allow;
  b.any_map_key = map_keys == SchemaMapKeys::any;
  b.any_policies = policies == SchemaPolicies::any;
  b.selection = &selection;
  auto *file = b.files.add_file();
  file->set_name("state_schema.proto");
  file->set_package("tracer.generated.state");
  file->set_syntax("proto3");
  b.file = file;
  auto root = std::make_shared<SchemaMessage>();
  root->cpp_type = "__tracer_payload_root<" + payload_type + ">";
  root->full_name = root->cpp_type;
  auto value = b.describe(payload, "value", 1, 0);
  root->fields.push_back(std::move(value));
  if (!b.error.empty()) {
    result.error = std::move(b.error);
    return result;
  }
  std::vector<std::string> roles;
  if (!collect_container_roles(*root, roles, result.error, limits.roles))
    return result;
  DescriptorEmitter emitter{*file, b.snapshot};
  emitter.emit(*root);
  const auto root_name = emitter.message_name(root->cpp_type);
  const auto root_full = "tracer.generated.state." + root_name;
  std::size_t messages = 0, fields = 0;
  for (const auto &f : b.files.file()) {
    if (static_cast<std::size_t>(b.files.file_size()) > limits.files) {
      result.error = "descriptor file limit exceeded";
      return result;
    }
    for (const auto &m : f.message_type()) {
      ++messages;
      fields += m.field_size();
    }
  }
  if (messages > limits.messages || fields > limits.fields) {
    result.error = "generated descriptor count limit exceeded";
    return result;
  }
  std::string bytes;
  if (!b.files.SerializeToString(&bytes)) {
    result.error = "descriptor serialization failed";
    return result;
  }
  if (bytes.size() > limits.descriptor_bytes) {
    result.error = "descriptor bundle exceeds limit";
    return result;
  }
  google::protobuf::DescriptorPool pool;
  for (const auto &f : b.files.file()) {
    if (!pool.BuildFile(f)) {
      result.error = "generated payload descriptor is invalid";
      return result;
    }
  }
  if (!pool.FindMessageTypeByName(root_full)) {
    result.error = "generated payload root is missing";
    return result;
  }
  const auto id = compute_schema_revision_id(bytes, family, root_full, roles);
  result.record = std::make_shared<const SchemaRecord>(
      std::move(family), root_full, id, std::move(bytes), std::move(root),
      std::move(roles));
  return result;
}
} // namespace

SchemaLimits SchemaLimits::value_snapshot() {
  constexpr auto unbounded = std::numeric_limits<std::size_t>::max();
  SchemaLimits limits;
  limits.descriptor_bytes = limits.files = limits.messages = limits.fields = unbounded;
  limits.name_bytes = limits.roles = unbounded;
  // The schema counts the root value as depth 0 and the capture counts it as level 1, and the
  // capture limit (max_capture_depth levels) includes the scalar at the bottom: a type the capture
  // could not hold even at its largest depth is refused when the schema is built.
  limits.depth = max_capture_depth - 1;
  return limits;
}

SchemaResult build_payload_schema(clang::ASTContext &ast,
                                  clang::QualType payload,
                                  StateFamilyKey family, SchemaLimits limits,
                                  CodecAccess access_policy, const SnapshotFieldSelection &selection,
                                  SchemaRecursion recursion,
                                  SchemaBorrowedViews borrowed_views,
                                  SchemaMapKeys map_keys,
                                  SchemaPolicies policies) {
  return build_payload_schema_impl(ast, payload, std::move(family), limits, access_policy,
                                   selection, recursion, borrowed_views, map_keys, policies);
}

bool has_standard_value_adapter(clang::QualType type) {
  return !type.isNull() && bool(standard_value_of(type.getNonReferenceType()));
}

const std::string *CapturePlan::reason(const clang::FieldDecl &field) const {
  const auto found = omitted.find(&field);
  return found == omitted.end() ? nullptr : &found->second;
}

void CapturePlan::omit(const clang::FieldDecl &field, std::string reason) {
  if (described.count(&field))
    conflict = true;
  omitted.try_emplace(&field, std::move(reason));
}

bool SnapshotFieldSelection::includes(const clang::CXXRecordDecl *root,
                                      const clang::FieldDecl &field) const {
  if (!record || !root || root->getCanonicalDecl() != record->getCanonicalDecl())
    return true;
  const auto name = field.getName();
  return std::any_of(names.begin(), names.end(), [&](const auto &selected) {
    return name == selected;
  });
}
} // namespace tracer::context_engine
