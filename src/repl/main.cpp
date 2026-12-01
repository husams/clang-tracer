#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

#include "completion.hpp"
#include "editor.hpp"
#include "external_editor.hpp"
#include "controller.hpp"
#include "help.hpp"
#include "interpreter.hpp"
#include "compiler_profile.hpp"
#include "plugins.hpp"
#include "shell.hpp"
#include "syntax.hpp"

namespace tr = tracer_repl;

namespace {
void interrupt(int) { tr::interrupted.store(true, std::memory_order_relaxed); }

void append_compiler_flags(std::vector<std::string> &arguments,
                           const std::string &text) {
  const auto flags = tr::split_compiler_flags(text);
  arguments.insert(arguments.end(), flags.begin(), flags.end());
}

void expand_extra_compile_arguments(tr::Command &command) {
  using Kind = tr::ExtraCompileArgumentInput::Kind;
  auto &arguments = command.extra_compile_arguments;
  const auto directory = command.option("--cwd");
  for (const auto &input : command.extra_compile_argument_inputs) {
    switch (input.kind) {
    case Kind::argument:
      if (input.text.empty())
        throw std::invalid_argument("--extra-arg requires a nonempty argument");
      arguments.push_back(input.text);
      break;
    case Kind::list:
      append_compiler_flags(arguments, input.text);
      break;
    case Kind::shell: {
      const auto reply = tr::run_shell(input.text, directory);
      std::cerr << reply.error;
      if (reply.status)
        throw std::runtime_error("--extra-args shell returned " +
                                 std::to_string(reply.status));
      append_compiler_flags(arguments, reply.output);
      break;
    }
    }
  }
}

bool color_output() {
  const auto* term = std::getenv("TERM");
  const auto* no_color = std::getenv("NO_COLOR");
  return ::isatty(STDOUT_FILENO) && term && *term &&
         std::string_view(term) != "dumb" && !(no_color && *no_color);
}

struct Signals {
  struct sigaction old{};

  Signals() {
    struct sigaction action{};
    action.sa_handler = interrupt;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, &old);
  }

  ~Signals() { sigaction(SIGINT, &old, nullptr); }
};

} // namespace

int main(int argc, char **argv) {
  std::cout.setf(std::ios::unitbuf);
  try {
    tr::Settings settings;
    std::uint32_t pid = 0;
    std::string process, startup_path;
    std::vector<std::string> cpp_args;
    bool fail_fast = false;
    if (const auto *endpoint = std::getenv("CLANG_TRACER_ENDPOINT")) {
      settings.endpoint = endpoint;
    }
    for (int i = 1; i < argc; ++i) {
      const std::string option = argv[i];
      if (option == "--help") {
        std::cout << "Usage: clang-tracer-repl [--attach PID | --process "
                     "FILTER] [--endpoint ENDPOINT]\n"
                     "  --server PATH --agent PATH --timeout SECONDS "
                     "--buffer-events N --buffer-bytes N\n"
                     "  --context-event-bytes N --context-transport-memory-bytes N (managed server)\n"
                     "  --cpp-arg ARG (repeatable) --startup FILE --fail-fast\n"
                     "  --extra-arg=ARG --extra-args FLAGS (repeatable, for probe compilation)\n"
                     "C++17; replxx 0.0.4; ANTLR generator/runtime 4.13.2; "
                     "LLVM 21 or 22.\n"
                     "Use %help for tracing commands and %help api for C++ "
                     "APIs. Tab completes C++ members. Without --endpoint, "
                     "startup is local and owned.\n";
        return 0;
      }
      if (option == "--fail-fast") {
        fail_fast = true;
        continue;
      }
      const auto equals = option.find('=');
      const auto name = option.substr(0, equals);
      if (name == "--extra-arg" || name == "--extra-args") {
        if (equals == std::string::npos && ++i == argc)
          throw std::invalid_argument("missing value for " + name);
        const std::string value =
            equals == std::string::npos ? argv[i] : option.substr(equals + 1);
        if (name == "--extra-args") {
          append_compiler_flags(settings.extra_compile_arguments, value);
        } else {
          if (value.empty())
            throw std::invalid_argument("--extra-arg requires a nonempty argument");
          settings.extra_compile_arguments.push_back(value);
        }
        continue;
      }
      if (++i == argc) {
        throw std::invalid_argument("missing value for " + option);
      }
      const std::string value = argv[i];
      if (option == "--attach") {
        pid = static_cast<std::uint32_t>(
            tr::unsigned_number(value, "PID", INT32_MAX));
        if (!pid) {
          throw std::invalid_argument("PID must be positive");
        }
      } else if (option == "--process") {
        process = value;
      } else if (option == "--endpoint") {
        if (value.empty()) {
          throw std::invalid_argument("endpoint must not be empty");
        }
        settings.endpoint = value;
      } else if (option == "--server") {
        settings.server = value;
      } else if (option == "--agent") {
        settings.agent = value;
      } else if (option == "--timeout") {
        settings.timeout_seconds =
            static_cast<unsigned>(tr::unsigned_number(value, "timeout", 300));
        settings.bulk_apply_timeout_seconds = settings.timeout_seconds;
      } else if (option == "--context-event-bytes") {
        settings.context_event_bytes = static_cast<std::uint32_t>(
            tr::unsigned_number(value, option, UINT32_MAX));
        if (!settings.context_event_bytes)
          throw std::invalid_argument(option + " must be positive");
      } else if (option == "--context-transport-memory-bytes") {
        settings.context_transport_memory_bytes =
            tr::unsigned_number(value, option, INT64_MAX);
        if (!settings.context_transport_memory_bytes)
          throw std::invalid_argument(option + " must be positive");
      } else if (option == "--buffer-events") {
        settings.max_events =
            tr::unsigned_number(value, "buffer events", 1000000);
      } else if (option == "--buffer-bytes") {
        settings.max_bytes =
            tr::unsigned_number(value, "buffer bytes", 1024ULL * 1024 * 1024);
      } else if (option == "--startup") {
        startup_path = value;
      } else if (option == "--cpp-arg") {
        cpp_args.push_back(value);
      } else {
        throw std::invalid_argument("unknown option: " + option);
      }
    }
    if (!settings.timeout_seconds || !settings.max_events ||
        !settings.max_bytes) {
      throw std::invalid_argument(
          "timeouts and buffer limits must be positive");
    }
    if (pid && !process.empty()) {
      throw std::invalid_argument(
          "--attach and --process are mutually exclusive");
    }
    std::ifstream startup;
    if (!startup_path.empty()) {
      startup.open(startup_path);
      if (!startup)
        throw std::runtime_error("cannot open REPL startup file: " + startup_path);
    }
    Signals signals;
    const bool color = color_output();
    tr::Input input(color);
    tr::Controller controller(settings, std::cout);
    tr::Facade facade(controller);
    tr::Plugins plugins;
    tr::CppEngine cpp(facade, std::move(cpp_args));
    input.use_cpp(cpp);
    auto choose = [&](const std::string &prompt) {
      return input.read(prompt).value_or("");
    };
    const auto read_startup = [&]() -> std::optional<std::string> {
      std::string line;
      if (std::getline(startup, line)) {
        std::cout << controller.prompt() << line << '\n';
        return line;
      }
      if (!startup.eof())
        throw std::runtime_error("cannot read REPL startup file: " + startup_path);
      return {};
    };
    if (input.terminal()) {
      std::cout << "Clang Tracer native C++17 REPL. %help lists commands; "
                   "%help api lists C++ APIs. Tab completes commands, paths, and C++.\n";
    }
    plugins.load_installed(cpp, std::cout, std::cerr);
    plugins.load_enabled(cpp, std::cout, std::cerr);
    controller.on_attach(
        [&](const auto& session) { plugins.load_attached(controller, session, cpp, std::cerr); });
    if (pid) {
      controller.attach(pid);
    } else if (!process.empty()) {
      controller.select_process(process, choose);
    }
    bool failed = false;
    std::vector<std::istringstream> scripts;
    const auto read_script = [&]() -> std::optional<std::string> {
      std::string line;
      if (std::getline(scripts.back(), line)) {
        std::cout << controller.prompt() << line << '\n';
        return line;
      }
      return {};
    };
    const auto read_part = [&](const std::string &prompt) {
      if (!scripts.empty()) return read_script();
      if (startup.is_open()) return read_startup();
      return input.read(prompt);
    };
    while (true) {
      // tracer.inject() can execute inside a JIT cell. Import after the cell
      // returns so the live interpreter is never re-entered.
      for (const auto &adapter : controller.take_pending_imports()) {
        try {
          const auto imported = cpp.import_prepared_adapter(
              adapter.source, controller.prepared_import_modules(adapter.session));
          if (!imported.empty())
            std::cout << imported << '\n';
        } catch (const std::exception &error) {
          std::cerr << "prepared C++ import skipped: " << error.what() << '\n';
        }
      }
      for (const auto &types : controller.take_pending_replay_types()) {
        try {
          const auto imported = cpp.import_recorded_types(types);
          if (!imported.empty())
            std::cout << imported << '\n';
        } catch (const std::exception &error) {
          std::cerr << "recorded C++ types skipped: " << error.what() << '\n';
        }
      }
      auto line = [&]() -> std::optional<std::string> {
        while (!scripts.empty()) {
          if (auto command = read_script()) return command;
          scripts.pop_back();
        }
        if (startup.is_open()) {
          if (auto command = read_startup()) return command;
          startup.close();
        }
        return input.read(controller.prompt(), true);
      }();
      if (!line)
        break;
      const bool stop_on_error = fail_fast || startup.is_open();
      const auto first = line->find_first_not_of(" \t\r\n");
      if (first == std::string::npos) {
        continue;
      }
      tr::interrupted = false;
      try {
        if ((*line)[first] != '%') {
          if (!cpp.evaluate(*line)) {
            failed = true;
            if (stop_on_error) {
              break;
            }
          }
          continue;
        }
        if (!input.terminal() || startup.is_open() || !scripts.empty()) {
          auto marker = tr::command_continuation(*line);
          while (marker != std::string_view::npos) {
            const auto part = read_part(controller.prompt());
            if (!part)
              throw std::invalid_argument("incomplete REPL command continuation");
            marker = tr::command_continuation(*part);
            // Consume the whole command even after it exceeds the parser's limit.
            if (line->size() <= tr::max_command_size) {
              line->push_back('\n');
              line->append(*part, 0, tr::max_command_size + 1 - line->size());
            }
          }
        }
        auto command = tr::parse_command(std::move(*line));
        if (command.has("--cwd")) {
          auto &directory = command.options.at("--cwd").front();
          std::error_code error;
          const auto absolute = std::filesystem::canonical(directory, error);
          if (error || !std::filesystem::is_directory(absolute, error))
            throw std::invalid_argument("--cwd is not an accessible directory: " + directory);
          directory = absolute.string();
        }
        expand_extra_compile_arguments(command);
        if (command.kind == tr::CommandKind::help) {
          tr::print_help(std::cout, command.arguments, cpp, color);
        } else if (tr::is_plugin_command(command.kind)) {
          plugins.execute(command, cpp, std::cout);
        } else if (command.kind == tr::CommandKind::agent_plugin_load ||
                   command.kind == tr::CommandKind::agent_plugin_reload) {
          controller.execute(command, [&](auto &request, const auto &path) {
            plugins.prepare_agent_plugin(request, path, controller.agent_plugin_manifest(request), cpp);
          });
        } else if (command.kind == tr::CommandKind::type) {
          tr::print_code(std::cout, cpp.describe_symbol(command.arguments.at(0)),
                         tr::Syntax::cpp, color);
        } else if (command.kind == tr::CommandKind::cpp_options) {
          if (!command.arguments.empty()) cpp.require_compiler_options_mutable();
          if (command.arguments.empty()) {
            std::cout << "Local C++ compiler arguments (in order):\n";
            for (const auto &argument : cpp.effective_compiler_options())
              std::cout << "  " << argument << '\n';
          } else if (command.arguments[0] == "compdb") {
            const auto profile = tr::compilation_database_profile(command.arguments.at(1), command.option("--file"));
            cpp.set_compiler_options(profile.arguments);
            std::cout << "Local C++ compiler options loaded from " << profile.source << '\n';
          } else {
            auto arguments = cpp.compiler_options();
            if (command.arguments[0] == "clear") arguments.clear();
            else for (std::size_t i = 1; i < command.arguments.size(); ++i) {
              if (std::find(command.shell_arguments.begin(), command.shell_arguments.end(), i) == command.shell_arguments.end()) {
                arguments.push_back(command.arguments[i]);
                continue;
              }
              const auto reply = tr::run_shell(command.arguments[i]);
              std::cerr << reply.error;
              if (reply.status) throw std::runtime_error("shell returned " + std::to_string(reply.status) + "; compiler options retained");
              const auto flags = tr::split_compiler_flags(reply.output);
              arguments.insert(arguments.end(), flags.begin(), flags.end());
            }
            cpp.set_compiler_options(std::move(arguments));
            std::cout << "Local C++ compiler options updated; tracing sessions retained\n";
          }
        } else if (command.kind == tr::CommandKind::cpp_import ||
                   command.kind == tr::CommandKind::cpp_generate) {
          const auto selected = command.options.find("--type");
          const auto types = selected == command.options.end() ? std::vector<std::string>{} : selected->second;
          std::cout << (command.kind == tr::CommandKind::cpp_generate
              ? cpp.generate_header(command.arguments.at(0), types, command.option("--output"))
              : cpp.import_header(command.arguments.at(0), types, command.option("--output"))) << '\n';
        } else if (command.kind == tr::CommandKind::shell) {
          const auto reply = tr::run_shell(command.arguments.at(0));
          std::cout << reply.output;
          std::cerr << reply.error;
          if (reply.status) throw std::runtime_error("shell returned " + std::to_string(reply.status));
        } else if (command.kind == tr::CommandKind::complete) {
          const auto candidates = cpp.complete(command.arguments.at(0));
          std::cout << "C++ completions (prefix=\"" << candidates.prefix
                    << "\"):\n";
          for (const auto &candidate : candidates.items)
            std::cout << "  " << candidate << '\n';
          if (candidates.items.empty())
            std::cout << "  (none)\n";
        } else if (command.kind == tr::CommandKind::cpp_reset) {
          cpp.reset();
          std::cout << "C++ analysis reset; tracing sessions retained\n";
        } else if (command.kind == tr::CommandKind::edit) {
          tr::EditedFile file(command.arguments.empty() ? "" : command.arguments.front());
          file.edit();
          auto source = file.source();
          if (file.script()) {
            scripts.emplace_back(std::move(source));
          } else if (source.find_first_not_of(" \t\r\n") != std::string::npos &&
                     !cpp.evaluate(source)) {
            failed = true;
            if (stop_on_error) break;
          }
        } else if (command.kind == tr::CommandKind::cpp_load) {
          if (!cpp.evaluate(tr::read_source(command.arguments.at(0)))) {
            failed = true;
            if (stop_on_error) {
              break;
            }
          }
        } else if (command.kind == tr::CommandKind::draft_edit) {
          std::cout
              << "Enter interceptor C++; .end finishes, .cancel discards.\n";
          std::string source;
          bool save = false;
          while (const auto part = read_part("interceptor> ")) {
            if (*part == ".cancel") {
              break;
            }
            if (*part == ".end") {
              save = true;
              break;
            }
            source += *part + '\n';
          }
          if (save) {
            controller.draft(command.arguments.at(0), std::move(source));
          }
        } else if (command.kind == tr::CommandKind::attach &&
                   command.arguments.empty()) {
          controller.select_process("", choose);
        } else if (!controller.execute(command)) {
          break;
        }
      } catch (const std::exception &error) {
        std::cerr << "error: " << error.what() << '\n';
        failed = true;
        if (stop_on_error) {
          break;
        }
      }
    }
    // Destroy JIT values before their facade/controller and before detaching.
    cpp.reset();
    controller.shutdown();
    return (fail_fast || startup.is_open() || !input.terminal()) && failed ? 1 : 0;
  } catch (const std::exception &error) {
    std::cerr << "clang-tracer-repl: " << error.what() << '\n';
    return 1;
  }
}
