#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace tracer_repl {
enum class CommandKind {
  server_start,
  server_connect,
  server_status,
  server_stop,
  attach,
  launch,
  children,
  resume,
  terminate,
  target_call,
  target_call_result,
  syscalls,
  sample_cpu,
  sample_allocations,
  faults,
  watchpoint,
  instructions_start,
  instructions_stop,
  instructions_replay,
  library_load,
  processes,
  sessions,
  use,
  status,
  detach,
  modules,
  module_index,
  module_use,
  module_types,
  module_symbols,
  module_show,
  module_emit,
  symbols,
  memory_maps,
  memory_read,
  memory_scan,
  memory_patch,
  memory_write,
  memory_allocate,
  memory_free,
  memory_restore,
  memory_import_hook,
  page_monitor_start,
  page_monitor_stop,
  live_update,
  live_preview,
  live_watch,
  live_status,
  live_revert,
  live_recover,
  live_mock,
  live_update_data,
  live_scan_heap,
  object_start,
  object_prepare,
  object_preview,
  object_status,
  object_stop,
  object_probe_prepare,
  object_probe_preview,
  object_probe_start,
  object_probe_status,
  object_probe_stop,
  probe_entry,
  probe_reload,
  prepare,
  resolve,
  inject,
  validate,
  probes,
  remove,
  draft_load,
  draft_edit,
  draft_show,
  draft_validate,
  draft_upload,
  events,
  event_list,
  event_show,
  event_diff,
  event_stack,
  event_calls,
  event_stats,
  event_clear,
  event_open,
  event_export,
  collect,
  record,
  cpp_load,
  edit,
  cpp_reset,
  cpp_import,
  cpp_generate,
  cpp_options,
  plugin_load,
  plugin_enable,
  plugin_disable,
  plugin_reload,
  plugin_list,
  plugin_run,
  plugin_commands,
  agent_plugin_load,
  agent_plugin_reload,
  agent_plugin_run,
  shell,
  complete,
  type,
  help,
  quit,
  threads,
  bulk_preview,
  bulk_apply,
  bulk_remove
};

struct ExtraCompileArgumentInput {
  enum class Kind { argument, list, shell };
  Kind kind;
  std::string text;
};

struct Command {
  CommandKind kind = CommandKind::help;
  std::vector<std::string> arguments;
  std::vector<std::size_t> shell_arguments;
  std::vector<ExtraCompileArgumentInput> extra_compile_argument_inputs;
  std::vector<std::string> extra_compile_arguments;
  std::map<std::string, std::vector<std::string>> options;
  bool has(const std::string &name) const;
  std::string option(const std::string &name,
                     const std::string &fallback = {}) const;
  std::uint64_t number(const std::string &name, std::uint64_t fallback) const;
};

inline constexpr std::size_t max_command_size = 65536;
std::size_t command_continuation(std::string_view line);
void normalize_command_continuations(std::string &input);
Command parse_command(std::string input);
std::uint64_t unsigned_number(const std::string &text, const std::string &name,
                              std::uint64_t maximum = UINT64_MAX);
std::uint64_t address_number(const std::string &text);
const std::vector<std::string> &command_names();
} // namespace tracer_repl
