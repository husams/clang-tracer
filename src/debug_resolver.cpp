#include "debug_resolver.hpp"

#include <cstdio>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/DebugInfo/DWARF/DWARFContext.h>
#include <llvm/DebugInfo/DWARF/DWARFDie.h>
#include <llvm/Demangle/Demangle.h>
#include <llvm/Object/Binary.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/BuildID.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/CRC.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/SHA256.h>
#include <llvm/TargetParser/Triple.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <fnmatch.h>

#include "tracer/compat.hpp"
#include "tracer/override_target.hpp"
#include "linux_syscalls.hpp"
#include "mapped_path.hpp"
#include "mapped_elf.hpp"
#include "prepared_contract.hpp"

namespace tracer::client {
namespace {
namespace api = clangtracer::v1;
using llvm::DWARFDie;
namespace dw = llvm::dwarf;

std::string name(DWARFDie d) {
  const char* n = d ? d.getName(llvm::DINameKind::ShortName) : nullptr;
  return n ? n : "";
}

std::uint64_t number(DWARFDie d, dw::Attribute a, std::uint64_t fallback = 0) {
  const auto v = d.findRecursively({a});
  return v ? v->getAsUnsignedConstant().value_or(fallback) : fallback;
}

DWARFDie type_of(DWARFDie d) {
  const auto v = d.findRecursively({dw::DW_AT_type});
  return v ? d.getAttributeValueAsReferencedDie(*v) : DWARFDie{};
}

std::string qualified(DWARFDie d) {
  std::vector<std::string> parts;
  for (; d; d = d.getParent()) {
    const auto tag = d.getTag();
    if (tag == dw::DW_TAG_namespace || tag == dw::DW_TAG_class_type ||
        tag == dw::DW_TAG_structure_type || tag == dw::DW_TAG_union_type ||
        tag == dw::DW_TAG_subprogram) {
      if (name(d).empty()) {
        return {};
      }
      parts.push_back(name(d));
    }
  }
  std::reverse(parts.begin(), parts.end());
  std::string out;
  for (const auto& p : parts) {
    if (!out.empty()) {
      out += "::";
    }
    out += p;
  }
  return out;
}

// Display name of a record type. Unlike qualified(), an unnamed namespace is kept as
// "(anonymous namespace)" so a record inside one is still identified. That spelling is for
// display and selectors only; the callback representation is derived from record_identity().
std::string record_display_name(DWARFDie d) {
  std::vector<std::string> parts;
  for (; d; d = d.getParent()) {
    const auto tag = d.getTag();
    if (tag == dw::DW_TAG_namespace || tag == dw::DW_TAG_class_type ||
        tag == dw::DW_TAG_structure_type || tag == dw::DW_TAG_union_type ||
        tag == dw::DW_TAG_subprogram) {
      auto part = name(d);
      if (part.empty()) {
        if (tag != dw::DW_TAG_namespace)
          return {};
        part = "(anonymous namespace)";
      }
      parts.push_back(std::move(part));
    }
  }
  std::reverse(parts.begin(), parts.end());
  std::string out;
  for (const auto& p : parts) {
    if (!out.empty()) {
      out += "::";
    }
    out += p;
  }
  return out;
}

bool in_anonymous_namespace(DWARFDie d) {
  for (d = d.getParent(); d; d = d.getParent())
    if (d.getTag() == dw::DW_TAG_namespace && name(d).empty())
      return true;
  return false;
}

// Identity of one record's debug description inside its debug image: the unit and the DIE.
// Two anonymous-namespace types with the same display name have different identities.
std::string record_identity(DWARFDie d) {
  const auto* unit = d.getDwarfUnit();
  char buffer[96];
  std::snprintf(buffer, sizeof buffer, "%s%llx:%llx", unit && unit->isTypeUnit() ? "tu:" : "cu:",
                static_cast<unsigned long long>(unit ? unit->getOffset() : 0),
                static_cast<unsigned long long>(d.getOffset()));
  return buffer;
}

std::string compact(const std::string& text) {
  std::string out;
  bool space = false;
  for (unsigned char c : text) {
    if (std::isspace(c)) {
      space = true;
      continue;
    }
    // Whitespace around punctuation is optional; whitespace separating two
    // identifier tokens is significant (unsigned long != unsignedlong).
    const auto identifier = [](unsigned char value) {
      return std::isalnum(value) || value == '_';
    };
    if (space && !out.empty() &&
        identifier(static_cast<unsigned char>(out.back())) && identifier(c)) {
      out += ' ';
    }
    out += c;
    space = false;
  }
  return out;
}

// A debug type that cannot be traced, kept as the kind of type (`head`) and the reason (`cause`)
// so a callable can put its role between them: `<head> for parameter 0 'x' of f: <cause>`.
struct UnsupportedDebugType : std::runtime_error {
  UnsupportedDebugType(std::string kind, std::string reason)
      : std::runtime_error(kind + ": " + reason), head(std::move(kind)),
        cause(std::move(reason)) {}
  std::string head, cause;

  std::string with_role(const std::string &role) const {
    return head + " for " + role + ": " + cause;
  }
};

struct Type {
  std::string spelling;
  std::uint64_t size = 0;
  api::ValueType value = api::VALUE_TYPE_UNSPECIFIED;
  DWARFDie record;
  bool reference = false;
  // The enumeration the type names by value or behind pointers, references and qualifiers.
  DWARFDie enumeration;
  // Why `value` is unspecified, when the type is understood but has no exact trace value type.
  std::optional<UnsupportedDebugType> unsupported;
};

Type read_type(DWARFDie d, unsigned depth = 0);

// The spelling of a type for a diagnostic; empty when the type cannot be spelled.
std::string diagnostic_spelling(DWARFDie d) {
  try {
    return read_type(d).spelling;
  } catch (const std::exception&) {
    return {};
  }
}

std::string member_pointer_diagnostic(DWARFDie d) {
  std::string kind = "pointer to data member";
  std::string text;
  const auto pointee = type_of(d);
  auto stripped = pointee;
  while (stripped && (stripped.getTag() == dw::DW_TAG_typedef ||
                      stripped.getTag() == dw::DW_TAG_const_type ||
                      stripped.getTag() == dw::DW_TAG_volatile_type))
    stripped = type_of(stripped);
  const auto containing = d.getAttributeValueAsReferencedDie(dw::DW_AT_containing_type);
  const auto owner = containing ? record_display_name(containing) : std::string();
  if (stripped && stripped.getTag() == dw::DW_TAG_subroutine_type) {
    kind = "pointer to member function";
    const auto result = type_of(stripped);
    const auto result_text = result ? diagnostic_spelling(result) : std::string("void");
    std::string parameters;
    bool complete = !result_text.empty() && !owner.empty();
    for (const auto child : stripped.children()) {
      if (child.getTag() != dw::DW_TAG_formal_parameter || number(child, dw::DW_AT_artificial))
        continue;
      const auto parameter = diagnostic_spelling(type_of(child));
      complete = complete && !parameter.empty();
      parameters += (parameters.empty() ? "" : ", ") + parameter;
    }
    if (complete)
      text = result_text + " (" + owner + "::*)(" + parameters + ")";
  } else {
    const auto pointee_text = diagnostic_spelling(pointee);
    if (!pointee_text.empty() && !owner.empty())
      text = pointee_text + " " + owner + "::*";
  }
  return kind + (text.empty() ? "" : " " + text) +
         " (DW_TAG_ptr_to_member_type); member pointers are not supported";
}

// The DIE whose parents are the scopes an enumeration was declared in. A type unit
// (-fdebug-types-section) leaves a skeleton at compile-unit level that only carries a signature;
// the definition is the top-level type of the unit, and its specification is the declaration
// nested in the real namespaces and classes. An out-of-class definition likewise points at its
// declaration. Attributes of the definition (name, size, type) are found recursively anyway.
DWARFDie declared_scope_die(DWARFDie d) {
  for (unsigned hops = 0; d && hops < 8; ++hops) {
    auto next = d.getAttributeValueAsReferencedDie(dw::DW_AT_signature);
    if (!next)
      next = d.getAttributeValueAsReferencedDie(dw::DW_AT_specification);
    // A type unit has its own offsets, so only the same DIE of the same unit ends the walk.
    if (!next || next == d)
      break;
    d = next;
  }
  return d;
}

// The qualified name of an enumeration the callback translation unit can declare. An enumeration
// that cannot be named from there (no name, anonymous namespace, unnamed class, function scope,
// class template specialization scope) is rejected with the reason.
std::string enumeration_name(DWARFDie d) {
  std::vector<std::string> parts{name(d)};
  std::string reason;
  if (parts.front().empty()) {
    parts.front() = "(unnamed)";
    reason = "it has no name";
  }
  for (auto scope = declared_scope_die(d).getParent(); scope; scope = scope.getParent()) {
    const auto tag = scope.getTag();
    const auto own = name(scope);
    if (tag == dw::DW_TAG_namespace) {
      if (own.empty() && reason.empty())
        reason = "declared inside an anonymous namespace";
      parts.push_back(own.empty() ? "(anonymous namespace)" : own);
    } else if (tag == dw::DW_TAG_class_type || tag == dw::DW_TAG_structure_type ||
               tag == dw::DW_TAG_union_type) {
      if (own.empty() && reason.empty())
        reason = "declared inside an unnamed class";
      else if (own.find('<') != std::string::npos && reason.empty())
        reason = "declared inside the class template specialization " + own;
      parts.push_back(own.empty() ? "(unnamed)" : own);
    } else if (tag == dw::DW_TAG_subprogram || tag == dw::DW_TAG_lexical_block) {
      if (reason.empty())
        reason = "declared inside a function";
      if (tag == dw::DW_TAG_subprogram)
        parts.push_back(own.empty() ? "(function)" : own);
    }
  }
  std::reverse(parts.begin(), parts.end());
  std::string out;
  for (const auto& part : parts)
    out += (out.empty() ? "" : "::") + part;
  if (!reason.empty())
    throw UnsupportedDebugType("unsupported debug enumeration " + out, reason);
  return out;
}

Type read_enumeration(DWARFDie d, unsigned depth) {
  const auto enum_name = enumeration_name(d);
  // The underlying type must be recorded: its width and signedness are never guessed.
  auto underlying = type_of(d);
  while (underlying && (underlying.getTag() == dw::DW_TAG_typedef ||
                        underlying.getTag() == dw::DW_TAG_const_type ||
                        underlying.getTag() == dw::DW_TAG_volatile_type))
    underlying = type_of(underlying);
  if (!underlying || underlying.getTag() != dw::DW_TAG_base_type)
    throw UnsupportedDebugType("unsupported debug enumeration " + enum_name,
                               "DWARF does not record its underlying type");
  const auto underlying_size = number(underlying, dw::DW_AT_byte_size);
  const auto size = number(d, dw::DW_AT_byte_size, underlying_size);
  const auto bytes = [](std::uint64_t count) {
    return std::to_string(count) + (count == 1 ? " byte" : " bytes");
  };
  if (size != underlying_size)
    throw UnsupportedDebugType("unsupported debug enumeration " + enum_name,
                               "its size " + std::to_string(size) +
                                   " differs from its underlying type " + name(underlying) + " (" +
                                   bytes(underlying_size) + ")");
  api::ValueType carrier = api::VALUE_TYPE_UNSPECIFIED;
  try {
    carrier = read_type(underlying, depth + 1).value;
  } catch (const std::exception&) {
    // A builtin that read_type does not support has no carrier either.
  }
  Type t{enum_name, size, carrier, {}, false, d, {}};
  // The ABI of the enumeration is the ABI of its underlying integer type. Every integer width has
  // a carrier, and the wrapper declares the underlying type itself (not the carrier's), so a
  // narrow or unsigned 32-bit enumeration is exact too. An underlying type without a carrier
  // (a size that is not the LP64 size of its spelling, an unknown builtin) is rejected.
  if (carrier != api::INT32 && carrier != api::INT64 && carrier != api::UINT64 &&
      carrier != api::BOOL) {
    t.value = api::VALUE_TYPE_UNSPECIFIED;
    t.unsupported = UnsupportedDebugType(
        "unsupported debug enumeration " + enum_name,
        "underlying type " + name(underlying) + " (" + bytes(underlying_size) +
            ") has no exact DWARF trace value type");
  }
  return t;
}

Type read_type(DWARFDie d, unsigned depth) {
  if (!d) {
    return {"void", 0, api::VOID, {}, false, {}, {}};
  }
  if (depth > 32) {
    throw std::runtime_error("debug type nesting exceeds 32");
  }
  switch (d.getTag()) {
  case dw::DW_TAG_typedef:
    return read_type(type_of(d), depth + 1);
  case dw::DW_TAG_const_type: {
    auto t = read_type(type_of(d), depth + 1);
    t.spelling = t.value == api::POINTER ? t.spelling + " const" : "const " + t.spelling;
    return t;
  }
  case dw::DW_TAG_volatile_type: {
    auto t = read_type(type_of(d), depth + 1);
    t.spelling += " volatile";
    return t;
  }
  case dw::DW_TAG_pointer_type: {
    auto t = read_type(type_of(d), depth + 1);
    if (number(d, dw::DW_AT_byte_size, 8) != 8) {
      throw std::runtime_error("non-LP64 debug pointer");
    }
    return {t.spelling + "*", 8, api::POINTER, t.record, false, t.enumeration, {}};
  }
  case dw::DW_TAG_reference_type:
  case dw::DW_TAG_rvalue_reference_type: {
    auto t = read_type(type_of(d), depth + 1);
    return {t.spelling + (d.getTag() == dw::DW_TAG_reference_type ? "&" : "&&"), 8, api::POINTER,
            t.record, true, t.enumeration, {}};
  }
  case dw::DW_TAG_enumeration_type:
    return read_enumeration(d, depth);
  case dw::DW_TAG_ptr_to_member_type:
    throw UnsupportedDebugType("unsupported debug type", member_pointer_diagnostic(d));
  case dw::DW_TAG_class_type:
  case dw::DW_TAG_structure_type:
  case dw::DW_TAG_union_type:
    return {record_display_name(d), number(d, dw::DW_AT_byte_size), api::OBJECT,
            d, false, {}, {}};
  case dw::DW_TAG_base_type:
    break;
  default:
    throw std::runtime_error("unsupported debug type: " + name(d));
  }
  Type t{name(d), number(d, dw::DW_AT_byte_size), api::VALUE_TYPE_UNSPECIFIED, {}, false, {}, {}};
  static const std::set<std::string> supported = {"bool",
                                                  "char",
                                                  "signed char",
                                                  "unsigned char",
                                                  "wchar_t",
                                                  "char16_t",
                                                  "char32_t",
                                                  "short",
                                                  "short int",
                                                  "unsigned short",
                                                  "unsigned short int",
                                                  "short unsigned int",
                                                  "int",
                                                  "unsigned int",
                                                  "long",
                                                  "long int",
                                                  "unsigned long",
                                                  "long unsigned int",
                                                  "unsigned long int",
                                                  "long long",
                                                  "long long int",
                                                  "unsigned long long",
                                                  "long long unsigned int",
                                                  "unsigned long long int",
                                                  "float",
                                                  "double"};
  if (!supported.count(t.spelling)) {
    throw UnsupportedDebugType("unsupported debug builtin", t.spelling);
  }
  // GCC spells these DWARF builtins differently from Clang and the demangler.
  // Use one spelling in selectors and declarations without changing the ABI.
  static const std::map<std::string, std::string> builtin_names = {
      {"short int", "short"}, {"unsigned short int", "unsigned short"},
      {"short unsigned int", "unsigned short"}, {"long int", "long"},
      {"long unsigned int", "unsigned long"}, {"unsigned long int", "unsigned long"},
      {"long long int", "long long"}, {"long long unsigned int", "unsigned long long"},
      {"unsigned long long int", "unsigned long long"}};
  if (const auto found = builtin_names.find(t.spelling); found != builtin_names.end())
    t.spelling = found->second;
  // The agent derives the wrapper type from the spelling, so a size other than the LP64 size of
  // the spelled type is left without a trace value type instead of being traced at a wrong width.
  static const std::map<std::string, std::uint64_t> lp64_sizes = {
      {"bool", 1}, {"char", 1}, {"signed char", 1}, {"unsigned char", 1},
      {"short", 2}, {"unsigned short", 2}, {"char16_t", 2},
      {"int", 4}, {"unsigned int", 4}, {"char32_t", 4}, {"wchar_t", 4},
      {"long", 8}, {"unsigned long", 8}, {"long long", 8}, {"unsigned long long", 8},
      {"float", 4}, {"double", 8}};
  if (const auto expected = lp64_sizes.find(t.spelling);
      expected == lp64_sizes.end() || expected->second != t.size)
    return t;
  // Narrow integers use the carriers of the header-prepared route: signed up to 32 bits travel as
  // int32, signed 64-bit as int64 and every unsigned width as uint64. The exact C++ type stays in
  // the spelling.
  const auto enc = number(d, dw::DW_AT_encoding);
  if (enc == dw::DW_ATE_boolean && t.size == 1) {
    t.value = api::BOOL;
  }
  if ((enc == dw::DW_ATE_signed || enc == dw::DW_ATE_signed_char) && t.size <= 4) {
    t.value = api::INT32;
  }
  if ((enc == dw::DW_ATE_signed || enc == dw::DW_ATE_signed_char) && t.size == 8) {
    t.value = api::INT64;
  }
  if (enc == dw::DW_ATE_unsigned || enc == dw::DW_ATE_unsigned_char || enc == dw::DW_ATE_UTF) {
    t.value = api::UINT64;
  }
  if (enc == dw::DW_ATE_float && t.size == 4) {
    t.value = api::FLOAT32;
  }
  if (enc == dw::DW_ATE_float && t.size == 8) {
    t.value = api::FLOAT64;
  }
  return t;
}

void describe_type_chain(DWARFDie type,
                         google::protobuf::RepeatedPtrField<api::DebugTypeLevel>* chain,
                         unsigned depth = 0) {
  if (depth > 32) throw std::runtime_error("debug field type nesting exceeds 32");
  bool is_const = false, is_volatile = false;
  unsigned qualifiers = 0;
  while (type && (type.getTag() == dw::DW_TAG_typedef ||
                  type.getTag() == dw::DW_TAG_const_type ||
                  type.getTag() == dw::DW_TAG_volatile_type)) {
    if (++qualifiers > 32) throw std::runtime_error("debug field qualifiers exceed 32");
    is_const |= type.getTag() == dw::DW_TAG_const_type;
    is_volatile |= type.getTag() == dw::DW_TAG_volatile_type;
    type = type_of(type);
  }
  auto* level = chain->Add();
  level->set_is_const(is_const);
  level->set_is_volatile(is_volatile);
  if (!type) { level->set_kind(api::DebugTypeLevel::VOID); return; }
  if (number(type, dw::DW_AT_address_class))
    throw std::runtime_error("nondefault debug address space is unsupported");
  if (type.getTag() == dw::DW_TAG_pointer_type) {
    level->set_kind(api::DebugTypeLevel::POINTER);
    level->set_byte_size(number(type, dw::DW_AT_byte_size, 8));
    describe_type_chain(type_of(type), chain, depth + 1);
  } else if (type.getTag() == dw::DW_TAG_base_type) {
    level->set_kind(api::DebugTypeLevel::BUILTIN);
    level->set_byte_size(number(type, dw::DW_AT_byte_size));
    level->set_dwarf_encoding(number(type, dw::DW_AT_encoding));
  } else {
    throw std::runtime_error("unsupported debug field type chain");
  }
}

DWARFDie declaration(DWARFDie d) {
  for (unsigned i = 0; d && i < 32; ++i) {
    auto next = d.getAttributeValueAsReferencedDie(dw::DW_AT_specification);
    if (!next) {
      next = d.getAttributeValueAsReferencedDie(dw::DW_AT_abstract_origin);
    }
    if (!next) {
      return d;
    }
    d = next;
  }
  return {};
}

std::vector<std::string> modules(std::uint32_t pid, bool include_runtime = false) {
  std::set<std::string> paths;
  const auto proc = "/proc/" + std::to_string(pid);
  const auto executable = tracer::detail::canonical_mapped_path(proc + "/exe");
  if (executable.empty()) {
    throw std::runtime_error("cannot resolve target executable path");
  }
  paths.insert(executable);
  std::ifstream maps(proc + "/maps");
  std::string line;
  while (std::getline(maps, line)) {
    std::istringstream in(line);
    std::string range, perms, offset, dev, inode, path;
    in >> range >> perms >> offset >> dev >> inode;
    std::getline(in >> std::ws, path);
    if (perms.find('x') == std::string::npos || path.empty() || path[0] != '/') {
      continue;
    }
    path = tracer::detail::canonical_mapped_path(path);
    if (path.empty()) {
      continue;
    }
    const auto base = std::filesystem::path(path).filename().string();
    bool runtime = false;
    for (const char* prefix : {"libc-", "libdl-", "librt-", "libm-", "ld-", "libc.", "ld-linux",
                               "libpthread", "libdl.", "librt.", "libm.", "libstdc++", "libgcc_s",
                               "libclang", "libLLVM", "libprotobuf", "libgrpc", "libabsl"}) {
      if (::tracer::compat::starts_with(base, prefix)) {
        runtime = true;
      }
    }
    if (!runtime || include_runtime) {
      paths.insert(path);
    }
  }
  return {paths.begin(), paths.end()};
}

void identity(api::DebugInfo& info, const std::string& path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) {
    throw std::runtime_error("cannot stat debug image: " + path);
  }
  info.set_module(tracer::detail::canonical_mapped_path(path));
  info.set_file_size(st.st_size);
}

struct ExecutableMapping {
  std::string path;
  std::string raw;
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
  std::uint64_t offset = 0;
  std::uint64_t inode = 0;
  unsigned device_major = 0;
  unsigned device_minor = 0;
  std::string device;
};

std::vector<ExecutableMapping> read_executable_mappings(
    std::uint32_t pid, const std::vector<std::string>& image_paths) {
  const std::set<std::string> path_set(image_paths.begin(), image_paths.end());
  std::ifstream maps("/proc/" + std::to_string(pid) + "/maps");
  if (!maps) {
    throw std::runtime_error("cannot read target executable mappings");
  }
  std::vector<ExecutableMapping> result;
  std::string line;
  while (std::getline(maps, line)) {
    std::istringstream in(line);
    std::string range, permissions, offset, device, inode, path;
    if (!(in >> range >> permissions >> offset >> device >> inode) ||
        permissions.size() < 3 || permissions[2] != 'x') {
      continue;
    }
    std::getline(in >> std::ws, path);
    path = tracer::detail::canonical_mapped_path(path);
    if (!::tracer::compat::contains(path_set, path)) {
      continue;
    }
    const auto dash = range.find('-');
    const auto colon = device.find(':');
    if (dash == std::string::npos || colon == std::string::npos) {
      continue;
    }
    try {
      ExecutableMapping mapping;
      mapping.path = path;
      mapping.raw = line;
      mapping.begin = std::stoull(range.substr(0, dash), nullptr, 16);
      mapping.end = std::stoull(range.substr(dash + 1), nullptr, 16);
      mapping.offset = std::stoull(offset, nullptr, 16);
      mapping.inode = std::stoull(inode);
      mapping.device_major = std::stoul(device.substr(0, colon), nullptr, 16);
      mapping.device_minor = std::stoul(device.substr(colon + 1), nullptr, 16);
      mapping.device = device;
      if (mapping.end > mapping.begin) {
        result.push_back(std::move(mapping));
      }
    } catch (...) {
      continue;
    }
  }
  std::sort(result.begin(), result.end(), [](const auto& left, const auto& right) {
    return left.raw < right.raw;
  });
  return result;
}

std::string mapping_fingerprint(
    const std::vector<std::string>& image_paths,
    const std::vector<ExecutableMapping>& executable_mappings) {
  llvm::SHA256 hash;
  for (const auto& path : image_paths) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) {
      throw std::runtime_error("cannot stat mapped debug image");
    }
    std::ostringstream identity;
    identity << path << '\0' << st.st_size << ':' << st.st_mtim.tv_sec << ':'
             << st.st_mtim.tv_nsec << ':' << st.st_ctim.tv_sec << ':'
             << st.st_ctim.tv_nsec << '\0';
    hash.update(identity.str());
  }

  for (const auto& mapping : executable_mappings) {
    std::ostringstream record;
    record << mapping.path << '\0' << mapping.begin << ':' << mapping.end << ':' << mapping.offset;
    hash.update(record.str());
  }

  const auto digest = hash.final();
  std::ostringstream fingerprint;
  for (const auto byte : digest) {
    fingerprint << std::hex << std::setw(2) << std::setfill('0')
                << static_cast<unsigned>(byte);
  }
  return fingerprint.str();
}

struct ExecutableSegment {
  std::uint64_t virtual_address = 0;
  std::uint64_t file_offset = 0;
  std::uint64_t file_size = 0;
};

std::vector<ExecutableSegment> executable_segments(
    const llvm::object::ELF64LEObjectFile& object) {
  std::vector<ExecutableSegment> result;
  auto programs = object.getELFFile().program_headers();
  if (!programs) {
    llvm::consumeError(programs.takeError());
    return result;
  }
  for (const auto& program : *programs) {
    if (program.p_type == llvm::ELF::PT_LOAD &&
        (program.p_flags & llvm::ELF::PF_X) != 0 && program.p_filesz != 0 &&
        program.p_offset <= std::numeric_limits<std::uint64_t>::max() - program.p_filesz &&
        program.p_vaddr <= std::numeric_limits<std::uint64_t>::max() - program.p_filesz) {
      result.push_back(
          {program.p_vaddr, program.p_offset, program.p_filesz});
    }
  }
  return result;
}

struct MappedExecutableRange {
  std::uint64_t begin = 0;
  std::uint64_t end = 0;
  std::uint64_t runtime_begin = 0;
};

std::vector<MappedExecutableRange> mapped_executable_ranges(
    const llvm::object::ELF64LEObjectFile& object,
    const api::DebugInfo& info,
    const std::vector<ExecutableSegment>& segments,
    const std::vector<ExecutableMapping>& mappings) {
  std::vector<MappedExecutableRange> result;
  const auto kind = object.getELFFile().getHeader().e_type;
  if (kind != llvm::ELF::ET_EXEC && kind != llvm::ELF::ET_DYN) {
    return result;
  }
  for (const auto& segment : segments) {
    const auto segment_end = segment.file_offset + segment.file_size;
    for (const auto& mapping : mappings) {
      if (mapping.path != info.module()) {
        continue;
      }
      const auto mapping_size = mapping.end - mapping.begin;
      if (mapping.offset > std::numeric_limits<std::uint64_t>::max() - mapping_size) {
        continue;
      }
      const auto mapping_end = mapping.offset + mapping_size;
      const auto file_begin = std::max(segment.file_offset, mapping.offset);
      const auto file_end = std::min(segment_end, mapping_end);
      if (file_end <= file_begin) {
        continue;
      }
      const auto virtual_begin =
          segment.virtual_address + (file_begin - segment.file_offset);
      const auto runtime_begin = mapping.begin + (file_begin - mapping.offset);
      if (kind == llvm::ELF::ET_EXEC && runtime_begin != virtual_begin) {
        continue;
      }
      result.push_back(
          {virtual_begin, virtual_begin + (file_end - file_begin), runtime_begin});
    }
  }
  return result;
}

bool contains_code_range(const std::vector<MappedExecutableRange>& ranges,
                         std::uint64_t low, std::uint64_t high) {
  return high > low &&
         std::any_of(ranges.begin(), ranges.end(), [&](const auto& range) {
           return low >= range.begin && high <= range.end;
         });
}

// Translate through the ELF segment's file offset, then the matching live
// executable mapping. This handles PIE/DSO relocation and ET_EXEC without
// assuming that a mapping's start or file offset equals the ELF load base.
std::uint64_t runtime_entry(std::uint32_t pid, const llvm::object::ELF64LEObjectFile& object,
                            const api::DebugInfo& info, std::uint64_t low, std::uint64_t high,
                            std::uint64_t* resolved_file_offset = nullptr) {
  const auto& elf = object.getELFFile();
  const auto kind = elf.getHeader().e_type;
  if (kind != llvm::ELF::ET_EXEC && kind != llvm::ELF::ET_DYN) {
    throw std::runtime_error("debug image is not an executable or shared object");
  }
  auto programs = elf.program_headers();
  if (!programs) {
    throw std::runtime_error("invalid ELF program headers: " +
                             llvm::toString(programs.takeError()));
  }
  std::set<std::uint64_t> file_offsets;
  for (const auto& p : *programs) {
    if (p.p_type != llvm::ELF::PT_LOAD || !(p.p_flags & llvm::ELF::PF_X) || low < p.p_vaddr ||
        low - p.p_vaddr >= p.p_filesz || high - low > p.p_filesz - (low - p.p_vaddr)) {
      continue;
    }
    if (p.p_offset > info.file_size() || p.p_filesz > info.file_size() - p.p_offset) {
      throw std::runtime_error("executable ELF segment exceeds debug image");
    }
    file_offsets.insert(p.p_offset + (low - p.p_vaddr));
  }
  if (file_offsets.empty()) {
    throw std::runtime_error("DWARF code range is outside executable ELF segments");
  }
  std::ifstream maps("/proc/" + std::to_string(pid) + "/maps");
  if (!maps) {
    throw std::runtime_error("cannot read target executable mappings");
  }
  std::set<std::uint64_t> entries;
  std::string line;
  while (std::getline(maps, line)) {
    std::istringstream in(line);
    std::string range, permissions, offset, device, inode;
    if (!(in >> range >> permissions >> offset >> device >> inode) || permissions.size() < 3 ||
        permissions[2] != 'x') {
      continue;
    }
    std::string path;
    std::getline(in >> std::ws, path);
    if (tracer::detail::canonical_mapped_path(path) != info.module()) {
      continue;
    }
    const auto dash = range.find('-');
    if (dash == std::string::npos) {
      throw std::runtime_error("invalid target mapping range");
    }
    const auto begin = std::stoull(range.substr(0, dash), nullptr, 16);
    const auto end = std::stoull(range.substr(dash + 1), nullptr, 16);
    const auto mapped_offset = std::stoull(offset, nullptr, 16);
    if (end <= begin) {
      throw std::runtime_error("invalid target mapping range");
    }
    for (const auto file_offset : file_offsets) {
      if (file_offset < mapped_offset || file_offset - mapped_offset >= end - begin) {
        continue;
      }
      const auto entry = begin + (file_offset - mapped_offset);
      if (high - low > end - entry || (kind == llvm::ELF::ET_EXEC && entry != low)) {
        continue;
      }
      entries.insert(entry);
      if (resolved_file_offset)
        *resolved_file_offset = file_offset;
    }
  }
  if (entries.size() != 1) {
    throw std::runtime_error("DWARF entry has no unique path-matched executable mapping");
  }
  return *entries.begin();
}

bool matches_process_bytes(std::uint32_t pid, std::uint64_t address,
                           std::string_view expected) {
  if (expected.size() > std::numeric_limits<std::uint64_t>::max() - address)
    return false;
  std::array<char, 4096> buffer;
  while (!expected.empty()) {
    const auto size = std::min(expected.size(), buffer.size());
    iovec local{buffer.data(), size};
    iovec remote{reinterpret_cast<void *>(address), size};
    if (linux_api::process_vm_readv(pid, &local, 1, &remote, 1, 0) !=
            static_cast<ssize_t>(size) ||
        std::string_view(buffer.data(), size) != expected.substr(0, size))
      return false;
    address += size;
    expected.remove_prefix(size);
  }
  return true;
}

std::optional<bool> matches_mapped_build_id(
    std::uint32_t pid, const llvm::object::ELF64LEObjectFile &object,
    std::uint64_t load_bias) {
  const auto id = llvm::object::getBuildID(&object);
  if (id.empty())
    return std::nullopt;
  // LLVM returns a view of the note descriptor in this ELF buffer.
  const auto *image = reinterpret_cast<const std::uint8_t *>(
      object.getMemoryBufferRef().getBufferStart());
  const auto offset = static_cast<std::uint64_t>(id.data() - image);
  auto programs = object.getELFFile().program_headers();
  if (!programs) {
    llvm::consumeError(programs.takeError());
    return std::nullopt;
  }
  bool loadable = false;
  for (const auto &segment : *programs) {
    if (segment.p_type != llvm::ELF::PT_LOAD || offset < segment.p_offset)
      continue;
    const auto delta = offset - segment.p_offset;
    const auto limit = std::numeric_limits<std::uint64_t>::max() - load_bias;
    if (delta > segment.p_filesz || id.size() > segment.p_filesz - delta ||
        segment.p_vaddr > limit || delta > limit - segment.p_vaddr)
      continue;
    loadable = true;
    if (matches_process_bytes(pid, load_bias + segment.p_vaddr + delta,
                              {reinterpret_cast<const char *>(id.data()), id.size()}))
      return true;
  }
  return loadable ? std::optional<bool>(false) : std::nullopt;
}

bool verified_mapping(std::uint32_t pid, const ExecutableMapping &mapping,
                      const llvm::object::ELF64LEObjectFile &object) {
  const auto bias = tracer::detail::mapped_elf_bias(object, mapping.begin, mapping.end, mapping.offset);
  return bias && tracer::detail::matches_mapped_elf(object, *bias,
      [pid](auto address, auto bytes) { return matches_process_bytes(pid, address, bytes); });
}

// DIE offsets on the path currently being described. A template argument can name a record
// whose own arguments name further records; a DIE met again on that path is a cycle and is
// described by name only, so no depth or size limit is needed to terminate.
using DescribePath = std::set<std::uint64_t>;

void describe_record(DWARFDie record, api::DebugInfo& info, bool behind_pointer = false,
                     bool template_provenance = true, DescribePath* path = nullptr);

// Keeps a record as an opaque description: no members, the alignment its own DIE declares, and
// the reason. The union tag stays, so every declaration of the record agrees.
void mark_opaque(DWARFDie record, api::DebugInfo &info, const std::string &reason) {
  info.clear_fields();
  info.clear_bases();
  info.set_record_alignment(number(record, dw::DW_AT_alignment));
  info.set_record_alignment_declared(info.record_alignment() != 0);
  info.set_record_is_union(record.getTag() == dw::DW_TAG_union_type);
  info.set_record_is_opaque(true);
  info.set_record_opaque_reason(info.record_name() + ": " + reason);
}

// A string-form attribute value, or nothing when it is absent or not a string.
std::optional<std::string> string_value(const std::optional<llvm::DWARFFormValue>& value) {
  if (!value)
    return std::nullopt;
  auto text = value->getAsCString();
  if (!text) {
    llvm::consumeError(text.takeError());
    return std::nullopt;
  }
  return *text ? std::optional<std::string>(*text) : std::nullopt;
}

std::string compile_unit_producer(DWARFDie die) {
  auto* unit = die ? die.getDwarfUnit() : nullptr;
  if (!unit)
    return {};
  return string_value(unit->getUnitDIE().find(dw::DW_AT_producer)).value_or(std::string());
}

// Qualified display name of an enumeration or record type, including its own name.
std::string type_display_name(DWARFDie die) {
  if (die.getTag() != dw::DW_TAG_enumeration_type)
    return record_display_name(die);
  const auto own = name(die);
  if (own.empty())
    return {};
  const auto scope = record_display_name(declared_scope_die(die).getParent());
  return scope.empty() ? own : scope + "::" + own;
}

// Describes the type of one template argument structurally. Anything DWARF can express here
// but this does not yet model throws, so a caller never keeps a partly described argument.
void describe_template_type(DWARFDie die, api::DebugTemplateType& out, DescribePath& path) {
  if (!die) {
    out.set_kind(api::DebugTemplateType::VOID);
    return;
  }
  const auto offset = die.getOffset();
  if (!path.insert(offset).second)
    throw std::runtime_error("cyclic template argument type");
  struct Leave {
    DescribePath& path;
    std::uint64_t offset;
    ~Leave() { path.erase(offset); }
  } leave{path, offset};
  switch (die.getTag()) {
  case dw::DW_TAG_typedef:
    describe_template_type(type_of(die), out, path);
    return;
  case dw::DW_TAG_const_type:
    describe_template_type(type_of(die), out, path);
    out.set_is_const(true);
    return;
  case dw::DW_TAG_volatile_type:
    describe_template_type(type_of(die), out, path);
    out.set_is_volatile(true);
    return;
  case dw::DW_TAG_pointer_type:
  case dw::DW_TAG_reference_type:
  case dw::DW_TAG_rvalue_reference_type:
    out.set_kind(die.getTag() == dw::DW_TAG_pointer_type ? api::DebugTemplateType::POINTER
                 : die.getTag() == dw::DW_TAG_reference_type
                     ? api::DebugTemplateType::LVALUE_REFERENCE
                     : api::DebugTemplateType::RVALUE_REFERENCE);
    out.set_byte_size(number(die, dw::DW_AT_byte_size, 8));
    describe_template_type(type_of(die), *out.mutable_element(), path);
    return;
  case dw::DW_TAG_base_type:
    out.set_kind(api::DebugTemplateType::BUILTIN);
    out.set_name(name(die));
    out.set_byte_size(number(die, dw::DW_AT_byte_size));
    out.set_dwarf_encoding(static_cast<std::uint32_t>(number(die, dw::DW_AT_encoding)));
    return;
  case dw::DW_TAG_enumeration_type: {
    out.set_kind(api::DebugTemplateType::ENUM);
    out.set_name(type_display_name(die));
    out.set_byte_size(number(die, dw::DW_AT_byte_size));
    if (out.name().empty())
      throw std::runtime_error("unnamed enumeration template argument");
    out.set_enum_scoped(number(die, dw::DW_AT_enum_class) != 0);
    // The underlying type, when the producer names one, so a consumer can declare the
    // enumeration with the size and signedness the target gave it.
    auto underlying = type_of(die);
    while (underlying && (underlying.getTag() == dw::DW_TAG_typedef ||
                          underlying.getTag() == dw::DW_TAG_const_type ||
                          underlying.getTag() == dw::DW_TAG_volatile_type))
      underlying = type_of(underlying);
    if (underlying && underlying.getTag() == dw::DW_TAG_base_type) {
      auto& element = *out.mutable_element();
      element.set_kind(api::DebugTemplateType::BUILTIN);
      element.set_name(name(underlying));
      element.set_byte_size(number(underlying, dw::DW_AT_byte_size));
      element.set_dwarf_encoding(static_cast<std::uint32_t>(number(underlying, dw::DW_AT_encoding)));
    }
    // Enclosing scope kinds, outermost first; left empty when every scope is a namespace.
    for (auto scope = declared_scope_die(die).getParent(); scope; scope = scope.getParent()) {
      const auto tag = scope.getTag();
      if (tag == dw::DW_TAG_namespace)
        out.add_scopes(api::RECORD_SCOPE_NAMESPACE);
      else if (tag == dw::DW_TAG_class_type || tag == dw::DW_TAG_structure_type ||
               tag == dw::DW_TAG_subprogram)
        out.add_scopes(api::RECORD_SCOPE_CLASS);
      else if (tag == dw::DW_TAG_union_type)
        out.add_scopes(api::RECORD_SCOPE_UNION);
    }
    auto* kinds = out.mutable_scopes();
    std::reverse(kinds->begin(), kinds->end());
    if (std::all_of(kinds->begin(), kinds->end(),
                    [](int kind) { return kind == api::RECORD_SCOPE_NAMESPACE; }))
      kinds->Clear();
    return;
  }
  case dw::DW_TAG_class_type:
  case dw::DW_TAG_structure_type:
  case dw::DW_TAG_union_type: {
    out.set_kind(api::DebugTemplateType::RECORD);
    out.set_name(record_display_name(die));
    out.set_byte_size(number(die, dw::DW_AT_byte_size));
    if (out.name().empty())
      throw std::runtime_error("unnamed record template argument");
    // The record is reached through the argument, so it is described like a record behind a
    // pointer: only its identity and layout are taken, never an ABI by value.
    api::DebugInfo nested;
    try {
      path.erase(offset);  // describe_record puts the record on the path itself.
      describe_record(die, nested, true, true, &path);
      // The program record named only as a template argument is declared from this description
      // and never compared with a compiler-built layout, so only flat members are trusted.
      if (!nested.record_is_opaque() && uses_recovered_layout(nested))
        mark_opaque(die, nested,
                    "its layout is not rebuilt when it is only a template argument");
      *out.mutable_record() = std::move(nested);
    } catch (const std::exception&) {
      out.clear_record();
    }
    return;
  }
  case dw::DW_TAG_array_type: {
    // One DW_TAG_subrange_type per dimension, outermost first: int[2][3] is an array of two
    // arrays of three. A dimension without a bound (int[]) keeps has_array_count unset.
    auto* level = &out;
    bool first = true;
    for (const auto child : die.children()) {
      if (child.getTag() != dw::DW_TAG_subrange_type)
        continue;
      if (!first)
        level = level->mutable_element();
      first = false;
      level->set_kind(api::DebugTemplateType::ARRAY);
      if (const auto count = child.find(dw::DW_AT_count); count && count->getAsUnsignedConstant()) {
        level->set_has_array_count(true);
        level->set_array_count(*count->getAsUnsignedConstant());
      } else if (const auto upper = child.find(dw::DW_AT_upper_bound);
                 upper && upper->getAsUnsignedConstant()) {
        level->set_has_array_count(true);
        level->set_array_count(*upper->getAsUnsignedConstant() + 1);
      }
    }
    level->set_kind(api::DebugTemplateType::ARRAY);
    describe_template_type(type_of(die), *level->mutable_element(), path);
    return;
  }
  case dw::DW_TAG_subroutine_type:
    out.set_kind(api::DebugTemplateType::FUNCTION);
    describe_template_type(type_of(die), *out.mutable_element(), path);
    for (const auto child : die.children()) {
      if (child.getTag() == dw::DW_TAG_formal_parameter)
        describe_template_type(type_of(child), *out.add_parameters(), path);
      else if (child.getTag() == dw::DW_TAG_unspecified_parameters)
        out.set_function_variadic(true);
    }
    return;
  default:
    throw std::runtime_error("unsupported template argument type");
  }
}

// The integral DW_AT_const_value of a value parameter as decimal text. A DWARF data form
// carries neither the signedness nor the width of the value: producers write a non-negative
// constant in the smallest DW_FORM_dataN that holds it, so 200 of type int arrives as one byte.
// Both therefore come from the parameter's type, never from the form.
std::optional<std::string> template_constant_text(DWARFDie parameter,
                                                  const api::DebugTemplateType& type) {
  const auto value = parameter.find(dw::DW_AT_const_value);
  if (!value)
    return std::nullopt;
  const auto form = value->getForm();
  const bool signed_form = form == dw::DW_FORM_sdata || form == dw::DW_FORM_implicit_const;
  // An enumeration constant is read through the enumeration's underlying type.
  const auto* builtin = &type;
  if (type.kind() == api::DebugTemplateType::ENUM && type.has_element())
    builtin = &type.element();
  bool is_signed = signed_form;
  std::uint64_t width = type.byte_size();
  if (builtin->kind() == api::DebugTemplateType::BUILTIN) {
    is_signed = builtin->dwarf_encoding() == dw::DW_ATE_signed ||
                builtin->dwarf_encoding() == dw::DW_ATE_signed_char;
    width = builtin->byte_size();
  }
  std::uint64_t bits = 0;
  if (signed_form) {
    const auto signed_value = value->getAsSignedConstant();
    if (!signed_value)
      return std::nullopt;
    bits = static_cast<std::uint64_t>(*signed_value);
  } else {
    const auto unsigned_value = value->getAsUnsignedConstant();
    if (!unsigned_value)
      return std::nullopt;
    bits = *unsigned_value;
  }
  if (width >= 1 && width < 8) {
    const auto used = width * 8;
    bits &= (std::uint64_t{1} << used) - 1;
    if (is_signed && (bits >> (used - 1)) != 0)
      bits |= ~std::uint64_t{0} << used;
  }
  return is_signed ? std::to_string(static_cast<std::int64_t>(bits)) : std::to_string(bits);
}

void describe_template_argument(DWARFDie parameter, api::DebugTemplateArgument& out,
                                DescribePath& path) {
  out.set_parameter_name(name(parameter));
  out.set_is_default(number(parameter, dw::DW_AT_default_value) != 0);
  switch (parameter.getTag()) {
  case dw::DW_TAG_template_type_parameter:
    out.set_kind(api::DebugTemplateArgument::TYPE);
    describe_template_type(type_of(parameter), *out.mutable_type(), path);
    return;
  case dw::DW_TAG_template_value_parameter: {
    out.set_kind(api::DebugTemplateArgument::VALUE);
    describe_template_type(type_of(parameter), *out.mutable_type(), path);
    if (const auto text = template_constant_text(parameter, out.type())) {
      out.set_has_constant_value(true);
      out.set_constant_value(*text);
    }
    return;
  }
  case dw::DW_TAG_GNU_template_template_param: {
    out.set_kind(api::DebugTemplateArgument::TEMPLATE);
    const auto text = string_value(parameter.find(dw::DW_AT_GNU_template_name));
    if (!text || text->empty())
      throw std::runtime_error("template template argument without a name");
    out.set_template_name(*text);
    return;
  }
  case dw::DW_TAG_GNU_template_parameter_pack:
    out.set_kind(api::DebugTemplateArgument::PACK);
    for (const auto element : parameter.children())
      describe_template_argument(element, *out.add_pack_elements(), path);
    return;
  default:
    throw std::runtime_error("unsupported template parameter tag");
  }
}

// Reads the record's template parameters from DWARF. A record with none, or with one this
// cannot describe, keeps an empty list: the display name is then the only evidence.
void describe_template_arguments(DWARFDie record, api::DebugInfo& info, DescribePath& path) {
  info.clear_template_arguments();
  try {
    for (const auto child : record.children()) {
      switch (child.getTag()) {
      case dw::DW_TAG_template_type_parameter:
      case dw::DW_TAG_template_value_parameter:
      case dw::DW_TAG_GNU_template_template_param:
      case dw::DW_TAG_GNU_template_parameter_pack:
        describe_template_argument(child, *info.add_template_arguments(), path);
        break;
      default:
        break;
      }
    }
  } catch (const std::exception&) {
    info.clear_template_arguments();
  }
}

// A record whose layout the debug data cannot describe. The layout readers throw it with the
// reason; describe_record turns it into an opaque description that keeps that reason.
struct OpaqueLayout : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// The type behind typedefs and cv-qualifiers. `qualified` is set when a cv-qualifier was passed.
DWARFDie unqualified_type(DWARFDie type, bool *qualified = nullptr) {
  std::set<std::uint64_t> seen;  // A typedef that names itself is malformed data.
  while (type) {
    const auto tag = type.getTag();
    if (tag != dw::DW_TAG_typedef && tag != dw::DW_TAG_const_type &&
        tag != dw::DW_TAG_volatile_type)
      break;
    if (!seen.insert(type.getOffset()).second)
      return {};
    if (qualified && tag != dw::DW_TAG_typedef)
      *qualified = true;
    type = type_of(type);
  }
  return type;
}

bool is_standard_library_name(const std::string &display) {
  return ::tracer::compat::starts_with(display, "std::") ||
         ::tracer::compat::starts_with(display, "__gnu_cxx::") ||
         ::tracer::compat::starts_with(display, "__cxxabiv1::");
}

bool is_record_tag(DWARFDie type) {
  if (!type)
    return false;
  const auto tag = type.getTag();
  return tag == dw::DW_TAG_class_type || tag == dw::DW_TAG_structure_type ||
         tag == dw::DW_TAG_union_type;
}

// What a record's name says about whether a callback can declare it from text, as a noun phrase
// for a diagnostic; empty when it can.
std::string undeclarable_record(DWARFDie record, const std::string &display) {
  if (display.empty())
    return "a type nested in an unnamed class";
  for (auto scope = record.getParent(); scope; scope = scope.getParent())
    if (scope.getTag() == dw::DW_TAG_subprogram || scope.getTag() == dw::DW_TAG_lexical_block)
      return "a type declared inside a function";
  if (in_anonymous_namespace(record))
    return "a type in an anonymous namespace";
  const auto outermost = display.substr(0, display.find("::"));
  if (outermost == "std" || outermost == "__gnu_cxx" || outermost == "__cxxabiv1")
    return "a standard-library type";
  if (display.find('<') != std::string::npos)
    return "a class template specialization";
  std::size_t begin = 0;
  while (true) {
    const auto end = display.find("::", begin);
    const auto part = display.substr(begin, end == std::string::npos ? end : end - begin);
    const bool plain = !part.empty() && !std::isdigit(static_cast<unsigned char>(part[0])) &&
                       std::all_of(part.begin(), part.end(), [](unsigned char c) {
                         return std::isalnum(c) || c == '_';
                       });
    if (!plain)
      return "a type whose name is not a plain identifier path";
    if (end == std::string::npos)
      return {};
    begin = end + 2;
  }
}

void describe_record_scopes(DWARFDie record, api::DebugInfo &info) {
  // Keep each enclosing scope's kind: a class scope cannot be rebuilt as a namespace.
  for (auto scope = record.getParent(); scope; scope = scope.getParent()) {
    const auto tag = scope.getTag();
    if (tag == dw::DW_TAG_namespace || tag == dw::DW_TAG_subprogram)
      info.add_record_scopes(api::RECORD_SCOPE_NAMESPACE);
    else if (tag == dw::DW_TAG_class_type || tag == dw::DW_TAG_structure_type)
      info.add_record_scopes(api::RECORD_SCOPE_CLASS);
    else if (tag == dw::DW_TAG_union_type)
      info.add_record_scopes(api::RECORD_SCOPE_UNION);
  }
  auto *kinds = info.mutable_record_scopes();
  std::reverse(kinds->begin(), kinds->end());
  if (std::all_of(kinds->begin(), kinds->end(),
                  [](int kind) { return kind == api::RECORD_SCOPE_NAMESPACE; }))
    kinds->Clear();
}

void describe_record_convention(DWARFDie record, api::DebugInfo &info) {
  const auto record_calling_convention = number(record, dw::DW_AT_calling_convention, 0);
  info.set_record_pass_by_reference(record_calling_convention == dw::DW_CC_pass_by_reference);
  info.set_record_calling_convention(
      record_calling_convention == dw::DW_CC_pass_by_value
          ? api::RECORD_PASS_BY_VALUE
          : (record_calling_convention == dw::DW_CC_pass_by_reference
                 ? api::RECORD_PASS_BY_REFERENCE
                 : api::RECORD_CALLING_CONVENTION_UNSPECIFIED));
}

std::string access_text(DWARFDie member, DWARFDie owner, bool unnamed_owner) {
  const auto access = unnamed_owner
                          ? dw::DW_ACCESS_public
                          : number(member, dw::DW_AT_accessibility,
                                   owner.getTag() == dw::DW_TAG_class_type
                                       ? dw::DW_ACCESS_private
                                       : dw::DW_ACCESS_public);
  return access == dw::DW_ACCESS_private     ? "private"
         : access == dw::DW_ACCESS_protected ? "protected"
                                             : "public";
}

// Reads one record's layout (bases, then members in declaration order) into `info`, whose name,
// scopes and size are already set. Throws OpaqueLayout, with the plain reason, for a shape the
// debug data does not let the agent rebuild and verify. `unnamed` is a record that is the type
// of an unnamed or anonymous member: its members are public.
void describe_layout(DWARFDie record, api::DebugInfo &info, DescribePath &path, bool unnamed);

// A base class or member class that is described as a record of its own.
void describe_named_record(DWARFDie record, api::DebugInfo &info, DescribePath &path) {
  info.set_record_name(record_display_name(record));
  describe_record_scopes(record, info);
  info.set_record_size(number(record, dw::DW_AT_byte_size));
  describe_record_convention(record, info);
  describe_layout(record, info, path, false);
}

struct LayoutReader {
  DWARFDie record;
  api::DebugInfo &info;
  DescribePath &path;
  bool unnamed;
  bool is_union;
  std::uint64_t natural_alignment = 1;

  bool fits(std::uint64_t offset, std::uint64_t size) const {
    return offset <= info.record_size() && size <= info.record_size() - offset;
  }

  void base(DWARFDie inheritance) {
    const auto type = unqualified_type(type_of(inheritance));
    const auto shown = type ? record_display_name(type) : std::string();
    if (number(inheritance, dw::DW_AT_virtuality))
      throw OpaqueLayout("virtual base class " + shown +
                         ": its location is found at run time and is not rebuilt from debug "
                         "data");
    const auto location = inheritance.find(dw::DW_AT_data_member_location);
    const auto offset = location ? location->getAsUnsignedConstant() : std::nullopt;
    if (!offset)
      throw OpaqueLayout("virtual base class " + shown +
                         ": its location is found at run time and is not rebuilt from debug "
                         "data");
    if (!type || (type.getTag() != dw::DW_TAG_class_type &&
                  type.getTag() != dw::DW_TAG_structure_type))
      throw OpaqueLayout("base class " + (shown.empty() ? std::string("(unnamed)") : shown) +
                         " is not a class that debug data describes");
    if (const auto phrase = undeclarable_record(type, shown); !phrase.empty())
      throw OpaqueLayout("base class " + shown + " is " + phrase +
                         ", which is not rebuilt from debug data");
    auto *described = info.add_bases();
    try {
      describe_named_record(type, *described->mutable_record(), path);
    } catch (const OpaqueLayout &reason) {
      throw OpaqueLayout("base class " + shown + ": " + reason.what());
    }
    const auto size = described->record().record_size();
    if (!fits(*offset, size))
      throw OpaqueLayout("base class " + shown + " does not fit in the record");
    described->set_byte_offset(*offset);
    described->set_access(access_text(inheritance, record, false));
    natural_alignment = std::max(natural_alignment, described->record().record_alignment());
  }

  // A bit-field of a plain integer type; its position is a bit offset from the record start.
  void bit_field(DWARFDie member, const std::string &field_name, std::uint64_t offset,
                 const std::string &label) {
    // DWARF does not list unnamed bit-fields: the padding is reproduced from the gaps.
    if (field_name.empty())
      return;
    const auto declared = type_of(member);
    const auto core = unqualified_type(declared);
    if (!core || core.getTag() != dw::DW_TAG_base_type)
      throw OpaqueLayout(label + " is a bit-field of a type that is not a plain integer");
    const auto encoding = number(core, dw::DW_AT_encoding);
    if (encoding != dw::DW_ATE_boolean && encoding != dw::DW_ATE_signed &&
        encoding != dw::DW_ATE_unsigned && encoding != dw::DW_ATE_signed_char &&
        encoding != dw::DW_ATE_unsigned_char && encoding != dw::DW_ATE_UTF)
      throw OpaqueLayout(label + " is a bit-field of a type that is not a plain integer");
    Type t;
    try {
      t = read_type(declared);
    } catch (const std::exception &error) {
      throw OpaqueLayout(label + " has a type that is not rebuilt from debug data (" +
                         error.what() + ")");
    }
    const auto width = number(member, dw::DW_AT_bit_size);
    std::uint64_t bit_offset = 0;
    if (const auto direct = member.find(dw::DW_AT_data_bit_offset)) {
      const auto value = direct->getAsUnsignedConstant();
      if (!value)
        throw OpaqueLayout(label + " has a bit offset that is not constant");
      bit_offset = *value;
    } else {
      // The DWARF 2-4 form counts from the most significant bit of the storage unit.
      const auto legacy = member.find(dw::DW_AT_bit_offset);
      const auto from_top = legacy ? legacy->getAsUnsignedConstant() : std::nullopt;
      if (!from_top)
        throw OpaqueLayout(label + " has no bit offset in the debug data");
      const auto storage = number(member, dw::DW_AT_byte_size, t.size);
      const auto end = (offset + storage) * 8;
      if (end < *from_top + width)
        throw OpaqueLayout(label + " has an inconsistent bit offset in the debug data");
      bit_offset = end - *from_top - width;
    }
    if (!width || !t.size || width > t.size * 8 ||
        bit_offset + width > info.record_size() * 8)
      throw OpaqueLayout(label + " does not fit in the record");
    auto *f = info.add_fields();
    f->set_name(field_name);
    f->set_builtin_type(t.spelling);
    try {
      describe_type_chain(declared, f->mutable_type_chain());
    } catch (const std::exception &error) {
      throw OpaqueLayout(label + " has a type that is not rebuilt from debug data (" +
                         error.what() + ")");
    }
    f->set_byte_offset(bit_offset / 8);
    f->set_byte_size(t.size);
    f->set_access(access_text(member, record, unnamed));
    f->set_bit_size(static_cast<std::uint32_t>(width));
    f->set_bit_offset(bit_offset);
    natural_alignment = std::max(natural_alignment, std::min<std::uint64_t>(t.size, 8));
  }

  void member(DWARFDie member) {
    const auto field_name = name(member);
    if (number(member, dw::DW_AT_artificial) &&
        ::tracer::compat::starts_with(field_name, "_vptr"))
      throw OpaqueLayout("it has virtual functions (a vtable pointer); dynamic classes are not "
                         "rebuilt from debug data");
    const auto label = field_name.empty() ? std::string("an anonymous member")
                                          : "member '" + field_name + "'";
    // Static data members have no object offset. Ignore only declarations explicitly marked
    // external/declaration; a missing location on an ordinary member means the instance layout
    // is incomplete (a union member sits at offset zero).
    const auto location = member.find(dw::DW_AT_data_member_location);
    std::uint64_t offset = 0;
    if (location) {
      const auto value = location->getAsUnsignedConstant();
      if (!value)
        throw OpaqueLayout(label + " is not at a constant offset");
      offset = *value;
    } else if (!member.find(dw::DW_AT_data_bit_offset)) {
      if (number(member, dw::DW_AT_external) || number(member, dw::DW_AT_declaration))
        return;
      if (!is_union)
        throw OpaqueLayout(label + " has no offset in the debug data");
    }
    if (member.find(dw::DW_AT_bit_size)) {
      bit_field(member, field_name, offset, label);
      return;
    }

    const auto declared = type_of(member);
    bool qualified = false;
    auto core = unqualified_type(declared, &qualified);
    auto element = declared;
    std::vector<std::uint64_t> extents;
    while (core && core.getTag() == dw::DW_TAG_array_type) {
      if (qualified)
        throw OpaqueLayout(label + " is a const or volatile qualified array");
      bool any = false;
      for (const auto dimension : core.children()) {
        if (dimension.getTag() != dw::DW_TAG_subrange_type)
          continue;
        any = true;
        std::optional<std::uint64_t> extent;
        if (const auto count = dimension.find(dw::DW_AT_count)) {
          extent = count->getAsUnsignedConstant();
        } else if (const auto upper = dimension.find(dw::DW_AT_upper_bound)) {
          const auto bound = upper->getAsUnsignedConstant();
          if (bound && *bound != std::numeric_limits<std::uint64_t>::max())
            extent = *bound + 1;
        }
        if (!extent || !*extent)
          throw OpaqueLayout(label + " is an array without a known size");
        extents.push_back(*extent);
      }
      if (!any)
        throw OpaqueLayout(label + " is an array without a known size");
      element = type_of(core);
      qualified = false;
      core = unqualified_type(element, &qualified);
    }
    std::uint64_t count = 1;
    for (const auto extent : extents) {
      if (count > std::numeric_limits<std::uint64_t>::max() / extent)
        throw OpaqueLayout(label + " is an array too large to describe");
      count *= extent;
    }

    auto *f = info.add_fields();
    f->set_name(field_name);
    f->set_access(access_text(member, record, unnamed));
    f->set_alignment(number(member, dw::DW_AT_alignment));
    for (const auto extent : extents)
      f->add_array_extents(extent);
    std::uint64_t element_size = 0, element_alignment = 1;

    if (is_record_tag(core)) {
      if (qualified)
        throw OpaqueLayout(label + " has a const or volatile qualified class type");
      element_size = number(core, dw::DW_AT_byte_size);
      auto &described = *f->mutable_record();
      const bool unnamed_type = name(core).empty();
      if (unnamed_type) {
        if (field_name.empty() && !extents.empty())
          throw OpaqueLayout("an anonymous member is an array");
        described.set_record_size(element_size);
        try {
          describe_layout(core, described, path, true);
        } catch (const OpaqueLayout &reason) {
          throw OpaqueLayout(label + " of an unnamed class type: " + reason.what());
        }
      } else {
        if (field_name.empty())
          throw OpaqueLayout("an anonymous member has the named type " +
                             record_display_name(core));
        const auto shown = record_display_name(core);
        if (const auto phrase = undeclarable_record(core, shown); !phrase.empty())
          throw OpaqueLayout(label + " has the type " + (shown.empty() ? "(unnamed)" : shown) +
                             ", " + phrase + ", which is not rebuilt from debug data");
        try {
          describe_named_record(core, described, path);
        } catch (const OpaqueLayout &reason) {
          throw OpaqueLayout(label + " of type " + shown + ": " + reason.what());
        }
      }
      element_alignment = described.record_alignment();
    } else {
      if (field_name.empty())
        throw OpaqueLayout("a member without a name is not a class type");
      Type t;
      try {
        t = read_type(element);
      } catch (const std::exception &error) {
        throw OpaqueLayout(label + " has a type that is not rebuilt from debug data (" +
                           error.what() + ")");
      }
      if (t.enumeration)
        throw OpaqueLayout(label + " is the enumeration " + t.spelling +
                           ", which is not rebuilt from debug data");
      if (t.reference)
        throw OpaqueLayout(label + " is the reference " + t.spelling +
                           "; reference members are not rebuilt from debug data");
      if (t.record)
        throw OpaqueLayout(label + " is a pointer to the class " + t.spelling +
                           "; pointers to classes are not rebuilt from debug data");
      if (!t.size)
        throw OpaqueLayout(label + " has no size in the debug data");
      f->set_builtin_type(t.spelling);
      try {
        describe_type_chain(element, f->mutable_type_chain());
      } catch (const std::exception &error) {
        throw OpaqueLayout(label + " has a type that is not rebuilt from debug data (" +
                           error.what() + ")");
      }
      element_size = t.size;
      element_alignment = std::min<std::uint64_t>(t.size, 8);
    }
    if (!element_size || count > std::numeric_limits<std::uint64_t>::max() / element_size ||
        !fits(offset, element_size * count))
      throw OpaqueLayout(label + " does not fit in the record");
    f->set_byte_offset(offset);
    f->set_byte_size(element_size * count);
    natural_alignment =
        std::max({natural_alignment, element_alignment, f->alignment()});
  }
};

// A record held by value holds its description as two nested protobuf messages (DebugField,
// DebugInfo), and the parser of the control channel refuses a message nested more than 100 levels
// (the default of protobuf). A description that deep is not sent at all: the RPC that carries it
// fails without a reason. 48 records were measured to pass; the bound keeps slack for the messages
// that wrap the description. A record nested deeper is described as opaque (size and alignment).
constexpr std::size_t kMaxDescribedRecordNesting = 44;

void describe_layout(DWARFDie record, api::DebugInfo &info, DescribePath &path, bool unnamed) {
  // A class cannot hold itself or a base of itself by value, so a record met again on its own
  // path is malformed debug data. The path ends with this call, also when it throws.
  if (!path.insert(record.getOffset()).second)
    throw OpaqueLayout("its members refer back to the class itself in the debug data");
  struct Leave {
    DescribePath &path;
    std::uint64_t offset;
    ~Leave() { path.erase(offset); }
  } leave{path, record.getOffset()};
  if (path.size() > kMaxDescribedRecordNesting)
    throw OpaqueLayout("it is nested more than " + std::to_string(kMaxDescribedRecordNesting) +
                       " records deep, more than the control channel can carry as a description");
  if (number(record, dw::DW_AT_declaration) || !info.record_size()) {
    const auto shown = record_display_name(record);
    throw OpaqueLayout("debug data of this module only declares " +
                       (shown.empty() ? std::string("this class") : shown) +
                       "; its members are described where the class is defined");
  }
  const bool is_union = record.getTag() == dw::DW_TAG_union_type;
  info.set_record_is_union(is_union);
  LayoutReader reader{record, info, path, unnamed, is_union};
  for (auto child : record.children()) {
    if (child.getTag() == dw::DW_TAG_inheritance)
      reader.base(child);
    else if (child.getTag() == dw::DW_TAG_member)
      reader.member(child);
  }
  const auto declared_alignment = number(record, dw::DW_AT_alignment);
  info.set_record_alignment(declared_alignment ? declared_alignment : reader.natural_alignment);
  info.set_record_alignment_declared(declared_alignment != 0);
}

// A record in an anonymous namespace is accepted only behind a pointer or reference: the
// callback then observes an address, and members are read only from the checked DWARF layout.
// By value it would need the original type's ABI, which no callback representation provides.
// `template_provenance` adds the DWARF template arguments and the producer. They are evidence
// for identity checks and diagnostics, not part of an entry's ABI contract, so contract
// comparisons between two definitions of one function leave them out.
void describe_record(DWARFDie record, api::DebugInfo& info, bool behind_pointer,
                     bool template_provenance, DescribePath* path) {
  const bool is_union = record.getTag() == dw::DW_TAG_union_type;
  if (record.getTag() != dw::DW_TAG_class_type && record.getTag() != dw::DW_TAG_structure_type &&
      !is_union) {
    throw std::runtime_error("unsupported debug receiver");
  }
  info.set_record_name(record_display_name(record));
  if (template_provenance) {
    DescribePath local;
    DescribePath& active = path ? *path : local;
    // A record already on the path keeps only its name and layout; its arguments are on the
    // path above it.
    if (active.insert(record.getOffset()).second) {
      describe_template_arguments(record, info, active);
      active.erase(record.getOffset());
    }
    info.set_producer(compile_unit_producer(record));
  }
  if (in_anonymous_namespace(record)) {
    if (!behind_pointer)
      throw std::runtime_error("anonymous-namespace record by value is unsupported");
    info.set_record_identity(record_identity(record));
  }
  describe_record_scopes(record, info);
  info.set_record_size(number(record, dw::DW_AT_byte_size));
  describe_record_convention(record, info);
  info.set_receiver_volatile(false);
  if (info.record_name().empty())
    throw std::runtime_error("incomplete debug record identity");
  info.set_record_is_union(is_union);
  try {
    DescribePath layout_path;
    describe_layout(record, info, layout_path, false);
    // A record described through its standard-library header keeps only the flat layout it had
    // before: the header, not debug data, supplies the rest.
    if (is_standard_library_name(info.record_name()) && uses_recovered_layout(info))
      throw OpaqueLayout("its layout is supplied by the standard library's own header, not "
                         "rebuilt from debug data");
    if (info.fields_size() == 0 && info.bases_size() == 0) {
      // A class without data members keeps the alignment it was described with.
      const auto alignment = info.record_alignment();
      mark_opaque(record, info, "it has no data members in the debug data");
      info.set_record_alignment(alignment);
    }
  } catch (const OpaqueLayout &opaque) {
    mark_opaque(record, info, opaque.what());
  }
}

void describe_methods(DWARFDie record, api::DebugInfo &info) {
  std::set<std::string> seen;
  for (auto method_die : record.children()) {
    if (method_die.getTag() != dw::DW_TAG_subprogram)
      continue;
    auto method = declaration(method_die);
    if (name(method) == name(record) ||
        ::tracer::compat::starts_with(name(method), "~"))
      continue;
    const auto accessibility = number(
        method, dw::DW_AT_accessibility,
        record.getTag() == dw::DW_TAG_class_type ? dw::DW_ACCESS_private
                                                 : dw::DW_ACCESS_public);
    const char *linkage = method_die.getName(llvm::DINameKind::LinkageName);
    if (accessibility != dw::DW_ACCESS_public || !linkage || !*linkage ||
        !seen.insert(linkage).second) {
      continue;
    }
    api::DebugMethod described;
    described.set_name(name(method));
    described.set_linkage_symbol(linkage);
    const auto calling_convention =
        number(method, dw::DW_AT_calling_convention, dw::DW_CC_normal);
    described.set_calling_convention(calling_convention);
    bool variadic = false;
    for (auto child : method_die.children())
      variadic |= child.getTag() == dw::DW_TAG_unspecified_parameters;
    described.set_is_variadic(variadic);
    described.set_is_virtual(number(method, dw::DW_AT_virtuality) != 0);
    if (auto return_die = type_of(method)) {
      try {
        const auto returned = read_type(return_die);
        // Recovered receiver classes do not declare enumerations, so such a method is skipped.
        if (returned.enumeration)
          continue;
        described.set_cpp_result_type(returned.spelling);
      } catch (const std::exception &) {
        continue;
      }
    } else {
      described.set_cpp_result_type("void");
    }
    bool has_this = false;
    bool unsupported = calling_convention != dw::DW_CC_normal || variadic;
    DWARFDie object_pointer = method_die.getAttributeValueAsReferencedDie(
        dw::DW_AT_object_pointer);
    if (!object_pointer)
      object_pointer = method.getAttributeValueAsReferencedDie(
          dw::DW_AT_object_pointer);
    bool first_formal = true;
    for (auto parameter : method_die.children()) {
      if (parameter.getTag() != dw::DW_TAG_formal_parameter)
        continue;
      const bool is_object_pointer =
          (object_pointer &&
           object_pointer.getOffset() == parameter.getOffset()) ||
          (!object_pointer && first_formal &&
           number(parameter, dw::DW_AT_artificial));
      first_formal = false;
      if (is_object_pointer) {
        has_this = true;
        auto this_type = type_of(parameter);
        while (this_type && (this_type.getTag() == dw::DW_TAG_const_type ||
                             this_type.getTag() == dw::DW_TAG_volatile_type ||
                             this_type.getTag() == dw::DW_TAG_typedef)) {
          described.set_is_const(described.is_const() ||
                                 this_type.getTag() == dw::DW_TAG_const_type);
          described.set_is_volatile(
              described.is_volatile() ||
              this_type.getTag() == dw::DW_TAG_volatile_type);
          this_type = type_of(this_type);
        }
        if (!this_type || this_type.getTag() != dw::DW_TAG_pointer_type) {
          unsupported = true;
          break;
        }
        this_type = type_of(this_type);
        while (this_type && (this_type.getTag() == dw::DW_TAG_const_type ||
                             this_type.getTag() == dw::DW_TAG_volatile_type ||
                             this_type.getTag() == dw::DW_TAG_typedef)) {
          described.set_is_const(described.is_const() ||
                                 this_type.getTag() == dw::DW_TAG_const_type);
          described.set_is_volatile(
              described.is_volatile() ||
              this_type.getTag() == dw::DW_TAG_volatile_type);
          this_type = type_of(this_type);
        }
        continue;
      }
      if (number(parameter, dw::DW_AT_artificial)) {
        unsupported = true;
        break;
      }
      try {
        const auto read = read_type(type_of(parameter));
        if (read.enumeration) {
          unsupported = true;
          break;
        }
        described.add_cpp_parameter_types(read.spelling);
      } catch (const std::exception &) {
        unsupported = true;
        break;
      }
    }
    described.set_is_static(!has_this);
    described.set_ref_qualifier(
        number(method, dw::DW_AT_rvalue_reference)
            ? "&&"
            : (number(method, dw::DW_AT_reference) ? "&" : ""));
    // Keep unsupported declarations in metadata so the agent can fail closed
    // before either a header declaration or a process symbol can bind them.
    (void)unsupported;
    *info.add_methods() = std::move(described);
  }
}

struct PreviewName {
  std::string qualified;
  std::string selector;
};

PreviewName preview_name(const std::string &linkage, std::string fallback);
int cdtor_kind(const std::string &linkage);

// Match a bare name or the name followed by its parameter list. A template
// argument can itself contain parentheses, for example void (*)(int).
bool selects_name(const std::string &selector, const std::string &name) {
  return !name.empty() && ::tracer::compat::starts_with(selector, name) &&
         (selector.size() == name.size() || selector[name.size()] == '(');
}

struct CallableShape {
  api::Signature signature;
  DWARFDie receiver;
  bool receiver_const = false;
  bool receiver_volatile = false;
  std::string result_spelling;
  std::string selector;
  std::string dwarf_selector;
  std::vector<api::DebugArgument> arguments;
  std::vector<std::string> argument_names;
  bool variadic = false;
  // The enumeration the result names by value or behind pointers and references, if any.
  std::optional<api::DebugTemplateType> result_enum;
};

// The enumeration a type names, described the way a template argument enumeration is.
std::optional<api::DebugTemplateType> describe_enumeration(const Type &type) {
  if (!type.enumeration)
    return std::nullopt;
  api::DebugTemplateType out;
  DescribePath path;
  describe_template_type(type.enumeration, out, path);
  if (out.name() != enumeration_name(type.enumeration))
    throw std::runtime_error("inconsistent debug enumeration name " + out.name());
  return out;
}

// Reads the type of the result or of one parameter. A type that cannot be traced is reported with
// its role and callable, so the diagnostic says which part of which callable it is.
Type read_role_type(DWARFDie type, const std::string &role) {
  try {
    return read_type(type);
  } catch (const UnsupportedDebugType &error) {
    throw std::runtime_error(error.with_role(role));
  }
}

// The receiver is identified by DW_AT_object_pointer, which a producer may attach to the concrete
// entry, its declaration or an origin of either, and which may name the parameter itself or its
// abstract origin. A producer may also omit the receiver's name, so the name is only a fallback.
bool is_object_pointer_parameter(DWARFDie parameter, const std::vector<DWARFDie> &owners) {
  std::vector<uint64_t> identities;
  for (auto d = parameter; d; ) {
    identities.push_back(d.getOffset());
    auto next = d.getAttributeValueAsReferencedDie(dw::DW_AT_abstract_origin);
    if (!next || next.getOffset() == d.getOffset() || identities.size() > 8)
      break;
    d = next;
  }
  for (auto owner : owners) {
    for (int depth = 0; owner && depth < 8; ++depth) {
      auto pointer = owner.getAttributeValueAsReferencedDie(dw::DW_AT_object_pointer);
      if (pointer) {
        for (auto id : identities)
          if (id == pointer.getOffset())
            return true;
      }
      auto next = owner.getAttributeValueAsReferencedDie(dw::DW_AT_specification);
      if (!next)
        next = owner.getAttributeValueAsReferencedDie(dw::DW_AT_abstract_origin);
      if (!next || next.getOffset() == owner.getOffset())
        break;
      owner = next;
    }
  }
  return false;
}

// Whether a callable is a constructor or a destructor. A destructor is named `~T`. A constructor
// is recognized from the Itanium name of its entry point (C1..C5), because its DWARF name need not
// be the name of its class: the constructors of the specialization `Box<int>` are named `Box`,
// and a producer may name a constructor template specialization `Box<int>` in a class `Box`. A
// description without a linkage name is compared by name, without template arguments.
bool is_special_member(DWARFDie die, DWARFDie decl) {
  const auto member = name(decl);
  if (::tracer::compat::starts_with(member, "~"))
    return true;
  for (auto entry : {die, decl}) {
    const char *linkage = entry ? entry.getName(llvm::DINameKind::LinkageName) : nullptr;
    if (linkage && cdtor_kind(linkage))
      return true;
  }
  const auto record = name(decl.getParent());
  return member.substr(0, member.find('<')) == record.substr(0, record.find('<'));
}

// `template_provenance` is passed on to describe_record for the argument records: only the
// description a probe is built from carries template arguments and the producer. Contract
// comparisons and discovery leave them out, so two definitions of one function from units
// built with different flags still have one contract.
CallableShape describe_callable(DWARFDie die, DWARFDie decl,
                                const PreviewName &display = {}, bool allow_virtual_entry = false,
                                bool allow_variadic = false, bool template_provenance = false) {
  // Constructors and destructors are concrete entry points (C1/C2, D0/D1/D2) even when the
  // destructor is virtual; a caller chooses one by its linkage symbol.
  const bool special_member = is_special_member(die, decl);
  if (number(decl, dw::DW_AT_calling_convention, dw::DW_CC_normal) != dw::DW_CC_normal) {
    throw std::runtime_error("nondefault debug calling convention is unsupported");
  }
  if (!allow_virtual_entry && !special_member && number(decl, dw::DW_AT_virtuality)) {
    throw std::runtime_error("virtual debug methods are unsupported");
  }

  CallableShape result;
  const auto result_role = "the result of " + qualified(decl);
  const auto return_type = read_role_type(type_of(decl), result_role);
  if (return_type.value == api::VALUE_TYPE_UNSPECIFIED) {
    throw std::runtime_error(return_type.unsupported
                                 ? return_type.unsupported->with_role(result_role)
                                 : "unsupported debug return ABI");
  }
  result.signature.set_result(return_type.value);
  result.result_spelling = return_type.spelling;
  result.result_enum = describe_enumeration(return_type);

  std::vector<DWARFDie> params;
  for (auto child : die.children()) {
    if (child.getTag() == dw::DW_TAG_formal_parameter) {
      params.push_back(child);
    }
  }
  if (params.empty()) {
    for (auto child : decl.children()) {
      if (child.getTag() == dw::DW_TAG_formal_parameter) {
        params.push_back(child);
      }
    }
  }
  std::vector<std::string> types;
  for (auto parameter : params) {
    if (number(parameter, dw::DW_AT_artificial) &&
        (name(parameter) == "this" || is_object_pointer_parameter(parameter, {die, decl}))) {
      auto type = type_of(parameter);
      while (type && (type.getTag() == dw::DW_TAG_const_type ||
                      type.getTag() == dw::DW_TAG_volatile_type ||
                      type.getTag() == dw::DW_TAG_typedef)) {
        type = type_of(type);
      }
      if (!type || type.getTag() != dw::DW_TAG_pointer_type) {
        throw std::runtime_error("invalid debug this pointer");
      }
      type = type_of(type);
      while (type && (type.getTag() == dw::DW_TAG_const_type ||
                      type.getTag() == dw::DW_TAG_volatile_type ||
                      type.getTag() == dw::DW_TAG_typedef)) {
        result.receiver_const |= type.getTag() == dw::DW_TAG_const_type;
        result.receiver_volatile |= type.getTag() == dw::DW_TAG_volatile_type;
        type = type_of(type);
      }
      result.receiver = type;
      continue;
    }
    // The base-object variants (C2/D2) of a class with virtual bases receive a hidden VTT
    // pointer after `this`, and some compilers add an in-charge flag. They are real register
    // arguments, so they stay in the argument list, but they are not part of the selector.
    const bool hidden = number(parameter, dw::DW_AT_artificial) != 0;
    // GCC names these `__vtt_parm` and `__in_chrg`, Clang names the VTT pointer `vtt`.
    if (hidden && !(special_member && (name(parameter) == "__vtt_parm" ||
                                       name(parameter) == "__in_chrg" ||
                                       name(parameter) == "vtt"))) {
      throw std::runtime_error("unsupported artificial debug parameter");
    }
    const auto parameter_role =
        "parameter " + std::to_string(result.arguments.size()) + " '" +
        (name(parameter).empty() ? "arg" + std::to_string(result.arguments.size())
                                 : name(parameter)) +
        "' of " + qualified(decl);
    const auto type = read_role_type(type_of(parameter), parameter_role);
    if (type.value == api::VALUE_TYPE_UNSPECIFIED || type.value == api::VOID) {
      throw std::runtime_error(type.unsupported
                                   ? type.unsupported->with_role(parameter_role)
                                   : "unsupported debug parameter ABI");
    }
    api::DebugArgument argument;
    argument.set_index(result.arguments.size());
    argument.set_cpp_type(type.spelling);
    argument.set_is_reference(type.reference);
    argument.set_is_object_value(type.value == api::OBJECT);
    if (auto enumeration = describe_enumeration(type))
      *argument.mutable_enum_type() = std::move(*enumeration);
    if (type.record) {
      describe_record(type.record, *argument.mutable_object_type(), type.value == api::POINTER,
                      template_provenance);
      describe_methods(type.record, *argument.mutable_object_type());
    }
    result.arguments.push_back(std::move(argument));
    result.signature.add_arguments(type.value);
    if (!hidden)
      types.push_back(type.spelling);
    result.argument_names.push_back(
        name(parameter).empty() ? "arg" + std::to_string(result.arguments.size() - 1)
                                : name(parameter));
  }
  for (auto child : decl.children()) {
    if (child.getTag() == dw::DW_TAG_unspecified_parameters) {
      if (!allow_variadic)
        throw std::runtime_error("variadic debug callable is unsupported");
      result.variadic = true;
    }
  }
  if (result.variadic)
    types.push_back("...");
  result.signature.set_kind(result.receiver ? api::METHOD : api::FUNCTION);
  const auto qualified_name = qualified(decl);
  result.selector = "(";
  for (std::size_t i = 0; i < types.size(); ++i) {
    if (i) {
      result.selector += ", ";
    }
    result.selector += types[i];
  }
  result.selector += ")";
  if (result.receiver_const) {
    result.selector += " const";
  }
  if (result.receiver_volatile) {
    result.selector += " volatile";
  }
  if (display.qualified.find('<') != std::string::npos) {
    if (::tracer::compat::ends_with(display.selector, " &&"))
      result.selector += " &&";
    else if (::tracer::compat::ends_with(display.selector, " &"))
      result.selector += " &";
    result.dwarf_selector = qualified_name + result.selector;
    result.selector = display.qualified + result.selector;
  } else {
    result.selector = qualified_name + result.selector;
  }
  return result;
}

// An entry detour executes for every folded name, including names outside the
// selection. Compare the typed contract without function or parameter names.
struct EntryAbi {
  std::string contract;  // signature, arguments and result spelling
  // Layout of the receiver and of an object result, when this description has the class in full.
  std::optional<std::string> receiver, result;
};

EntryAbi callable_abi(DWARFDie die) {
  const auto decl = declaration(die);
  const auto shape = describe_callable(die, decl, {}, true, true);
  api::ProbeSpec abi;
  *abi.mutable_signature() = shape.signature;
  auto &info = *abi.mutable_debug_info();
  info.set_callable_is_variadic(shape.variadic);
  // GCC describes a class in full only in some translation units; the others carry a
  // declaration of it. The same function emitted from two of them has one contract, so layouts
  // are compared only between descriptions that have them.
  const auto complete = [](DWARFDie record) { return !number(record, dw::DW_AT_declaration); };
  EntryAbi result;
  if (shape.receiver) {
    info.set_receiver_volatile(shape.receiver_volatile);
    if (complete(shape.receiver)) {
      api::DebugInfo layout;
      describe_record(shape.receiver, layout, false, false);
      result.receiver = layout.SerializeAsString();
    }
  }
  for (const auto &argument : shape.arguments)
    *info.add_arguments() = argument;
  const auto returned = read_type(type_of(decl));
  info.set_result_cpp_type(returned.spelling);
  info.set_result_is_reference(returned.reference);
  info.set_result_is_object_value(returned.value == api::OBJECT);
  if (shape.result_enum)
    *info.mutable_result_enum_type() = *shape.result_enum;
  if (returned.record && complete(returned.record)) {
    api::DebugInfo layout;
    describe_record(returned.record, layout, returned.value == api::POINTER, false);
    result.result = layout.SerializeAsString();
  }
  result.contract = abi.SerializeAsString();
  return result;
}

bool incompatible_entry_abis(const std::vector<DWARFDie> &entries,
                             const std::function<void()> &check_cancelled) {
  if (entries.size() < 2)
    return false;
  std::optional<EntryAbi> expected;
  for (const auto die : entries) {
    check_cancelled();
    try {
      auto abi = callable_abi(die);
      if (expected) {
        if (abi.contract != expected->contract ||
            (abi.receiver && expected->receiver && *abi.receiver != *expected->receiver) ||
            (abi.result && expected->result && *abi.result != *expected->result))
          return true;
        if (!expected->receiver) expected->receiver = abi.receiver;
        if (!expected->result) expected->result = abi.result;
      } else {
        expected = std::move(abi);
      }
    } catch (const std::exception &) {
      // A second concrete subprogram with an unsupported contract cannot safely
      // inherit the primary's ABI. ELF-only aliases have no such subprogram.
      return true;
    }
  }
  return false;
}

constexpr const char *incompatible_entry_diagnostic =
    "shared runtime entry has incompatible or unsupported DWARF callable ABIs";

std::uint64_t die_low_pc(DWARFDie die) {
  std::uint64_t low = 0, high = 0, section = 0;
  return die.getLowAndHighPC(low, high, section) ? low : 0;
}

// Address of a defined function symbol with this exact linkage name, or zero.
std::uint64_t elf_function_address(const llvm::object::ELF64LEObjectFile &object,
                                   const std::string &linkage) {
  std::uint64_t result = 0;
  const auto visit = [&](const llvm::object::SymbolRef &symbol) {
    if (result)
      return;
    const llvm::object::ELFSymbolRef elf(symbol);
    auto name = symbol.getName();
    if (!name) {
      llvm::consumeError(name.takeError());
      return;
    }
    if (*name != linkage || elf.getELFType() != llvm::ELF::STT_FUNC || !elf.getSize())
      return;
    auto address = symbol.getAddress();
    if (!address) {
      llvm::consumeError(address.takeError());
      return;
    }
    result = *address;
  };
  for (const auto &symbol : object.symbols())
    visit(symbol);
  for (const auto &symbol : object.getDynamicSymbolIterators())
    visit(symbol);
  return result;
}

// 0 for anything else, 1 for a constructor entry point (C1/C2/C3), 2 for a destructor entry
// point (D0/D1/D2). Decided from the mangled name, so it also works for ELF-only symbols.
int cdtor_kind(const std::string &linkage) {
  if (linkage.size() < 3 || linkage.compare(0, 2, "_Z") != 0)
    return 0;
  llvm::ItaniumPartialDemangler demangler;
  if (demangler.partialDemangle(linkage.c_str()) || !demangler.isCtorOrDtor())
    return 0;
  const std::unique_ptr<char, decltype(&std::free)> base(
      demangler.getFunctionBaseName(nullptr, nullptr), &std::free);
  return base && base.get()[0] == '~' ? 2 : 1;
}

std::pair<std::uint64_t, std::uint64_t> callable_code_range(DWARFDie die) {
  std::uint64_t low = 0, high = 0, section = 0;
  if (!die.getLowAndHighPC(low, high, section) || high <= low) {
    throw std::runtime_error("callable has no concrete contiguous DWARF code range");
  }
  if (auto entry_pc = die.find(dw::DW_AT_entry_pc)) {
    const auto entry = entry_pc->getAsAddress();
    if (!entry || *entry != low) {
      throw std::runtime_error("unsupported DWARF entry_pc");
    }
  }
  return {low, high};
}

constexpr const char *no_concrete_entry_prefix = "no concrete implementation entry: ";

// A virtual declaration whose DIE carries no code is not an entry to patch. A DIE with
// DW_AT_ranges (a body split into hot and cold parts) does have code; whether that code is
// usable is callable_code_range's question, not this one.
bool bodyless_virtual_declaration(DWARFDie die, DWARFDie decl) {
  return number(decl, dw::DW_AT_virtuality, dw::DW_VIRTUALITY_none) != dw::DW_VIRTUALITY_none &&
         !die.find(dw::DW_AT_low_pc) && !die.find(dw::DW_AT_ranges);
}

std::string no_concrete_entry_diagnostic(DWARFDie decl, const std::string &selector) {
  return std::string(no_concrete_entry_prefix) + selector +
         (number(decl, dw::DW_AT_virtuality, dw::DW_VIRTUALITY_none) ==
                  dw::DW_VIRTUALITY_pure_virtual
              ? " is a pure virtual declaration without a body in this module"
              : " is declared virtual but has no executable body in this module (for example a "
                "pure virtual method that is not defined)") +
         "; select a concrete override by its full selector, or prepare with --include/--compdb "
         "for the derived class definitions that provide one";
}

bool in_override_section(const llvm::object::ELF64LEObjectFile &object,
                         std::uint64_t low, std::uint64_t high) {
  for (const auto &section : object.sections()) {
    auto name = section.getName();
    if (!name) {
      llvm::consumeError(name.takeError());
      continue;
    }
    const auto start = section.getAddress();
    if (*name == CLANG_TRACER_OVERRIDE_SECTION && section.isText() &&
        low >= start && high - start <= section.getSize())
      return true;
  }
  return false;
}

void resolve_method_symbols(const llvm::object::ELF64LEObjectFile &object,
                            std::uint32_t pid,
                            const api::DebugInfo &module_identity,
                            api::DebugInfo &record) {
  for (auto &method : *record.mutable_methods()) {
    if (method.linkage_symbol().empty())
      continue;
    for (const auto &symbol : object.symbols()) {
      auto symbol_name = symbol.getName();
      if (!symbol_name) {
        llvm::consumeError(symbol_name.takeError());
        continue;
      }
      if (*symbol_name != method.linkage_symbol())
        continue;
      auto symbol_type = symbol.getType();
      if (!symbol_type) {
        llvm::consumeError(symbol_type.takeError());
        continue;
      }
      if (*symbol_type != llvm::object::SymbolRef::ST_Function)
        continue;
      auto address = symbol.getAddress();
      auto size = symbol.getSize();
      if (!address) {
        llvm::consumeError(address.takeError());
        continue;
      }
      if (size == 0 || *address > UINT64_MAX - size)
        continue;
      try {
        method.set_runtime_entry(runtime_entry(pid, object, module_identity,
                                               *address, *address + size));
      } catch (const std::exception &) {
        continue;
      }
      break;
    }
  }
}

bool lists_symbol(const llvm::object::ELF64LEObjectFile &object,
                  const std::string &selected, const std::string &selected_name) {
  const auto matches = [&](const llvm::object::SymbolRef &symbol) {
    auto flags = symbol.getFlags();
    if (!flags) {
      llvm::consumeError(flags.takeError());
      return false;
    }
    if (*flags & llvm::object::SymbolRef::SF_Undefined)
      return false;
    auto symbol_name = symbol.getName();
    if (!symbol_name) {
      llvm::consumeError(symbol_name.takeError());
      return false;
    }
    const auto raw = compact(symbol_name->str());
    const auto demangled = compact(llvm::demangle(symbol_name->str()));
    const auto name = demangled.substr(0, demangled.find('('));
    const auto scope = name.rfind("::");
    if (raw == selected || demangled == selected || name == selected_name ||
        (scope != std::string::npos && name.substr(scope + 2) == selected_name))
      return true;
    if (selected.find('<') == std::string::npos ||
        demangled.find('<') == std::string::npos)
      return false;
    return selects_name(selected,
                        compact(preview_name(symbol_name->str(), {}).qualified));
  };
  for (const auto &symbol : object.symbols())
    if (matches(symbol)) return true;
  for (const auto &symbol : object.getDynamicSymbolIterators())
    if (matches(symbol)) return true;
  return false;
}

std::optional<std::string> separate_debug_file(
    const std::string &path, const llvm::object::ELF64LEObjectFile &object) {
  const auto main_build_id = llvm::object::getBuildID(&object);
  std::string debuglink_name;
  std::optional<std::uint32_t> debuglink_crc;
  for (const auto &section : object.sections()) {
    auto section_name = section.getName();
    if (!section_name || *section_name != ".gnu_debuglink") {
      if (!section_name)
        llvm::consumeError(section_name.takeError());
      continue;
    }
    auto contents = section.getContents();
    if (!contents) {
      llvm::consumeError(contents.takeError());
      break;
    }
    const auto nul = contents->find('\0');
    if (nul == llvm::StringRef::npos || nul + 1 >= contents->size())
      break;
    debuglink_name = contents->substr(0, nul).str();
    std::size_t crc_offset = (nul + 1 + 3) & ~std::size_t(3);
    if (crc_offset > contents->size() ||
        contents->size() - crc_offset < sizeof(std::uint32_t))
      break;
    debuglink_crc = llvm::support::endian::read32le(
        reinterpret_cast<const std::uint8_t *>(contents->data() + crc_offset));
    break;
  }

  std::vector<std::pair<std::string, bool>> candidates;
  const auto module_path = std::filesystem::path(path);
  if (!debuglink_name.empty() && debuglink_crc) {
    candidates.emplace_back(
        (module_path.parent_path() / debuglink_name).string(), false);
    candidates.emplace_back(
        (module_path.parent_path() / ".debug" / debuglink_name).string(), false);
    candidates.emplace_back(
        (std::filesystem::path("/usr/lib/debug") /
         module_path.parent_path().relative_path() / debuglink_name)
            .string(),
        false);
  }
  if (!main_build_id.empty()) {
    std::string build_id;
    for (const auto byte : main_build_id) {
      constexpr char digits[] = "0123456789abcdef";
      build_id.push_back(digits[byte >> 4]);
      build_id.push_back(digits[byte & 0x0f]);
    }
    candidates.emplace_back(
        (module_path.parent_path() / ".debug" /
         (module_path.filename().string() + ".debug")).string(),
        true);
    candidates.emplace_back(
        "/usr/lib/debug/.build-id/" + build_id.substr(0, 2) + "/" +
            build_id.substr(2) + ".debug",
        true);
  }

  for (const auto &[candidate, require_build_id] : candidates) {
    std::ifstream input(candidate, std::ios::binary);
    if (!input)
      continue;
    std::string bytes((std::istreambuf_iterator<char>(input)),
                      std::istreambuf_iterator<char>());
    if (bytes.empty())
      continue;
    if (debuglink_crc) {
      const auto crc = llvm::crc32(llvm::ArrayRef<std::uint8_t>(
          reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()));
      if (crc != *debuglink_crc)
        continue;
    }
    auto debug_binary = llvm::object::createBinary(candidate);
    if (!debug_binary) {
      llvm::consumeError(debug_binary.takeError());
      continue;
    }
    const auto *debug_object = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(
        debug_binary->getBinary());
    if (!debug_object || !debug_object->isELF() ||
        debug_object->getArch() != object.getArch() ||
        !debug_object->isLittleEndian())
      continue;
    const auto debug_build_id = llvm::object::getBuildID(debug_object);
    if (require_build_id && debug_build_id.empty())
      continue;
    if (!main_build_id.empty() && !debug_build_id.empty() &&
        !std::equal(main_build_id.begin(), main_build_id.end(),
                    debug_build_id.begin(), debug_build_id.end()))
      continue;
    return candidate;
  }
  return std::nullopt;
}
} // namespace

void verify_rebound_method_signature(DWARFDie function, const api::PreparedInjector &prepared) {
  while (function && function.getTag() != dw::DW_TAG_subprogram)
    function = function.getParent();
  const auto decl = declaration(function);
  if (!decl)
    throw std::runtime_error("compatible method rebinding needs a concrete DWARF subprogram");
  const auto shape = describe_callable(function, decl, {}, true);
  const auto &expected = prepared.signature();
  const auto &types = prepared.header_types();
  auto receiver = types.record_name();
  if (::tracer::compat::starts_with(receiver, "::"))
    receiver.erase(0, 2);
  const auto spelling = [](std::string value) {
    if (::tracer::compat::starts_with(value, "::"))
      value.erase(0, 2);
    value = compact(value);
    if (value == "std::basic_string_view<char,std::char_traits<char>>")
      return std::string("std::basic_string_view<char>");
    return value;
  };
  const auto verified_string_view_layout = [&](const api::DebugInfo &actual,
                                                const api::DebugInfo &wanted) {
#if defined(__x86_64__)
    const auto record_name = spelling(wanted.record_name());
    if (record_name != "std::basic_string_view<char>" ||
        spelling(actual.record_name()) != record_name || actual.record_is_opaque() ||
        actual.record_size() != 16 ||
        (actual.record_alignment() && actual.record_alignment() != 8) ||
        wanted.record_size() != 16 || wanted.record_alignment() != 8 ||
        actual.record_calling_convention() != api::RECORD_PASS_BY_VALUE ||
        wanted.record_calling_convention() != api::RECORD_PASS_BY_VALUE ||
        actual.record_pass_by_reference() || wanted.record_pass_by_reference() ||
        actual.fields_size() != 2 || wanted.prepared_layout_sha256().size() != 32)
      return false;
    const auto &length = actual.fields(0);
    const auto &data = actual.fields(1);
    const auto canonical_field_type = [](std::string type) {
      type = compact(type);
      if (type == "long unsigned int" || type == "unsigned long int")
        return std::string("unsignedlong");
      if (type == "unsigned long")
        return std::string("unsignedlong");
      if (type == "const char*")
        return std::string("constchar*");
      return type;
    };
    if (length.name() != "_M_len" || length.byte_offset() != 0 ||
        length.byte_size() != 8 || canonical_field_type(length.builtin_type()) != "unsignedlong" ||
        data.name() != "_M_str" || data.byte_offset() != 8 || data.byte_size() != 8 ||
        canonical_field_type(data.builtin_type()) != "constchar*")
      return false;
    if (length.type_chain_size() != 1 ||
        length.type_chain(0).kind() != api::DebugTypeLevel::BUILTIN ||
        length.type_chain(0).byte_size() != 8 ||
        length.type_chain(0).dwarf_encoding() != llvm::dwarf::DW_ATE_unsigned ||
        data.type_chain_size() != 2 ||
        data.type_chain(0).kind() != api::DebugTypeLevel::POINTER ||
        data.type_chain(0).byte_size() != 8 ||
        data.type_chain(1).kind() != api::DebugTypeLevel::BUILTIN ||
        data.type_chain(1).byte_size() != 1 || !data.type_chain(1).is_const())
      return false;

    llvm::SHA256 hash;
    const auto add = [&](std::string_view value) {
      hash.update(std::to_string(value.size()) + ":" + std::string(value));
    };
    const auto number = [&](std::uint64_t value) { add(std::to_string(value)); };
    // This is the source-side record_layout() sequence for libstdc++'s two
    // word string_view; the prepared digest binds these fields to its header.
    add(wanted.record_name());
    number(16);
    number(8);
    number(1);
    add("_M_len");
    add("unsigned long");
    number(0);
    number(0);
    add("_M_str");
    add("const char *");
    number(64);
    number(0);
    const auto digest = hash.final();
    return std::equal(digest.begin(), digest.end(),
        reinterpret_cast<const std::uint8_t *>(wanted.prepared_layout_sha256().data()));
#else
    (void)actual;
    (void)wanted;
    return false;
#endif
  };
  const auto matches = [&](api::ValueType kind, const std::string &actual, const std::string &wanted) {
    return kind != api::OBJECT && spelling(actual) == spelling(wanted);
  };
  if (!shape.receiver)
    throw std::runtime_error("compatible method rebinding needs a DWARF receiver for " + receiver);
  if (const auto actual = qualified(shape.receiver); actual != receiver)
    throw std::runtime_error("compatible method rebinding found a different receiver (DWARF " +
                             actual + ", prepared " + receiver + ")");
  if (shape.receiver_volatile || types.receiver_volatile())
    throw std::runtime_error("compatible method rebinding does not support volatile receivers");
  if (shape.signature.kind() != expected.kind())
    throw std::runtime_error("compatible method rebinding found a different callable kind");
  if (shape.signature.arguments_size() != expected.arguments_size() ||
      types.arguments_size() != expected.arguments_size())
    throw std::runtime_error("compatible method rebinding found a different argument count");
  const auto result_types = " (DWARF " + shape.result_spelling + ", prepared " +
      types.result_cpp_type() + ")";
  if (shape.signature.result() != expected.result())
    throw std::runtime_error("compatible method rebinding found a different return ABI" + result_types);
  if (expected.result() == api::OBJECT)
    throw std::runtime_error("compatible method rebinding cannot verify a by-value object return ABI" +
                             result_types);
  if (!matches(expected.result(), shape.result_spelling, types.result_cpp_type()))
    throw std::runtime_error("compatible method rebinding found a different return type" + result_types);
  const auto matches_object_value = [&](const api::DebugArgument &actual,
                                        const api::DebugArgument &wanted) {
    if (!actual.is_object_value() || actual.is_reference() || !actual.has_object_type() ||
        !wanted.is_object_value() || wanted.is_reference() || !wanted.has_object_type())
      return false;
    const auto &actual_type = actual.object_type();
    const auto &wanted_type = wanted.object_type();
    // Top-level cv-qualifiers on a by-value parameter do not change its ABI.
    return verified_string_view_layout(actual_type, wanted_type);
  };
  for (int index = 0; index < expected.arguments_size(); ++index) {
    const auto &actual = shape.arguments[index];
    const auto &wanted = types.arguments(index);
    const bool argument_matches = expected.arguments(index) == api::OBJECT
        ? matches_object_value(actual, wanted)
        : matches(expected.arguments(index), actual.cpp_type(), wanted.cpp_type());
    if (shape.signature.arguments(index) != expected.arguments(index) || !argument_matches)
      throw std::runtime_error("compatible method rebinding found a different or unverified ABI for argument " +
                               std::to_string(index + 1) + " (DWARF " + actual.cpp_type() +
                               ", prepared " + wanted.cpp_type() + ")");
  }
}

std::vector<std::string> list_debug_modules(std::uint32_t pid) {
  return modules(pid);
}

std::uint64_t bind_live_executable(std::uint32_t pid, const std::string &path,
                                  const llvm::object::ObjectFile &object,
                                  std::uint64_t entry, std::uint64_t size,
                                  bool allow_main_without_build_id) {
  const auto *elf = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(&object);
#if defined(__aarch64__)
  constexpr auto native_arch = llvm::Triple::aarch64;
#else
  constexpr auto native_arch = llvm::Triple::x86_64;
#endif
  if (!elf || elf->getArch() != native_arch || !size ||
      size > std::numeric_limits<std::uint64_t>::max() - entry)
    throw std::invalid_argument("object watch requires an ELF code range for the native Linux architecture");
  api::DebugInfo info;
  info.set_module(path);
  info.set_file_size(object.getMemoryBufferRef().getBufferSize());
  std::uint64_t offset = 0;
  const auto live = runtime_entry(pid, *elf, info, entry, entry + size, &offset);
  if (live < entry)
    throw std::runtime_error("cannot verify the mapped executable build ID");
  if (const auto build_id = matches_mapped_build_id(pid, *elf, live - entry)) {
    if (!*build_id)
      throw std::runtime_error("mapped executable build ID differs from ELF");
  } else {
    const auto image = "/proc/" + std::to_string(pid) + "/exe";
    if (!allow_main_without_build_id || tracer::detail::canonical_mapped_path(image) != path)
      throw std::runtime_error("cannot verify the mapped executable build ID");
    const auto mappings = read_executable_mappings(pid, {path});
    if (std::none_of(mappings.begin(), mappings.end(), [&](const auto &map) {
          return verified_mapping(pid, map, *elf) && live >= map.begin && live < map.end &&
                 size <= map.end - live && offset >= map.offset &&
                 offset - map.offset == live - map.begin;
        }))
      throw std::runtime_error("cannot verify the primary ELF mapping identity");
  }
  return live - entry;
}

LiveCodeMappings snapshot_live_code_mappings(
    std::uint32_t pid, const std::string &path,
    const llvm::object::ObjectFile &object, std::uint64_t bias) {
  const auto &elf = llvm::cast<llvm::object::ELF64LEObjectFile>(object).getELFFile();
  auto programs = elf.program_headers();
  if (!programs)
    throw std::runtime_error(llvm::toString(programs.takeError()));
  struct Segment { std::uint64_t address, offset, size; };
  std::vector<Segment> segments;
  const auto file_size = object.getMemoryBufferRef().getBufferSize();
  for (const auto &program : *programs) {
    if (program.p_type != llvm::ELF::PT_LOAD || !(program.p_flags & llvm::ELF::PF_X))
      continue;
    if (program.p_offset > file_size || program.p_filesz > file_size - program.p_offset)
      throw std::runtime_error("executable ELF segment exceeds debug image");
    segments.push_back({program.p_vaddr, program.p_offset, program.p_filesz});
  }
  const std::vector<std::string> paths{path};
  auto mappings = read_executable_mappings(pid, paths);
  auto fingerprint = mapping_fingerprint(paths, mappings);
  return {
      [segments = std::move(segments), mappings = std::move(mappings), bias]
      (std::uint64_t entry, std::uint64_t size) {
        if (!size || entry > UINT64_MAX - bias)
          return false;
        std::set<std::uint64_t> addresses;
        for (const auto &segment : segments) {
          if (entry < segment.address || entry - segment.address >= segment.size ||
              size > segment.size - (entry - segment.address))
            continue;
          const auto offset = segment.offset + (entry - segment.address);
          for (const auto &mapping : mappings) {
            if (offset < mapping.offset || offset - mapping.offset >= mapping.end - mapping.begin)
              continue;
            const auto address = mapping.begin + (offset - mapping.offset);
            if (size <= mapping.end - address)
              addresses.insert(address);
          }
        }
        return addresses.size() == 1 && *addresses.begin() == bias + entry;
      },
      [pid, paths, fingerprint = std::move(fingerprint)] {
        return mapping_fingerprint(paths, read_executable_mappings(pid, paths)) == fingerprint;
      },
  };
}

std::optional<std::string> find_matching_debug_file(
    const std::string &path, const llvm::object::ObjectFile &object) {
  const auto *elf = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(&object);
  return elf ? separate_debug_file(path, *elf) : std::nullopt;
}

std::string verified_function_code(std::uint32_t pid, const api::DebugInfo &info,
                                   std::uint64_t max_bytes, std::string_view expected_image_sha256) {
  const auto size = info.entry_size();
  const auto entry = info.entry_virtual_address();
  if (!size || size > max_bytes || size > UINT64_MAX - entry)
    throw std::runtime_error("function exceeds the verified code size limit");
  struct stat before{};
  if (!expected_image_sha256.empty() && ::stat(info.module().c_str(), &before) != 0)
    throw std::runtime_error("cannot identify the prepared image");
  auto binary = llvm::object::createBinary(info.module());
  if (!binary)
    throw std::runtime_error(llvm::toString(binary.takeError()));
  const auto *elf = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(binary->getBinary());
  if (!elf)
    throw std::runtime_error("function image is not a Linux x86-64 ELF");
  std::uint64_t offset = 0;
  const auto live = runtime_entry(pid, *elf, info, entry, entry + size, &offset);
  const auto image = elf->getMemoryBufferRef().getBuffer();
  if (!expected_image_sha256.empty()) {
    const auto digest = llvm::SHA256::hash(llvm::ArrayRef<std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(image.data()), image.size()));
    if (std::string_view(reinterpret_cast<const char *>(digest.data()), digest.size()) !=
        expected_image_sha256)
      throw std::runtime_error("verified function image digest changed before patching");
    const auto mappings = read_executable_mappings(pid, {info.module()});
    const bool mapped = std::any_of(mappings.begin(), mappings.end(), [&](const auto &map) {
      return verified_mapping(pid, map, *elf) && live >= map.begin && live < map.end &&
          size <= map.end - live && offset >= map.offset && offset - map.offset == live - map.begin;
    });
    struct stat after{};
    if (!mapped || ::stat(info.module().c_str(), &after) != 0 ||
        before.st_size != after.st_size || before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
        before.st_ctim.tv_nsec != after.st_ctim.tv_nsec)
      throw std::runtime_error("prepared image no longer identifies the live mapping");
  }
  const bool digest_only = !expected_image_sha256.empty() && llvm::object::getBuildID(elf).empty();
  if (live != info.runtime_entry() || live < entry ||
      (!digest_only && !matches_mapped_build_id(pid, *elf, live - entry).value_or(false)) ||
      offset > image.size() || size > image.size() - offset)
    throw std::runtime_error("function image identity changed before patching");
  const std::string code(image.substr(offset, size).str());
  if (!matches_process_bytes(pid, live, code))
    throw std::runtime_error("verified function code differs from the live image");
  return code;
}

api::ListModulesResponse list_debug_module_mappings(std::uint32_t pid,
                                                   const std::string &elf_path, bool include_runtime) {
  const auto paths = modules(pid, include_runtime);
  const auto mappings = read_executable_mappings(pid, paths);
  const auto fingerprint = mapping_fingerprint(paths, mappings);
  api::ListModulesResponse result;
  if (!elf_path.empty() && std::find(paths.begin(), paths.end(), elf_path) == paths.end())
    throw std::runtime_error("ELF view requires an exact path from %modules");
  std::map<std::string, std::string> build_ids;
  for (const auto &path : paths) {
    result.add_modules(path);
    auto binary = llvm::object::createBinary(path);
    if (!binary) {
      llvm::consumeError(binary.takeError());
      continue;
    }
    if (const auto *elf = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(
            binary->getBinary())) {
      for (const auto &mapping : mappings)
        if (mapping.path == path && verified_mapping(pid, mapping, *elf))
          build_ids.emplace(mapping.raw, llvm::toHex(llvm::object::getBuildID(elf), true));
      if (path != elf_path)
        continue;
      const auto checked = [](auto value) {
        if (!value)
          throw std::runtime_error("cannot read ELF view: " + llvm::toString(value.takeError()));
        return *value;
      };
      std::size_t output_bytes = 0;
      const auto add = [&](api::ModuleElfEntry::Kind kind, llvm::StringRef name,
                           std::uint64_t address, std::uint64_t size) {
        if (name.empty())
          return;
        output_bytes += name.size() + 32;
        if (result.elf_entries_size() == 8192 || output_bytes > 1024 * 1024)
          throw std::runtime_error("ELF view exceeds its output budget");
        auto *entry = result.add_elf_entries();
        entry->set_kind(kind);
        entry->set_name(name.str());
        entry->set_elf_address(address);
        entry->set_size(size);
      };
      for (const auto &symbol : elf->getDynamicSymbolIterators()) {
        const auto flags = checked(symbol.getFlags());
        const auto symbol_name = checked(symbol.getName());
        if (flags & llvm::object::SymbolRef::SF_Undefined)
          add(api::ModuleElfEntry::IMPORT, symbol_name, 0, 0);
        else if (flags & llvm::object::SymbolRef::SF_Exported)
          add(api::ModuleElfEntry::EXPORT, symbol_name, checked(symbol.getAddress()), symbol.getSize());
      }
      for (const auto &section : elf->sections())
        add(api::ModuleElfEntry::SECTION, checked(section.getName()),
            section.getAddress(), section.getSize());
    }
  }
  if (!elf_path.empty() && std::none_of(mappings.begin(), mappings.end(), [&](const auto &mapping) {
        return mapping.path == elf_path && build_ids.count(mapping.raw);
      }))
    throw std::runtime_error("ELF backing file no longer matches the mapped image");
  for (const auto &mapping : mappings) {
    auto &entry = *result.add_mappings();
    entry.set_path(mapping.path);
    entry.set_begin_address(mapping.begin);
    entry.set_end_address(mapping.end);
    entry.set_file_offset(mapping.offset);
    entry.set_device(mapping.device);
    entry.set_inode(mapping.inode);
    const auto id = build_ids.find(mapping.raw);
    if (id != build_ids.end())
      entry.set_build_id(id->second);
  }
  const auto current = modules(pid, include_runtime);
  if (mapping_fingerprint(current, read_executable_mappings(pid, current)) !=
      fingerprint)
    throw std::invalid_argument("mapped images changed during discovery; restart listing");
  result.set_mapping_token(fingerprint);
  return result;
}

namespace {

using PreviewCandidate = api::BulkTraceCandidate;

bool glob_matches(const std::string &pattern, const std::string &value) {
  return ::fnmatch(pattern.c_str(), value.c_str(), FNM_NOESCAPE) == 0;
}

PreviewName preview_name(const std::string &linkage, std::string fallback) {
  llvm::ItaniumPartialDemangler demangler;
  if (demangler.partialDemangle(linkage.c_str()) || !demangler.isFunction() ||
      demangler.isSpecialName())
    return {fallback, fallback};
  using Text = std::unique_ptr<char, decltype(&std::free)>;
  std::size_t size = 0;
  const Text name(demangler.getFunctionName(nullptr, &size), &std::free);
  const Text params(demangler.getFunctionParameters(nullptr, &size), &std::free);
  const Text full(demangler.finishDemangle(nullptr, &size), &std::free);
  if (!name || !params || !full)
    return {fallback, fallback};
  std::string selector = std::string(name.get()) + params.get();
  const std::string pretty = full.get();
  const auto begin = pretty.find(selector);
  if (begin != std::string::npos)
    selector = pretty.substr(begin);
  return {name.get(), std::move(selector)};
}

std::optional<llvm::object::OwningBinary<llvm::object::Binary>>
open_debug_companion(const std::string &path,
                     const llvm::object::ELF64LEObjectFile &object) {
  const auto debug_path = separate_debug_file(path, object);
  if (!debug_path)
    return std::nullopt;
  auto binary = llvm::object::createBinary(*debug_path);
  if (!binary) {
    llvm::consumeError(binary.takeError());
    return std::nullopt;
  }
  const auto *elf = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(binary->getBinary());
  if (!elf || elf->getArch() != llvm::Triple::x86_64)
    return std::nullopt;
  return std::move(*binary);
}

void verify_prepared_entry_abis(const std::string &path,
    const llvm::object::ELF64LEObjectFile &object, std::uint64_t entry,
    const DebugLookupOptions &options) {
  // Source-only packages also install typed detours. Use available DWARF to
  // check their folded peers, while preserving preparation without DWARF.
  auto companion = open_debug_companion(path, object);
  const auto *debug_object = companion
      ? llvm::cast<llvm::object::ELF64LEObjectFile>(companion->getBinary()) : &object;
  auto dwarf = llvm::DWARFContext::create(*debug_object);
  const auto check_cancelled = [&] {
    if (options.is_cancelled())
      throw std::runtime_error("prepared lookup cancelled");
  };
  std::vector<DWARFDie> entries;
  std::uint64_t visited = 0;
  for (const auto &unit : dwarf->compile_units()) {
    std::vector<std::pair<DWARFDie, std::size_t>> pending{{unit->getUnitDIE(false), 0}};
    while (!pending.empty()) {
      const auto [die, depth] = pending.back();
      pending.pop_back();
      if (!die)
        continue;
      if ((visited++ % 128) == 0)
        check_cancelled();
      if (options.max_entries && visited > options.max_entries)
        throw DebugLookupLimit("debug entry limit exceeded; increase --debug-max-entries or use 0");
      if (options.max_depth && depth > options.max_depth)
        throw DebugLookupLimit("debug depth limit exceeded; increase --debug-max-depth or use 0");
      if (die.getTag() == dw::DW_TAG_subprogram && die_low_pc(die) == entry)
        entries.push_back(die);
      for (auto child : die.children())
        pending.emplace_back(child, depth + 1);
    }
  }
  check_cancelled();
  if (incompatible_entry_abis(entries, check_cancelled))
    throw std::runtime_error(incompatible_entry_diagnostic);
}

} // namespace

api::PreviewBulkTraceResponse preview_bulk_trace(
    std::uint32_t pid, const api::BulkTraceRules &rules,
    const std::function<bool()> &is_cancelled) {
  const auto paths = modules(pid);
  const auto mappings = read_executable_mappings(pid, paths);
  const auto fingerprint = mapping_fingerprint(paths, mappings);
  std::map<std::string, std::string> exacts;
  for (const auto &selector : rules.exact_selectors())
    exacts.try_emplace(compact(selector), selector);
  std::set<std::string> matched_exacts;
  using Key = std::tuple<std::string, std::string, std::uint64_t, std::string>;
  std::map<Key, PreviewCandidate> candidates;
  const auto check_cancelled = [&] {
    if (is_cancelled())
      throw std::runtime_error("bulk trace preview cancelled");
  };
  const auto glob_any = [](const auto &patterns, const PreviewName &name,
                           const std::string &canonical) {
    return std::any_of(patterns.begin(), patterns.end(), [&](const auto &pattern) {
      return glob_matches(pattern, name.qualified) ||
             glob_matches(pattern, name.selector) ||
             (canonical != name.selector && glob_matches(pattern, canonical));
    });
  };
  for (const auto &path : paths) {
    check_cancelled();
    const auto basename = std::filesystem::path(path).filename().string();
    if (!rules.module_globs().empty() &&
        std::none_of(rules.module_globs().begin(), rules.module_globs().end(),
                     [&](const auto &pattern) {
                       return glob_matches(pattern, path) || glob_matches(pattern, basename);
                     }))
      continue;
    auto binary = llvm::object::createBinary(path);
    if (!binary) {
      llvm::consumeError(binary.takeError());
      continue;
    }
    const auto *object = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(binary->getBinary());
    if (!object || object->getArch() != llvm::Triple::x86_64)
      continue;
    api::DebugInfo image;
    identity(image, path);
    struct stat file{};
    if (::stat(path.c_str(), &file) != 0)
      throw std::invalid_argument("mapped images changed during preview; retry");
    std::vector<ExecutableMapping> verified;
    std::copy_if(mappings.begin(), mappings.end(), std::back_inserter(verified),
                 [&](const auto &m) { return m.path == path && verified_mapping(pid, m, *object); });
    const auto ranges = mapped_executable_ranges(*object, image,
                                                  executable_segments(*object), verified);
    const auto emit = [&](const PreviewName &name, const std::string &canonical,
                          const std::string &linkage, std::uint64_t low,
                          std::uint64_t high, PreviewCandidate::AbiStatus status,
                          std::string diagnostic) {
      const auto exact = exacts.find(compact(canonical));
      const auto alternate = exacts.find(compact(name.selector));
      if ((exact == exacts.end() && alternate == exacts.end() &&
           !glob_any(rules.include_globs(), name, canonical)) ||
          glob_any(rules.exclude_globs(), name, canonical))
        return;
      if (exact != exacts.end())
        matched_exacts.insert(exact->first);
      if (alternate != exacts.end())
        matched_exacts.insert(alternate->first);
      std::set<std::uint64_t> addresses;
      for (const auto &range : ranges)
        if (low >= range.begin && high <= range.end)
          addresses.insert(range.runtime_begin + (low - range.begin));
      if (addresses.empty()) {
        status = PreviewCandidate::UNSUPPORTED;
        diagnostic = "no verified mapped executable entry" +
                     (diagnostic.empty() ? std::string{} : "; " + diagnostic);
      } else if (addresses.size() != 1) {
        status = PreviewCandidate::AMBIGUOUS;
        diagnostic = "ELF entry maps to multiple runtime addresses";
      }
      const Key key{compact(canonical), path, low, linkage};
      auto [entry, added] = candidates.try_emplace(key);
      auto &candidate = entry->second;
      if (!added && (candidate.abi_status() == PreviewCandidate::DWARF_SUPPORTED ||
                     status != PreviewCandidate::DWARF_SUPPORTED))
        return;
      if (candidates.size() > 4096)
        throw DebugLookupLimit("bulk preview exceeds 4096 matches; narrow the selection");
      auto &symbol = *candidate.mutable_function();
      symbol.set_selector(canonical);
      symbol.set_module_path(path);
      symbol.set_linkage_symbol(linkage);
      symbol.set_elf_address(low);
      if (addresses.size() == 1)
        symbol.set_runtime_address(*addresses.begin());
      candidate.set_abi_status(status);
      candidate.set_diagnostic(std::move(diagnostic));
    };
    std::set<std::pair<std::string, std::uint64_t>> described;
    // A function with internal linkage, such as one taking a pointer to an anonymous-namespace
    // type, can have no DW_AT_linkage_name. Its DWARF row then carries the bare name, while the
    // ELF symbol is mangled; remember the entry so the ELF pass does not list it a second time.
    std::map<std::uint64_t, std::set<std::string>> unlinked;
    auto companion = open_debug_companion(path, *object);
    const auto *debug_object = companion
        ? llvm::cast<llvm::object::ELF64LEObjectFile>(companion->getBinary())
        : object;
    auto dwarf = llvm::DWARFContext::create(*debug_object);
    std::map<std::uint64_t, std::vector<DWARFDie>> entry_dies;
    std::size_t visited = 0;
    for (const auto &unit : dwarf->compile_units()) {
      std::vector<DWARFDie> pending{unit->getUnitDIE(false)};
      while (!pending.empty()) {
        if ((visited++ % 128) == 0)
          check_cancelled();
        const auto die = pending.back();
        pending.pop_back();
        if (!die)
          continue;
        for (auto child : die.children())
          pending.push_back(child);
        if (die.getTag() != dw::DW_TAG_subprogram)
          continue;
        std::uint64_t low = 0, high = 0, section = 0;
        if (!die.getLowAndHighPC(low, high, section) || high <= low)
          continue;
        entry_dies[low].push_back(die);
        const auto decl = declaration(die);
        const auto qname = qualified(decl);
        if (qname.empty())
          continue;
        const auto *mangled = die.getName(llvm::DINameKind::LinkageName);
        const auto linkage = mangled ? std::string(mangled) : name(decl);
        auto display = preview_name(linkage, qname);
        const auto potential = [&](const auto &entry) {
          return ::tracer::compat::starts_with(entry.first, compact(qname) + "(") ||
                 ::tracer::compat::starts_with(entry.first, compact(display.qualified) + "(");
        };
        if (!glob_any(rules.include_globs(), display, qname) &&
            std::none_of(exacts.begin(), exacts.end(), potential) &&
            std::none_of(rules.include_globs().begin(), rules.include_globs().end(),
                         [](const auto &glob) { return glob.find('(') != std::string::npos; }))
          continue;
        described.emplace(linkage, low);
        // DWARFDie::getName() answers with the plain name when there is no linkage name.
        if (!::tracer::compat::starts_with(linkage, "_Z"))
          unlinked[low].insert(compact(qname));
        auto selector = display.selector;
        auto status = PreviewCandidate::DWARF_SUPPORTED;
        std::string diagnostic;
        try {
          callable_code_range(die);
          // A virtual method with a body is a concrete entry, reached through its vtable slot or
          // a direct call, like any other function.
          const auto shape = describe_callable(die, decl, display, true, true);
          if (shape.receiver) {
            api::DebugInfo record;
            describe_record(shape.receiver, record, false, false);
          }
          const auto result_type = read_type(type_of(decl));
          if (result_type.record) {
            api::DebugInfo record;
            describe_record(result_type.record, record, result_type.value == api::POINTER, false);
          }
          selector = shape.selector;
          if (shape.variadic)
            diagnostic = "variadic, fixed arguments only: the variadic tail is forwarded, not captured";
        } catch (const std::exception &error) {
          status = PreviewCandidate::UNSUPPORTED;
          diagnostic = error.what();
        }
        emit(display, selector, linkage, low, high, status, std::move(diagnostic));
      }
    }
    const auto visit_elf = [&](const llvm::object::SymbolRef &symbol) {
      if ((visited++ % 128) == 0)
        check_cancelled();
      const llvm::object::ELFSymbolRef elf(symbol);
      if (elf.getELFType() != llvm::ELF::STT_FUNC || !elf.getSize())
        return;
      auto address = symbol.getAddress();
      auto linkage = symbol.getName();
      if (!address || !linkage) {
        if (!address) llvm::consumeError(address.takeError());
        if (!linkage) llvm::consumeError(linkage.takeError());
        return;
      }
      if (!*address || elf.getSize() > UINT64_MAX - *address ||
          described.count({linkage->str(), *address}))
        return;
      const auto display = preview_name(linkage->str(), linkage->str());
      if (const auto same = unlinked.find(*address);
          same != unlinked.end() && same->second.count(compact(display.qualified)))
        return;
      emit(display, display.selector, linkage->str(), *address, *address + elf.getSize(),
           PreviewCandidate::UNSUPPORTED, "ELF symbol has no matching concrete DWARF ABI");
    };
    for (const auto &symbol : object->symbols())
      visit_elf(symbol);
    for (const auto &symbol : object->getDynamicSymbolIterators())
      visit_elf(symbol);
    // Check all concrete descriptions at each selected entry, not just the
    // selected names: unselected callers also run through the typed detour.
    std::map<std::uint64_t, bool> incompatible;
    for (auto &[key, candidate] : candidates) {
      const auto &function = candidate.function();
      if (function.module_path() != path)
        continue;
      check_cancelled();
      const auto address = function.elf_address();
      auto [checked, added] = incompatible.try_emplace(address, false);
      if (added)
        checked->second = incompatible_entry_abis(entry_dies[address], check_cancelled);
      if (checked->second) {
        candidate.set_abi_status(PreviewCandidate::AMBIGUOUS);
        candidate.set_diagnostic(incompatible_entry_diagnostic);
      }
    }
  }
  check_cancelled();
  const auto current = modules(pid);
  if (mapping_fingerprint(current, read_executable_mappings(pid, current)) != fingerprint)
    throw std::invalid_argument("mapped images changed during preview; retry");

  std::map<std::string, std::set<std::pair<std::string, std::uint64_t>>> selector_entries;
  std::map<std::uint64_t, std::vector<const Key *>> by_address;
  for (const auto &[key, candidate] : candidates) {
    const auto &function = candidate.function();
    selector_entries[std::get<0>(key)].emplace(function.module_path(), function.elf_address());
    if (function.runtime_address())
      by_address[function.runtime_address()].push_back(&key);
  }
  // Entry points of one constructor or destructor at different addresses (C1/C2, D0/D1/D2) are
  // expected; each is its own candidate, told apart by its linkage symbol. Entry points that
  // share an address are aliases and go through the alias rows below.
  std::map<std::string, bool> variants_only;
  for (const auto &[key, candidate] : candidates) {
    auto [slot, added] = variants_only.try_emplace(std::get<0>(key), true);
    if (!cdtor_kind(candidate.function().linkage_symbol()))
      slot->second = false;
  }
  for (auto &[key, candidate] : candidates) {
    if (selector_entries.at(std::get<0>(key)).size() > 1) {
      if (variants_only.at(std::get<0>(key))) {
        if (candidate.diagnostic().empty())
          candidate.set_diagnostic("constructor/destructor variant " +
                                   candidate.function().linkage_symbol());
      } else {
        candidate.set_abi_status(PreviewCandidate::AMBIGUOUS);
        candidate.set_diagnostic("selector identifies multiple entries; narrow the module selection");
      }
    }
  }
  // Symbols that share one runtime entry are names for the same code: identical C1/C2 bodies,
  // linker identical-code folding, explicit aliases. One supported candidate (the first in
  // key order) is the primary and gets the probe; the others are reported as ALIAS so a bulk
  // apply installs one probe and still covers every name. Without a supported primary the
  // names cannot be probed, so they stay ambiguous.
  for (const auto &[address, keys] : by_address) {
    if (keys.size() < 2)
      continue;
    const Key *primary = nullptr;
    for (const auto *key : keys)
      if (candidates.at(*key).abi_status() == PreviewCandidate::DWARF_SUPPORTED) {
        primary = key;
        break;
      }
    for (const auto *key : keys) {
      auto &candidate = candidates.at(*key);
      if (key == primary || candidate.abi_status() == PreviewCandidate::AMBIGUOUS)
        continue;
      if (primary) {
        candidate.set_abi_status(PreviewCandidate::ALIAS);
        candidate.set_diagnostic("alias of " + candidates.at(*primary).function().linkage_symbol());
      } else {
        candidate.set_abi_status(PreviewCandidate::AMBIGUOUS);
        candidate.set_diagnostic("multiple selected symbols share this runtime entry");
      }
    }
  }
  api::PreviewBulkTraceResponse result;
  for (auto &[key, candidate] : candidates)
    result.add_candidates()->Swap(&candidate);
  for (const auto &[key, selector] : exacts)
    if (!matched_exacts.count(key))
      result.add_unmatched_exact_selectors(selector);
  return result;
}

ResolvedCallable bind_prepared_callable(std::uint32_t pid,
                                        const api::PreparedInjector &prepared,
                                        const DebugLookupOptions &options,
                                        const std::function<PreparedCodePatch(
                                            std::uint64_t)> &live_patch) {
  const auto scalar = [](api::ValueType type, bool result) {
    return (result && type == api::VOID) || type == api::INT32 ||
           type == api::INT64 || type == api::UINT64 || type == api::FLOAT32 ||
           type == api::FLOAT64;
  };
  const auto &signature = prepared.signature();
  const auto version = prepared.format_version();
  if (version == 3)
    throw std::invalid_argument("legacy typed prepared package requires regeneration");
  const bool typed = tracer::prepared::is_typed_version(version);
  const bool pinned = (version == 1 || typed) &&
                      prepared.module_sha256().size() == 32 && !prepared.module_name().empty();
  const bool source_only = (version == 2 || typed) &&
                           prepared.module_sha256().empty() && prepared.module_name().empty();
  const auto supported = [&](api::ValueType type, bool result) {
    return scalar(type, result) ||
           (typed && (type == api::BOOL || type == api::POINTER || type == api::OBJECT));
  };
  if ((!pinned && !source_only) ||
      prepared.selector().empty() ||
      prepared.selector().size() > 4096 ||
      prepared.selector().find('\0') != std::string::npos ||
      prepared.symbol().empty() || prepared.symbol().size() > 511 ||
      prepared.symbol().find('\0') != std::string::npos ||
      prepared.module_name().size() > 4095 ||
      prepared.module_name().find_first_of("/\0", 0, 2) != std::string::npos ||
      prepared.target_triple().size() > 256 ||
      prepared.target_triple().find('\0') != std::string::npos ||
      !::tracer::compat::starts_with(prepared.target_triple(), "x86_64-") ||
      prepared.target_triple().find("linux") == std::string::npos ||
      prepared.target_triple().find("gnux32") != std::string::npos ||
      (signature.kind() != api::FUNCTION && !(typed && signature.kind() == api::METHOD)) ||
      !supported(signature.result(), true) ||
      prepared.argument_names_size() != signature.arguments_size())
    throw std::invalid_argument(
        "invalid or unsupported prepared injector contract");
  for (int i = 0; i < signature.arguments_size(); ++i) {
    const auto &name = prepared.argument_names(i);
    if (!supported(signature.arguments(i), false) || name.empty() ||
        name.size() > 63 || name.find('\0') != std::string::npos)
      throw std::invalid_argument("invalid prepared argument");
  }
  api::DebugInfo types;
  if (typed) {
    // Only accept source layout and signature facts from the artifact.
    // Live addresses, recovered fields and method entrypoints must never
    // be copied from a package.
    const auto &source = prepared.header_types();
    const auto copy_record = [](const api::DebugInfo &from, api::DebugInfo &to) {
      if (from.record_name().empty() || from.record_size() == 0 ||
          from.record_alignment() == 0 || from.prepared_layout_sha256().size() != 32 ||
          !from.record_is_opaque() ||
          from.record_calling_convention() != (from.record_pass_by_reference()
              ? api::RECORD_PASS_BY_REFERENCE : api::RECORD_PASS_BY_VALUE))
        throw std::invalid_argument("invalid prepared record layout");
      to.set_record_name(from.record_name());
      to.set_record_size(from.record_size());
      to.set_record_alignment(from.record_alignment());
      to.set_record_is_opaque(true);
      to.set_record_pass_by_reference(from.record_pass_by_reference());
      to.set_record_calling_convention(from.record_calling_convention());
      to.set_prepared_layout_sha256(from.prepared_layout_sha256());
    };
    const auto validate_type = [](api::ValueType wire, const std::string &spelling,
                                  bool object, bool reference, bool record) {
      if (spelling.empty() || spelling.size() > 4096 ||
          spelling.find('\0') != std::string::npos ||
          object != (wire == api::OBJECT) || (object && (!record || reference)) ||
          ((reference || (record && !object)) && wire != api::POINTER))
        throw std::invalid_argument("invalid prepared C++ type");
    };
    (void)tracer::prepared::adapter_source(prepared);
    if ((version == tracer::prepared::typed_version && prepared.adapter_toolchain_options().empty()) ||
        prepared.has_header_context() || prepared.include_headers_size() != 0 ||
        source.arguments_size() != signature.arguments_size() ||
        source.record_name().empty() == (signature.kind() == api::METHOD))
      throw std::invalid_argument("invalid prepared header metadata");
    if (signature.kind() == api::METHOD) {
      copy_record(source, types);
      types.set_receiver_volatile(source.receiver_volatile());
    }
    validate_type(signature.result(), source.result_cpp_type(),
                  source.result_is_object_value(), source.result_is_reference(),
                  source.has_result_object_type());
    types.set_result_cpp_type(source.result_cpp_type());
    types.set_result_is_reference(source.result_is_reference());
    types.set_result_is_object_value(source.result_is_object_value());
    if (source.has_result_object_type()) {
      copy_record(source.result_object_type(), *types.mutable_result_object_type());
      if (source.result_is_reference() || source.result_is_object_value())
        types.set_result_pass_by_reference(source.result_object_type().record_pass_by_reference());
    }
    for (int i = 0; i < source.arguments_size(); ++i) {
      const auto &from = source.arguments(i);
      validate_type(signature.arguments(i), from.cpp_type(), from.is_object_value(),
                    from.is_reference(), from.has_object_type());
      auto &to = *types.add_arguments();
      to.set_index(i);
      to.set_cpp_type(from.cpp_type());
      to.set_is_reference(from.is_reference());
      to.set_is_object_value(from.is_object_value());
      if (from.has_object_type())
        copy_record(from.object_type(), *to.mutable_object_type());
    }
    if (types.SerializeAsString() != source.SerializeAsString())
      throw std::invalid_argument("prepared metadata contains unexpected fields");
  } else if (prepared.has_header_types() || prepared.has_header_context() ||
             !prepared.include_headers().empty() || !prepared.adapter_declarations().empty() ||
             !prepared.adapter_standard_headers().empty() || !prepared.adapter_abi_options().empty() ||
             !prepared.adapter_toolchain_options().empty() || prepared.adapter_uses_default_toolchain()) {
    throw std::invalid_argument("unexpected header metadata in scalar package");
  }
  std::vector<ResolvedCallable> matches;
  for (const auto &path : modules(pid)) {
    if (options.is_cancelled())
      throw std::runtime_error("prepared lookup cancelled");
    if (!options.module.empty()) {
      if (options.module.front() == '/'
              ? path != options.module
              : path.find(options.module) == std::string::npos)
        continue;
    } else if (pinned && std::filesystem::path(path).filename() !=
                            prepared.module_name()) {
      continue;
    }
    auto binary = llvm::object::createBinary(path);
    if (!binary) {
      llvm::consumeError(binary.takeError());
      continue;
    }
    const auto *object =
        llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(binary->getBinary());
    if (!object || object->getArch() != llvm::Triple::x86_64)
      continue;
    const auto bytes = binary->getBinary()->getMemoryBufferRef().getBuffer();
    if (pinned) {
      const auto digest = llvm::SHA256::hash(llvm::ArrayRef<std::uint8_t>(
          reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size()));
      if (std::string(reinterpret_cast<const char *>(digest.data()),
                      digest.size()) != prepared.module_sha256())
        continue;
    }
    std::set<std::pair<std::uint64_t, std::uint64_t>> ranges;
    const auto visit = [&](const llvm::object::SymbolRef &symbol) {
      auto name = symbol.getName();
      if (!name) {
        llvm::consumeError(name.takeError());
        return;
      }
      if (*name != prepared.symbol())
        return;
      auto flags = symbol.getFlags();
      if (!flags) {
        llvm::consumeError(flags.takeError());
        return;
      }
      auto type = symbol.getType();
      if (!type) {
        llvm::consumeError(type.takeError());
        return;
      }
      if ((*flags & llvm::object::SymbolRef::SF_Undefined) ||
          *type != llvm::object::SymbolRef::ST_Function ||
          llvm::object::ELFSymbolRef(symbol).getELFType() !=
              llvm::ELF::STT_FUNC)
        return;
      auto address = symbol.getAddress();
      if (!address) {
        llvm::consumeError(address.takeError());
        return;
      }
      const auto size = llvm::object::ELFSymbolRef(symbol).getSize();
      if (size && size <= std::numeric_limits<std::uint64_t>::max() - *address)
        ranges.emplace(*address, size);
    };
    for (const auto &symbol : object->symbols())
      visit(symbol);
    for (const auto &symbol : object->getDynamicSymbolIterators())
      visit(symbol);
    if (ranges.empty()) {
      if (const auto debug_path = separate_debug_file(path, *object)) {
        auto debug = llvm::object::createBinary(*debug_path);
        if (!debug) {
          llvm::consumeError(debug.takeError());
        } else if (const auto *debug_object =
                       llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(debug->getBinary())) {
          for (const auto &symbol : debug_object->symbols())
            visit(symbol);
        }
      }
    }
    if (ranges.empty() && source_only)
      continue;
    if (ranges.empty())
      throw std::runtime_error(
          std::string(no_concrete_entry_prefix) + prepared.selector() + " (" +
          prepared.symbol() + ") is not a defined function in " + path +
          "; if it is a declaration without a body (for example a pure virtual method that "
          "is not defined), prepare a concrete override with its own selector");
    if (ranges.size() != 1)
      throw std::runtime_error(
          "prepared function has no unique concrete ELF symbol");

    api::DebugInfo info = types;
    info.set_module(path);
    info.set_file_size(bytes.size());
    const auto [entry, size] = *ranges.begin();
    verify_prepared_entry_abis(path, *object, entry, options);
    std::uint64_t file_offset = 0;
    const auto address = runtime_entry(pid, *object, info, entry, entry + size,
                                       &file_offset);
    // Verify against bytes in the running process.
    // For images without a build ID the agent checks the function body, using
    // its saved prefix when replacing one of its own detours.
    if (address < entry)
      throw std::runtime_error("invalid prepared image load bias");
    if (const auto matched = matches_mapped_build_id(pid, *object, address - entry)) {
      if (!*matched)
        throw std::runtime_error("prepared module build ID differs from the live image");
    } else if (live_patch) {
      const auto code = std::string_view(bytes.data() + file_offset, size);
      const auto patch = live_patch(address);
      const auto prefix_size = patch.original.size();
      if (code.substr(0, prefix_size) != patch.original ||
          !matches_process_bytes(pid, address, patch.installed) ||
          !matches_process_bytes(pid, address + prefix_size, code.substr(prefix_size)))
        throw std::runtime_error("prepared function code differs from the live image");
    }
    info.set_entry_virtual_address(entry);
    info.set_entry_size(size);
    info.set_runtime_entry(address);
    info.set_selector(prepared.selector());
    const auto spelling = [](api::ValueType type) -> std::string {
      switch (type) {
      case api::VOID: return "void";
      case api::INT32: return "int";
      case api::INT64: return "long long";
      case api::UINT64: return "unsigned long long";
      case api::FLOAT32: return "float";
      case api::FLOAT64: return "double";
      default: throw std::runtime_error("unsupported prepared scalar type");
      }
    };
    if (!typed) {
      info.set_result_cpp_type(spelling(signature.result()));
      for (int i = 0; i < signature.arguments_size(); ++i) {
        auto *argument = info.add_arguments();
        argument->set_index(i);
        argument->set_cpp_type(spelling(signature.arguments(i)));
      }
    }
    ResolvedCallable found;
    *found.spec.mutable_debug_info() = std::move(info);
    *found.spec.mutable_prepared() = prepared;
    *found.spec.mutable_signature() = signature;
    found.spec.set_symbol(prepared.symbol());
    for (const auto &name : prepared.argument_names())
      found.spec.add_argument_names(name);
    found.declaration = found.spec.debug_info().result_cpp_type() + " " + prepared.selector();
    found.source = path;
    matches.push_back(std::move(found));
  }
  if (matches.empty())
    throw std::runtime_error(pinned
        ? "PREPARED_MODULE_MISMATCH: no mapped module matches the prepared image digest"
        : "prepared symbol was not found in the target's mapped modules: " + prepared.symbol() +
          "; if it is a declaration without a body (for example a pure virtual method that is "
          "not defined), prepare a concrete override with its own selector");
  if (matches.size() != 1)
    throw std::runtime_error("prepared module is ambiguous; select an exact --module path");
  return std::move(matches.front());
}

ResolvedCallable resolve_debug_callable(std::uint32_t pid, const std::string& selector,
                                       const DebugLookupOptions &options) {
  if (selector.empty() || selector.find('\0') != std::string::npos) {
    throw std::runtime_error("invalid debug selector");
  }
  const auto selected = compact(selector);
  const auto paren = selected.find('(');
  const auto selected_name = selected.substr(0, paren);
  // A mangled selector names exactly one ELF symbol. The symbol either owns a concrete DWARF
  // subprogram or is an alias (explicit alias, folded function) for code described by another
  // subprogram at the same address.
  const bool by_linkage = selected.size() > 2 && selected.compare(0, 2, "_Z") == 0;
  std::map<std::string, ResolvedCallable> matches;
  std::string rejected;
  // Set when the selected callable is a virtual declaration without code (see the final error).
  std::string bodyless;
  // The first rejection of a DIE that has no code; `rejected` is kept for definitions.
  std::string declaration_rejected;
  // An adjusting or covariant-return thunk is an ELF function without a DWARF subprogram.
  const bool thunk_selector = by_linkage &&
      (selected.rfind("_ZTh", 0) == 0 || selected.rfind("_ZTv", 0) == 0 ||
       selected.rfind("_ZTc", 0) == 0);
  bool thunk_defined = false;
  std::uint64_t visited = 0;
  const auto check_cancelled = [&] {
    if (options.is_cancelled())
      throw std::runtime_error("debug lookup cancelled");
  };
  for (const auto &path : modules(pid)) {
    check_cancelled();
    if (!options.module.empty() &&
        (options.module.front() == '/' ? path != options.module
                                      : path.find(options.module) == std::string::npos))
      continue;
    api::DebugInfo before;
    identity(before, path);
    auto binary = llvm::object::createBinary(path);
    if (!binary) {
      llvm::consumeError(binary.takeError());
      continue;
    }
    const auto* object = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(binary->getBinary());
    if (!object || !object->isELF() || object->getArch() != llvm::Triple::x86_64 ||
        object->getBytesInAddress() != 8 || !object->isLittleEndian()) {
      continue;
    }
    if (thunk_selector && elf_function_address(*object, selected))
      thunk_defined = true;
    if (options.module.empty() && !lists_symbol(*object, selected, selected_name))
      continue;
    std::optional<llvm::object::OwningBinary<llvm::object::Binary>>
        separate_debug_binary;
    const llvm::object::ELF64LEObjectFile *dwarf_object = object;
    if (const auto debug_path = separate_debug_file(path, *object)) {
      auto loaded_debug = llvm::object::createBinary(*debug_path);
      if (loaded_debug) {
        const auto *candidate = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(
            loaded_debug->getBinary());
        if (candidate && candidate->isELF() &&
            candidate->getArch() == llvm::Triple::x86_64 &&
            candidate->isLittleEndian()) {
          separate_debug_binary.emplace(std::move(*loaded_debug));
          dwarf_object = candidate;
        }
      } else {
        llvm::consumeError(loaded_debug.takeError());
      }
    }
    auto dwarf = llvm::DWARFContext::create(*dwarf_object);
    std::map<std::uint64_t, std::vector<DWARFDie>> entry_dies;
    // Set by the second pass over a module when `selected` is an alias without a subprogram.
    std::uint64_t alias_address = 0;
    bool owns_subprogram = false;
    const auto visit = [&](DWARFDie die, std::size_t depth) {
      if (!die) {
        return;
      }
      // RPC cancellation checks are expensive. Bound unchecked traversal to
      // 128 entries while retaining checks at work boundaries and completion.
      if ((visited % 128) == 0)
        check_cancelled();
      if (options.max_entries && visited >= options.max_entries) {
        check_cancelled();
        throw DebugLookupLimit("debug entry limit exceeded; increase --debug-max-entries or use 0");
      }
      ++visited;
      if (options.max_depth && depth > options.max_depth) {
        check_cancelled();
        throw DebugLookupLimit("debug depth limit exceeded; increase --debug-max-depth or use 0");
      }
      if (die.getTag() == dw::DW_TAG_subprogram) {
        if (!alias_address) {
          if (const auto entry = die_low_pc(die))
            entry_dies[entry].push_back(die);
        }
        auto decl = declaration(die);
        const auto qname = qualified(decl);
        const char *linkage = die.getName(llvm::DINameKind::LinkageName);
        const std::string symbol = linkage ? linkage : name(decl);
        const auto display = (qname.find('<') != std::string::npos ||
                              selected.find('<') != std::string::npos)
            ? preview_name(symbol, qname) : PreviewName{};
        const auto dwarf_name = compact(qname);
        const auto symbol_name = compact(display.qualified);
        if (by_linkage && symbol == selected && die_low_pc(die))
          owns_subprogram = true;
        if (!qname.empty() &&
            (by_linkage ? (symbol == selected ||
                           (alias_address && die_low_pc(die) == alias_address))
                        : (selects_name(selected, dwarf_name) ||
                           selects_name(selected, name(decl)) ||
                           selects_name(selected, symbol_name)))) {
          try {
            if (number(decl, dw::DW_AT_calling_convention, dw::DW_CC_normal) != dw::DW_CC_normal) {
              throw std::runtime_error("nondefault debug calling convention is unsupported");
            }
            // A virtual declaration without code has no entry, whatever its ABI. It is the
            // answer only when it is the declaration that was selected (not an overload of the
            // same name), no definition of it is found and nothing more specific was rejected.
            // Clang leaves the receiver of a declaration unnamed, so the declaration may not be
            // describable; its demangled linkage name is compared instead.
            if (bodyless_virtual_declaration(die, decl)) {
              bool is_selected = by_linkage || selected == dwarf_name ||
                                 selected == name(decl) || selected == symbol_name;
              if (!is_selected) {
                try {
                  const auto shape = describe_callable(die, decl, display, true, true);
                  is_selected = compact(shape.selector) == selected ||
                                compact(shape.dwarf_selector) == selected;
                } catch (const std::exception &) {
                  is_selected = compact(llvm::demangle(symbol)) == selected;
                }
              }
              if (is_selected)
                bodyless = no_concrete_entry_diagnostic(decl, selector);
              return;
            }
            ResolvedCallable found;
            const auto shape =
                describe_callable(die, decl, display, options.allow_virtual_entry, true, true);
            const bool bare_name = by_linkage || selected == dwarf_name ||
                                   selected == name(decl) || selected == symbol_name;
            if (!bare_name && compact(shape.selector) != selected &&
                compact(shape.dwarf_selector) != selected &&
                (display.qualified.find('<') == std::string::npos ||
                 compact(display.selector) != selected))
              return;
            if (options.require_override_abi) {
              const auto producer = die.getDwarfUnit()->getUnitDIE().find(dw::DW_AT_producer);
              auto text = producer ? producer->getAsCString() : llvm::Expected<const char *>(nullptr);
              if (!text) {
                llvm::consumeError(text.takeError());
                throw std::runtime_error("scalar overrides require Clang DWARF calling-convention evidence");
              }
              const auto scope = decl.getParent().getTag();
              if (!*text || !llvm::StringRef(*text).contains("clang version ") ||
                  (scope != dw::DW_TAG_compile_unit && scope != dw::DW_TAG_namespace) ||
                  number(die, dw::DW_AT_calling_convention, dw::DW_CC_normal) != dw::DW_CC_normal)
                throw std::runtime_error("scalar overrides require Clang DWARF for a SysV free function");
              for (const auto child : die.children())
                if (child.getTag() == dw::DW_TAG_unspecified_parameters)
                  throw std::runtime_error("variadic functions cannot use scalar overrides");
            }
            found.spec.mutable_signature()->CopyFrom(shape.signature);
            for (const auto& argument_name : shape.argument_names) {
              found.spec.add_argument_names(argument_name);
            }
            auto* info = found.spec.mutable_debug_info();
            *info = before;
            const auto [low, high] = callable_code_range(die);
            if (options.require_override_abi && !in_override_section(*object, low, high))
              throw std::runtime_error("scalar overrides require TRACER_SCALAR_OVERRIDE_TARGET on the function definition");
            info->set_entry_virtual_address(low);
            info->set_entry_size(high - low);
            info->set_runtime_entry(runtime_entry(pid, *object, *info, low, high));
            info->set_selector(shape.selector);
            info->set_callable_is_variadic(shape.variadic);
            if (shape.receiver) {
              describe_record(shape.receiver, *info);
              describe_methods(shape.receiver, *info);
              info->set_receiver_volatile(shape.receiver_volatile);
            }
            // The compiler and library release the traced code was built with.
            info->set_producer(compile_unit_producer(die));
            {
              const auto result_type = read_type(type_of(declaration(die)));
              info->set_result_cpp_type(result_type.spelling);
              info->set_result_is_object_value(result_type.value == api::OBJECT);
              info->set_result_is_reference(result_type.reference);
              if (shape.result_enum)
                *info->mutable_result_enum_type() = *shape.result_enum;
              if (result_type.record) {
                describe_record(result_type.record, *info->mutable_result_object_type(),
                                result_type.value == api::POINTER);
                describe_methods(result_type.record,
                                 *info->mutable_result_object_type());
                info->set_result_pass_by_reference(
                    info->result_object_type().record_pass_by_reference());
              }
            }
            for (const auto& argument : shape.arguments) {
              *info->add_arguments() = argument;
            }
            resolve_method_symbols(*object, pid, before, *info);
            for (auto &argument : *info->mutable_arguments())
              if (argument.has_object_type())
                resolve_method_symbols(*object, pid, before,
                                       *argument.mutable_object_type());
            if (info->has_result_object_type())
              resolve_method_symbols(*object, pid, before,
                                     *info->mutable_result_object_type());
            // An alias keeps its own linkage name; the DWARF description is the primary's.
            found.spec.set_symbol(by_linkage ? selected : symbol);
            found.declaration = shape.result_spelling + " " + shape.selector;
            found.source = path;
            const auto key = path + ":" + std::to_string(low);
            matches[key] = std::move(found);
          } catch (const std::exception& e) {
            // A DIE without code is a declaration: what is wrong with it only matters when no
            // definition says something more specific.
            if (die.find(dw::DW_AT_low_pc) || die.find(dw::DW_AT_ranges))
              rejected = e.what();
            else if (declaration_rejected.empty())
              declaration_rejected = e.what();
          }
        }
      }
    };
    const auto traverse = [&] {
      for (const auto& unit : dwarf->compile_units()) {
        check_cancelled();
        std::vector<std::pair<DWARFDie, std::size_t>> pending{{unit->getUnitDIE(false), 0}};
        while (!pending.empty()) {
          const auto [die, depth] = pending.back();
          pending.pop_back();
          visit(die, depth);
          if (die) {
            const auto children_begin = pending.size();
            for (auto child : die.children())
              pending.emplace_back(child, depth + 1);
            std::reverse(pending.begin() + children_begin, pending.end());
          }
        }
      }
    };
    const auto matched_before = matches.size();
    traverse();
    // An ELF-only alias has no subprogram of its own: bind it to the subprogram at the same
    // address. A symbol that owns a subprogram is never treated as an alias, so linker-folded
    // functions (one subprogram per name at one address) keep their own description.
    if (by_linkage && !owns_subprogram && matches.size() == matched_before) {
      alias_address = elf_function_address(*object, selected);
      if (alias_address)
        traverse();
    }
    for (auto match = matches.begin(); match != matches.end();) {
      const auto &found = match->second;
      if (found.source == path && incompatible_entry_abis(
              entry_dies[found.spec.debug_info().entry_virtual_address()], check_cancelled)) {
        rejected = incompatible_entry_diagnostic;
        match = matches.erase(match);
      } else {
        ++match;
      }
    }
  }
  check_cancelled();
  // A demangled declaration of an ELF-only alias finds no subprogram. Map it to the ELF symbols
  // with that demangled name and bind each one by linkage name.
  if (matches.empty() && !by_linkage && paren != std::string::npos) {
    std::set<std::string> linkages;
    for (const auto &path : modules(pid)) {
      check_cancelled();
      if (!options.module.empty() &&
          (options.module.front() == '/' ? path != options.module
                                        : path.find(options.module) == std::string::npos))
        continue;
      auto binary = llvm::object::createBinary(path);
      if (!binary) {
        llvm::consumeError(binary.takeError());
        continue;
      }
      const auto *object = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(binary->getBinary());
      if (!object || object->getArch() != llvm::Triple::x86_64)
        continue;
      const auto collect = [&](const llvm::object::SymbolRef &symbol) {
        auto symbol_name = symbol.getName();
        if (!symbol_name) {
          llvm::consumeError(symbol_name.takeError());
          return;
        }
        if (symbol_name->size() > 2 && symbol_name->starts_with("_Z") &&
            compact(llvm::demangle(symbol_name->str())) == selected)
          linkages.insert(symbol_name->str());
      };
      for (const auto &symbol : object->symbols())
        collect(symbol);
      for (const auto &symbol : object->getDynamicSymbolIterators())
        collect(symbol);
    }
    for (const auto &linkage : linkages) {
      try {
        auto resolved = resolve_debug_callable(pid, linkage, options);
        matches.emplace(resolved.source + ":" +
                            std::to_string(resolved.spec.debug_info().entry_virtual_address()),
                        std::move(resolved));
      } catch (const std::exception &error) {
        rejected = error.what();
      }
    }
  }
  if (matches.size() != 1) {
    if (matches.empty() && rejected.empty() && !bodyless.empty())
      throw std::runtime_error(bodyless);
    if (matches.empty() && rejected.empty() && thunk_defined)
      rejected = "this is an adjusting or covariant-return thunk entry, which has no DWARF "
                 "subprogram of its own and is unsupported; select the implementation it "
                 "forwards to";
    if (rejected.empty())
      rejected = declaration_rejected;
    std::string error = matches.empty()
                            ? "no supported matching callable in mapped ELF debug information; "
                              "build/install matching DWARF symbols"
                            : "ambiguous debug callable; specify its full signature";
    if (!rejected.empty()) {
      error += ": " + rejected;
    }
    for (const auto& [key, c] : matches) {
      // The linkage symbol tells constructor/destructor variants (C1/C2, D0/D1/D2) apart.
      error += "\n  " + c.declaration + " [" + c.spec.symbol() + "]";
    }
    throw std::runtime_error(error);
  }
  return std::move(matches.begin()->second);
}

DebugSymbolPage list_debug_symbols(
    std::uint32_t pid, const std::string& query, const std::string& module,
    std::size_t page_size, const std::string& after_selector,
    const std::string& after_linkage_symbol, const std::string& after_module_path,
    const std::string& expected_mapping_fingerprint,
    const std::function<bool()>& is_cancelled,
    bool include_addresses, std::uint64_t address) {
  const auto image_paths = modules(pid);
  const auto mappings = read_executable_mappings(pid, image_paths);
  const auto current_fingerprint = mapping_fingerprint(image_paths, mappings);
  if (!expected_mapping_fingerprint.empty() &&
      expected_mapping_fingerprint != current_fingerprint) {
    throw std::invalid_argument("mapped images changed; restart symbol listing");
  }

  using Key = std::tuple<std::string, std::string, std::string>;
  const Key after{after_selector, after_linkage_symbol, after_module_path};
  std::map<Key, DebugSymbol> candidates;
  bool cancelled = false;
  for (const auto& path : image_paths) {
    if (is_cancelled()) {
      cancelled = true;
      break;
    }
    if (!module.empty() && path.find(module) == std::string::npos) {
      continue;
    }
    if (address && std::none_of(mappings.begin(), mappings.end(),
                               [&](const auto &mapping) {
           return mapping.path == path && address >= mapping.begin &&
                  address < mapping.end;
         }))
      continue;
    auto binary = llvm::object::createBinary(path);
    if (!binary) {
      llvm::consumeError(binary.takeError());
      continue;
    }
    const auto* object = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(binary->getBinary());
    if (!object || !object->isELF() || object->getArch() != llvm::Triple::x86_64 ||
        object->getBytesInAddress() != 8 || !object->isLittleEndian()) {
      continue;
    }
    api::DebugInfo module_identity;
    identity(module_identity, path);
    const auto segments = executable_segments(*object);
    std::vector<ExecutableMapping> module_mappings;
    std::copy_if(mappings.begin(), mappings.end(), std::back_inserter(module_mappings),
                 [&](const auto& mapping) { return mapping.path == path; });
    const auto mapped_ranges =
        mapped_executable_ranges(*object, module_identity, segments, module_mappings);
    std::vector<MappedExecutableRange> verified_ranges;
    if (include_addresses || address) {
      struct stat file{};
      if (::stat(path.c_str(), &file) == 0) {
        module_mappings.erase(
            std::remove_if(module_mappings.begin(), module_mappings.end(),
                           [&](const auto &mapping) { return !verified_mapping(pid, mapping, *object); }),
            module_mappings.end());
        verified_ranges = mapped_executable_ranges(
            *object, module_identity, segments, module_mappings);
      }
    }
    std::optional<llvm::object::OwningBinary<llvm::object::Binary>>
        separate_debug_binary;
    const llvm::object::ELF64LEObjectFile *dwarf_object = object;
    if (const auto debug_path = separate_debug_file(path, *object)) {
      auto loaded_debug = llvm::object::createBinary(*debug_path);
      if (loaded_debug) {
        const auto *candidate = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(
            loaded_debug->getBinary());
        if (candidate && candidate->isELF() &&
            candidate->getArch() == llvm::Triple::x86_64 &&
            candidate->isLittleEndian()) {
          separate_debug_binary.emplace(std::move(*loaded_debug));
          dwarf_object = candidate;
        }
      } else {
        llvm::consumeError(loaded_debug.takeError());
      }
    }
    auto dwarf = llvm::DWARFContext::create(*dwarf_object);
    const auto visit = [&](DWARFDie die) {
      if (!die || cancelled) {
        return;
      }
      if (is_cancelled()) {
        cancelled = true;
        return;
      }
      if (die.getTag() == dw::DW_TAG_subprogram) {
        const auto decl = declaration(die);
        try {
          if (qualified(decl).empty()) {
            throw std::runtime_error("callable has no qualified name");
          }
          const char *linkage = die.getName(llvm::DINameKind::LinkageName);
          const std::string linkage_symbol = linkage ? linkage : name(decl);
          const auto [low, high] = callable_code_range(die);
          if (!contains_code_range(mapped_ranges, low, high)) {
            throw std::runtime_error("callable is outside mapped executable image ranges");
          }
          const auto display = preview_name(linkage_symbol, {});
          const auto shape = describe_callable(die, decl, display, true, true);
          // The resolver validates the receiver layout too; discovery must not
          // advertise a method that the existing probe path cannot admit.
          if (shape.receiver) {
            api::DebugInfo receiver_info;
            describe_record(shape.receiver, receiver_info, false, false);
          }
          const auto& selector = shape.selector;
          if (linkage_symbol.empty()) {
            throw std::runtime_error("callable has no linkage name");
          }
          if (selector.find(query) != std::string::npos ||
              linkage_symbol.find(query) != std::string::npos) {
            std::set<std::uint64_t> runtime_entries;
            for (const auto &range : verified_ranges) {
              if (low < range.begin || high > range.end)
                continue;
              const auto entry = range.runtime_begin + (low - range.begin);
              if (!address || (address >= entry && address - entry < high - low))
                runtime_entries.insert(entry);
            }
            if (address && runtime_entries.empty())
              return;
            const Key key{selector, linkage_symbol, path};
            if (key > after) {
              DebugSymbol item{selector, linkage_symbol, path};
              if (runtime_entries.size() == 1) {
                item.runtime_address = *runtime_entries.begin();
                item.elf_address = low;
              }
              auto [existing, added] = candidates.try_emplace(key, std::move(item));
              if (!added && existing->second.runtime_address != item.runtime_address) {
                existing->second.runtime_address = 0;
                existing->second.elf_address = 0;
              }
              if (page_size != 0 && candidates.size() > page_size &&
                  candidates.size() - page_size > 1) {
                candidates.erase(std::prev(candidates.end()));
              }
            }
          }
        } catch (const std::exception&) {
          // Omit unsupported or incomplete callables; list only selectors
          // that the existing DWARF resolver can accept.
        }
      }
    };
    for (const auto& unit : dwarf->compile_units()) {
      if (is_cancelled()) {
        cancelled = true;
        break;
      }
      // Keep traversal storage on the heap so deep DWARF does not impose a
      // recursion limit. Results are ordered by key, independent of visit order.
      std::vector<DWARFDie> pending{unit->getUnitDIE(false)};
      while (!pending.empty() && !cancelled) {
        const auto die = pending.back();
        pending.pop_back();
        visit(die);
        if (die && !cancelled) {
          for (auto child : die.children()) {
            pending.push_back(child);
          }
        }
      }
      if (cancelled) {
        break;
      }
    }
    if (cancelled) {
      break;
    }
  }

  if (!cancelled) {
    const auto current_paths = modules(pid);
    const auto current_mappings = read_executable_mappings(pid, current_paths);
    if (current_paths != image_paths ||
        mapping_fingerprint(current_paths, current_mappings) != current_fingerprint) {
      throw std::invalid_argument("mapped images changed during discovery; restart listing");
    }
  }

  DebugSymbolPage page;
  page.mapping_fingerprint = current_fingerprint;
  page.cancelled = cancelled;
  page.has_more = page_size != 0 && candidates.size() > page_size;
  auto end = candidates.end();
  if (page.has_more) {
    --end;
  }
  for (auto item = candidates.begin(); item != end; ++item) {
    page.symbols.push_back(item->second);
  }
  return page;
}

bool is_constructor_symbol(const std::string &linkage) { return cdtor_kind(linkage) == 1; }

bool is_destructor_symbol(const std::string &linkage) { return cdtor_kind(linkage) == 2; }

} // namespace tracer::client
