#include "tracer/compat.hpp"
#include "controller.hpp"
#include "local_perf.hpp"
#include "object_probe_package.hpp"
#include "tracer/instruction_trace.h"
#include "../abi_tags.hpp"
#include "../prepared_contract.hpp"
#include "../snapshot_limits.hpp"
#include "../preparer_diagnostics.hpp"
#include "../standard_headers.hpp"
#include "../module_index_format.hpp"
#include "../proc_identity.hpp"
#include "../sqlite_events.hpp"
#include "../bounded_proto.hpp"
#include "../live_mock.hpp"
#include "../value_snapshot_storage.hpp"

#include <algorithm>
#include <array>
#include <utility>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <cctype>
#include <cstdlib>
#include <cerrno>
#include <poll.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif
#include <system_error>

#include <grpcpp/grpcpp.h>
#include <google/protobuf/io/zero_copy_stream_impl.h>
#include <google/protobuf/text_format.h>
#include <fcntl.h>
#include <unistd.h>

#include "background_events.hpp"
#include "prepared_libraries.hpp"
#include "tracer/compiler_options.hpp"

extern char **environ;

namespace tracer_repl {
namespace api = clangtracer::v1;
static_assert(std::atomic<bool>::is_always_lock_free,
              "signal cancellation requires lock-free bool");
std::atomic<bool> interrupted{false};

namespace {
std::string printable_proc_text(std::string value) {
  for (char &ch : value) {
    const auto byte = static_cast<unsigned char>(ch);
    if (byte < 32 || byte == 127)
      ch = '?';
  }
  return value;
}

std::size_t memory_scalar_size(std::string_view type) {
  if (type == "u8" || type == "i8")
    return 1;
  if (type == "u16" || type == "i16")
    return 2;
  if (type == "u32" || type == "i32" || type == "f32")
    return 4;
  if (type == "u64" || type == "i64" || type == "f64")
    return 8;
  throw std::invalid_argument("expected u8/u16/u32/u64, i8/i16/i32/i64, f32 or f64");
}

template <typename Float, typename Bits>
void print_memory_float(std::ostream &out, Bits bits) {
  static_assert(sizeof(Float) == sizeof(Bits) && std::numeric_limits<Float>::is_iec559);
  Float value;
  std::memcpy(&value, &bits, sizeof(value));
  out << std::setprecision(std::numeric_limits<Float>::max_digits10) << value;
}

void print_memory_scalar(std::ostream &out, std::uint64_t address,
                         std::string_view bytes, std::string_view type) {
  std::uint64_t bits = 0;
  for (std::size_t i = 0; i < bytes.size(); ++i)
    bits |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i])) << (8 * i);
  std::ostringstream result;
  result << "0x" << std::hex << address << std::dec << ' ' << type << '=';
  if (type == "f32") {
    print_memory_float<float>(result, static_cast<std::uint32_t>(bits));
  } else if (type == "f64") {
    print_memory_float<double>(result, bits);
  } else if (type.front() == 'i') {
    const auto width = bytes.size() * 8;
    const auto mask = UINT64_MAX >> (64 - width);
    const auto sign = std::uint64_t{1} << (width - 1);
    const auto value = bits & sign ? -1 - static_cast<std::int64_t>(mask ^ bits)
                                   : static_cast<std::int64_t>(bits);
    result << value;
  } else {
    result << bits;
  }
  out << result.str() << '\n';
}

void print_memory_dump(std::ostream &out, std::uint64_t address, std::string_view bytes) {
  constexpr std::size_t row_width = 16;
  std::ostringstream dump;
  dump << std::hex << std::setfill('0');
  for (std::size_t offset = 0; offset < bytes.size(); offset += row_width) {
    const auto row = bytes.substr(offset, row_width);
    dump << "0x" << address + offset << "  ";
    for (std::size_t i = 0; i < row_width; ++i) {
      if (i < row.size())
        dump << std::setw(2) << static_cast<unsigned>(static_cast<unsigned char>(row[i])) << ' ';
      else
        dump << "   ";
    }
    dump << " |";
    for (const unsigned char ch : row)
      dump << (ch >= 32 && ch <= 126 ? static_cast<char>(ch) : '.');
    dump << "|\n";
  }
  out << dump.str();
}

std::pair<std::string, std::string> parse_memory_pattern(std::string_view text) {
  const auto parse_bytes = [](std::string_view source, bool wildcards) {
    std::istringstream input{std::string(source)};
    std::string token, bytes, mask;
    while (input >> token) {
      if (token.size() != 2)
        throw std::invalid_argument("memory pattern needs two hex digits or wildcards per byte");
      unsigned value = 0, bits = 0;
      for (const unsigned char ch : token) {
        value <<= 4;
        bits <<= 4;
        if (wildcards && ch == '?')
          continue;
        const auto nibble = std::string_view("0123456789abcdef").find(
            static_cast<char>(std::tolower(ch)));
        if (nibble == std::string_view::npos)
          throw std::invalid_argument("invalid hex digit in memory pattern or mask");
        value |= static_cast<unsigned>(nibble);
        bits |= 0xf;
      }
      bytes.push_back(static_cast<char>(value));
      mask.push_back(static_cast<char>(bits));
    }
    if (bytes.empty())
      throw std::invalid_argument("memory pattern and explicit mask must be nonempty");
    return std::make_pair(std::move(bytes), std::move(mask));
  };
  const auto colon = text.find(':');
  auto [pattern, mask] = parse_bytes(text.substr(0, colon), true);
  if (colon != std::string_view::npos) {
    const auto explicit_mask = parse_bytes(text.substr(colon + 1), false).first;
    if (explicit_mask.size() != pattern.size())
      throw std::invalid_argument("memory pattern and explicit mask must have the same length");
    for (std::size_t i = 0; i < mask.size(); ++i)
      mask[i] = static_cast<char>(mask[i] & explicit_mask[i]);
  }
  return {std::move(pattern), std::move(mask)};
}

void save_bulk_manifest(const std::string &path, const api::BulkTraceRules &rules) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0)
    throw std::system_error(errno, std::generic_category(),
                            "cannot create new bulk trace manifest " + path);
  google::protobuf::io::FileOutputStream stream(fd);
  stream.SetCloseOnDelete(true);
  const bool printed = google::protobuf::TextFormat::Print(rules, &stream);
  stream.SetCloseOnDelete(false);
  const bool closed = stream.Close();
  if (!printed || !closed) {
    ::unlink(path.c_str());
    throw std::runtime_error("cannot write bulk trace manifest: " + path);
  }
}

api::BulkTraceRules read_bulk_manifest(const std::string &path) {
  api::BulkTraceRules rules;
  if (!google::protobuf::TextFormat::ParseFromString(read_source(path), &rules))
    throw std::invalid_argument("invalid bulk trace manifest: " + path);
  return rules;
}

std::string new_bulk_batch_id() {
  std::random_device random;
  std::uniform_int_distribution<unsigned> nibble(0, 15);
  std::string id(32, '0');
  for (auto &ch : id)
    ch = "0123456789abcdef"[nibble(random)];
  return id;
}

void print_bulk_report(std::ostream &out, const char *operation,
                       const api::BulkTraceReport &report) {
  for (const auto &row : report.entries()) {
    const auto &function = row.function();
    out << api::BulkTraceEntry::Status_Name(row.status()) << ' '
        << std::quoted(printable_proc_text(function.selector().empty()
                           ? function.linkage_symbol() : function.selector()));
    if (!function.linkage_symbol().empty())
      out << " symbol=" << printable_proc_text(function.linkage_symbol());
    if (!function.module_path().empty())
      out << " module=" << std::quoted(printable_proc_text(function.module_path()));
    if (row.has_probe())
      out << " probe=" << row.probe().id()
          << " restored=" << (row.probe().original_bytes_restored() ? "true" : "false");
    if (!row.diagnostic().empty())
      out << " reason=" << std::quoted(printable_proc_text(row.diagnostic()));
    out << '\n';
  }
  for (const auto &selector : report.unmatched_exact_selectors())
    out << "UNMATCHED " << std::quoted(printable_proc_text(selector)) << '\n';
  out << "bulk " << operation << " batch=" << report.batch_id()
      << " complete=" << (report.complete() ? "true" : "false");
  if (report.has_available_slots())
    out << " available=" << report.available_slots();
  out << '\n';
}

template <class Response, class Call>
Response unary(Call call, unsigned timeout = 30) {
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::seconds(timeout));
  Response response;
  const auto status = call(context, response);
  if (!status.ok()) {
    throw std::runtime_error("RPC " + std::to_string(status.error_code()) +
                             ": " + status.error_message());
  }
  return response;
}

class Cancellation {
  std::atomic<bool> done_{false};
  std::thread thread_;

public:
  explicit Cancellation(grpc::ClientContext &context)
      : thread_([this, &context] {
          while (!done_.load()) {
            if (interrupted) {
              context.TryCancel();
              return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
          }
        }) {}

  ~Cancellation() {
    done_.store(true);
    thread_.join();
  }
};

std::string probe_path(const Command &command, const std::string &path) {
  if (path.empty() || !command.has("--cwd"))
    return path;
  return (std::filesystem::path(command.option("--cwd")) / path).string();
}

std::string probe_module(const Command &command, bool path_required = false) {
  const auto module = command.option("--module");
  const std::filesystem::path path(module);
  if (!command.has("--cwd") || path.is_absolute() ||
      (!path_required && !path.has_parent_path()))
    return module;
  return std::filesystem::path(probe_path(command, module)).lexically_normal().string();
}

std::vector<std::string> probe_extra_arguments(const Command &command,
                                               const Settings &settings) {
  auto arguments = settings.extra_compile_arguments;
  arguments.insert(arguments.end(), command.extra_compile_arguments.begin(),
                   command.extra_compile_arguments.end());
  return arguments;
}

void resolution_options(api::ResolveProbeRequest &request,
                        const Command &command,
                        const Settings &settings) {
  request.set_module(probe_module(command));
  request.set_compilation_database(probe_path(command, command.option("--compdb")));
  request.set_translation_unit(probe_path(command, command.option("--translation-unit")));
  if (command.has("--compdb") && request.compilation_database().empty())
    throw std::invalid_argument("--compdb requires a path");
  auto includes = command.options.find("--include");
  if (includes != command.options.end()) {
    for (const auto &value : includes->second) {
      request.add_include_headers(probe_path(command, value));
    }
  }
  auto options = command.options.find("--compile-option");
  if (options != command.options.end()) {
    for (const auto &value : options->second) {
      request.add_compile_options(value);
    }
  }
  if (const auto mappings = command.options.find("--std-header");
      mappings != command.options.end()) {
    for (const auto &value : mappings->second) {
      tracer::standard_headers::Entry entry;
      if (const auto problem = tracer::standard_headers::parse_entry(value, entry);
          !problem.empty())
        throw std::invalid_argument("--std-header " + value + ": " + problem);
      request.add_standard_headers(value);
    }
  }
  if (command.has("--translation-unit") &&
      (request.translation_unit().empty() || request.compilation_database().empty()))
    throw std::invalid_argument("--translation-unit requires a file and --compdb");
  for (const auto &argument : tracer::normalize_extra_compile_arguments(
           probe_extra_arguments(command, settings), {}, {}, command.option("--cwd")))
    request.add_extra_compile_arguments(argument);
}

std::string compact_selector(const std::string &value) {
  std::string result;
  bool space = false;
  const auto identifier = [](unsigned char c) { return std::isalnum(c) || c == '_'; };
  for (unsigned char c : value) {
    if (std::isspace(c)) {
      space = true;
      continue;
    }
    if (space && !result.empty() && identifier(result.back()) && identifier(c))
      result += ' ';
    result += static_cast<char>(c);
    space = false;
  }
  return result;
}

enum class PreparedMode { off, prefer, require };

template <class Request, class Packages>
PreparedMode prepared_options(Request &request, const Command &options,
                              const Packages &packages,
                              std::ostream &out) {
  const auto selector = compact_selector(request.selector());
  auto directory = probe_path(options, options.option("--prepared"));
  if (!options.has("--prepared")) {
    const auto package = packages.find(selector);
    if (package != packages.end()) directory = package->second.directory;
  }
  const auto mode = options.option("--prepared-mode", directory.empty() ? "off" : "prefer");
  if (mode == "off") return PreparedMode::off;
  if (mode != "require" && mode != "prefer")
    throw std::invalid_argument("--prepared-mode must be off, prefer or require");
  try {
    if (directory.empty())
      throw std::invalid_argument(
          "No prepared package for this selector. Run %probe prepare or pass --prepared DIRECTORY.");
    const auto file = std::filesystem::path(directory) / "prepared.pb";
    std::ifstream input(file, std::ios::binary);
    api::PreparedInjector prepared;
    if (!input || !prepared.ParseFromIstream(&input))
      throw std::runtime_error("invalid prepared contract");
    if (prepared.format_version() == 3)
      throw std::runtime_error("legacy typed prepared package requires regeneration");
    const bool typed = tracer::prepared::is_typed_version(prepared.format_version());
    const bool pinned = (prepared.format_version() == 1 || typed) &&
                        prepared.module_sha256().size() == 32 && !prepared.module_name().empty();
    const bool source_only = (prepared.format_version() == 2 || typed) &&
                             prepared.module_sha256().empty() && prepared.module_name().empty();
    // A package keeps the tagged spelling of an ABI-tagged callable it was prepared for; the
    // same callable may be requested without its tags, but a request that spells any tag must
    // match exactly.
    const bool same_callable = compact_selector(prepared.selector()) == selector ||
        (selector.find("[abi:") == selector.npos &&
         compact_selector(tracer::strip_abi_tags(prepared.selector())) == selector);
    if ((!pinned && !source_only) || !same_callable)
      throw std::runtime_error("invalid prepared contract or selector mismatch");
    *request.mutable_prepared() = prepared;
    request.set_selector(prepared.selector());
    return mode == "require" ? PreparedMode::require : PreparedMode::prefer;
  } catch (const std::exception &error) {
    if (mode == "require") throw;
    out << "prepared metadata unavailable; falling back to DWARF: " << error.what() << '\n';
    return PreparedMode::off;
  }
}
} // namespace

Controller::Controller(Settings settings, std::ostream &out)
    : settings_(std::move(settings)), out_(out) {
  if (!settings_.max_events || !settings_.max_bytes) {
    throw std::invalid_argument("event and byte limits must be positive");
  }
}

Controller::~Controller() {
  try {
    shutdown();
  } catch (const std::exception &error) {
    std::cerr << "cleanup: " << error.what() << '\n';
  }
}

static std::unique_ptr<api::Tracer::Stub>
new_stub(const std::string &endpoint) {
  grpc::ChannelArguments arguments;
  arguments.SetMaxReceiveMessageSize(-1);
  arguments.SetMaxSendMessageSize(-1);
  return api::Tracer::NewStub(grpc::CreateCustomChannel(
      endpoint, grpc::InsecureChannelCredentials(), arguments));
}

void Controller::connect(const std::string &endpoint) {
  auto next = new_stub(endpoint);
  api::ListSessionsRequest request;
  unary<api::ListSessionsResponse>(
      [&](auto &context, auto &response) {
        return next->ListSessions(&context, request, &response);
      },
      2);
  endpoint_ = endpoint;
  stop_background();
  stub_ = std::move(next);
  agent_packages_.clear();
  selected_ = {};
  ++connection_;
}

void Controller::start_server(const Command &command) {
  if (server_.running()) {
    throw std::runtime_error("this console already owns a running server");
  }
  require_no_owned_targets();
  if (!owned_sessions_.empty() || !pending_attaches_.empty()) {
    throw std::runtime_error(
        "resolve console-created or uncertain sessions before changing server");
  }
  server_.start(command.option("--executable", settings_.server),
                command.option("--agent", settings_.agent),
                settings_.timeout_seconds,
                static_cast<std::uint32_t>(command.number(
                    "--context-event-bytes", settings_.context_event_bytes)),
                command.number("--context-transport-memory-bytes",
                               settings_.context_transport_memory_bytes));
  connect(server_.endpoint());
  out_ << "server ready endpoint=" << endpoint_
       << " ownership=this-console pid=" << server_.pid() << '\n';
}

void Controller::stop_owned_server() {
  // The server finishes stopping only after this console's connection has
  // closed, and an idle gRPC client reads the server's shutdown notice no
  // sooner than its five-second backup poll. Close the connection first.
  const bool connected = stub_ != nullptr;
  stop_background();
  stub_.reset();
  try {
    server_.stop(settings_.timeout_seconds);
  } catch (...) {
    // The server is retained for recovery; keep the console pointed at it.
    if (connected && !endpoint_.empty())
      stub_ = new_stub(endpoint_);
    throw;
  }
  owned_sessions_.clear();
  pending_attaches_.clear();
  disconnect();
}

void Controller::disconnect() {
  stop_background();
  stub_.reset();
  agent_packages_.clear();
  object_probe_preview_.reset();
  selected_ = {};
  ++connection_;
  endpoint_.clear();
}

std::string Controller::reconcile_attaches(bool *snapshot_available) {
  if (snapshot_available)
    *snapshot_available = false;
  if (pending_attaches_.empty())
    return {};
  std::ostringstream recovery;
  recovery << "endpoint=" << endpoint_;
  for (const auto &entry : pending_attaches_)
    recovery << " pid=" << entry.first;
  if (!stub_)
    return recovery.str() + " (disconnected; inspect this endpoint manually)";
  try {
    api::ListSessionsRequest request;
    const auto current = unary<api::ListSessionsResponse>(
        [&](auto &c, auto &r) { return stub_->ListSessions(&c, request, &r); },
        2);
    if (snapshot_available)
      *snapshot_available = true;
    for (auto &entry : pending_attaches_) {
      for (const auto &session : current.sessions()) {
        if (session.pid() == entry.first &&
            !entry.second.previous_ids.count(session.id())) {
          entry.second.candidate_ids.insert(session.id());
          recovery << " candidate_session=" << session.id()
                   << " state=" << api::Session::State_Name(session.state());
        }
      }
    }
  } catch (const std::exception &error) {
    recovery << " reconciliation unavailable: " << error.what();
  }
  recovery << "; inspect %sessions and explicitly %detach SESSION if "
              "appropriate; candidate ownership is not assumed";
  return recovery.str();
}

void Controller::ensure_connected() {
  if (stub_) {
    return;
  }
  if (!settings_.endpoint.empty()) {
    connect(settings_.endpoint);
  } else {
    start_server(Command{});
  }
}

std::string Controller::prompt() const {
  return selected_.id.empty()
             ? "tracer> "
             : "tracer[" + std::to_string(selected_.pid) + "]> ";
}

std::uint64_t Controller::require_session(const SessionHandle &session, bool scalar_overrides) {
  if (!stub_ || session.id.empty() || session.connection != connection_) {
    throw std::runtime_error(
        "no valid selected session; use %attach PID or %use SESSION");
  }
  if (scalar_overrides && endpoint_.rfind("unix:", 0) != 0)
    throw std::runtime_error("scalar overrides require a local Unix control socket");
  api::ListSessionsRequest request;
  auto response = unary<api::ListSessionsResponse>(
      [&](auto &c, auto &r) { return stub_->ListSessions(&c, request, &r); });
  for (const auto &entry : response.sessions()) {
    if (entry.id() == session.id && entry.state() == api::Session::ATTACHED) {
      if (scalar_overrides && !entry.jit_runtime().scalar_overrides_supported())
        throw std::runtime_error("the server and agent do not support scalar overrides");
      return entry.process_start_time();
    }
  }
  throw std::runtime_error("session is no longer attached: " + session.id);
}

void Controller::require_idle_target(const SessionHandle &session) const {
  const auto owned = owned_targets_.find(session.pid);
  if (owned != owned_targets_.end() && owned->second.session.id == session.id &&
      owned->second.process->call_pending())
    throw std::runtime_error("target call pending; use %call-result or %terminate");
}

void Controller::on_attach(std::function<void(const api::Session&)> hook) {
  attachment_hook_ = std::move(hook);
}

std::filesystem::path Controller::agent_plugin_manifest(const api::AgentPluginRequest& request) const {
  if (const auto session = agent_packages_.find(request.session_id()); session != agent_packages_.end()) {
    if (const auto package = session->second.find(request.plugin_id()); package != session->second.end())
      return package->second;
  }
  return {};
}

void Controller::agent_plugin(const api::AgentPluginRequest& request,
                              const std::filesystem::path& manifest) {
  const auto response = unary<api::AgentPluginResponse>(
      [&](auto& context, auto& reply) { return stub_->AgentPlugin(&context, request, &reply); },
      settings_.timeout_seconds);
  if (!manifest.empty())
    agent_packages_[request.session_id()].insert_or_assign(request.plugin_id(), manifest);
  if (request.operation() == api::AgentPluginRequest::RUN) {
    out_ << "agent " << request.plugin_id() << '.' << request.command() << " = " << response.value()
         << '\n';
  } else {
    out_ << "agent " << request.plugin_id() << " generation " << response.generation()
         << " active ("
         << (response.reused_repl_object() ? "REPL object"
             : response.cache_hit()        ? "cache hit"
                                           : "compiled")
         << ")\n";
  }
}

SessionHandle Controller::attach(std::uint32_t pid,
                                 std::uint64_t expected_start_time,
                                 const std::string &expected_executable) {
  if (!pid || pid > INT32_MAX) {
    throw std::invalid_argument("PID must be positive and fit a native PID");
  }
  ensure_connected();
  if (pending_attaches_.count(pid)) {
    throw std::runtime_error(
        "previous attach outcome is uncertain; no automatic retry: " +
        reconcile_attaches());
  }
  api::ListSessionsRequest list;
  const auto before = unary<api::ListSessionsResponse>(
      [&](auto &c, auto &r) { return stub_->ListSessions(&c, list, &r); });
  for (const auto &s : before.sessions()) {
    if (s.pid() == pid && s.state() == api::Session::ATTACHED) {
      if ((expected_start_time && s.process_start_time() != expected_start_time) ||
          (!expected_executable.empty() && s.executable() != expected_executable))
        throw std::runtime_error("target identity changed; refresh process selection");
      selected_ = {s.id(), s.pid(), connection_};
      out_ << "selected existing session=" << s.id() << " pid=" << pid << '\n';
      return selected_;
    }
  }
  api::AttachRequest request;
  request.set_pid(pid);
  request.set_expected_process_start_time(expected_start_time);
  request.set_expected_executable(expected_executable);
  out_ << "attaching pid=" << pid << " endpoint=" << endpoint_ << " ...\n"
       << std::flush;
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::seconds(settings_.timeout_seconds));
  api::Session response;
  const auto status = stub_->Attach(&context, request, &response);
  if (!status.ok()) {
    PendingAttach pending;
    for (const auto &entry : before.sessions())
      pending.previous_ids.insert(entry.id());
    pending_attaches_.emplace(pid, std::move(pending));
    bool snapshot_available = false;
    auto recovery = reconcile_attaches(&snapshot_available);
    const auto code = status.error_code();
    const bool may_finish_later = code == grpc::StatusCode::DEADLINE_EXCEEDED ||
                                  code == grpc::StatusCode::CANCELLED ||
                                  code == grpc::StatusCode::UNAVAILABLE ||
                                  code == grpc::StatusCode::UNKNOWN ||
                                  code == grpc::StatusCode::INTERNAL;
    if (snapshot_available && pending_attaches_.at(pid).candidate_ids.empty() &&
        !may_finish_later) {
      pending_attaches_.erase(pid);
      recovery.clear();
    }
    throw std::runtime_error(
        "Attach RPC " + std::to_string(code) + ": " + status.error_message() +
        (recovery.empty() ? "" : "\nattach outcome uncertain; " + recovery));
  }
  if (!response.id().empty()) {
    owned_sessions_.insert(response.id());
  }
  if (response.state() != api::Session::ATTACHED) {
    throw std::runtime_error("attach did not complete; session=" +
                             response.id() + " " + response.error());
  }
  if ((expected_start_time && response.process_start_time() != expected_start_time) ||
      (!expected_executable.empty() && response.executable() != expected_executable)) {
    detach({response.id(), response.pid(), connection_});
    throw std::runtime_error("server did not confirm the selected target identity");
  }
  selected_ = {response.id(), response.pid(), connection_};
  out_ << "attached session=" << selected_.id << " pid=" << selected_.pid
       << '\n';
  if (response.has_jit_runtime()) {
    out_ << "target JIT runtime " << response.jit_runtime().ShortDebugString()
         << '\n';
  }
  if (attachment_hook_) {
    attachment_hook_(response);
  }
  return selected_;
}

void Controller::prune_owned_targets() {
  for (auto it = owned_targets_.begin(); it != owned_targets_.end();) {
    if (it->second.process->running())
      ++it;
    else
      it = owned_targets_.erase(it);
  }
}

void Controller::require_no_owned_targets() {
  prune_owned_targets();
  if (!owned_targets_.empty())
    throw std::runtime_error("terminate owned targets before changing server");
}

void Controller::launch(const Command &command) {
  prune_owned_targets();
  if (owned_targets_.size() >= 16)
    throw std::runtime_error("owned target limit reached");
  ensure_connected();
  // An owned server is authorized by PID. Any other endpoint is assumed to be
  // a server on this host, so the child accepts any permitted tracer.
  const bool owned_server = server_.running() && endpoint_ == server_.endpoint();
  const int tracer_pid = owned_server ? server_.pid() : OwnedTarget::any_tracer;

  LaunchOptions options;
  options.executable = command.arguments.at(0);
  options.cwd = command.option("--cwd");
  options.input = command.option("--stdin");
  options.output = command.option("--stdout");
  options.error = command.option("--stderr");
  options.preload = command.option("--preload");
  options.supervise = command.has("--supervise");
  options.gate_children = command.has("--gate-children");
  if (command.has("--arg"))
    options.arguments = command.options.at("--arg");
  if (command.has("--env"))
    options.environment = command.options.at("--env");

  auto target = OwnedTarget::start(options, tracer_pid);
  const auto pid = target->pid();
  auto &owned = owned_targets_.emplace(pid, OwnedLaunch{std::move(target), {}}).first->second;
  auto &process = *owned.process;
  try {
    out_ << "launching pid=" << pid
         << " stdout=" << std::quoted(printable_proc_text(process.output_path()))
         << " stderr=" << std::quoted(printable_proc_text(process.error_path()))
         << '\n' << std::flush;
    process.wait_ready(command.number("--timeout", settings_.timeout_seconds), interrupted);
    const auto start = tracer::proc::start_time(tracer::proc::directory(pid) / "stat");
    if (!start)
      throw std::runtime_error("cannot verify owned target identity");
    owned.session = attach(pid, start, process.executable());
    if (interrupted.load())
      throw std::runtime_error("target launch cancelled");
  } catch (const std::exception &error) {
    try {
      process.terminate();
    } catch (const std::exception &cleanup) {
      throw std::runtime_error(std::string(error.what()) + "; " + cleanup.what() +
                               "; retry with %terminate " + std::to_string(pid));
    }
    const auto session = std::move(owned.session);
    owned_targets_.erase(pid);
    pending_attaches_.erase(pid);
    if (!session.id.empty()) {
      try {
        detach(session);
      } catch (const std::exception &cleanup) {
        throw std::runtime_error(std::string(error.what()) +
                                 "; target reaped, session cleanup failed: " + cleanup.what());
      }
    }
    throw;
  }
  out_ << "launched pid=" << pid << " session=" << owned.session.id
       << " paused=true\n";
}

void Controller::control_target(const Command &command) {
  const auto pid = command.arguments.empty()
                       ? selected_.pid
                       : static_cast<std::uint32_t>(unsigned_number(command.arguments[0], "PID", INT32_MAX));
  const auto found = owned_targets_.find(pid);
  if (found == owned_targets_.end()) {
    if (command.kind == CommandKind::resume) {
      for (const auto &entry : owned_targets_) {
        if (entry.second.process->resume_child(pid)) {
          out_ << "resumed child pid=" << pid << '\n';
          return;
        }
      }
    }
    throw std::runtime_error("specify a PID launched by this REPL or select its session");
  }
  auto &owned = found->second;
  if (command.kind == CommandKind::resume) {
    require_idle_target(owned.session);
    require_session(owned.session);
    owned.process->resume();
    out_ << "resumed pid=" << pid << '\n';
    return;
  }
  owned.process->terminate();
  const auto session = std::move(owned.session);
  owned_targets_.erase(found);
  pending_attaches_.erase(pid);
  out_ << "terminated pid=" << pid << '\n';
  if (owned_sessions_.count(session.id))
    detach(session);
}

void Controller::call_target(const Command &command) {
  const auto found = owned_targets_.find(selected_.pid);
  if (found == owned_targets_.end() || found->second.session.id != selected_.id ||
      found->second.session.connection != connection_)
    throw std::runtime_error("select a target launched by this REPL");
  auto &target = *found->second.process;
  if (command.kind == CommandKind::target_call) {
    require_idle_target(selected_);
    require_session(selected_);
    const auto args = command.options.find("--arg");
    const std::vector<std::string> no_args;
    if (interrupted.load())
      throw std::runtime_error("target call cancelled before submission");
    target.start_call(command.arguments.at(0), args == command.options.end() ? no_args : args->second);
  }
  const auto result = target.call_result(command.number("--timeout", settings_.timeout_seconds), interrupted);
  out_ << "call result pid=" << found->first << ' ' << result << '\n';
}

namespace {
// Finds a session by exact ID, or by ID prefix when allowed. Returns null when
// nothing matches; throws when a prefix is ambiguous.
const api::Session *find_session(const api::ListSessionsResponse &listed,
                                 const std::string &text, bool allow_prefix) {
  const api::Session *prefix = nullptr;
  bool ambiguous = false;
  for (const auto &s : listed.sessions()) {
    if (s.id() == text)
      return &s;
    if (allow_prefix && !text.empty() && s.id().compare(0, text.size(), text) == 0) {
      ambiguous = prefix != nullptr;
      prefix = &s;
    }
  }
  if (ambiguous)
    throw std::runtime_error("ambiguous session prefix: " + text);
  return prefix;
}

const api::Session &match_session(const api::ListSessionsResponse &listed,
                                  const std::string &text) {
  const auto *found = find_session(listed, text, true);
  if (!found)
    throw std::runtime_error("unknown session: " + text + "; list IDs with %sessions");
  return *found;
}
} // namespace

void Controller::detach(const SessionHandle &session) {
  if (!stub_ || session.id.empty() || session.connection != connection_) {
    throw std::runtime_error("invalid session handle");
  }
  for (const auto &entry : owned_targets_) {
    auto &target = entry.second;
    if (target.session.id == session.id && target.process->paused() &&
        target.process->running())
      throw std::runtime_error("resume or terminate the paused target before detaching");
  }
  stop_background(session.id);
  api::DetachRequest request;
  request.set_session_id(session.id);
  auto response = unary<api::Session>(
      [&](auto &c, auto &r) { return stub_->Detach(&c, request, &r); },
      settings_.timeout_seconds);
  if (response.state() != api::Session::DETACHED &&
      response.state() != api::Session::EXITED) {
    throw std::runtime_error("detach restoration incomplete: " + session.id +
                             " " + response.error());
  }
  owned_sessions_.erase(session.id);
  agent_packages_.erase(session.id);
  for (auto it = pending_attaches_.begin(); it != pending_attaches_.end();) {
    const bool identified = it->second.candidate_ids.erase(session.id) != 0 ||
                            (response.pid() == it->first &&
                             !it->second.previous_ids.count(session.id));
    if (identified)
      it->second.previous_ids.insert(session.id);
    if (identified && it->second.candidate_ids.empty())
      it = pending_attaches_.erase(it);
    else
      ++it;
  }
  if (selected_.id == session.id) {
    selected_ = {};
  }
  out_ << "detached session=" << request.session_id() << '\n';
  if (response.has_object_probe()) {
    const auto &group = response.object_probe();
    out_ << "object-probe registration=" << group.registration_id()
         << " active=" << (group.active() ? "yes" : "no")
         << " restoration_pending=" << (group.restoration_pending() ? "yes" : "no")
         << " | " << group.diagnostic() << '\n';
  }
}

api::ProbeSpec Controller::resolve(const std::string &selector,
                                   const Command &command) {
  require_session(selected_);
  return resolve_for(selected_, selector, command);
}

api::ProbeSpec Controller::resolve_for(const SessionHandle &session,
                                       const std::string &selector,
                                       const Command &command) {
  api::ResolveProbeRequest request;
  request.set_session_id(session.id);
  request.set_selector(selector);
  resolution_options(request, command, settings_);
  const auto prepared = prepared_options(request, command, prepared_packages_, out_);
  const auto resolve = [&] {
    auto spec = unary<api::ProbeSpec>(
        [&](auto &c, auto &r) { return stub_->ResolveProbe(&c, request, &r); },
        settings_.timeout_seconds);
    if (!request.extra_compile_arguments().empty() &&
        !spec.extra_compile_arguments_checked())
      throw std::runtime_error("server does not support extra compiler arguments");
    return spec;
  };
  try {
    auto spec = resolve();
    if (prepared != PreparedMode::off &&
        (!spec.has_prepared() || spec.prepared().SerializeAsString() !=
                                    request.prepared().SerializeAsString()))
      throw std::runtime_error("server does not support the prepared contract");
    if (!request.compilation_database().empty() && !spec.has_header_context())
      throw std::runtime_error("server did not return the requested compilation database context");
    return spec;
  } catch (const std::exception &error) {
    if (prepared != PreparedMode::prefer ||
        (!request.compilation_database().empty() && request.include_headers().empty()))
      throw;
    out_ << "prepared contract rejected; falling back to DWARF: " << error.what() << '\n';
    request.clear_prepared();
    request.set_selector(selector);
    return resolve();
  }
}

std::filesystem::path Controller::module_index_path(const Command &command) const {
  namespace fs = std::filesystem;
  if (command.has("--module-index"))
    return probe_path(command, command.option("--module-index"));
  if (command.has("--index")) return command.option("--index");
  if (command.has("--module")) {
    const auto sidecar = probe_path(command, command.option("--module")) + ".tracer.sqlite";
    if (fs::is_regular_file(sidecar)) return sidecar;
  }
  if (!default_module_index_.empty()) return default_module_index_;
  const auto conventional = probe_path(command, "module-index.sqlite");
  if (fs::is_regular_file(conventional)) return conventional;
  throw std::invalid_argument("no default module index; run %module index or %module use INDEX");
}

ModuleList::~ModuleList() = default;
ModuleInfo::~ModuleInfo() = default;

api::ListModulesResponse Controller::module_snapshot(bool include_mappings) {
  return module_snapshot(selected_, include_mappings);
}

api::ListModulesResponse Controller::module_snapshot(const SessionHandle &session,
                                                     bool include_mappings) {
  require_session(session);
  api::ListModulesRequest request;
  request.set_session_id(session.id);
  request.set_include_mappings(include_mappings);
  auto response = unary<api::ListModulesResponse>(
      [&](auto &context, auto &result) { return stub_->ListModules(&context, request, &result); },
      settings_.timeout_seconds);
  if (include_mappings && response.mapping_token().empty())
    throw std::runtime_error("server does not support mapped module details");
  return response;
}

ModuleList Controller::modules(const std::string &filter) {
  const auto response = module_snapshot(false);
  ModuleList modules;
  for (const auto &path : response.modules()) {
    if (path.find(filter) != std::string::npos)
      modules.paths.push_back(path);
  }
  return modules;
}

ModuleInfo Controller::module_info(const std::string &name) {
  const auto response = module_snapshot(true);
  const bool use_basename = name.find('/') == std::string::npos;
  ModuleInfo info;
  for (const auto &path : response.modules()) {
    if (path != name && !(use_basename && std::filesystem::path(path).filename() == name))
      continue;
    if (!info.path.empty())
      throw std::invalid_argument("ambiguous module name: " + name + " (use its full path)");
    info.path = path;
  }
  if (info.path.empty())
    throw std::invalid_argument("module not found: " + name);
  info.mapping_token = response.mapping_token();
  for (const auto &entry : response.mappings()) {
    if (entry.path() == info.path) {
      info.mappings.push_back({entry.begin_address(), entry.end_address(),
                               entry.file_offset(), entry.device(), entry.inode(),
                               entry.build_id()});
    }
  }
  return info;
}

::tracer_module::ModuleIndex Controller::open_module_index(const std::filesystem::path &path) {
  auto index = ::tracer_module::ModuleIndex::open(path.empty() ? module_index_path(Command{}) : path);
  default_module_index_ = index.path();
  return index;
}

::tracer_module::ModuleIndex Controller::build_module_index(const ::tracer_module::ModuleSource &source,
    const std::filesystem::path &output, const ::tracer_module::ModuleIndexOptions &options) {
  const auto path = output.empty()
      ? std::filesystem::path(source.image.string() + ".tracer.sqlite") : output;
  auto index = ::tracer_module::ModuleIndex::build(source, path, options);
  default_module_index_ = index.path();
  return index;
}

void Controller::module_command(const Command &command) {
  using K = CommandKind;
  using ::tracer_module::ModuleIndex;
  namespace fs = std::filesystem;
  if (command.kind == K::module_use) {
    out_ << "module index=" << open_module_index(command.arguments.at(0)).path() << '\n';
    return;
  }
  if (command.kind == K::module_index) {
    auto image = command.option("--file");
    const auto mapped = command.option("--module");
    const auto mapping = command.option("--mapping");
    if ((image.empty() == mapped.empty()) || (mapped.empty() != mapping.empty()))
      throw std::invalid_argument("use --file ELF or --module PATH --mapping TOKEN");
    auto options = ::tracer_module::ModuleIndexOptions{
        command.number("--max-entries", 0),
        static_cast<std::uint32_t>(command.number("--max-depth", 0)),
        [] { return interrupted.load(); }};
    if (command.number("--max-depth", 0) > UINT32_MAX)
      throw std::invalid_argument("--max-depth must fit a 32-bit depth");
    std::string build_id;
    if (!mapped.empty()) {
#ifdef __linux__
      require_session(selected_);
      if (server_.endpoint().empty() || endpoint_ != server_.endpoint())
        throw std::invalid_argument("mapped module indexing requires the REPL's local server; use --file for a local ELF");
      api::ListModulesRequest request;
      request.set_session_id(selected_.id);
      request.set_include_mappings(true);
      const auto reply = unary<api::ListModulesResponse>(
          [&](auto &context, auto &result) { return stub_->ListModules(&context, request, &result); },
          settings_.timeout_seconds);
      if (mapping != reply.mapping_token())
        throw std::invalid_argument("stale module mapping token; run %modules --details");
      struct stat file{};
      if (::stat(mapped.c_str(), &file) != 0)
        throw std::invalid_argument("mapped ELF is unavailable locally");
      for (const auto &entry : reply.mappings()) {
        if (entry.path() != mapped || entry.build_id().empty()) continue;
        build_id = entry.build_id();
        break;
      }
      if (build_id.empty()) throw std::invalid_argument("cannot verify the mapped ELF build identity");
      image = mapped;
#else
      throw std::invalid_argument("mapped module indexing requires Linux");
#endif
    }
    auto source = ::tracer_module::ModuleSource::file(image, command.option("--debug-file"));
    source.expected_build_id = std::move(build_id);
    const auto index = build_module_index(source, command.option("--output"), options);
    out_ << "module index=" << index.path() << '\n';
    for (const auto &message : index.identity().diagnostics) out_ << message << '\n';
    return;
  }
  const auto index = ModuleIndex::open(module_index_path(command));
  const auto output = command.option("--output");
  const auto values = [&](const std::string &key) -> std::vector<std::string> {
    const auto found = command.options.find(key);
    return found == command.options.end() ? std::vector<std::string>{} : found->second;
  };
  if (command.kind == K::module_show) {
    const auto id = command.option("--id");
    if (values("--type").size() + values("--symbol").size() + values("--id").size() != 1)
      throw std::invalid_argument("select exactly one --type, --symbol, or --id");
    if (command.has("--type")) out_ << ::tracer::module_index::format_json(index.find_type(command.option("--type")));
    else if (command.has("--symbol")) out_ << ::tracer::module_index::format_json(index.find_symbol(command.option("--symbol")));
    else if (!id.empty() && id[0] == 's') out_ << ::tracer::module_index::format_json(index.get_symbol(id));
    else out_ << ::tracer::module_index::format_json(index.get_type(id));
    out_ << '\n';
  } else if (command.kind == K::module_emit) {
    if (output.empty()) throw std::invalid_argument("%module emit requires --output");
    ::tracer_module::ModuleSelection selection;
    for (const auto &name : values("--type")) selection.types.push_back(index.find_type(name).id);
    for (const auto &name : values("--symbol")) selection.symbols.push_back(index.find_symbol(name).id);
    for (const auto &id : values("--id")) {
      if (!id.empty() && id[0] == 's') selection.symbols.push_back(id);
      else selection.types.push_back(id);
    }
    index.emit_headers(selection, output);
    out_ << "generated headers=" << fs::absolute(output) << '\n';
  } else {
    const ::tracer_module::ModuleQuery query{command.option("--filter"), command.option("--page"),
                                       static_cast<std::size_t>(command.number("--limit", 0))};
    const bool json = command.has("--format");
    if (command.kind == K::module_types) {
      if (command.has("--exported")) throw std::invalid_argument("--exported is for module symbols");
      const auto page = index.types(query);
      if (json) out_ << ::tracer::module_index::format_json(page) << '\n';
      else {
        for (const auto &type : page.entries)
          out_ << type.id << ' ' << type.kind << ' ' << type.name
               << (type.size ? " size=" + std::to_string(*type.size) : "") << '\n';
        if (!page.next_page.empty()) out_ << "next_page=" << page.next_page << '\n';
      }
    } else {
      const auto page = index.symbols({query, command.has("--exported")});
      if (json) out_ << ::tracer::module_index::format_json(page) << '\n';
      else {
        for (const auto &symbol : page.entries)
          out_ << symbol.id << ' ' << symbol.kind << ' ' << symbol.selector
               << (symbol.version.empty() ? "" : " @" + symbol.version)
               << (symbol.exported ? " exported" : "") << '\n';
        if (!page.next_page.empty()) out_ << "next_page=" << page.next_page << '\n';
      }
    }
  }
}

namespace {
std::string preparer_executable() {
  const char *configured = std::getenv("TRACER_PREPARE_EXECUTABLE");
  std::string executable = "clang-tracer-prepare-injectors-native";
  if (configured && *configured) {
    executable = configured;
  }
#ifdef __linux__
  else {
    std::error_code error;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error) {
      const auto sibling = self.parent_path() / executable;
      if (std::filesystem::is_regular_file(sibling, error)) executable = sibling.string();
    }
  }
#endif
  return executable;
}

void run_preparer(std::vector<std::string> arguments, const char *failure) {
  std::vector<char *> argv;
  for (auto &argument : arguments) argv.push_back(argument.data());
  argv.push_back(nullptr);
  int diagnostic_pipe[2]{};
  if (::pipe(diagnostic_pipe) != 0)
    throw std::system_error(errno, std::generic_category(), "cannot capture native preparation diagnostics");
  for (const auto fd : diagnostic_pipe) {
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0 || ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
      const int error = errno;
      ::close(diagnostic_pipe[0]);
      ::close(diagnostic_pipe[1]);
      throw std::system_error(error, std::generic_category(), "cannot secure native preparation diagnostics");
    }
  }
  if (::fcntl(diagnostic_pipe[0], F_SETFL, O_NONBLOCK) < 0) {
    const int error = errno;
    ::close(diagnostic_pipe[0]);
    ::close(diagnostic_pipe[1]);
    throw std::system_error(error, std::generic_category(), "cannot configure native preparation diagnostics");
  }
  posix_spawn_file_actions_t actions;
  int configured = ::posix_spawn_file_actions_init(&actions);
  const bool actions_initialized = configured == 0;
  if (!configured)
    configured = ::posix_spawn_file_actions_adddup2(&actions, diagnostic_pipe[1], STDERR_FILENO);
  if (!configured && diagnostic_pipe[0] != STDERR_FILENO)
    configured = ::posix_spawn_file_actions_addclose(&actions, diagnostic_pipe[0]);
  if (!configured && diagnostic_pipe[1] != STDERR_FILENO)
    configured = ::posix_spawn_file_actions_addclose(&actions, diagnostic_pipe[1]);
  if (configured) {
    if (actions_initialized)
      ::posix_spawn_file_actions_destroy(&actions);
    ::close(diagnostic_pipe[0]);
    ::close(diagnostic_pipe[1]);
    throw std::system_error(configured, std::generic_category(), "cannot configure native preparation diagnostics");
  }
  pid_t pid = 0;
  const int started = ::posix_spawnp(&pid, argv.front(), &actions, nullptr, argv.data(), environ);
  ::posix_spawn_file_actions_destroy(&actions);
  ::close(diagnostic_pipe[1]);
  if (started) {
    ::close(diagnostic_pipe[0]);
    throw std::system_error(started, std::generic_category(), "cannot start native preparer");
  }
  std::array<char, 4096> buffer{};
  // The preparer's terminal reason belongs in the REPL error. Its other
  // output continues to stream while the child is running.
  const auto failure_prefix = tracer::prepared::preparer_failure_prefix;
  std::string line_prefix, failure_reason;
  bool at_line_start = true, saw_failure = false, capturing_reason = false;
  const auto relay_stderr = [&](std::string_view bytes) {
    while (!bytes.empty()) {
      const auto newline = bytes.find('\n');
      const bool complete_line = newline != bytes.npos;
      const auto length = complete_line ? newline + 1 : bytes.size();
      const auto part = bytes.substr(0, length);
      bytes.remove_prefix(length);
      if (capturing_reason) {
        failure_reason.append(part);
        capturing_reason = !complete_line;
      } else if (at_line_start && !saw_failure) {
        line_prefix.append(part);
        if (::tracer::compat::starts_with(failure_prefix, line_prefix) && line_prefix.size() < failure_prefix.size())
          continue;
        if (::tracer::compat::starts_with(line_prefix, failure_prefix)) {
          saw_failure = true;
          capturing_reason = !complete_line;
          failure_reason.assign(line_prefix, failure_prefix.size());
        } else {
          std::cerr << line_prefix;
        }
        line_prefix.clear();
      } else {
        std::cerr << part;
      }
      at_line_start = complete_line;
    }
  };
  int read_error = 0;
  const auto drain = [&](std::size_t size) {
    ssize_t count;
    do {
      count = ::read(diagnostic_pipe[0], buffer.data(), std::min(size, buffer.size()));
    } while (count < 0 && errno == EINTR);
    if (count > 0) {
      relay_stderr({buffer.data(), static_cast<std::size_t>(count)});
    } else if (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
      read_error = errno;
    }
    return count;
  };

  int status = 0;
  pid_t waited;
  bool pipe_open = true;
  do {
    do {
      waited = ::waitpid(pid, &status, pipe_open ? WNOHANG : 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != 0)
      break;
    const auto count = drain(buffer.size());
    if (!count || read_error) {
      ::close(diagnostic_pipe[0]);
      pipe_open = false;
    } else if (count < 0) {
      pollfd ready{diagnostic_pipe[0], POLLIN, 0};
      // A descendant may keep the pipe open after the preparer exits.
      // Check the leader's status even when stderr has no new bytes.
      (void)::poll(&ready, 1, 20);
    }
  } while (true);
  if (pipe_open) {
    if (waited == pid) {
      int pending = 0;
      if (::ioctl(diagnostic_pipe[0], FIONREAD, &pending) == 0) {
        while (pending > 0) {
          const auto count = drain(static_cast<std::size_t>(pending));
          if (count <= 0)
            break;
          pending -= static_cast<int>(count);
        }
      } else {
        (void)drain(buffer.size());
      }
    }
    ::close(diagnostic_pipe[0]);
  }
  if (!line_prefix.empty())
    std::cerr << line_prefix;
  if (waited < 0)
    throw std::runtime_error("cannot wait for native preparation");
  if (read_error)
    throw std::system_error(read_error, std::generic_category(), "cannot read native preparation diagnostics");
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    if (saw_failure)
      std::cerr << failure_prefix << failure_reason;
    return;
  }
  while (!failure_reason.empty() && (failure_reason.back() == '\n' || failure_reason.back() == '\r'))
    failure_reason.pop_back();
  const auto status_message = WIFSIGNALED(status)
      ? "preparer terminated by signal " + std::to_string(WTERMSIG(status))
      : WIFEXITED(status) ? "preparer exited with status " + std::to_string(WEXITSTATUS(status))
                         : std::string("unexpected preparer status");
  throw std::runtime_error(std::string(failure) + ": " + status_message +
                           (failure_reason.empty() ? "" : ": " + failure_reason));
}

class PreparationDirectory {
  std::string path_ = (std::filesystem::temp_directory_path() / "clang-tracer-object-XXXXXX").string();

public:
  PreparationDirectory() {
    if (!::mkdtemp(path_.data()))
      throw std::system_error(errno, std::generic_category(), "cannot stage object preparation");
  }
  ~PreparationDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }
  std::filesystem::path file(const std::string &name) const { return std::filesystem::path(path_) / name; }
};

void discover_writers(const Command &command, api::ObjectWatchRequest &request) {
  if (!command.has("--compdb") || !command.has("--translation-unit"))
    throw std::invalid_argument("writer discovery requires --compdb and --translation-unit");
  PreparationDirectory staging;
  const auto file = staging.file("writers.pb");
  std::vector<std::string> arguments{preparer_executable(), "--write-candidates",
      request.concrete_type() + "::" + request.field(), "--compdb", command.option("--compdb"),
      "--output", file.string()};
  for (const auto &unit : command.options.at("--translation-unit")) {
    arguments.push_back("--translation-unit");
    arguments.push_back(unit);
  }
  run_preparer(std::move(arguments), "native writer discovery failed");
  api::ObjectWatchRequest result;
  std::ifstream input(file, std::ios::binary);
  if (!input || std::filesystem::file_size(file) > 1024 * 1024 || !result.ParseFromIstream(&input))
    throw std::runtime_error("cannot read source writer candidates");
  if (request.code_symbol().empty()) {
    if (result.source_writers().empty())
      throw std::invalid_argument("writer discovery requires --code when it finds no candidates");
    request.set_code_symbol(result.source_writers(0).symbol());
    std::set<std::string> seen{request.code_symbol()};
    for (const auto &writer : result.source_writers())
      if (seen.insert(writer.symbol()).second)
        request.add_additional_code_symbols(writer.symbol());
  }
  *request.mutable_source_writers() = std::move(*result.mutable_source_writers());
}
} // namespace

Controller::PreparedPackage Controller::prepare_package(const std::string &selector,
                                                         const Command &options) {
  const bool elf_mode = options.has("--signature");
  const bool indexed = !elf_mode && (options.has("--module-index") || options.has("--id") ||
                                 !options.has("--include"));
  // Headers are the type definitions of a callable selected by ELF symbol or index entry.
  const bool type_context = (elf_mode || indexed) && options.has("--include");
  std::vector<std::string> arguments{preparer_executable(), "--selector", selector};
  if (indexed) {
    arguments.insert(arguments.end(), {"--module-index", module_index_path(options).string()});
    if (options.has("--id")) arguments.insert(arguments.end(), {"--id", options.option("--id")});
    if (options.has("--generated")) arguments.insert(arguments.end(),
        {"--generated", probe_path(options, options.option("--generated"))});
  } else if (elf_mode) {
    arguments.insert(arguments.end(), {"--signature", options.option("--signature")});
    if (options.has("--member")) arguments.push_back("--member");
  }
  if (type_context || (!elf_mode && !indexed)) {
    const auto database = probe_path(options, options.option("--compdb", "compile_commands.json"));
    if (!options.has("--compdb") && !std::filesystem::is_regular_file(database))
      throw std::invalid_argument(
          "compile_commands.json was not found in the current directory. Pass --compdb FILE.");
    arguments.insert(arguments.end(), {"--compdb", database});
  }
  if (options.has("--metadata-only")) arguments.push_back("--metadata-only");
  if (options.has("--no-automatic-members")) arguments.push_back("--no-automatic-members");
  // Limits are validated by the prepare tool, which also reads the environment.
  for (const auto &limit : tracer::kLimitSpecs) {
    const auto key = std::string("--") + limit.name;
    if (options.has(key)) arguments.insert(arguments.end(), {key, options.option(key)});
  }
  if (options.has("--receiver-storage")) arguments.push_back("--receiver-storage");
  for (const auto *key : {"--translation-unit", "--module"}) {
    if (options.has(key)) {
      arguments.emplace_back(key);
      arguments.push_back(probe_path(options, options.option(key)));
    }
  }
  for (const auto *key : {"--include", "--output"}) {
    const auto found = options.options.find(key);
    if (found == options.options.end()) {
      if ((elf_mode || indexed) && std::string_view(key) == "--include") continue;
      throw std::invalid_argument(std::string("preparation requires ") + key);
    }
    for (const auto &value : found->second) {
      arguments.emplace_back(key);
      arguments.push_back(probe_path(options, value));
    }
  }
  // Compiler arguments belong to headers: a declaration source or a type context.
  auto extra = (type_context || (!elf_mode && !indexed))
                   ? probe_extra_arguments(options, settings_) : std::vector<std::string>{};
  if (options.has("--cwd"))
    extra = tracer::normalize_extra_compile_arguments(extra, {}, {}, options.option("--cwd"));
  for (const auto &argument : extra) {
    arguments.emplace_back("--extra-arg");
    arguments.push_back(argument);
  }
  run_preparer(std::move(arguments), indexed ? "indexed probe preparation failed" :
      elf_mode ? "native ELF signature preparation failed" : "native header preparation failed");
  const auto output = probe_path(options, options.option("--output"));
  const auto directory = options.has("--cwd") ? std::filesystem::canonical(output)
                                               : std::filesystem::absolute(output);
  PreparedPackage package{directory.string(), {}};
  const auto file = directory / "prepared.pb";
  std::ifstream input(file, std::ios::binary);
  if (!input || !package.artifact.ParseFromIstream(&input)) {
    throw std::runtime_error("cannot read newly generated prepared package");
  }
  out_ << "prepared directory=" << directory << '\n';
  return package;
}

void Controller::object_probe_command(const Command &command) {
  using K = CommandKind;
  using Request = api::ObjectProbeRequest;
  const auto values = [&](const char *name) {
    const auto found = command.options.find(name);
    return found == command.options.end() ? std::vector<std::string>{} : found->second;
  };
  if (command.kind == K::object_probe_prepare) {
    if (!command.has("--output"))
      throw std::invalid_argument("object probe preparation requires --output FILE");
    const auto output = command.option("--output");
    if (std::filesystem::exists(std::filesystem::symlink_status(output)))
      throw std::invalid_argument("object-probe package already exists; select a new --output file");
    ObjectProbePackageInput input;
    input.qualified_type = command.arguments.at(0);
    input.methods = values("--method");
    input.fields = values("--field");
    input.writer_selectors = values("--code");
    input.allow_dwarf_writer_fallback = command.has("--dwarf-writers");
    input.compile.includes = values("--include");
    input.compile.compilation_database = command.option("--compdb");
    input.compile.translation_unit = command.option("--translation-unit");
    input.compile.extra_arguments = probe_extra_arguments(command, settings_);
    if (command.has("--callbacks"))
      input.callback_source = read_source(command.option("--callbacks"));
    if (input.fields.size() > 1)
      throw std::invalid_argument("select one field per object probe");
    if (!input.fields.empty() && input.writer_selectors.empty()) {
      api::ObjectWatchRequest discovery;
      discovery.set_concrete_type(input.qualified_type);
      discovery.set_field(input.fields.front());
      discover_writers(command, discovery);
      input.writer_selectors.push_back(discovery.code_symbol());
      for (const auto &additional : discovery.additional_code_symbols())
        input.writer_selectors.push_back(additional);
    }
    if (!input.fields.empty() && input.methods.empty() && !input.allow_dwarf_writer_fallback &&
        (!command.has("--compdb") || !command.has("--translation-unit")))
      throw std::invalid_argument("supply original compilation context or select --dwarf-writers");
    PreparationDirectory staging;
    std::size_t method_index = 0;
    const auto package = ObjectProbePackage::prepare(input,
        [&](const std::string &selector, const ObjectProbeCompileInputs &compile) {
      Command options;
      options.options["--receiver-storage"] = {"true"};
      options.options["--include"] = compile.includes;
      options.options["--compdb"] = {compile.compilation_database};
      options.options["--translation-unit"] = {compile.translation_unit};
      options.options["--output"] = {staging.file(std::to_string(method_index++)).string()};
      options.extra_compile_argument_inputs = command.extra_compile_argument_inputs;
      options.extra_compile_arguments = command.extra_compile_arguments;
      try {
        return prepare_package(selector, options).artifact;
      } catch (const std::exception &error) {
        throw std::runtime_error("cannot prepare object probe method " + selector + " | " + error.what());
      }
    });
    package.save(output);
    out_ << "object-probe package=" << command.option("--output")
         << " type=" << input.qualified_type << " methods=" << input.methods.size()
         << " writers=" << input.writer_selectors.size() << '\n';
    return;
  }

  const bool inspecting = command.kind == K::object_probe_status || command.kind == K::object_probe_stop;
  if (!inspecting)
    require_session(selected_);
  else if (!stub_ || selected_.id.empty() || selected_.connection != connection_)
    throw std::runtime_error("no valid selected session; use %attach PID or %use SESSION");
  Request request;
  request.set_session_id(selected_.id);
  std::string definition;
  if (inspecting) {
    request.set_action(command.kind == K::object_probe_status ? Request::STATUS : Request::STOP);
    if (!command.arguments.empty())
      request.set_registration_id(unsigned_number(command.arguments.front(), "registration id"));
  } else {
    if (!command.has("--package"))
      throw std::invalid_argument("object probe requires --package FILE");
    const auto package = ObjectProbePackage::load(command.option("--package"));
    const auto &input = package.input();
    const auto starting = command.kind == K::object_probe_start;
    request.set_action(Request::START);
    for (const auto &artifact : package.prepared_methods())
      *request.add_methods() = artifact;
    request.set_callback_source(input.callback_source);
    const auto module_path = [](const std::string &selector) {
      const std::filesystem::path path(selector);
      return path.has_parent_path() ? std::filesystem::absolute(path).lexically_normal().string() : selector;
    };
    request.set_method_module(module_path(command.option("--method-module", command.option("--module"))));
    auto &watch = *request.mutable_watch();
    watch.set_concrete_type(input.qualified_type);
    watch.set_code_module(module_path(command.option("--module")));
    if (!input.fields.empty()) {
      watch.set_field(input.fields.front());
      watch.set_code_symbol(input.writer_selectors.front());
      for (std::size_t i = 1; i < input.writer_selectors.size(); ++i)
        watch.add_additional_code_symbols(input.writer_selectors[i]);
    }
    watch.set_follow_calls(command.has("--follow-calls"));
    watch.set_no_values(command.has("--no-values"));
    watch.set_first_seen(command.has("--first-seen"));
    watch.set_union_tag(command.option("--union-tag"));
    if (command.has("--synchronization")) {
      const auto policy = command.option("--synchronization");
      if (policy == "thread-confined")
        watch.set_synchronization(api::ObjectWatchRequest::THREAD_CONFINED);
      else if (policy == "caller-lock")
        watch.set_synchronization(api::ObjectWatchRequest::CALLER_LOCK);
      else
        throw std::invalid_argument("synchronization must be thread-confined or caller-lock");
    }
    for (const auto &mapping : values("--union-case")) {
      const auto split = mapping.find('=');
      if (split == std::string::npos || !split || split + 1 == mapping.size())
        throw std::invalid_argument("--union-case requires TAG=MEMBER");
      const auto literal = mapping.substr(0, split);
      auto *item = watch.add_union_cases();
      if (literal.front() == '-') {
        std::size_t consumed = 0;
        const auto tag = std::stoll(literal, &consumed);
        if (consumed != literal.size())
          throw std::invalid_argument("invalid signed union discriminator");
        item->set_tag_bits(static_cast<std::uint64_t>(tag));
      } else {
        item->set_tag_bits(unsigned_number(literal, "union discriminator"));
      }
      item->set_member(mapping.substr(split + 1));
    }
    definition = request.SerializeAsString();
    if (starting && object_probe_preview_ && object_probe_preview_->definition == definition)
      *request.mutable_preview() = object_probe_preview_->binding;
    if (!starting)
      request.set_action(Request::PREVIEW);
  }
  const auto result = unary<api::ObjectProbeStatus>(
      [&](auto &context, auto &reply) { return stub_->ObjectProbe(&context, request, &reply); },
      settings_.timeout_seconds);
  if (request.action() == Request::PREVIEW) {
    object_probe_preview_ = ObjectProbePreview{std::move(definition), result.binding()};
    const auto &watch = result.watch();
    out_ << "object-probe preview build_id=" << watch.plan().executable_build_id()
         << " writer_build_id=" << watch.plan().writer_build_id()
         << " sites=" << watch.store_sites() << " unsupported=" << watch.unsupported_sites()
         << " redirects=" << watch.redirects_size() << '\n';
    for (const auto &binding : watch.plan().bindings())
      out_ << "  " << binding.role() << " " << binding.function()
           << " module=" << binding.module() << " pc=0x" << std::hex << binding.runtime_pc()
           << std::dec << '\n';
    for (const auto &patch : result.binding().method_patches())
      out_ << "  method " << patch.function() << " module=" << patch.module()
           << " pc=0x" << std::hex << patch.runtime_pc() << std::dec
           << " verified_bytes=" << patch.patch_size() << '\n';
    out_ << result.diagnostic() << '\n';
    if (!watch.diagnostic().empty())
      out_ << watch.diagnostic() << '\n';
    return;
  }
  const auto &watch = result.watch();
  out_ << "object-probe registration=" << result.registration_id()
       << " active=" << (result.active() ? "yes" : "no")
       << " methods=" << result.methods_size()
       << " observations=" << watch.observations() << " dropped=" << watch.dropped()
       << " coverage_gaps=" << watch.coverage_gaps()
       << " runtime_gap_hits=" << watch.runtime_gap_hits()
       << " restoration_pending=" << (result.restoration_pending() ? "yes" : "no")
       << " | " << result.diagnostic() << '\n';
  for (const auto &method : result.methods())
    out_ << "  method_probe=" << method.id()
         << " active=" << (method.active() ? "yes" : "no")
         << " restored=" << (method.original_bytes_restored() ? "yes" : "no") << '\n';
  if (result.restoration_pending())
    throw std::runtime_error("retry %object-probe stop with the registration id");
}

void Controller::prepare(const std::string &selector, const Command &options) {
  prepared_packages_.insert_or_assign(compact_selector(selector), prepare_package(selector, options));
}

void Controller::prepare_object_methods(const Command &command, api::ObjectWatchRequest &request) {
  if (!command.has("--on") || !command.has("--include"))
    throw std::invalid_argument("snapshot preparation requires --on METHOD and --include HEADER");
  const auto &methods = command.options.at("--on");
  const auto units = command.options.find("--translation-unit");
  if (units != command.options.end() && units->second.size() != 1 &&
      units->second.size() != methods.size())
    throw std::invalid_argument("provide one translation unit or one per method in method order");
  if (methods.size() > 16)
    throw std::invalid_argument("snapshot preparation allows up to 16 methods");
  PreparationDirectory staging;
  Command options;
  options.options["--receiver-storage"] = {"true"};
  for (const auto *name : {"--include", "--compdb"})
    if (command.has(name))
      options.options[name] = command.options.at(name);
  if (command.has("--policy"))
    options.options["--include"].push_back(command.option("--policy"));
  options.options["--module"] = {request.executable_file()};
  for (std::size_t index = 0; index < methods.size(); ++index) {
    if (units != command.options.end())
      options.options["--translation-unit"] = {
          units->second[units->second.size() == 1 ? 0 : index]};
    options.options["--output"] = {staging.file(std::to_string(index)).string()};
    *request.add_methods() = prepare_package(methods[index], options).artifact;
  }
}

std::vector<PendingPreparedImport> Controller::take_pending_imports() {
  return std::exchange(pending_imports_, {});
}

std::function<api::ListModulesResponse()>
Controller::prepared_import_modules(const SessionHandle &session) {
#if defined(__linux__) && defined(__x86_64__)
  if (!server_.endpoint().empty() && endpoint_ == server_.endpoint())
    return [this, session] { return module_snapshot(session, true); };
  // Another server's mappings count only when this host's kernel confirms them
  // for a process owned by the REPL's user.
  return [this, session] {
    auto modules = module_snapshot(session, true);
    std::string text;
    bool readable = false;
    if (session.pid) {
      const auto path = "/proc/" + std::to_string(session.pid) + "/maps";
      const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
      if (fd >= 0) {
        struct stat status{};
        readable = ::fstat(fd, &status) == 0 && status.st_uid == ::geteuid();
        // The kernel bounds the file by the process's mapping count (vm.max_map_count).
        char buffer[65536];
        while (readable) {
          const auto count = ::read(fd, buffer, sizeof(buffer));
          if (count < 0 && errno == EINTR) continue;
          if (count < 0) readable = false;
          if (count <= 0) break;
          text.append(buffer, static_cast<std::size_t>(count));
        }
        ::close(fd);
      }
    }
    if (!readable) {
      modules.clear_mappings();
      return modules;
    }
    std::istringstream maps(text);
    return tracer_repl::confirmed_local_mappings(std::move(modules), maps);
  };
#else
  (void)session;
#endif
  return {};
}

std::vector<api::PreparedInjector> Controller::take_pending_replay_types() {
  return std::exchange(pending_replay_types_, {});
}

std::uint64_t Controller::inject(const SessionHandle &session,
                                 const std::string &selector,
                                 const std::string &source,
                                 const Command &options) {
  require_idle_target(session);
  const bool override_arguments = options.has("--allow-arg-overrides");
  const bool override_result = options.has("--allow-result-override");
  const bool replacement = options.has("--allow-replacement");
  const bool call_original = options.has("--allow-call-original");
  require_session(session, override_arguments || override_result || replacement || call_original);
  const auto resolve_started = std::chrono::steady_clock::now();
  auto spec = resolve_for(session, selector, options);
  const auto resolve_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - resolve_started).count();
  spec.set_callback_source(source);
  // The server verifies file-backed source before assigning its package identity.
  if (options.has("--callback"))
    spec.set_callback_package_path(std::filesystem::absolute(
        probe_path(options, options.option("--callback"))).string());
  spec.set_stack_depth(
      static_cast<unsigned>(options.number("--stack-depth", 0)));
  spec.set_include_internal_stack_frames(
      options.option("--stack-application-only", "true") == "false");
  spec.set_print_arguments(options.has("--print-arguments"));
  spec.set_print_result(options.has("--print-result"));
  spec.set_allow_argument_overrides(override_arguments);
  spec.set_allow_result_override(override_result);
  spec.set_allow_replacement(replacement);
  spec.set_allow_call_original(call_original);
  spec.set_trace_exceptions(options.has("--trace-exceptions"));
  spec.set_reclaimable(options.has("--reclaimable"));
  spec.set_snapshot_return_pointee(options.has("--snapshot-return-pointee"));
  for (const auto &limit : tracer::kLimitSpecs) {
    const auto key = std::string("--") + limit.name;
    if (options.has(key)) tracer::set_limit(*spec.mutable_snapshot_limits(), limit.name, options.option(key));
  }
  spec.set_snapshot_receiver_at_return(options.has("--snapshot-receiver-at-return"));
  spec.set_native_backend(options.option("--backend", "auto"));
  spec.set_direct_caller(options.option("--caller"));
  api::AddProbeRequest request;
  request.set_session_id(session.id);
  *request.mutable_spec() = std::move(spec);
  const auto result = unary<api::Probe>(
      [&](auto &c, auto &r) { return stub_->AddProbe(&c, request, &r); },
      settings_.timeout_seconds);
  if (!result.active()) {
    throw std::runtime_error("probe installation did not become active");
  }
  // Only import declarations generated locally in this REPL and returned
  // intact by resolution.
  const auto &artifact = request.spec().prepared();
  const auto package = prepared_packages_.find(compact_selector(selector));
  if (tracer::prepared::is_typed_version(artifact.format_version()) &&
      package != prepared_packages_.end() &&
      artifact.SerializeAsString() == package->second.artifact.SerializeAsString())
    pending_imports_.push_back(
        {tracer::prepared::adapter_source(package->second.artifact), session});
  out_ << "installed probe=" << result.id()
       << " session=" << result.session_id();
  if (result.jit_compile_ns() && result.patch_install_ns())
    out_ << " resolve_ns=" << resolve_ns
         << " jit_compile_ns=" << result.jit_compile_ns()
         << " patch_install_ns=" << result.patch_install_ns();
  if (!result.backend().empty()) {
    out_ << " backend=" << result.backend() << " reason=" << result.backend_reason()
         << " entry=0x" << std::hex << result.entry_address()
         << " patch=0x" << result.patch_address();
    if (result.relay_address())
      out_ << " relay=0x" << result.relay_address();
    out_ << std::dec;
  }
  out_ << '\n';
  for (const auto &note : result.capture_notes())
    out_ << "capture note: " << note << '\n';
  return result.id();
}

void Controller::draft(const std::string &name, std::string source) {
  if (source.empty()) {
    throw std::invalid_argument("draft must contain nonempty source");
  }
  drafts_[name] = std::move(source);
}

const EventBuffer &Controller::buffer(const std::string &name) const {
  const auto it = batches_.find(name);
  if (it == batches_.end()) {
    throw std::runtime_error("unknown event collection: " + name);
  }
  return it->second;
}

Collection Controller::batch(const std::string &name) const {
  return buffer(name).snapshot();
}

void Controller::print(const Event &event) const {
  out_ << event.describe() << '\n' << std::flush;
}

void Controller::print(const Collection &collection) const {
  out_ << "Collection retained=" << collection.size()
       << " received=" << collection.received
       << " evicted=" << collection.evicted
       << " complete=" << (collection.complete ? "true" : "false")
       << " cancelled=" << (collection.cancelled ? "true" : "false")
       << " timed_out=" << (collection.timed_out ? "true" : "false") << '\n';
  for (const auto &event : collection)
    print(event);
  out_ << std::flush;
}

RecordResult Controller::watch(const Command &command, bool display,
                               const std::string &record_path) {
  ensure_connected();
  CallbackErrorFilter callback_errors = CallbackErrorFilter::include;
  if (command.has("--callback-errors")) {
    const auto value = command.option("--callback-errors");
    if (value == "exclude")
      callback_errors = CallbackErrorFilter::exclude;
    else if (value == "only")
      callback_errors = CallbackErrorFilter::only;
    else if (value != "include")
      throw std::invalid_argument(
          "--callback-errors must be include, exclude, or only");
  }
  api::WatchEventsRequest request;
  if (command.has("--session")) {
    request.add_session_ids(command.option("--session"));
  } else if (!command.has("--all")) {
    require_session(selected_);
    request.add_session_ids(selected_.id);
  }
  request.set_after_sequence(command.number("--after", 0));
  const bool record_sqlite = command.has("--sqlite");
  request.set_include_replay_types(record_sqlite);
  auto names = command.options.find("--name");
  if (names != command.options.end()) {
    for (const auto &name : names->second) {
      request.add_names(name);
    }
  }
  const auto collection_name =
      command.option("--as", display ? "live" : "batch");
  const auto reserved = background_storage();
  std::size_t used_events = reserved.first, used_bytes = reserved.second;
  if (record_path.empty()) {
    for (const auto &entry : batches_) {
      if (entry.first == collection_name) {
        continue;
      }
      used_bytes += entry.second.bytes();
      used_events += entry.second.events().size();
    }
  }
  if (used_bytes >= settings_.max_bytes ||
      used_events >= settings_.max_events) {
    throw std::runtime_error(
        "collection storage is full; clear collections or release event ranges");
  }
  EventBuffer next(settings_.max_events - used_events,
                   settings_.max_bytes - used_bytes);

  struct OutputFile {
    int fd = -1;

    ~OutputFile() {
      if (fd >= 0) {
        ::close(fd);
      }
    }
  } output;

  std::unique_ptr<tracer::client::SQLiteEvents> sqlite;
  if (record_sqlite) {
    sqlite = std::make_unique<tracer::client::SQLiteEvents>(record_path);
  } else if (!record_path.empty()) {
    output.fd = create_recording(record_path);
  }
  grpc::ClientContext context;
  const auto count = command.number("--count", 0);
  const auto timeout =
      command.number("--timeout", count ? settings_.timeout_seconds : 0);
  if (timeout) {
    context.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::seconds(timeout));
  }
  if (record_path.empty())
    batches_.erase(collection_name);
  auto reader = stub_->WatchEvents(&context, request);
  Cancellation cancellation(context);
  std::map<std::uint64_t, api::PreparedInjector> pending_types;
  api::TraceEvent event;
  std::uint64_t accepted = 0, cursor = request.after_sequence();
  while ((!count || accepted < count) && reader->Read(&event)) {
    cursor = event.sequence();
    if (command.has("--probe") &&
        event.probe_id() != command.number("--probe", 0)) {
      continue;
    }
    if (command.has("--phase") &&
        api::TracePhase_Name(event.phase()) != command.option("--phase")) {
      // The server can send the adapter once for a batch. Keep it if the
      // event carrying it is filtered out before the next stored event.
      if (sqlite && event.has_replay_types())
        pending_types.insert_or_assign(event.probe_id(),
                                       std::move(*event.mutable_replay_types()));
      continue;
    }
    if (!callback_error_matches(event, callback_errors)) {
      if (sqlite && event.has_replay_types())
        pending_types.insert_or_assign(event.probe_id(),
                                       std::move(*event.mutable_replay_types()));
      continue;
    }
    if (sqlite) {
      auto types = pending_types.extract(event.probe_id());
      if (!types.empty() && !event.has_replay_types())
        *event.mutable_replay_types() = std::move(types.mapped());
      sqlite->write(std::array{event});
    } else if (output.fd >= 0) {
      write_record(output.fd, event);
    } else {
      next.push(event);
    }
    if (display) {
      out_ << event_summary(event) << '\n' << std::flush;
    }
    ++accepted;
  }
  const bool complete = count && accepted == count;
  if (complete) {
    context.TryCancel();
  }
  const auto status = reader->Finish();
  if (output.fd >= 0) {
    const int fd = output.fd;
    output.fd = -1;
    if (::close(fd) != 0) {
      throw std::runtime_error("recording close failed; partial file retained");
    }
  }
  const RecordResult result{accepted, cursor, complete, interrupted != 0,
                            status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED};
  out_ << "received=" << result.received << " cursor=" << result.cursor
       << " complete=" << (result.complete ? "true" : "false")
       << " cancelled=" << (result.cancelled ? "true" : "false")
       << " timed_out=" << (result.timed_out ? "true" : "false");
  if (record_path.empty()) {
    next.complete = result.complete;
    next.cancelled = result.cancelled;
    next.timed_out = result.timed_out;
    out_ << " collection=" << collection_name
         << " retained=" << next.events().size() << " evicted=" << next.evicted;
    batches_.insert_or_assign(collection_name, std::move(next));
  } else {
    out_ << " recording=" << record_path;
  }
  out_ << '\n';
  if (!status.ok() && !complete && !interrupted &&
      status.error_code() != grpc::StatusCode::DEADLINE_EXCEEDED) {
    throw std::runtime_error("WatchEvents " +
                             std::to_string(status.error_code()) + ": " +
                             status.error_message());
  }
  if (status.ok() && !complete && !interrupted) {
    throw std::runtime_error(
        "event stream ended early; partial results retained");
  }
  return result;
}

Collection Controller::collect(const SessionHandle &session,
                               std::uint64_t count, unsigned timeout) {
  require_session(session);
  if (!count || !timeout || timeout > 86400) {
    throw std::invalid_argument(
        "collection count and timeout must be positive");
  }
  Command command;
  command.options = {{"--session", {session.id}},
                     {"--count", {std::to_string(count)}},
                     {"--timeout", {std::to_string(timeout)}},
                     {"--as", {"cpp"}}};
  watch(command, false);
  return batch("cpp");
}

RecordResult Controller::record(const std::string &path,
                                const RecordOptions &options) {
  if (path.empty() || path == ":memory:" || path.find('\0') != std::string::npos)
    throw std::invalid_argument("SQLite recording requires a persistent file path");
  if (options.session && options.all_sessions)
    throw std::invalid_argument("recording session conflicts with all_sessions");
  if (!options.phase.empty() && options.phase != "PRE" && options.phase != "POST" &&
      options.phase != "EXCEPTION")
    throw std::invalid_argument("recording phase must be PRE, POST or EXCEPTION");
  if (options.callback_errors != CallbackErrorFilter::include &&
      options.callback_errors != CallbackErrorFilter::exclude &&
      options.callback_errors != CallbackErrorFilter::only)
    throw std::invalid_argument("invalid callback error filter");
  if (options.timeout_seconds > 86400)
    throw std::invalid_argument("recording timeout must be at most 86400 seconds");

  Command command;
  command.options["--sqlite"] = {"true"};
  if (options.session) {
    require_session(*options.session);
    command.options["--session"] = {options.session->id};
  }
  if (options.all_sessions)
    command.options["--all"] = {"true"};
  if (!options.names.empty())
    command.options["--name"] = options.names;
  if (!options.phase.empty())
    command.options["--phase"] = {options.phase};
  if (options.callback_errors == CallbackErrorFilter::exclude)
    command.options["--callback-errors"] = {"exclude"};
  else if (options.callback_errors == CallbackErrorFilter::only)
    command.options["--callback-errors"] = {"only"};
  if (options.probe_id)
    command.options["--probe"] = {std::to_string(options.probe_id)};
  if (options.after_sequence)
    command.options["--after"] = {std::to_string(options.after_sequence)};
  if (options.count)
    command.options["--count"] = {std::to_string(options.count)};
  if (options.timeout_seconds)
    command.options["--timeout"] = {std::to_string(options.timeout_seconds)};
  return watch(command, false, path);
}

std::pair<std::size_t, std::size_t> Controller::background_storage() const {
  std::pair<std::size_t, std::size_t> used{};
  for (const auto& weak : background_) {
    if (auto state = weak.lock()) {
      const auto reserved = state->reserved();
      used.first += reserved.first;
      used.second += reserved.second;
    }
  }
  return used;
}

EventBuffer Controller::read_recording(const std::string &path,
                                       const EventQuery &query) const {
  auto [events, bytes] = background_storage();
  for (const auto &entry : batches_) {
    bytes += entry.second.bytes();
    events += entry.second.events().size();
  }
  if (bytes >= settings_.max_bytes || events >= settings_.max_events) {
    throw std::runtime_error(
        "clear collections or release event ranges before loading a recording");
  }
  auto recording = open_recording(path, settings_.max_events - events,
                                 settings_.max_bytes - bytes, query);
  for (auto &types : recording.replay_types)
    pending_replay_types_.push_back(std::move(types));
  recording.replay_types.clear();
  return recording;
}

Collection Controller::replay(const std::string &path,
                              const EventQuery &query) const {
  return read_recording(path, query).snapshot();
}

void Controller::stop_background(const std::string& session_id) {
  for (auto it = background_.begin(); it != background_.end();) {
    if (auto state = it->lock()) {
      if (session_id.empty() || state->session.id == session_id) {
        state->stop();
      }
      ++it;
    } else {
      it = background_.erase(it);
    }
  }
}

EventRange Controller::events(const SessionHandle& session, std::uint64_t count, unsigned timeout) {
  if (!count || !timeout || timeout > 86400) {
    throw std::invalid_argument(
        "collection count and timeout must be positive; timeout at most 86400 seconds");
  }
  auto range = events_async(session, count, timeout);
  while (range.running() && !interrupted) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  range.stop();
  return range;
}

EventRange Controller::events_async(const SessionHandle& session, std::uint64_t count,
                                    unsigned timeout) {
  require_session(session);
  if (timeout > 86400) {
    throw std::invalid_argument("event timeout must be at most 86400 seconds");
  }
  auto used = background_storage();
  for (const auto& entry : batches_) {
    used.first += entry.second.events().size();
    used.second += entry.second.bytes();
  }
  if (used.first >= settings_.max_events || used.second >= settings_.max_bytes) {
    throw std::runtime_error(
        "collection storage is full; clear collections or release event ranges");
  }
  auto state = std::make_shared<BackgroundEvents>(endpoint_, session, count, timeout,
                                                  settings_.max_events - used.first,
                                                  settings_.max_bytes - used.second);
  background_.erase(std::remove_if(background_.begin(), background_.end(),
                                   [](const auto& weak) { return weak.expired(); }),
                    background_.end());
  background_.push_back(state);
  return EventRange(std::move(state));
}

std::vector<Controller::ProcessChoice>
Controller::processes(const std::string &filter) const {
#ifdef __linux__
  if (server_.pid() < 0) {
    throw std::runtime_error("process listing is local-owned-server only; "
                             "remote attach requires an explicit PID");
  }
  std::vector<ProcessChoice> result;
  for (const auto &entry : std::filesystem::directory_iterator("/proc")) {
    const auto name = entry.path().filename().string();
    if (name.empty() ||
        name.find_first_not_of("0123456789") != std::string::npos) {
      continue;
    }
    const auto pid =
        static_cast<unsigned>(unsigned_number(name, "PID", INT32_MAX));
    if (pid == static_cast<unsigned>(::getpid()) ||
        pid == static_cast<unsigned>(server_.pid())) {
      continue;
    }
    try {
      const auto start = tracer::proc::start_time(entry.path() / "stat");
      std::error_code error;
      auto executable =
          std::filesystem::read_symlink(entry.path() / "exe", error).string();
      if (error || executable.find(filter) == std::string::npos)
        continue;
      std::ifstream input(entry.path() / "cmdline", std::ios::binary);
      std::string command(4096, '\0');
      input.read(command.data(), command.size());
      command.resize(input.gcount());
      std::replace(command.begin(), command.end(), '\0', ' ');
      if (tracer::proc::start_time(entry.path() / "stat") == start)
        result.push_back({pid, start, std::move(executable), std::move(command)});
    } catch (const std::runtime_error &) {
      // A process may exit or become inaccessible while reading /proc.
    }
  }
  std::sort(result.begin(), result.end(),
            [](const auto &left, const auto &right) { return left.pid < right.pid; });
  return result;
#else
  (void)filter;
  throw std::runtime_error("process listing needs a local Linux server; use "
                           "%attach PID for remote tracing");
#endif
}

void Controller::select_process(
    const std::string &filter,
    const std::function<std::string(const std::string &)> &read) {
  ensure_connected();
  const auto choices = processes(filter);
  if (choices.empty()) {
    throw std::runtime_error("no matching processes");
  }
  auto selected = choices.begin();
  if (choices.size() > 1) {
    for (const auto &choice : choices)
      out_ << choice.pid << " start=" << choice.start_time << " exe="
           << std::quoted(printable_proc_text(choice.executable)) << " "
           << printable_proc_text(choice.command) << '\n';
    const auto choice = read("Attach PID (empty cancels)> ");
    if (choice.empty())
      return;
    const auto pid = unsigned_number(choice, "PID", INT32_MAX);
    selected = std::find_if(choices.begin(), choices.end(),
                            [&](const auto &p) { return p.pid == pid; });
    if (selected == choices.end())
      throw std::invalid_argument("PID was not in the displayed process list");
  }
  const auto proc = tracer::proc::directory(selected->pid);
  if (tracer::proc::start_time(proc / "stat") != selected->start_time ||
      std::filesystem::read_symlink(proc / "exe") != selected->executable)
    throw std::runtime_error("target identity changed; refresh process selection");
  attach(selected->pid, selected->start_time, selected->executable);
}

void Controller::preview_bulk_trace(const Command &command) {
  require_session(selected_);
  api::PreviewBulkTraceRequest request;
  request.set_session_id(selected_.id);
  auto &rules = *request.mutable_rules();
  if (command.has("--manifest")) {
    rules = read_bulk_manifest(command.option("--manifest"));
  } else {
    rules.set_version(1);
    const auto copy = [&](const char *option, auto *field) {
      const auto values = command.options.find(option);
      if (values != command.options.end())
        for (const auto &value : values->second)
          *field->Add() = value;
    };
    copy("--module", rules.mutable_module_globs());
    copy("--include", rules.mutable_include_globs());
    copy("--exclude", rules.mutable_exclude_globs());
    copy("--exact", rules.mutable_exact_selectors());
  }
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::seconds(settings_.timeout_seconds));
  Cancellation cancellation(context);
  api::PreviewBulkTraceResponse response;
  const auto status = stub_->PreviewBulkTrace(&context, request, &response);
  if (!status.ok())
    throw std::runtime_error("bulk trace preview: " + status.error_message());

  unsigned supported = 0;
  for (const auto &candidate : response.candidates()) {
    const auto &function = candidate.function();
    out_ << api::BulkTraceCandidate::AbiStatus_Name(candidate.abi_status()) << " ";
    if (function.runtime_address())
      out_ << "address=0x" << std::hex << function.runtime_address() << std::dec;
    else
      out_ << "address=unavailable";
    out_ << " " << std::quoted(printable_proc_text(function.selector()))
         << " symbol=" << printable_proc_text(function.linkage_symbol())
         << " module=" << std::quoted(printable_proc_text(function.module_path()));
    if (!candidate.diagnostic().empty())
      out_ << " reason=" << std::quoted(printable_proc_text(candidate.diagnostic()));
    out_ << '\n';
    if (candidate.abi_status() == api::BulkTraceCandidate::DWARF_SUPPORTED)
      ++supported;
  }
  for (const auto &selector : response.unmatched_exact_selectors())
    out_ << "UNMATCHED " << std::quoted(printable_proc_text(selector))
         << " reason=\"no matching concrete entry after module and exclusion rules\"\n";
  out_ << "dry-run matched=" << response.candidates_size()
       << " dwarf_supported=" << supported
       << " limit=" << (response.retained_limit()
                            ? std::to_string(response.retained_limit())
                            : "unlimited")
       << " session_retained=" << response.session_retained();
  if (response.has_agent_retained())
    out_ << " agent_retained=" << response.agent_retained();
  if (!response.retained_limit())
    out_ << " available=unlimited fits=yes";
  else if (response.has_available_slots())
    out_ << " available=" << response.available_slots()
         << " fits=" << (supported <= response.available_slots() ? "yes" : "no");
  else
    out_ << " available=unknown fits=unknown";
  out_ << '\n';
  if (command.has("--save")) {
    const auto path = command.option("--save");
    save_bulk_manifest(path, rules);
    out_ << "manifest=" << std::quoted(printable_proc_text(path)) << '\n';
  }
}

void Controller::apply_bulk_trace(const Command &command) {
  require_idle_target(selected_);
  require_session(selected_);
  api::ApplyBulkTraceRequest request;
  request.set_session_id(selected_.id);
  *request.mutable_rules() = read_bulk_manifest(command.option("--manifest"));
  if (command.has("--callback"))
    request.set_callback_source(read_source(command.option("--callback")));
  request.set_batch_id(new_bulk_batch_id());
  out_ << "bulk apply starting batch=" << request.batch_id() << std::endl;

  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() +
                       std::chrono::seconds(settings_.bulk_apply_timeout_seconds));
  api::BulkTraceReport report;
  grpc::Status status;
  {
    Cancellation cancellation(context);
    status = stub_->ApplyBulkTrace(&context, request, &report);
  }
  if (!status.ok()) {
    auto message = "bulk trace apply: " + status.error_message();
    if (status.error_code() == grpc::StatusCode::CANCELLED ||
        status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED ||
        status.error_code() == grpc::StatusCode::UNAVAILABLE ||
        status.error_code() == grpc::StatusCode::UNKNOWN ||
        status.error_code() == grpc::StatusCode::INTERNAL) {
      // Removal takes the session operation lock after apply's own rollback.
      // Use a fresh deadline so cancellation cannot also cancel restoration.
      api::RemoveBulkTraceRequest remove;
      remove.set_session_id(request.session_id());
      remove.set_batch_id(request.batch_id());
      grpc::ClientContext cleanup_context;
      cleanup_context.set_deadline(std::chrono::system_clock::now() +
          std::chrono::seconds(std::max(default_bulk_apply_timeout_seconds,
                                       settings_.bulk_apply_timeout_seconds)));
      api::BulkTraceReport cleanup;
      const auto restored = stub_->RemoveBulkTrace(&cleanup_context, remove, &cleanup);
      if (restored.ok())
        print_bulk_report(out_, "restore", cleanup);
      if (restored.ok() && cleanup.complete()) {
        message += " | batch restored";
      } else if (restored.error_code() == grpc::StatusCode::NOT_FOUND) {
        message += " | cleanup: " + restored.error_message();
      } else {
        message += restored.ok() ? " | batch restoration incomplete" :
                                   " | cleanup: " + restored.error_message();
        message += " | retry with %trace remove " + request.batch_id();
      }
    }
    throw std::runtime_error(message);
  }
  print_bulk_report(out_, "apply", report);
  if (!report.complete()) {
    auto message = report.diagnostic();
    if (std::any_of(report.entries().begin(), report.entries().end(), [](const auto &row) {
          return row.status() == api::BulkTraceEntry::RESTORE_PENDING;
        }))
      message += " | retry with %trace remove " + request.batch_id();
    throw std::runtime_error(message);
  }
}

void Controller::remove_bulk_trace(const std::string &batch_id) {
  require_idle_target(selected_);
  require_session(selected_);
  api::RemoveBulkTraceRequest request;
  request.set_session_id(selected_.id);
  request.set_batch_id(batch_id);
  const auto report = unary<api::BulkTraceReport>(
      [&](auto &context, auto &response) { return stub_->RemoveBulkTrace(&context, request, &response); },
      settings_.timeout_seconds);
  print_bulk_report(out_, "remove", report);
  if (!report.complete())
    throw std::runtime_error(report.diagnostic() + " | retry with %trace remove " + batch_id);
}

bool Controller::execute(const Command& command, const PrepareAgentPlugin& prepare_agent) {
  const auto &args = command.arguments;
  using K = CommandKind;
  switch (command.kind) {
  case K::quit:
    return false;
  case K::server_start:
    start_server(command);
    return true;
  case K::server_connect:
    require_no_owned_targets();
    if (server_.running() || !owned_sessions_.empty() ||
        !pending_attaches_.empty()) {
      throw std::runtime_error(
          "detach sessions and stop the owned server before reconnecting");
    }
    connect(args.at(0));
    settings_.endpoint = args.at(0);
    out_ << "connected endpoint=" << endpoint_ << " ownership=external\n";
    return true;
  case K::server_stop:
    require_no_owned_targets();
    if (server_.pid() < 0) {
      throw std::runtime_error("this console does not own a server");
    }
    stop_owned_server();
    out_ << "owned server stopped after restoration\n";
    return true;
  case K::server_status:
  case K::status: {
    prune_owned_targets();
    const bool owned = server_.running();
    out_ << "endpoint=" << (endpoint_.empty() ? settings_.endpoint : endpoint_)
         << " ownership="
         << (owned ? "this-console" : "external-or-unconnected")
         << " child_pid=" << server_.pid() << " session=" << selected_.id
         << '\n';
    if (stub_) {
      api::ListSessionsRequest request;
      unary<api::ListSessionsResponse>(
          [&](auto &c, auto &r) {
            return stub_->ListSessions(&c, request, &r);
          },
          1);
      out_ << "ready=true\n";
    } else {
      out_ << "ready=unconnected\n";
    }
    if (!pending_attaches_.empty())
      out_ << reconcile_attaches() << '\n';
    for (const auto &target : owned_targets_)
      out_ << "owned_target pid=" << target.first
           << " paused=" << (target.second.process->paused() ? "true" : "false")
           << " calls=" << (target.second.process->calls_enabled() ? "enabled" : "unavailable")
           << " call_pending=" << (target.second.process->call_pending() ? "true" : "false") << '\n';
    for (const auto &b : batches_) {
      out_ << "collection=" << b.first << " events=" << b.second.events().size()
           << " bytes=" << b.second.bytes() << '\n';
    }
    return true;
  }
  case K::attach:
    attach(static_cast<unsigned>(unsigned_number(args.at(0), "PID", INT32_MAX)),
           command.number("--start-time", 0));
    return true;
  case K::launch:
    launch(command);
    return true;
  case K::children:
    for (const auto &entry : owned_targets_)
      for (const auto pid : entry.second.process->children())
        out_ << "gated child pid=" << pid << " owner=" << entry.first << '\n';
    return true;
  case K::resume:
  case K::terminate:
    control_target(command);
    return true;
  case K::target_call:
  case K::target_call_result:
    call_target(command);
    return true;
  case K::syscalls:
  case K::watchpoint:
  case K::faults:
  case K::sample_allocations:
  case K::sample_cpu: {
    if (!server_.running() || endpoint_ != server_.endpoint())
      throw std::runtime_error("local perf capture requires the REPL's owned local server");
    const auto start = require_session(selected_);
    auto mode = command.kind == K::syscalls ? LocalPerfMode::syscalls : LocalPerfMode::cpu;
    if (command.kind == K::faults)
      mode = LocalPerfMode::faults;
    if (command.kind == K::sample_allocations)
      mode = LocalPerfMode::allocations;
    Watchpoint watch{};
    if (command.kind == K::watchpoint) {
      mode = LocalPerfMode::watchpoint;
      watch = {static_cast<std::uint32_t>(command.number("--tid", 0)),
               address_number(command.option("--address")),
               static_cast<unsigned>(command.number("--size", 0)),
               command.option("--access") == "read-write"};
      api::ReadMemoryRequest request;
      request.set_session_id(selected_.id);
      request.set_mapping_token(command.option("--mapping"));
      request.set_address(watch.address);
      request.set_size(watch.size);
      const auto result = unary<api::ReadMemoryResponse>(
          [&](auto &c, auto &r) { return stub_->ReadMemory(&c, request, &r); },
          settings_.timeout_seconds);
      if (result.address() != watch.address || result.data().size() != watch.size)
        throw std::runtime_error("watchpoint range could not be verified");
    }
    capture_local_perf(mode, selected_.pid, start, command.number("--timeout", 2),
                       command.number("--count", 256), interrupted, out_,
                       mode == LocalPerfMode::watchpoint ? &watch : nullptr);
    return true;
  }
  case K::bulk_preview:
    preview_bulk_trace(command);
    return true;
  case K::bulk_apply:
    apply_bulk_trace(command);
    return true;
  case K::bulk_remove:
    remove_bulk_trace(args.at(0));
    return true;
  case K::sessions:
  case K::use:
  case K::probes: {
    ensure_connected();
    api::ListSessionsRequest request;
    const auto response = unary<api::ListSessionsResponse>(
        [&](auto &c, auto &r) { return stub_->ListSessions(&c, request, &r); });
    if (command.kind == K::use) {
      const auto &s = match_session(response, args.at(0));
      if (s.state() != api::Session::ATTACHED) {
        throw std::runtime_error("session " + s.id() + " is " +
                                 api::Session::State_Name(s.state()) +
                                 "; only an ATTACHED session can be selected");
      }
      selected_ = {s.id(), s.pid(), connection_};
      out_ << "selected session=" << s.id() << '\n';
      return true;
    }
    if (command.kind == K::sessions && response.sessions().empty())
      out_ << "no sessions\n";
    for (const auto &s : response.sessions()) {
      if (command.kind == K::sessions) {
        out_ << (s.id() == selected_.id ? "* " : "  ") << s.id() << " pid=" << s.pid()
             << " state=" << api::Session::State_Name(s.state())
             << " probes=" << s.probes_size();
        if (!s.executable().empty())
          out_ << " executable=" << s.executable();
        if (!s.error().empty())
          out_ << " error=\"" << s.error() << '"';
        out_ << '\n';
      }
      if (command.kind == K::probes && s.id() == selected_.id) {
        for (const auto &probe : s.probes()) {
          out_ << probe.ShortDebugString() << '\n';
        }
      }
    }
    return true;
  }
  case K::detach: {
    auto session = selected_;
    if (!args.empty()) {
      ensure_connected();
      session.id = args[0];
      session.connection = connection_;
      // Accept a unique ID prefix. An ID the listing does not know is still
      // sent as typed so recovery of a late-published session keeps working.
      api::ListSessionsRequest request;
      api::ListSessionsResponse listed;
      bool listed_ok = true;
      try {
        listed = unary<api::ListSessionsResponse>(
            [&](auto &c, auto &r) { return stub_->ListSessions(&c, request, &r); });
      } catch (const std::runtime_error &) {
        listed_ok = false;
      }
      if (listed_ok && find_session(listed, args[0], true)) {
        const auto &s = match_session(listed, args[0]);
        if (s.state() == api::Session::DETACHED || s.state() == api::Session::EXITED) {
          out_ << "note: session " << s.id() << " is already "
               << api::Session::State_Name(s.state()) << '\n';
        }
        session.id = s.id();
      }
    }
    detach(session);
    return true;
  }
  case K::object_probe_prepare:
  case K::object_probe_preview:
  case K::object_probe_start:
  case K::object_probe_status:
  case K::object_probe_stop:
    object_probe_command(command);
    return true;
  case K::live_update:
  case K::live_preview:
  case K::live_watch:
  case K::live_status:
  case K::live_revert:
  case K::live_recover:
  case K::live_mock:
  case K::live_update_data:
  case K::live_scan_heap: {
    require_session(selected_);
    api::LiveUpdateRequest request;
    request.set_session_id(selected_.id);
    switch (command.kind) {
    case K::live_update: request.set_action(api::LiveUpdateRequest::UPDATE); break;
    case K::live_preview:
    case K::live_watch: request.set_action(api::LiveUpdateRequest::PREVIEW); break;
    case K::live_status: request.set_action(api::LiveUpdateRequest::STATUS); break;
    case K::live_revert: request.set_action(api::LiveUpdateRequest::REVERT); break;
    case K::live_recover: request.set_action(api::LiveUpdateRequest::RECOVER); break;
    case K::live_mock: request.set_action(api::LiveUpdateRequest::MOCK); break;
    case K::live_update_data: request.set_action(api::LiveUpdateRequest::UPDATE_DATA); break;
    case K::live_scan_heap: request.set_action(api::LiveUpdateRequest::SCAN_HEAP); break;
    default: throw std::logic_error("invalid live command");
    }
    if (command.kind == K::live_revert && !args.empty()) {
      request.set_revision(unsigned_number(args.front(), "revision"));
      request.set_has_exact_revision(true);
    }
    if (command.has("--retention-limit")) {
      const auto limit = command.number("--retention-limit", 0);
      if (!limit)
        throw std::invalid_argument("retention limit must be positive");
      request.set_retention_limit(limit);
    }
    if (command.has("--payload-limit"))
      request.set_payload_limit(command.number("--payload-limit", 0));
    const auto snapshot = [](const std::filesystem::path &path) {
      std::ifstream input(path, std::ios::binary);
      if (!input)
        throw std::runtime_error("cannot read saved source " + path.string());
      return std::string(std::istreambuf_iterator<char>(input), {});
    };
    std::map<std::string, std::string> watched;
    if (command.kind == K::live_update || command.kind == K::live_preview ||
        command.kind == K::live_watch) {
      if (args.empty())
        throw std::invalid_argument("provide at least one source or header");
      for (const auto &arg : args) {
        const auto path = std::filesystem::canonical(arg).string();
        auto contents = snapshot(path);
        if (command.kind == K::live_watch) {
          if (!watched.emplace(path, std::move(contents)).second)
            throw std::invalid_argument("duplicate live watch file: " + path);
        } else {
          auto *source = request.add_sources();
          source->set_path(path);
          source->set_contents(std::move(contents));
        }
      }
    } else if (command.kind != K::live_status && command.kind != K::live_revert &&
               command.kind != K::live_recover) {
      for (const auto &arg : args)
        request.add_arguments(arg);
    }
    if (command.kind != K::live_status && command.kind != K::live_revert &&
        command.kind != K::live_recover) {
      request.set_build_manifest(std::filesystem::absolute(
          command.option("--build", "clang-tracer-live.textproto")).string());
      request.set_compilation_database(std::filesystem::absolute(
          command.option("--compdb", "compile_commands.json")).string());
    }
    for (const auto &[name, options] : command.options) {
      if (name == "--compdb" || name == "--build" || name == "--retention-limit" ||
          name == "--payload-limit")
        continue;
      for (const auto &value : options) {
        auto *option = request.add_options();
        option->set_name(name);
        option->set_value(value);
      }
    }
    if (command.kind == K::live_mock)
      tracer::live::snapshot_live_mock(request);
    const auto print = [&](const api::LiveUpdateStatus &response) {
      out_ << "live " << api::LiveUpdateStatus::State_Name(response.state())
           << " revision=" << response.active_revision()
           << " retained=" << response.retained_generations() << '/' << response.retention_limit();
      if (!response.diagnostic().empty())
        out_ << " " << response.diagnostic();
      out_ << '\n';
      for (const auto &note : response.notes())
        out_ << "  " << note << '\n';
      for (const auto &entry : response.candidates()) {
        out_ << "  " << api::LiveUpdateStatus::State_Name(entry.state())
             << ' ' << entry.signature() << " [" << entry.symbol() << "] "
             << entry.module() << " " << entry.source();
        if (entry.address())
          out_ << " address=0x" << std::hex << entry.address() << std::dec;
        if (!entry.diagnostic().empty())
          out_ << " " << entry.diagnostic();
        out_ << '\n';
      }
      out_.flush();
    };
    const auto perform = [&] {
      return unary<api::LiveUpdateStatus>(
          [&](auto &context, auto &response) {
            Cancellation cancel(context);
            return stub_->LiveUpdate(&context, request, &response);
          },
          settings_.timeout_seconds);
    };
    const auto preview_and_apply = [&] {
      request.clear_preview_revision();
      request.set_action(api::LiveUpdateRequest::PREVIEW);
      const auto preview = perform();
      print(preview);
      if (preview.state() != api::LiveUpdateStatus::PLANNED || interrupted)
        return preview.state() == api::LiveUpdateStatus::UNCHANGED;
      request.set_preview_revision(preview.active_revision());
      request.set_action(api::LiveUpdateRequest::UPDATE);
      const auto applied = perform();
      print(applied);
      return applied.state() == api::LiveUpdateStatus::APPLIED ||
             applied.state() == api::LiveUpdateStatus::UNCHANGED;
    };
    if (command.kind == K::live_watch) {
      out_ << "Watching " << watched.size() << " live source files. Press Ctrl-C to stop.\n";
      out_.flush();
      std::map<std::string, std::string> pending;
      while (!interrupted) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        request.clear_sources();
        std::map<std::string, std::string> saved;
        try {
          for (const auto &[path, before] : watched) {
            auto contents = snapshot(path);
            if (contents != before)
              saved.emplace(path, std::move(contents));
          }
        } catch (const std::exception &) {
          // Editors may temporarily remove a path while replacing its contents.
          continue;
        }
        if (saved.empty() || interrupted)
          continue;
        for (auto &[path, contents] : saved) {
          watched.at(path) = contents;
          pending.insert_or_assign(path, std::move(contents));
        }
        for (const auto &[path, contents] : pending) {
          auto *source = request.add_sources();
          source->set_path(path);
          source->set_contents(contents);
        }
        try {
          if (preview_and_apply())
            pending.clear();
        } catch (const std::exception &) {
          if (!interrupted)
            throw;
        }
      }
      out_ << "Live watch stopped.\n";
      out_.flush();
    } else if (command.kind == K::live_update) {
      preview_and_apply();
    } else {
      print(perform());
    }
    return true;
  }
  case K::object_start:
  case K::object_prepare:
  case K::object_preview:
  case K::object_status:
  case K::object_stop: {
    const bool preparing = command.kind == K::object_prepare;
    const bool previewing = command.kind == K::object_preview;
    const bool defining = preparing || previewing || command.kind == K::object_start;
    if (preparing)
      ensure_connected();
    else
      require_session(selected_);
    api::ObjectWatchRequest request;
    if (defining) {
      const auto mode = command.option("--mode", command.has("--on") ? "snapshots" : "");
      if (!mode.empty() && mode != "writes" && mode != "snapshots" && mode != "logical-writes")
        throw std::invalid_argument("--mode must be writes, logical-writes or snapshots");
      if (command.has("--plan")) {
        for (const auto &[option, values] : command.options)
          if (option != "--plan" && option != "--mode" && option != "--stack-depth" &&
              option != "--max-elements" && option != "--max-string-bytes" &&
              option != "--max-depth" && option != "--max-snapshot-bytes" &&
              option != "--max-instances" && option != "--max-events" &&
              option != "--event-buffer" && option != "--no-values" &&
              option != "--timeout" && option != "--tid" && option != "--module" &&
              option != "--rendezvous" && option != "--overflow" && option != "--stack-cfi" &&
              option != "--serialize-wait-us" && option != "--runtime-limit")
            throw std::invalid_argument("object definition options cannot override --plan");
        if (preparing)
          throw std::invalid_argument("prepare from an explicit object definition");
        api::ObjectWatchPackage package;
        const auto file = std::filesystem::path(command.option("--plan")) / "object-plan.pb";
        std::ifstream input(file, std::ios::binary);
        if (!input || !package.ParseFromIstream(&input) || package.version() != 1 ||
            !package.has_definition() || !package.has_plan()) {
          throw std::runtime_error("cannot read object watch package: " + file.string());
        }
        request = package.definition();
        *request.mutable_prepared_bindings() = package.plan();
        if (command.has("--module")) {
          if (request.mode() == api::ObjectWatchRequest::SNAPSHOTS)
            request.set_snapshot_module(command.option("--module"));
          else if (!request.code_module().empty())
            request.set_code_module(command.option("--module"));
          else
            throw std::invalid_argument("--module requires a saved method or shared writer plan; "
                "prepare a shared writer with %object prepare TYPE --executable APP --module LIB");
        }
        if (command.has("--no-values"))
          request.set_no_values(true);
        if (!mode.empty() &&
            ((mode == "snapshots") != (request.mode() == api::ObjectWatchRequest::SNAPSHOTS) ||
             (mode == "logical-writes") != request.logical_updates()))
          throw std::invalid_argument("the requested mode does not match the saved object package");
      } else {
        if (!args.empty() && command.has("--type"))
          throw std::invalid_argument("provide either a record argument or --type");
        request.set_concrete_type(args.empty() ? command.option("--type") : args.front());
        if (mode == "snapshots") {
          if (!preparing)
            throw std::invalid_argument("snapshot watches require a prepared --plan");
          if (command.has("--discover-writers"))
            throw std::invalid_argument("source writer discovery requires a write watch");
          request.set_mode(api::ObjectWatchRequest::SNAPSHOTS);
          if (command.has("--field"))
            for (const auto &value : command.options.at("--field"))
              request.add_snapshot_fields(value);
          if (command.has("--key"))
            for (const auto &value : command.options.at("--key"))
              request.add_snapshot_keys(value);
        } else {
          for (const auto *name : {"--include", "--policy",
                                   "--on", "--key", "--emit-source",
                                   "--max-depth", "--max-snapshot-bytes"})
            if (command.has(name))
              throw std::invalid_argument(std::string(name) + " requires snapshot preparation");
          if (command.has("--field") && command.options.at("--field").size() != 1)
            throw std::invalid_argument("write watches require a single --field");
          if ((command.has("--discover-writers") && !preparing) ||
              ((command.has("--compdb") || command.has("--translation-unit")) &&
               !command.has("--discover-writers")))
            throw std::invalid_argument("writer source inputs require %object prepare --discover-writers");
        }
        request.set_base_type(command.option("--base"));
        request.set_owner_type(command.option("--owner"));
        request.set_owner_add(command.option("--owner-add"));
        request.set_owner_get(command.option("--owner-get"));
        request.set_owner_remove(command.option("--owner-remove"));
        request.set_owner_snapshot(command.option("--owner-snapshot"));
        request.set_field(command.option("--field"));
        request.set_collection(command.option("--collection"));
        request.set_snapshot_field(command.option("--snapshot-field"));
        request.set_code_symbol(command.option("--code"));
        if (command.has("--code")) {
          const auto &writers = command.options.at("--code");
          request.set_code_symbol(writers.front());
          for (std::size_t i = 1; i < writers.size(); ++i)
            request.add_additional_code_symbols(writers[i]);
        }
        request.set_code_module(command.option("--module"));
        request.set_borrow_caller(command.option("--caller"));
        request.set_no_values(command.has("--no-values"));
        request.set_logical_updates(mode == "logical-writes");
        request.set_first_seen(command.has("--first-seen") || command.has("--vector") ||
                               command.has("--map") || command.has("--pointee"));
        request.set_writer_entry(command.has("--writer-entry"));
        request.set_follow_calls(command.has("--follow-calls"));
        request.set_syscall_output(command.has("--syscall-output"));
        request.set_vector_field(command.option("--vector"));
        request.set_map_field(command.option("--map"));
        request.set_map_key(command.option("--map-key"));
        request.set_pointee_field(command.option("--pointee"));
        request.set_union_tag(command.option("--union-tag"));
        if (command.has("--union-case")) {
          for (const auto &mapping : command.options.at("--union-case")) {
            const auto split = mapping.find('=');
            if (split == std::string::npos || split == 0 || split + 1 == mapping.size())
              throw std::invalid_argument("--union-case requires TAG=MEMBER");
            auto &item = *request.add_union_cases();
            const auto literal = mapping.substr(0, split);
            if (literal.front() == '-') {
              std::size_t consumed = 0;
              const auto negative = std::stoll(literal, &consumed, 10);
              if (consumed != literal.size())
                throw std::invalid_argument("invalid signed union discriminator");
              item.set_tag_bits(static_cast<std::uint64_t>(negative));
            } else {
              const auto tag = unsigned_number(literal, "union discriminator");
              if (tag <= UINT32_MAX)
                item.set_tag(tag);
              else
                item.set_tag_bits(tag);
            }
            item.set_member(mapping.substr(split + 1));
          }
        }
        if (command.has("--async-signal"))
          for (const auto &value : command.options.at("--async-signal"))
            request.add_async_signals(unsigned_number(value, "asynchronous signal", 64));
        if (command.has("--map") != command.has("--map-key"))
          throw std::invalid_argument("--map and --map-key are required together");
        if (command.has("--synchronization") || request.mode() == api::ObjectWatchRequest::SNAPSHOTS) {
          if (request.mode() != api::ObjectWatchRequest::SNAPSHOTS && request.vector_field().empty() &&
              request.map_field().empty() && request.pointee_field().empty() &&
              request.union_tag().empty() && request.owner_type().empty() && !request.first_seen() &&
              !request.syscall_output() && !command.has("--shared-file"))
            throw std::invalid_argument("--synchronization requires a scoped, snapshot, collection, ownership, union or syscall watch");
          const auto synchronization = command.option("--synchronization");
          if (synchronization == "thread-confined")
            request.set_synchronization(api::ObjectWatchRequest::THREAD_CONFINED);
          else if (synchronization == "caller-lock")
            request.set_synchronization(api::ObjectWatchRequest::CALLER_LOCK);
          else if (synchronization == "stable-at-boundaries" &&
                   request.mode() == api::ObjectWatchRequest::SNAPSHOTS)
            request.set_synchronization(api::ObjectWatchRequest::STABLE_AT_BOUNDARIES);
          else
            throw std::invalid_argument("provide a supported --synchronization policy");
        }
        if (command.has("--mutation")) {
          const auto &mutations = command.options.at("--mutation");
          request.set_mutation_symbol(mutations.front());
          for (std::size_t i = 1; i < mutations.size(); ++i)
            request.add_additional_mutation_symbols(mutations[i]);
        }
        if (command.has("--element-key")) {
          const auto key = command.option("--element-key");
          const auto split = key.find('=');
          if (split == std::string::npos || split == 0 || split + 1 == key.size())
            throw std::invalid_argument("--element-key requires FIELD=UINT32");
          request.set_element_key_field(key.substr(0, split));
          request.set_element_key(unsigned_number(key.substr(split + 1), "element key", UINT32_MAX));
        }
        const auto backend = command.option("--backend", "ptrace");
        if (backend == "code-cache")
          request.set_backend(api::ObjectWatchRequest::CODE_CACHE);
        else if (backend != "ptrace")
          throw std::invalid_argument("--backend must be ptrace or code-cache");
      }
      if (command.has("--rendezvous")) {
        if (request.backend() != api::ObjectWatchRequest::CODE_CACHE)
          throw std::invalid_argument("--rendezvous requires code-cache");
        request.set_application_rendezvous(command.option("--rendezvous"));
      }
      if (request.syscall_output() &&
          (request.backend() != api::ObjectWatchRequest::PTRACE ||
           request.mode() != api::ObjectWatchRequest::WRITES))
        throw std::invalid_argument("--syscall-output requires diagnostic write capture");
      if (command.has("--overflow")) {
        const auto policy = command.option("--overflow");
        if (request.backend() != api::ObjectWatchRequest::CODE_CACHE ||
            request.mode() != api::ObjectWatchRequest::WRITES || (policy != "drop" && policy != "stop"))
          throw std::invalid_argument("--overflow requires code-cache and drop or stop");
        request.set_overflow_policy(policy == "stop" ? api::ObjectWatchRequest::STOP_CAPTURE :
                                                      api::ObjectWatchRequest::DROP_NEW);
      }
      if (preparing) {
        const auto file = command.option("--executable", command.option("--module"));
        if (file.empty() || !command.has("--output"))
          throw std::invalid_argument("object prepare requires --module ELF and --output DIRECTORY");
        request.set_executable_file(std::filesystem::canonical(file).string());
        if (!command.has("--executable"))
          request.clear_code_module();
        else if (!request.code_module().empty())
          request.set_code_module(std::filesystem::canonical(request.code_module()).string());
        if (request.mode() == api::ObjectWatchRequest::SNAPSHOTS)
          prepare_object_methods(command, request);
        else if (command.has("--discover-writers"))
          discover_writers(command, request);
      } else if (command.has("--executable") || command.has("--output")) {
        throw std::invalid_argument("--executable and --output are for object prepare");
      }
      const auto number = [&](const std::string &name, std::uint32_t fallback,
                              std::uint32_t maximum) {
        return unsigned_number(command.option(name, std::to_string(fallback)), name, maximum);
      };
      request.set_stack_depth(number("--stack-depth", request.stack_depth(), 64));
      if (command.has("--stack-cfi"))
        request.set_cfi_stack(true);
      if (request.cfi_stack() && (!request.stack_depth() ||
          request.backend() != api::ObjectWatchRequest::CODE_CACHE ||
          request.mode() != api::ObjectWatchRequest::WRITES))
        throw std::invalid_argument("--stack-cfi requires code-cache write capture and --stack-depth");
      request.set_serialize_wait_us(number("--serialize-wait-us", request.serialize_wait_us(),
                                          UINT32_MAX));
      if (request.serialize_wait_us() && (request.mode() != api::ObjectWatchRequest::WRITES ||
          request.backend() != api::ObjectWatchRequest::CODE_CACHE || request.writer_tid()))
        throw std::invalid_argument("--serialize-wait-us requires code-cache writes from all watched threads");
      if (request.follow_calls() && (request.mode() != api::ObjectWatchRequest::WRITES ||
          request.backend() != api::ObjectWatchRequest::CODE_CACHE))
        throw std::invalid_argument("--follow-calls requires code-cache write capture");
      request.set_runtime_limit(number("--runtime-limit", request.runtime_limit(), 65536));
      if (request.runtime_limit() && !request.follow_calls())
        throw std::invalid_argument("--runtime-limit requires --follow-calls");
      if (command.has("--shared-file"))
        request.set_shared_file(std::filesystem::absolute(command.option("--shared-file")).string());
      if (!request.shared_file().empty() && (request.mode() != api::ObjectWatchRequest::WRITES ||
          request.backend() != api::ObjectWatchRequest::CODE_CACHE))
        throw std::invalid_argument("--shared-file requires code-cache write capture");
      request.set_max_elements(number("--max-elements",
          request.max_elements() ? request.max_elements() : 4096, 65536));
      request.set_max_string_bytes(number("--max-string-bytes",
          request.max_string_bytes() ? request.max_string_bytes() : 4096, 65536));
      if (request.mode() == api::ObjectWatchRequest::SNAPSHOTS) {
        request.set_snapshot_max_depth(number("--max-depth",
            request.snapshot_max_depth() ? request.snapshot_max_depth() : 32,
            tracer::context_engine::max_capture_depth));
        request.set_snapshot_max_bytes(number("--max-snapshot-bytes",
            request.snapshot_max_bytes() ? request.snapshot_max_bytes() : 4096,
            tracer::max_snapshot_bytes));
      } else if (command.has("--max-depth") || command.has("--max-snapshot-bytes")) {
        throw std::invalid_argument("snapshot bounds require a snapshot watch");
      }
      const auto default_instances =
          request.mode() == api::ObjectWatchRequest::SNAPSHOTS || !request.vector_field().empty() ||
          !request.map_field().empty() || !request.pointee_field().empty() ? 1024U : 0U;
      request.set_max_instances(number("--max-instances",
          request.max_instances() ? request.max_instances() : default_instances, 65536));
      request.set_max_events(unsigned_number(command.option("--max-events",
          std::to_string(request.max_events())), "maximum observations"));
      request.set_event_buffer(number("--event-buffer", request.event_buffer(), 65536));
      if (command.has("--event-buffer") && request.event_buffer() < 2)
        throw std::invalid_argument("--event-buffer requires at least two slots");
      request.set_timeout_seconds(number("--timeout", request.timeout_seconds(), UINT32_MAX));
      if (command.has("--tid")) {
        if (preparing || request.mode() == api::ObjectWatchRequest::SNAPSHOTS)
          throw std::invalid_argument("--tid selects a live writer thread");
        const auto tid = number("--tid", 0, INT32_MAX);
        if (!tid)
          throw std::invalid_argument("--tid requires a positive thread ID");
        request.set_writer_tid(tid);
      }
      if (request.serialize_wait_us() && request.writer_tid())
        throw std::invalid_argument("--serialize-wait-us requires writes from all watched threads");
      request.set_action(preparing ? api::ObjectWatchRequest::PREPARE :
                         previewing ? api::ObjectWatchRequest::PREVIEW : api::ObjectWatchRequest::START);
    } else {
      request.set_action(command.kind == K::object_stop ? api::ObjectWatchRequest::STOP
                                                      : api::ObjectWatchRequest::STATUS);
      if (!args.empty())
        request.set_watch_id(unsigned_number(args.front(), "watch ID"));
    }
    request.set_session_id(preparing ? "" : selected_.id);
    const auto result = unary<api::ObjectWatchStatus>(
        [&](auto &c, auto &r) { return stub_->ObjectWatch(&c, request, &r); },
        settings_.timeout_seconds);
    if (preparing) {
      const auto directory = std::filesystem::absolute(command.option("--output"));
      if (!std::filesystem::create_directory(directory))
        throw std::runtime_error("object package directory already exists: " + directory.string());
      try {
        api::ObjectWatchPackage package;
        package.set_version(1);
        auto &definition = *package.mutable_definition();
        definition = request;
        definition.set_action(api::ObjectWatchRequest::START);
        definition.clear_executable_file();
        if (!definition.code_module().empty())
          definition.set_code_module(std::filesystem::path(definition.code_module()).filename().string());
        *package.mutable_plan() = result.plan();
        std::ofstream plan(directory / "object-plan.pb", std::ios::binary);
        std::ofstream text(directory / "object-definition.textproto");
        if (!plan || !text || !package.SerializeToOstream(&plan))
          throw std::runtime_error("cannot write object watch package");
        text << definition.DebugString();
        plan.close();
        text.close();
        if (!plan || !text)
          throw std::runtime_error("cannot finish object watch package");
        if (command.has("--emit-source")) {
          const auto source = std::filesystem::absolute(command.option("--emit-source"));
          if (!std::filesystem::create_directory(source))
            throw std::runtime_error("adapter source directory already exists: " + source.string());
          try {
            for (int index = 0; index < request.methods_size(); ++index) {
              std::ofstream adapter(source / ("method-" + std::to_string(index + 1) + ".hpp"));
              adapter << tracer::prepared::adapter_source(request.methods(index));
              adapter.close();
              if (!adapter)
                throw std::runtime_error("cannot write generated snapshot adapter");
            }
          } catch (...) {
            std::error_code error;
            std::filesystem::remove_all(source, error);
            throw;
          }
        }
      } catch (...) {
        std::error_code cleanup;
        std::filesystem::remove(directory / "object-plan.pb", cleanup);
        std::filesystem::remove(directory / "object-definition.textproto", cleanup);
        std::filesystem::remove(directory, cleanup);
        throw;
      }
      out_ << "object package=" << directory << '\n';
    }
    out_ << "watch=" << result.watch_id() << " active=" << (result.active() ? "yes" : "no")
         << " stores=" << result.store_sites() << " unsupported=" << result.unsupported_sites()
         << " observations=" << result.observations()
         << " restoration_pending=" << (result.restoration_pending() ? "yes" : "no")
         << " values=" << (result.no_values() ? "off" : "on")
         << " backend=" << (result.mode() == api::ObjectWatchRequest::SNAPSHOTS ? "method-detour" :
                            result.backend() == api::ObjectWatchRequest::CODE_CACHE ? "code-cache" : "ptrace")
         << " executed_stores=" << result.executed_stores()
         << " dropped=" << result.dropped()
         << " redirects=" << result.redirects_size();
    if (result.mode() == api::ObjectWatchRequest::SNAPSHOTS)
      out_ << " receivers=" << result.admitted_receivers();
    if (result.mode() == api::ObjectWatchRequest::SNAPSHOTS || result.coverage_gaps())
      out_ << " coverage_gaps=" << result.coverage_gaps();
    if (result.runtime_gap_hits())
      out_ << " runtime_gap_hits=" << result.runtime_gap_hits();
    if (result.helper_reentries())
      out_ << " helper_reentries=" << result.helper_reentries();
    if (result.coverage_gaps() || result.runtime_gap_hits() || result.unsupported_sites() || result.dropped() ||
        result.external_write_order_unknown())
      out_ << " coverage=partial";
    if (!result.capture_limit().empty())
      out_ << " capture_limit=" << result.capture_limit();
    if (result.event_buffer())
      out_ << " event_buffer=" << result.event_buffer();
    if (result.runtime_translations())
      out_ << " runtime_translations=" << result.runtime_translations()
           << " runtime_reclaimed=" << result.runtime_reclaimed();
    if (result.static_fragments())
      out_ << " static_fragments=" << result.static_fragments()
           << " static_reclaimed=" << result.static_reclaimed();
    out_ << " | " << result.diagnostic() << '\n';
    const auto hex = [](const std::string &bytes) {
      std::ostringstream out;
      out << std::hex << std::setfill('0');
      for (unsigned char byte : bytes)
        out << std::setw(2) << unsigned(byte);
      return out.str();
    };
    if (!result.binding_status().empty())
      out_ << "binding=" << result.binding_status() << '\n';
    if (result.has_plan()) {
      const auto &plan = result.plan();
      for (const auto &candidate : plan.source_writers())
        out_ << "source_writer=" << std::quoted(candidate.function()) << " symbol="
             << std::quoted(candidate.symbol()) << " file=" << std::quoted(candidate.file())
             << " line=" << candidate.line() << '\n';
      if (result.mode() == api::ObjectWatchRequest::WRITES)
        out_ << "field=" << request.field() << " encoding=" << std::quoted(plan.field_encoding())
             << " offset=" << plan.field_offset() << " build_id=" << plan.writer_build_id() << '\n';
      for (const auto &binding : plan.bindings()) {
        out_ << "site role=" << std::quoted(binding.role()) << " elf=0x" << std::hex
             << binding.elf_pc();
        if (binding.runtime_pc())
          out_ << " pc=0x" << binding.runtime_pc();
        out_ << std::dec << " bytes=" << binding.original().size()
             << " module=" << std::quoted(binding.module())
             << " function=" << std::quoted(binding.function());
        if (binding.role() == "store" || ::tracer::compat::starts_with(binding.role(), "inline mutation "))
          out_ << " original=" << hex(binding.original());
        if (binding.role() == "method")
          out_ << " patch_bytes=" << binding.patch_size() << " original=" << hex(binding.original());
        out_ << '\n';
      }
    }
    for (const auto &probe : result.method_probes())
      out_ << "method_probe=" << probe.id() << " active=" << (probe.active() ? "yes" : "no")
           << " restored=" << (probe.original_bytes_restored() ? "yes" : "no") << '\n';
    for (const auto &redirect : result.redirects())
      out_ << "redirect=0x" << std::hex << redirect.pc()
           << " translated=0x" << redirect.translated_pc() << std::dec
           << " original=" << hex(redirect.original())
           << " installed=" << hex(redirect.installed()) << '\n';
    if (result.dispatch_pc())
      out_ << "dispatch=0x" << std::hex << result.dispatch_pc()
           << " target=0x" << result.dispatch_target()
           << " return=0x" << result.dispatch_return() << std::dec
           << " matched=" << result.matched_dispatches() << '\n';
    if (result.restoration_pending())
      throw std::runtime_error("retry %object stop before detaching");
    return true;
  }
  case K::module_index:
  case K::module_use:
  case K::module_types:
  case K::module_symbols:
  case K::module_show:
  case K::module_emit:
    module_command(command);
    return true;
  case K::modules: {
    if (!command.has("--watch") && !command.has("--elf")) {
      const auto filter = command.option("--filter");
      if (!command.has("--details")) {
        for (const auto &module : modules(filter))
          out_ << module << '\n';
      } else {
        const auto response = module_snapshot(true);
        out_ << "mapping=" << response.mapping_token() << '\n';
        for (const auto &entry : response.mappings()) {
          if (entry.path().find(filter) == std::string::npos)
            continue;
          out_ << "0x" << std::hex << entry.begin_address() << "-0x"
               << entry.end_address() << " offset=0x" << entry.file_offset()
               << std::dec << " device=" << entry.device() << " inode="
               << entry.inode() << " build_id="
               << (entry.build_id().empty() ? "unavailable" : entry.build_id())
               << " " << std::quoted(printable_proc_text(entry.path())) << '\n';
        }
      }
      return true;
    }
    require_session(selected_);
    api::ListModulesRequest request;
    request.set_session_id(selected_.id);
    request.set_include_mappings(command.has("--watch"));
    request.set_elf_path(command.option("--elf"));
    const auto modules = [&] { return unary<api::ListModulesResponse>(
        [&](auto &c, auto &r) { return stub_->ListModules(&c, request, &r); }); };
    const auto response = modules();
    if (command.has("--watch")) {
      const auto indexed = [](const api::ListModulesResponse &snapshot) {
        std::map<std::string, api::ModuleMapping> entries;
        for (const auto &mapping : snapshot.mappings())
          entries.emplace(mapping.SerializeAsString(), mapping);
        return entries;
      };
      if (response.mapping_token().empty())
        throw std::runtime_error("server does not support mapped module snapshots");
      auto before = indexed(response);
      const auto deadline = std::chrono::steady_clock::now() +
          std::chrono::seconds(command.number("--timeout", 5));
      const auto limit = command.number("--count", 16);
      std::uint64_t count = 0;
      out_ << "module watch ready\n" << std::flush;
      const auto report = [&](const auto &from, const auto &to, const char *kind) {
        for (const auto &[key, mapping] : from) {
          if (count == limit)
            break;
          if (to.count(key))
            continue;
          out_ << "module " << kind << " address=0x" << std::hex << mapping.begin_address()
               << std::dec << " " << std::quoted(printable_proc_text(mapping.path())) << '\n'
               << std::flush;
          ++count;
        }
      };
      while (!interrupted.load() && count < limit && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (interrupted.load() || std::chrono::steady_clock::now() >= deadline)
          break;
        auto after = indexed(modules());
        report(before, after, "unloaded");
        report(after, before, "loaded");
        before = std::move(after);
      }
      out_ << "module watch complete changes=" << count << '\n';
    } else {
      if (response.elf_entries().empty())
        throw std::runtime_error("server did not return an ELF view");
      for (const auto &entry : response.elf_entries())
        out_ << "elf " << api::ModuleElfEntry::Kind_Name(entry.kind())
             << " address=0x" << std::hex << entry.elf_address() << std::dec
             << " size=" << entry.size() << ' '
             << std::quoted(printable_proc_text(entry.name())) << '\n';
    }
    return true;
  }
  case K::memory_maps: {
    require_session(selected_);
    api::ListMemoryMappingsRequest request;
    request.set_session_id(selected_.id);
    const auto response = unary<api::ListMemoryMappingsResponse>(
        [&](auto &c, auto &r) { return stub_->ListMemoryMappings(&c, request, &r); },
        settings_.timeout_seconds);
    out_ << "memory mapping=" << response.mapping_token() << '\n';
    for (const auto &entry : response.mappings()) {
      out_ << "0x" << std::hex << entry.begin_address() << "-0x"
           << entry.end_address() << ' ' << entry.permissions()
           << " offset=0x" << entry.file_offset() << std::dec
           << " device=" << entry.device() << " inode=" << entry.inode()
           << ' ' << std::quoted(printable_proc_text(entry.path())) << '\n';
    }
    out_ << "memory mappings=" << response.mappings_size() << '\n';
    return true;
  }
  case K::instructions_start: {
    require_session(selected_);
    if (!server_.running())
      throw std::runtime_error("instruction tracing requires the REPL's owned local server");
    api::StartInstructionTraceRequest request;
    request.set_session_id(selected_.id);
    request.set_mapping_token(command.option("--mapping"));
    request.set_tid(command.number("--tid", 0));
    request.set_address(address_number(command.option("--address")));
    request.set_size(command.number("--size", 0));
    request.set_max_records(command.number("--count", 256));
    request.set_timeout_seconds(command.number("--timeout", 5));
    request.set_registers(command.has("--registers"));
    request.set_discover_calls(command.has("--discover"));
    request.set_callback_library(command.option("--callback-library"));
    if (command.has("--memory-address")) {
      request.set_memory_address(address_number(command.option("--memory-address")));
      request.set_memory_size(command.number("--memory-size", 0));
    }
    const auto result = unary<api::InstructionTrace>(
        [&](auto &c, auto &r) { return stub_->StartInstructionTrace(&c, request, &r); },
        settings_.timeout_seconds);
    out_ << "instructions started tid=" << result.tid() << " address=0x"
         << std::hex << result.address() << std::dec << " size=" << result.size()
         << " count-limit=" << request.max_records()
         << " timeout=" << request.timeout_seconds() << '\n';
    return true;
  }
  case K::page_monitor_start:
  case K::page_monitor_stop: {
    if (!server_.running() || endpoint_ != server_.endpoint())
      throw std::runtime_error("page monitoring requires the REPL's owned local server");
    require_idle_target(selected_);
    require_session(selected_);
    if (command.kind == K::page_monitor_start) {
      api::StartPageMonitorRequest request;
      request.set_session_id(selected_.id);
      request.set_mapping_token(command.option("--mapping"));
      request.set_tid(unsigned_number(command.option("--tid"), "monitor TID", INT32_MAX));
      request.set_address(address_number(command.option("--address")));
      request.set_size(unsigned_number(command.option("--size"), "monitor size", UINT32_MAX));
      request.set_timeout_seconds(command.number("--timeout", 5));
      const auto result = unary<api::PageMonitorResult>(
          [&](auto &c, auto &r) { return stub_->StartPageMonitor(&c, request, &r); },
          settings_.timeout_seconds);
      out_ << "page monitor started tid=" << result.tid() << '\n' << std::flush;
    } else {
      api::StopPageMonitorRequest request;
      request.set_session_id(selected_.id);
      const auto result = unary<api::PageMonitorResult>(
          [&](auto &c, auto &r) { return stub_->StopPageMonitor(&c, request, &r); },
          settings_.timeout_seconds);
      for (const auto &access : result.accesses())
        out_ << "page " << (access.write() ? "write" : "read") << " address=0x"
             << std::hex << access.address() << " pc=0x" << access.pc() << std::dec << '\n';
      out_ << "page monitor stopped count=" << result.accesses_size()
           << " expired=" << (result.expired() ? "true" : "false") << '\n';
    }
    return true;
  }
  case K::instructions_replay:
  case K::instructions_stop: {
    constexpr std::uint64_t magic = 0x3145434152545443ULL; // CTTRACE1
    constexpr int max_bytes = INT32_MAX; // Protobuf CodedInputStream uses signed int sizes.
    api::InstructionRecording recording;
    if (command.kind == K::instructions_replay) {
      const int fd = ::open(args.at(0).c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
      if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "open instruction recording");
      google::protobuf::io::FileInputStream input(fd);
      input.SetCloseOnDelete(true);
      struct stat status {};
      if (::fstat(fd, &status) < 0 || !S_ISREG(status.st_mode) || status.st_size <= 0 ||
          static_cast<std::uint64_t>(status.st_size) > max_bytes)
        throw std::invalid_argument("instruction recording must be a regular file within the Protobuf size range");
      google::protobuf::io::CodedInputStream bytes(&input);
      bytes.SetTotalBytesLimit(max_bytes);
      const auto end = bytes.PushLimit(static_cast<int>(status.st_size));
      if (!recording.ParseFromCodedStream(&bytes) || !bytes.ConsumedEntireMessage() ||
          bytes.BytesUntilLimit() != 0)
        throw std::invalid_argument("invalid instruction recording");
      bytes.PopLimit(end);
      if (recording.magic() != magic || recording.version() != 1 || !recording.has_trace())
        throw std::invalid_argument("unsupported instruction recording format");
    } else {
      require_session(selected_);
      if (!server_.running())
        throw std::runtime_error("instruction tracing requires the REPL's owned local server");
      api::StopInstructionTraceRequest request;
      request.set_session_id(selected_.id);
      *recording.mutable_trace() = unary<api::InstructionTrace>(
          [&](auto &c, auto &r) { return stub_->StopInstructionTrace(&c, request, &r); },
          settings_.timeout_seconds);
    }
    const auto &result = recording.trace();
    if (!result.tid() || !result.address() || !result.size() ||
        result.size() > TRACER_INSTRUCTION_MAX_BYTES ||
        result.reason() < api::InstructionTrace::STOPPED || result.reason() > api::InstructionTrace::TIMEOUT ||
        result.pcs_size() > TRACER_INSTRUCTION_MAX_RECORDS ||
        (result.discover_calls() ? result.call_targets_size() != result.pcs_size() || result.details_size()
                                 : result.call_targets_size() != 0) ||
        (result.details_size() && result.details_size() != result.pcs_size()))
      throw std::runtime_error("invalid instruction capture response");
    for (const auto pc : result.pcs())
      if (pc < result.address() || pc - result.address() >= result.size())
        throw std::runtime_error("instruction capture PC outside its range");
    for (const auto &detail : result.details())
      if ((detail.registers_size() && detail.registers_size() != TRACER_INSTRUCTION_REGISTER_COUNT) ||
          (detail.memory_size() && (detail.memory_size() > 8 || detail.memory_access() < 1 ||
                                    detail.memory_access() > 3)))
        throw std::runtime_error("invalid instruction capture detail");
    if (command.has("--save")) {
      recording.set_magic(magic);
      recording.set_version(1);
      const auto path = command.option("--save");
      if (recording.ByteSizeLong() > max_bytes)
        throw std::runtime_error("instruction recording exceeds the Protobuf size range");
      const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "create instruction recording");
      const bool written = recording.SerializeToFileDescriptor(fd);
      const bool closed = ::close(fd) == 0;
      if (!written || !closed) {
        ::unlink(path.c_str());
        throw std::runtime_error("could not write instruction recording");
      }
    }
    constexpr const char *registers[] = {
        "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp",
        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    static_assert(std::size(registers) == TRACER_INSTRUCTION_REGISTER_COUNT);
    std::map<std::uint64_t, unsigned> targets;
    for (int i = 0; i < result.pcs_size(); ++i) {
      if (result.discover_calls()) {
        const auto target = result.call_targets(i);
        ++targets[target];
        out_ << "call pc=0x" << std::hex << result.pcs(i) << " target=0x" << target << std::dec << '\n';
        continue;
      }
      out_ << "instruction pc=0x" << std::hex << result.pcs(i);
      if (result.details_size()) {
        const auto &detail = result.details(i);
        for (int j = 0; j < detail.registers_size(); ++j)
          out_ << ' ' << registers[j] << "=0x" << detail.registers(j);
        if (detail.has_callback_value())
          out_ << " callback=0x" << detail.callback_value();
        if (detail.memory_size()) {
          out_ << " memory=0x" << detail.memory_address() << std::dec
               << " size=" << detail.memory_size() << " access="
               << (detail.memory_access() == TRACER_INSTRUCTION_MEMORY_READ ? "read" :
                   detail.memory_access() == TRACER_INSTRUCTION_MEMORY_WRITE ? "write" : "read-write");
        }
      }
      out_ << std::dec << '\n';
    }
    for (const auto &[target, count] : targets)
      out_ << "discovered target=0x" << std::hex << target << std::dec << " calls=" << count << '\n';
    out_ << "instructions stopped tid=" << result.tid() << " count=" << result.pcs_size()
         << " reason=" << api::InstructionTrace::Reason_Name(result.reason())
         << " truncated=" << (result.reason() == api::InstructionTrace::LIMIT ? "true" : "false")
         << '\n';
    return true;
  }
  case K::memory_read: {
    require_session(selected_);
    api::ReadMemoryRequest request;
    request.set_session_id(selected_.id);
    request.set_mapping_token(command.option("--mapping"));
    request.set_address(address_number(args.at(0)));
    const auto type = command.option("--type");
    const auto size = command.has("--type")
        ? memory_scalar_size(type)
        : unsigned_number(command.option("--count"), "memory read size", 65536);
    request.set_size(static_cast<std::uint32_t>(size));
    const auto response = unary<api::ReadMemoryResponse>(
        [&](auto &c, auto &r) { return stub_->ReadMemory(&c, request, &r); },
        settings_.timeout_seconds);
    if (response.address() != request.address() || response.data().size() != size)
      throw std::runtime_error("invalid memory read response");
    if (command.has("--type"))
      print_memory_scalar(out_, request.address(), response.data(), type);
    else
      print_memory_dump(out_, request.address(), response.data());
    return true;
  }
  case K::library_load:
  case K::memory_allocate:
  case K::memory_free: {
    if (!server_.running() || endpoint_ != server_.endpoint())
      throw std::runtime_error("target mutation requires the REPL's owned local server");
    require_idle_target(selected_);
    require_session(selected_);
    if (command.kind == K::library_load) {
      api::LoadTargetLibraryRequest request;
      request.set_session_id(selected_.id);
      request.set_path(std::filesystem::absolute(args.at(0)).string());
      const auto result = unary<api::TargetLibrary>(
          [&](auto &c, auto &r) { return stub_->LoadTargetLibrary(&c, request, &r); },
          settings_.timeout_seconds);
      out_ << "library loaded path=" << result.path() << " lifetime=target-process\n";
      return true;
    }
    api::MemoryAllocation result;
    if (command.kind == K::memory_allocate) {
      api::AllocateMemoryRequest request;
      request.set_session_id(selected_.id);
      request.set_size(unsigned_number(args.at(0), "allocation size", 1048576));
      result = unary<api::MemoryAllocation>(
          [&](auto &c, auto &r) { return stub_->AllocateMemory(&c, request, &r); },
          settings_.timeout_seconds);
    } else {
      api::FreeMemoryRequest request;
      request.set_session_id(selected_.id);
      request.set_allocation_id(unsigned_number(args.at(0), "allocation ID"));
      result = unary<api::MemoryAllocation>(
          [&](auto &c, auto &r) { return stub_->FreeMemory(&c, request, &r); },
          settings_.timeout_seconds);
    }
    out_ << "memory allocation=" << result.id() << " address=0x" << std::hex
         << result.address() << std::dec << " size=" << result.size()
         << " freed=" << (result.freed() ? "true" : "false") << '\n';
    return true;
  }
  case K::memory_write:
  case K::memory_patch:
  case K::memory_import_hook:
  case K::memory_restore: {
    if (!server_.running() || endpoint_ != server_.endpoint())
      throw std::runtime_error("memory mutation requires the REPL's owned local server");
    require_idle_target(selected_);
    require_session(selected_);
    api::MemoryPatch response;
    if (command.kind == K::memory_restore) {
      api::RestoreMemoryPatchRequest request;
      request.set_session_id(selected_.id);
      request.set_patch_id(unsigned_number(args.at(0), "patch ID"));
      response = unary<api::MemoryPatch>(
          [&](auto &c, auto &r) { return stub_->RestoreMemoryPatch(&c, request, &r); },
          settings_.timeout_seconds);
    } else {
      api::ApplyMemoryPatchRequest request;
      request.set_session_id(selected_.id);
      request.set_mapping_token(command.option("--mapping"));
      request.set_module(command.option("--module"));
      if (command.kind == K::memory_import_hook) {
        auto *hook = request.mutable_import_slot();
        hook->set_symbol(command.option("--symbol"));
        hook->set_abi(command.option("--abi"));
        hook->set_expected_target(address_number(command.option("--original")));
        hook->set_replacement_target(address_number(command.option("--address")));
      } else {
        const auto bytes = [&](const char *option) {
          auto [value, mask] = parse_memory_pattern(command.option(option));
          if (mask.find_first_not_of(static_cast<char>(0xff)) != std::string::npos)
            throw std::invalid_argument("memory patch bytes cannot use wildcards or masks");
          return value;
        };
        if (command.kind == K::memory_write) {
          auto *patch = request.mutable_writable();
          patch->set_address(address_number(args.at(0)));
          patch->set_expected(bytes("--expect"));
          patch->set_replacement(bytes("--replace"));
        } else {
          auto *patch = request.mutable_executable();
          patch->set_elf_address(address_number(command.option("--elf-address")));
          patch->set_expected(bytes("--expect"));
          patch->set_replacement(bytes("--replace"));
        }
      }
      response = unary<api::MemoryPatch>(
          [&](auto &c, auto &r) { return stub_->ApplyMemoryPatch(&c, request, &r); },
          settings_.timeout_seconds);
    }
    out_ << "memory patch=" << response.id() << " address=0x" << std::hex << response.address()
         << std::dec << " size=" << response.size()
         << " restored=" << (response.restored() ? "true" : "false") << '\n';
    return true;
  }
  case K::memory_scan: {
    require_session(selected_);
    api::ScanMemoryRequest request;
    request.set_session_id(selected_.id);
    request.set_mapping_token(command.option("--mapping"));
    request.set_address(address_number(args.at(0)));
    request.set_size(static_cast<std::uint32_t>(
        unsigned_number(command.option("--count"), "memory scan size", 1048576)));
    auto [pattern, mask] = parse_memory_pattern(command.option("--pattern"));
    request.set_pattern(std::move(pattern));
    request.set_mask(std::move(mask));
    if (command.has("--limit")) {
      const auto limit = unsigned_number(command.option("--limit"), "memory scan match limit", 1024);
      if (!limit)
        throw std::invalid_argument("memory scan match limit must be positive");
      request.set_max_matches(static_cast<std::uint32_t>(limit));
    }
    const auto response = unary<api::ScanMemoryResponse>(
        [&](auto &c, auto &r) {
          Cancellation cancellation(c);
          return stub_->ScanMemory(&c, request, &r);
        },
        settings_.timeout_seconds);
    for (const auto address : response.addresses())
      out_ << "match=0x" << std::hex << address << std::dec << '\n';
    out_ << "memory scan matches=" << response.addresses_size()
         << " truncated=" << (response.truncated() ? "true" : "false") << '\n';
    return true;
  }
  case K::probe_entry: {
    require_session(selected_);
    api::PreviewFunctionEntryRequest request;
    request.set_session_id(selected_.id);
    request.set_mapping_token(command.option("--mapping"));
    request.set_module(probe_module(command, command.has("--elf-address")));
    if (command.has("--elf-address")) {
      request.set_elf_address(address_number(command.option("--elf-address")));
      request.set_abi(command.option("--abi"));
    } else {
      request.set_selector(args.at(0));
    }
    const auto response = unary<api::PreviewFunctionEntryResponse>(
        [&](auto &c, auto &r) {
          Cancellation cancellation(c);
          return stub_->PreviewFunctionEntry(&c, request, &r);
        },
        settings_.timeout_seconds);
    out_ << "entry=0x" << std::hex << response.runtime_address()
         << " elf=0x" << response.elf_address() << std::dec
         << " module=" << std::quoted(printable_proc_text(response.module()))
         << " boundary=" << api::PreviewFunctionEntryResponse::Boundary_Name(response.boundary())
         << " abi=" << response.abi() << " function_size=" << response.function_size()
         << " verified_bytes=" << response.entry_bytes().size();
    if (!response.selector().empty())
      out_ << " selector=" << std::quoted(printable_proc_text(response.selector()));
    out_ << '\n';
    for (const auto &instruction : response.instructions()) {
      std::ostringstream line;
      line << "0x" << std::hex << instruction.address() << "  ";
      for (const unsigned char byte : instruction.encoding())
        line << std::setfill('0') << std::setw(2) << static_cast<unsigned>(byte) << ' ';
      line << std::dec << ' ' << instruction.assembly();
      if (instruction.flow() != api::EntryInstruction::ORDINARY) {
        line << " flow=" << api::EntryInstruction::Flow_Name(instruction.flow());
        if (instruction.has_target_address())
          line << " target=0x" << std::hex << instruction.target_address() << std::dec;
        else
          line << " target=unresolved";
      }
      if (instruction.falls_through())
        line << " next=0x" << std::hex << instruction.address() + instruction.encoding().size();
      out_ << line.str() << '\n';
    }
    if (response.decode_failed())
      out_ << "disassembly incomplete within verified window\n";
    if (response.patch_size())
      out_ << "patch_size=" << response.patch_size() << " relocation=copy\n";
    else
      out_ << "patch_size=0 reason="
           << std::quoted(printable_proc_text(response.patch_diagnostic())) << '\n';
    return true;
  }
  case K::threads: {
    require_session(selected_);
    api::ListThreadsRequest request;
    request.set_session_id(selected_.id);
    const auto response = unary<api::ListThreadsResponse>(
        [&](auto &c, auto &r) { return stub_->ListThreads(&c, request, &r); });
    for (const auto &thread : response.threads())
      out_ << "tid=" << thread.tid() << " start=" << thread.start_time()
           << " name=" << std::quoted(printable_proc_text(thread.name())) << '\n';
    return true;
  }
  case K::symbols: {
    require_session(selected_);
    api::ListSymbolsRequest request;
    request.set_session_id(selected_.id);
    request.set_query(command.option("--filter"));
    request.set_module(command.option("--module"));
    request.set_page_size(static_cast<unsigned>(
        unsigned_number(command.option("--limit", "0"), "limit", UINT32_MAX)));
    request.set_page_token(command.option("--page"));
    request.set_mapping_token(command.option("--mapping"));
    request.set_include_addresses(command.has("--addresses"));
    if (command.has("--address"))
      request.set_address(address_number(command.option("--address")));
    const auto response = unary<api::ListSymbolsResponse>(
        [&](auto &c, auto &r) { return stub_->ListSymbols(&c, request, &r); });
    const bool addresses = request.include_addresses() || request.address();
    if (addresses) {
      if (response.mapping_token().empty())
        throw std::runtime_error("server does not support symbol address lookup");
      out_ << "mapping=" << response.mapping_token() << '\n';
    }
    for (const auto &symbol : response.symbols()) {
      out_ << symbol.selector() << " [" << symbol.module_path() << "]";
      if (symbol.runtime_address())
        out_ << " address=0x" << std::hex << symbol.runtime_address()
             << " elf=0x" << symbol.elf_address() << std::dec;
      else if (addresses)
        out_ << " address=unavailable";
      out_ << '\n';
    }
    if (!response.next_page_token().empty()) {
      out_ << "next_page=" << response.next_page_token() << '\n';
    }
    return true;
  }
  case K::prepare:
    prepare(args.at(0), command);
    return true;
  case K::resolve:
    out_ << resolve(args.at(0), command).DebugString();
    return true;
  case K::inject: {
    constexpr auto observer = R"cpp(
template <> class Interceptor<tracer::ResolvedSignature> {
public:
  void pre(const Call &) {}
  void post(const Call &) {}
};
)cpp";
    const auto source = command.has("--callback")
                            ? read_source(probe_path(command, command.option("--callback")))
                            : observer;
    inject(selected_, args.at(0), source, command);
    return true;
  }
  case K::validate:
  case K::draft_validate: {
    require_idle_target(selected_);
    const bool override_arguments = command.has("--allow-arg-overrides");
    const bool override_result = command.has("--allow-result-override");
    const bool replacement = command.has("--allow-replacement");
    const bool call_original = command.has("--allow-call-original");
    require_session(selected_, override_arguments || override_result || replacement || call_original);
    const bool named = command.kind == K::draft_validate;
    const auto selector = named ? command.option("--target") : args.at(0);
    api::ResolveProbeRequest resolution;
    resolution_options(resolution, command, settings_);
    api::ValidateProbeRequest request;
    request.set_session_id(selected_.id);
    request.set_selector(selector);
    request.set_allow_argument_overrides(override_arguments);
    request.set_allow_result_override(override_result);
    request.set_allow_replacement(replacement);
    request.set_allow_call_original(call_original);
    request.set_trace_exceptions(command.has("--trace-exceptions"));
    request.set_reclaimable(command.has("--reclaimable"));
    const auto callback = probe_path(command, command.option("--callback"));
    request.set_callback_source(named ? drafts_.at(args.at(0)) : read_source(callback));
    *request.mutable_include_headers() = resolution.include_headers();
    *request.mutable_standard_headers() = resolution.standard_headers();
    *request.mutable_compile_options() = resolution.compile_options();
    *request.mutable_extra_compile_arguments() = resolution.extra_compile_arguments();
    request.set_module(resolution.module());
    request.set_compilation_database(resolution.compilation_database());
    request.set_translation_unit(resolution.translation_unit());
    const auto prepared = prepared_options(request, command, prepared_packages_, out_);
    const auto validate = [&] { return unary<api::ValidationReport>(
        [&](auto &c, auto &r) { return stub_->ValidateProbe(&c, request, &r); },
        settings_.timeout_seconds); };
    api::ValidationReport response;
    try {
      response = validate();
      if (prepared != PreparedMode::off && !response.prepared_used())
        throw std::runtime_error("server does not support prepared validation");
    } catch (const std::exception &error) {
      if (prepared != PreparedMode::prefer ||
          (!request.compilation_database().empty() && request.include_headers().empty()))
        throw;
      out_ << "prepared validation rejected; falling back to DWARF: " << error.what() << '\n';
      request.clear_prepared();
      request.set_selector(selector);
      response = validate();
    }
    out_ << response.DebugString();
    if (!response.success()) {
      throw std::runtime_error("interceptor validation failed");
    }
    if (!request.extra_compile_arguments().empty() &&
        !response.extra_compile_arguments_applied())
      throw std::runtime_error("server and agent do not support extra compiler arguments");
    return true;
  }
  case K::agent_plugin_load:
  case K::agent_plugin_reload:
  case K::agent_plugin_run: {
    require_session(selected_);
    using Request = api::AgentPluginRequest;
    const bool run = command.kind == K::agent_plugin_run;
    const bool load = command.kind == K::agent_plugin_load;
    const auto id = load ? command.option("--as") : args.at(0);
    Request request;
    request.set_session_id(selected_.id);
    request.set_plugin_id(id);
    request.set_operation(run ? Request::RUN : load ? Request::LOAD : Request::RELOAD);
    if (run)
      request.set_command(args.at(1));
    else {
      const auto path_index = load ? 0u : 1u;
      const bool has_path = path_index < args.size();
      const auto path = has_path ? args[path_index] : std::string{};
      if (has_path && path.empty())
        throw std::invalid_argument("agent plugin source path is empty");
      if (prepare_agent)
        prepare_agent(request, path);
      else if (has_path)
        request.set_source(read_source(path));
      else
        throw std::invalid_argument("agent plugin reload requires FILE or an installed package");
    }
    agent_plugin(request);
    return true;
  }
  case K::probe_reload: {
    require_idle_target(selected_);
    require_session(selected_);
    api::ReloadProbeRequest request;
    request.set_session_id(selected_.id);
    request.set_probe_id(unsigned_number(args.at(0), "probe ID"));
    const auto reload = [&](const std::string &source) {
      request.set_callback_source(source);
      const auto response = unary<api::ReloadProbeResponse>(
        [&](auto &c, auto &r) {
          Cancellation cancellation(c);
          return stub_->ReloadProbe(&c, request, &r);
        },
        settings_.timeout_seconds);
      out_ << "reloaded probe=" << response.probe().id()
           << " replaces=" << response.probe().replaces_probe_id()
           << " retained_limit=" << (response.retained_limit()
                                        ? std::to_string(response.retained_limit())
                                        : "unlimited");
      if (response.has_agent_retained())
        out_ << " agent_retained=" << response.agent_retained();
      else
        out_ << " agent_retained=unknown";
      out_ << '\n' << std::flush;
      request.set_probe_id(response.probe().id());
    };
    const auto path = probe_path(command, command.option("--callback"));
    if (!command.has("--watch")) {
      reload(read_source(path));
      return true;
    }
    auto previous = read_source(path);
    auto candidate = previous;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::seconds(command.number("--timeout", 15));
    const auto limit = command.number("--count", 16);
    std::uint64_t count = 0;
    out_ << "probe watch ready probe=" << request.probe_id() << '\n' << std::flush;
    while (!interrupted.load() && count < limit && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      if (interrupted.load() || std::chrono::steady_clock::now() >= deadline)
        break;
      try {
        auto source = read_source(path);
        if (source != candidate) {
          candidate = std::move(source);
          continue;
        }
      } catch (const std::exception &) {
        candidate = previous;
        continue; // An editor may briefly remove the file during a save.
      }
      if (candidate == previous)
        continue;
      previous = candidate;
      try {
        reload(candidate);
      } catch (const std::exception &error) {
        out_ << "probe watch rejected: " << error.what() << '\n' << std::flush;
      }
      ++count;
    }
    out_ << "probe watch complete changes=" << count << " probe=" << request.probe_id() << '\n';
    return true;
  }
  case K::remove: {
    require_idle_target(selected_);
    require_session(selected_);
    api::RemoveProbeRequest request;
    request.set_session_id(selected_.id);
    request.set_probe_id(unsigned_number(args.at(0), "probe ID"));
    const auto response = unary<api::Probe>(
        [&](auto &c, auto &r) { return stub_->RemoveProbe(&c, request, &r); },
        settings_.timeout_seconds);
    out_ << "removed probe=" << response.id() << " restored="
         << (response.original_bytes_restored() ? "true" : "false")
         << (response.reclaimed() ? " reclaimed=true" : "") << '\n';
    if (!response.original_bytes_restored() && !response.superseded_by_probe_id()) {
      throw std::runtime_error("probe restoration incomplete");
    }
    return true;
  }
  case K::draft_load:
    draft(command.option("--as"), read_source(args.at(0)));
    out_ << "draft=" << command.option("--as") << '\n';
    return true;
  case K::draft_show:
    out_ << drafts_.at(args.at(0)) << '\n';
    return true;
  case K::draft_upload:
    inject(selected_, command.option("--target"), drafts_.at(args.at(0)),
           command);
    return true;
  case K::events:
    watch(command, true);
    return true;
  case K::collect:
    watch(command, false);
    return true;
  case K::record:
    watch(command, false, args.at(0));
    return true;
  case K::event_list: {
    const auto &b = buffer(args.at(0));
    std::size_t n = 0;
    const auto limit = command.number("--limit", 20);
    for (const auto &event : b.events()) {
      if (limit && n >= limit) {
        break;
      }
      out_ << n++ << " " << event_summary(event->message) << '\n';
    }
    return true;
  }
  case K::event_show: {
    auto b = batch(args.at(0));
    const auto index = command.number("--index", 0);
    if (index >= b.size())
      throw std::out_of_range("event index is outside the retained collection");
    print(b.at(index));
    return true;
  }
  case K::event_diff: {
    const auto &events = buffer(args.at(0)).events();
    const auto pre = command.number("--pre", 0);
    const auto post = command.number("--post", 0);
    if (pre >= events.size() || post >= events.size())
      throw std::out_of_range("event index is outside the retained collection");
    const auto keys = command.options.find("--key");
    print_receiver_delta(events[pre]->message, events[post]->message,
        keys == command.options.end() ? std::vector<std::string>{} : keys->second, out_);
    return true;
  }
  case K::event_stack: {
    const auto &events = buffer(args.at(0)).events();
    const auto index = command.number("--index", 0);
    if (index >= events.size())
      throw std::out_of_range("event index is outside the retained collection");
    print_event_stack(events[index]->message, out_);
    out_ << std::flush;
    return true;
  }
  case K::event_calls:
  case K::event_stats:
    event_statistics(buffer(args.at(0)), out_, command.kind == K::event_calls);
    return true;
  case K::event_clear:
    if (!batches_.erase(args.at(0))) {
      throw std::runtime_error("unknown collection");
    }
    return true;
  case K::event_open: {
    const auto name = command.option("--as");
    if (batches_.count(name)) {
      throw std::runtime_error("collection already exists: " + name +
                               "; choose a new name or use %events clear NAME");
    }
    EventQuery query;
    const auto callback_errors = command.option("--callback-errors", "include");
    if (callback_errors == "exclude")
      query.callback_errors = CallbackErrorFilter::exclude;
    else if (callback_errors == "only")
      query.callback_errors = CallbackErrorFilter::only;
    else if (callback_errors != "include")
      throw std::invalid_argument(
          "--callback-errors must be include, exclude, or only");
    auto loaded = read_recording(args.at(0), query);
    out_ << "opened events=" << loaded.received
         << " retained=" << loaded.events().size()
         << " evicted=" << loaded.evicted << '\n';
    batches_.emplace(name, std::move(loaded));
    return true;
  }
  case K::event_export:
    export_json(buffer(args.at(0)), command.option("--output"));
    return true;
  case K::processes:
    ensure_connected();
    for (const auto &p : processes(command.option("--filter"))) {
      out_ << p.pid << " start=" << p.start_time << " exe="
           << std::quoted(printable_proc_text(p.executable)) << " "
           << printable_proc_text(p.command) << '\n';
    }
    return true;
  case K::help:
  case K::cpp_load:
  case K::edit:
  case K::cpp_reset:
  case K::cpp_import:
  case K::cpp_options:
  case K::cpp_generate:
  case K::plugin_load:
  case K::plugin_enable:
  case K::plugin_disable:
  case K::plugin_reload:
  case K::plugin_list:
  case K::plugin_run:
  case K::plugin_commands:
  case K::shell:
  case K::complete:
  case K::type:
  case K::draft_edit:
    throw std::logic_error("command requires the interactive driver");
  }
  throw std::logic_error("unhandled command");
}

void Controller::shutdown() {
  stop_background();
  std::string failures;
  for (auto it = owned_targets_.begin(); it != owned_targets_.end();) {
    try {
      it->second.process->terminate();
      pending_attaches_.erase(it->first);
      it = owned_targets_.erase(it);
    } catch (const std::exception &e) {
      failures += "pid=" + std::to_string(it->first) + ": " + e.what() + "\n";
      ++it;
    }
  }
  for (const auto &id : std::vector<std::string>(owned_sessions_.begin(),
                                                 owned_sessions_.end())) {
    try {
      detach({id, 0, connection_});
    } catch (const std::exception &e) {
      failures += "session=" + id + ": " + e.what() + "\n";
    }
  }
  if (server_.pid() >= 0) {
    try {
      stop_owned_server();
    } catch (const std::exception &e) {
      failures += e.what();
    }
  }
  if (!pending_attaches_.empty())
    failures += "uncertain attach: " + reconcile_attaches() + "\n";
  if (!failures.empty()) {
    throw std::runtime_error("cleanup requires recovery at " + endpoint_ +
                             "\n" + failures);
  }
}

Facade::Facade(Controller &controller) : controller_(&controller) {}

const SessionHandle &Facade::selected_session() const {
  return controller_->selected_session();
}

SessionHandle Facade::attach(std::uint32_t pid) {
  return controller_->attach(pid);
}

ModuleList Facade::modules(const std::string &filter) {
  return controller_->modules(filter);
}

ModuleInfo Facade::module_info(const std::string &name) {
  return controller_->module_info(name);
}

::tracer_module::ModuleIndex Facade::module_index(const ::tracer_module::ModuleSource &source,
    const std::filesystem::path &output, const ::tracer_module::ModuleIndexOptions &options) {
  return controller_->build_module_index(source, output, options);
}

::tracer_module::ModuleIndex Facade::open_module_index(const std::filesystem::path &path) {
  return controller_->open_module_index(path);
}

void Facade::prepare(const std::string &selector, const std::string &header,
                     const std::string &output, const std::string &compdb,
                     const std::string &translation_unit) {
  prepare(selector, header, compdb, translation_unit, {}, output);
}

void Facade::prepare(const std::string &selector, const std::string &header,
                     const std::string &compdb, const std::string &translation_unit,
                     const std::string &module, const std::string &output) {
  prepare(selector, std::vector<std::string>{header}, compdb, translation_unit,
          module, output);
}

void Facade::prepare(const std::string &selector,
                     const std::vector<std::string> &headers,
                     const std::string &output, const std::string &compdb,
                     const std::string &translation_unit) {
  prepare(selector, headers, compdb, translation_unit, {}, output);
}

void Facade::prepare(const std::string &selector,
                     const std::vector<std::string> &headers,
                     const std::string &compdb, const std::string &translation_unit,
                     const std::string &module, const std::string &output) {
  if (headers.empty() ||
      std::any_of(headers.begin(), headers.end(), [](const auto &header) {
        return header.empty() || header.find('\0') != std::string::npos;
      }))
    throw std::invalid_argument("preparation requires nonempty header paths");
  Command options;
  options.options = {{"--include", headers}, {"--output", {output}}};
  if (!compdb.empty()) options.options["--compdb"] = {compdb};
  if (!translation_unit.empty()) options.options["--translation-unit"] = {translation_unit};
  if (!module.empty()) options.options["--module"] = {module};
  controller_->prepare(selector, options);
}

void Facade::prepare(const std::string &selector,
                     std::initializer_list<std::string> headers,
                     const std::string &output, const std::string &compdb,
                     const std::string &translation_unit) {
  prepare(selector, std::vector<std::string>(headers), output, compdb,
          translation_unit);
}

void Facade::prepare(const std::string &selector,
                     std::initializer_list<std::string> headers,
                     const std::string &compdb, const std::string &translation_unit,
                     const std::string &module, const std::string &output) {
  prepare(selector, std::vector<std::string>(headers), compdb, translation_unit,
          module, output);
}

void Facade::detach(const SessionHandle &session) {
  controller_->detach(session);
}

std::uint64_t Facade::inject(const SessionHandle &session,
                             const std::string &selector,
                             const std::string &file) {
  Command options;
  options.options["--callback"] = {file};
  return controller_->inject(session, selector, read_source(file), options);
}

Collection Facade::collect(const SessionHandle &session, std::uint64_t count,
                           unsigned timeout) {
  return controller_->collect(session, count, timeout);
}

EventRange Facade::events(const SessionHandle& session, std::uint64_t count, unsigned timeout) {
  return controller_->events(session, count, timeout);
}

EventRange Facade::events_async(const SessionHandle& session, std::uint64_t count,
                                unsigned timeout) {
  return controller_->events_async(session, count, timeout);
}

RecordResult Facade::record(const std::string &path, const RecordOptions &options) {
  return controller_->record(path, options);
}

Collection Facade::replay(const std::string &path, const EventQuery &query) const {
  return controller_->replay(path, query);
}

Collection Facade::batch(const std::string &name) const {
  return controller_->batch(name);
}

std::uint64_t Facade::inject(const SessionHandle &session,
                            const std::string &selector, const std::string &file,
                            const std::string &prepared, const std::string &mode) {
  Command options;
  options.options = {{"--prepared", {prepared}}, {"--prepared-mode", {mode}},
                     {"--callback", {file}}};
  return controller_->inject(session, selector, read_source(file), options);
}

void Facade::print(const Event &event) const { controller_->print(event); }
void Facade::print(const Collection &collection) const {
  controller_->print(collection);
}
} // namespace tracer_repl
