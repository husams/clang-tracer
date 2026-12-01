#include <iostream>
#include <stdexcept>

#include "commands.hpp"

using namespace tracer_repl;

int main() {
  auto require = [](bool ok) {
    if (!ok) {
      throw std::runtime_error("command check failed");
    }
  };
  auto bad = [&](const std::string &s) {
    try {
      parse_command(s);
    } catch (const std::exception &) {
      return;
    }
    throw std::runtime_error("accepted malformed command: " + s);
  };
  const auto live = parse_command("%live update \"source one.cpp\" source-two.cpp "
                                  "--build inputs.textproto --retention-limit 3");
  require(live.kind == CommandKind::live_update && live.arguments.size() == 2 &&
          live.arguments.front() == "source one.cpp" && live.number("--retention-limit", 0) == 3);
  require(parse_command("%live preview source.cpp").kind == CommandKind::live_preview);
  require(parse_command("%live status").kind == CommandKind::live_status);
  require(parse_command("%live watch source.cpp").kind == CommandKind::live_watch);
  require(parse_command("%object prepare --type demo::State --code f --field value --output watch")
              .option("--output") == "watch");
  require(parse_command("%live revert 0").arguments.front() == "0");
  require(parse_command("%live recover").kind == CommandKind::live_recover);
  bad("%live recover 0");
  require(parse_command("%attach 12345").kind == CommandKind::attach);
  require(parse_command("%edit").kind == CommandKind::edit);
  require(parse_command("%edit").arguments.empty());
  require(parse_command("%edit 'my snippet.cpp'").arguments == std::vector<std::string>{"my snippet.cpp"});
  require(parse_command("%edit setup.repl").arguments == std::vector<std::string>{"setup.repl"});
  bad("%edit first.cpp second.cpp");
  bad("%edit --unknown");
  bad("%edit ''");
  bad("%edit 'unterminated.cpp");
  bad("%edit %quit");
  require(parse_command("%edit '--named.cpp'").arguments.front() == "--named.cpp");
  require(parse_command("%edit \\\n 'continued file.cpp'").arguments.front() == "continued file.cpp");
  const auto launch = parse_command(
      "%launch ./app --arg \"--first\" --arg \"\" --env VAR=1 --env \"VAR=two words\" --timeout 5");
  require(launch.kind == CommandKind::launch && launch.arguments.at(0) == "./app" &&
          launch.options.at("--arg") == std::vector<std::string>{"--first", ""} &&
          launch.options.at("--env") == std::vector<std::string>{"VAR=1", "VAR=two words"} &&
          launch.number("--timeout", 0) == 5);
  require(parse_command("%resume").arguments.empty());
  require(parse_command("%terminate 123").kind == CommandKind::terminate);
  const auto call = parse_command("%call app::sum --arg -3 --arg 1.25 --timeout 1");
  require(call.kind == CommandKind::target_call && call.arguments[0] == "app::sum" &&
          call.options.at("--arg") == std::vector<std::string>{"-3", "1.25"});
  require(parse_command("%call-result --timeout 2").kind == CommandKind::target_call_result);
  require(parse_command("%syscalls --count 64").kind == CommandKind::syscalls);
  require(parse_command("%sample cpu --timeout 1").kind == CommandKind::sample_cpu);
  bad("%sample cpu --timeout 61");
  bad("%syscalls --count 8193");
  require(parse_command("%instructions start --tid 23 --address 0x4000 --size 64 --mapping m --count 7")
              .kind == CommandKind::instructions_start);
  require(parse_command("%instructions stop").kind == CommandKind::instructions_stop);
  const auto extended = parse_command("%instructions start --tid 23 --address 0x4000 --size 64 "
      "--mapping m --registers --callback-library /tmp/observer.so --memory-address 0x8000 --memory-size 8");
  require(extended.has("--registers") && extended.option("--callback-library") == "/tmp/observer.so" &&
          extended.option("--memory-address") == "0x8000" && extended.number("--memory-size", 0) == 8);
  require(parse_command("%watchpoint --tid 23 --address 0x4000 --size 8 --mapping m --access read-write")
              .kind == CommandKind::watchpoint);
  bad("%watchpoint --tid 23 --address 0x4001 --size 8 --mapping m --access write");
  bad("%watchpoint --tid 23 --address 0x4000 --size 8 --mapping m --access read");
  bad("%instructions start --tid 23 --address 0x4000 --size 64 --mapping m --memory-address 0x8000");
  bad("%instructions start --address 0x4000 --tid 23 --size 64");
  bad("%instructions start --tid 0 --address 0x4000 --size 64 --mapping m");
  bad("%instructions start --tid 23 --address 0x4000 --size 65537 --mapping m");
  bad("%instructions start --tid 23 --address 0x4000 --size 64 --mapping m --timeout 61");
  bad("%instructions start --tid 23 --address 0x4000 --size 64 --mapping m --count 8193");
  const auto overrides = parse_command("%probe inject f --callback hook.cpp --allow-arg-overrides --allow-result-override");
  require(overrides.has("--allow-arg-overrides") && overrides.has("--allow-result-override"));
  require(parse_command("%probe validate f --callback hook.cpp --allow-result-override")
              .has("--allow-result-override"));
  bad("%probe inject f --callback hook.cpp --allow-arg-overrides --allow-arg-overrides");
  bad("%call");
  bad("%call-result --arg 1");
  bad("%launch app --cwd here --cwd there");
  bad("%launch app --timeout 0");
  bad("%resume 0");
  bad("%terminate 2147483648");
  require(parse_command("%probe prepare \"demo::compute(int)\" --include api.hpp "
      "--compdb build --translation-unit src/api.cpp --module app --output prepared").kind
          == CommandKind::prepare);
  const auto prepare = parse_command("%probe prepare \"demo::compute(int)\" --include api.hpp "
      "--output prepared");
  require(prepare.kind == CommandKind::prepare && !prepare.has("--compdb") &&
          !prepare.has("--translation-unit") && !prepare.has("--module"));
  const auto indexed = parse_command(
      "%probe prepare 'demo::score(demo::Packet const&)' --output prepared");
  require(indexed.kind == CommandKind::prepare && !indexed.has("--module-index"));
  require(parse_command("%module types --index 'my index.sqlite' --format json")
              .option("--index") == "my index.sqlite");
  require(parse_command("%module symbols --exported --limit 10").has("--exported"));
  // Headers are a type context for an indexed or explicit-signature preparation.
  const auto indexed_context = parse_command(
      "%probe prepare f --module-index types.sqlite --include types.hpp --compdb build "
      "--translation-unit src/api.cpp --output prepared");
  require(indexed_context.kind == CommandKind::prepare && indexed_context.has("--include") &&
          indexed_context.has("--module-index") && indexed_context.has("--compdb"));
  require(parse_command("%probe prepare f --signature 'app::Item(int)' --module app "
                        "--include types.hpp --compdb build --output prepared")
              .has("--include"));
  // An index chosen by --id (default search) takes the headers as a type context too.
  require(parse_command("%probe prepare f --include types.hpp --id s1 --compdb build "
                        "--output prepared").has("--id"));
  bad("%probe prepare f --module-index types.sqlite --include types.hpp --generated out "
      "--output prepared");
  bad("%probe prepare f --signature 'int(int)' --module app --module-index types.sqlite "
      "--output prepared");
  bad("%probe prepare f --signature 'int(int)' --module app --compdb build --output prepared");
  bad("%probe prepare f --module-index types.sqlite");
  for (const auto *probe : {"%probe prepare f --include h --output out",
                            "%probe resolve f",
                            "%probe validate f --callback hook.cpp",
                            "%probe inject f --callback hook.cpp",
                            "%probe entry f --mapping token",
                            "%probe entry --module app --elf-address 0x1 --abi linux-x86-64-sysv --mapping token",
                            "%probe reload 1 --callback hook.cpp",
                            "%probe remove 1", "%probes"}) {
    const auto command = parse_command(std::string(probe) + " --cwd 'work dir'");
    require(command.option("--cwd") == "work dir");
  }
  bad("%probe resolve f --cwd");
  bad("%probe resolve f --cwd ''");
  bad("%probe resolve f --cwd one --cwd two");
  bad("%server start --cwd dir");
  using ExtraKind = ExtraCompileArgumentInput::Kind;
  const auto extra = parse_command(
      R"args(%probe prepare f --extra-args "-I generated -DFIRST=1" )args"
      R"args(--include api.hpp --extra-args -I'generated files' -DSECOND=2 `my-conf --cxxflags` )args"
      R"args(--extra-arg "-Ione more" --output prepared)args");
  const auto &inputs = extra.extra_compile_argument_inputs;
  require(extra.arguments == std::vector<std::string>{"f"} &&
          extra.option("--include") == "api.hpp" &&
          extra.option("--output") == "prepared" && inputs.size() == 4);
  require(inputs[0].kind == ExtraKind::list && inputs[0].text == "-I generated -DFIRST=1");
  require(inputs[1].kind == ExtraKind::list && inputs[1].text == "-I'generated files' -DSECOND=2");
  require(inputs[2].kind == ExtraKind::shell && inputs[2].text == "my-conf --cxxflags");
  require(inputs[3].kind == ExtraKind::argument && inputs[3].text == "-Ione more");
  require(parse_command("%probe inject f --callback hook.cpp --extra-arg -DHOOK=1 --print-result")
              .has("--print-result"));
  require(parse_command("%probe validate f --callback hook.cpp --extra-args -DHOOK=1")
              .extra_compile_argument_inputs.size() == 1);
  const auto original_with_flags = parse_command(
      "%probe inject f --callback hook.cpp --extra-args -DHOOK=1 "
      "--allow-call-original --trace-exceptions --stack-depth full");
  require(original_with_flags.extra_compile_argument_inputs.size() == 1 &&
          original_with_flags.extra_compile_argument_inputs.front().text == "-DHOOK=1");
  require(original_with_flags.has("--allow-call-original") &&
          original_with_flags.has("--trace-exceptions") &&
          original_with_flags.number("--stack-depth", 0) == UINT32_MAX);
  bad("%probe prepare f --include api.hpp --output prepared --extra-args");
  bad("%probe validate f --callback hook.cpp --extra-args `unfinished");
  bad("%server start --extra-arg -DHOOK=1");
  bad("%probe prepare f --include api.hpp --compdb \"\" "
      "--translation-unit src/api.cpp --module app --output prepared");
  bad("%probe prepare f --include api.hpp --translation-unit \"\" --module app --output prepared");
  require(parse_command("%probe inject \"demo::compute(int)\" --callback hook.cpp "
      "--prepared prepared --prepared-mode require").option("--prepared-mode") == "require");
  bad("%probe prepare \"demo::compute(int)\" --include api.hpp");
  const auto observe = parse_command("%probe inject f --prepared d --prepared-mode require");
  require(observe.kind == CommandKind::inject && !observe.has("--callback") &&
          observe.option("--prepared") == "d" && observe.option("--prepared-mode") == "require");
  bad("%probe inject f --callback");
  bad("%probe validate f");
  bad("%probe reload 1");
  const auto inject = parse_command("%probe inject f --callback h --prepared-mode require");
  require(inject.option("--prepared-mode") == "require" && !inject.has("--prepared"));
  bad("%probe inject f --callback h --prepared-mode require --prepared \"\"");
  bad("%probe inject f --callback h --prepared d --prepared-mode typo");
  // Followed-member limits: every option of the table parses at prepare and inject.
  const auto limited_prepare = parse_command(
      "%probe prepare f --include api.hpp --output prepared --no-automatic-members "
      "--follow-depth 5 --follow-members unlimited --record-members 7 --nested-depth off "
      "--string-bytes 6000 --vector-elements 10 --checked-reads 9 --snapshot-reserve 0 "
      "--snapshot-arena 65536 --snapshot-slice 8192 --snapshot-depth 40");
  require(limited_prepare.has("--no-automatic-members") &&
          limited_prepare.option("--follow-depth") == "5" &&
          limited_prepare.option("--follow-members") == "unlimited" &&
          limited_prepare.option("--nested-depth") == "off" &&
          limited_prepare.option("--snapshot-slice") == "8192" &&
          limited_prepare.option("--snapshot-depth") == "40");
  const auto limited_inject = parse_command(
      "%probe inject f --prepared d --string-bytes 6000 --follow-depth 2 --snapshot-arena unlimited "
      "--snapshot-depth unlimited");
  require(limited_inject.option("--snapshot-depth") == "unlimited" &&
          limited_inject.option("--string-bytes") == "6000" &&
          limited_inject.option("--follow-depth") == "2" &&
          limited_inject.option("--snapshot-arena") == "unlimited");
  bad("%probe inject f --prepared d --follow-depth");
  bad("%probe inject f --prepared d --follow-depth 2 --follow-depth 3");
  auto p = parse_command(
      "%probe inject \"Calculator::multiply(int, int) const\" --callback 'my "
      "callback.cpp' --stack-depth 16");
  require(p.kind == CommandKind::inject);
  require(p.arguments.at(0) == "Calculator::multiply(int, int) const");
  require(p.option("--callback") == "my callback.cpp");
  require(p.number("--stack-depth", 0) == 16);
  const auto full_stack = parse_command(
      "%interceptor upload hook --target compute --stack-depth full "
      "--stack-application-only false");
  require(full_stack.number("--stack-depth", 0) == UINT32_MAX);
  require(full_stack.option("--stack-application-only") == "false");
  require(parse_command("%probe inject f --backend entry").option("--backend") == "entry");
  bad("%probe inject f --backend code-cache");
  bad("%probe inject f --backend entry --caller g");
  bad("%interceptor upload hook --target f --caller ''");
  bad("%probe inject f --stack-application-only maybe");
  require(parse_command("%object start --type demo::State --code f --field value --backend code-cache")
              .option("--backend") == "code-cache");
  require(parse_command("%server start --context-event-bytes 4194304")
              .number("--context-event-bytes", 0) == 4194304);
  bad("%server start --context-event-bytes 0");
  require(parse_command("%server start --context-event-bytes 25165824 "
                        "--context-transport-memory-bytes 234881024")
              .number("--context-transport-memory-bytes", 0) == 234881024);
  bad("%server start --context-transport-memory-bytes 0");
  require(!parse_command("%events").has("--count"));
  require(!parse_command("%collect --as live").has("--count"));
  require(parse_command("%collect --as cpp").option("--as") == "cpp");
  const auto failures = parse_command(
      "%collect --callback-errors only --count 4");
  require(failures.option("--callback-errors") == "only");
  const auto record_failures = parse_command(
      "%record failures.pb --callback-errors exclude --count 2");
  require(record_failures.option("--callback-errors") == "exclude");
  const auto opened = parse_command(
      "%events open capture.pb --as saved --callback-errors exclude");
  require(opened.kind == CommandKind::event_open &&
              opened.option("--callback-errors") == "exclude");
  require(parse_command("%help Event").arguments.at(0) == "Event");
  require(parse_command("%help api tracer_repl::Event").arguments ==
          std::vector<std::string>{"api", "tracer_repl::Event"});
  const auto agent_reload = parse_command("%plugin agent reload a");
  require(agent_reload.kind == CommandKind::agent_plugin_reload &&
          agent_reload.arguments == std::vector<std::string>{"a"});
  require(parse_command("%plugin agent reload a \"plugin source.cpp\"").arguments ==
          std::vector<std::string>{"a", "plugin source.cpp"});
  bad("%plugin agent reload");
  bad("%plugin agent reload a first.cpp second.cpp");
  require(parse_command("%help %probe inject").arguments ==
          std::vector<std::string>{"probe", "inject"});
  bad("%help %");
  require(parse_command("%complete \"data.at(0).\"").kind ==
          CommandKind::complete);
  bad("%complete");
  require(parse_command("%type tracer.events_async").kind == CommandKind::type);
  require(parse_command("%type std::string").arguments.at(0) == "std::string");
  bad("%type");
  bad("%type name another");
  require(
      parse_command(
          "%cpp import \"app/types.hpp\" --type app::Order --type app::Address")
          .kind == CommandKind::cpp_import);
  auto options = parse_command("%cpp options add \"-I/path with spaces\" "
                               "\"-DFEATURE=1\" --sysroot=/sdk");
  require(options.kind == CommandKind::cpp_options &&
          options.arguments.size() == 4);
  require(options.arguments.at(1) == "-I/path with spaces");
  require(parse_command("%cpp options").arguments.empty());
  bad("%cpp options add");
  bad("%cpp options clear trailing");
  bad("%cpp import");
  require(parse_command("%cpp generate app.hpp --output mappings.hpp").kind == CommandKind::cpp_generate);
  require(parse_command("%cpp options compdb build --file src/app.hpp").option("--file") == "src/app.hpp");
  auto shell_flags = parse_command("%cpp options add `cat flags.txt` \"-DMORE=1\"");
  require(shell_flags.shell_arguments.size() == 1 && shell_flags.shell_arguments.at(0) == 1);
  require(shell_flags.arguments.at(1) == "cat flags.txt");
  require(parse_command("%shell \"printf hello\"").kind == CommandKind::shell);
  bad("%cpp generate app.hpp --output one --output two");
  bad("%cpp options compdb build");
  bad("%cpp options add `unfinished");
  bad("%cpp import `cat flags.txt`");
  require(parse_command("%events show batch --index 0").kind ==
          CommandKind::event_show);
  const auto stack_view = parse_command("%events stack fullstack --index 3");
  require(stack_view.kind == CommandKind::event_stack &&
          stack_view.arguments.at(0) == "fullstack" &&
          stack_view.number("--index", 0) == 3);
  require(parse_command("%events stack stack --index 0").arguments.at(0) == "stack");
  bad("%events stack fullstack");
  bad("%events stack fullstack --index -1");
  const auto draft_check = parse_command(
      "%interceptor validate hook --target \"demo::compute(int)\" "
      "--prepared-mode require");
  require(draft_check.kind == CommandKind::draft_validate &&
          draft_check.arguments.at(0) == "hook" &&
          draft_check.option("--target") == "demo::compute(int)" &&
          draft_check.option("--prepared-mode") == "require");
  bad("%interceptor validate hook");
  bad("%interceptor validate hook --target compute --stack-depth 4");
  bad("%attach 12345 trailing");
  bad("%probe inject \"unfinished --callback f.cpp");
  bad("%collect --count 3 --count 4");
  bad("%collect --count 0");
  bad("%events --timeout -1");
  bad("%events --phase UNKNOWN");
  bad("%events --all --session other");
  bad("%server stop --agent nope");
  bad("%attach 99999999999999999999999999999999999999");
  bad("%collect --count 10 %detach");
  bad("%record");
  bad("%record \"\"");
  const auto sqlite = parse_command("%record capture.db --count 10 --sqlite --name account.adjusted");
  require(sqlite.kind == CommandKind::record && sqlite.arguments.at(0) == "capture.db" &&
          sqlite.has("--sqlite") && sqlite.number("--count", 0) == 10 &&
          sqlite.option("--name") == "account.adjusted");
  bad("%record capture.db --sqlite --sqlite");
  bad("%collect --sqlite");
  bad("%events --probe 0");
  bad("%events --after 999999999999999999999999999999999");
  bad("%symbols --limit 4294967296");
  require(parse_command("%threads").kind == CommandKind::threads);
  require(parse_command("%modules --details").has("--details"));
  require(parse_command("%modules --filter libdemo.so").option("--filter") == "libdemo.so");
  const auto module_filter = parse_command("%modules --details --filter 'lib with spaces'");
  require(module_filter.kind == CommandKind::modules && module_filter.has("--details") &&
          module_filter.option("--filter") == "lib with spaces");
  require(parse_command("%modules --filter demo --details").has("--details"));
  bad("%modules --filter");
  bad("%modules --filter one --filter two");
  require(parse_command("%modules --elf libdemo.so").option("--elf") == "libdemo.so");
  require(parse_command("%modules --watch --count 2 --timeout 10").number("--count", 0) == 2);
  bad("%modules --elf libdemo.so --filter demo");
  bad("%modules --watch --filter demo");
  require(parse_command("%attach 42 --start-time 100").number("--start-time", 0) == 100);
  require(parse_command("%symbols --filter demo --addresses").has("--addresses"));
  require(address_number(parse_command("%symbols --address 0x100a --mapping s:token")
                             .option("--address")) == 0x100a);
  bad("%attach 42 --start-time 0");
  bad("%symbols --address 0x100a");
  bad("%symbols --address 0x100a --mapping token --page other");
  bad("%symbols --address 0xzz --mapping token");
  bad("%symbols --address 18446744073709551616 --mapping token");
  const auto bulk = parse_command(
      "%trace preview --module 'lib*.so' --module target --include 'app::*' "
      "--exclude 'app::detail::*' --exact 'app::run(int)' --save rules.textproto");
  require(bulk.kind == CommandKind::bulk_preview && bulk.options.at("--module").size() == 2);
  require(parse_command("%trace preview --manifest rules.textproto").has("--manifest"));
  bad("%trace preview --exclude 'app::*'");
  bad("%trace preview --manifest rules --exact 'app::run(int)'");
  bad("%trace preview --include ''");
  bad("%trace preview --include app --save one --save two");
  std::cout << "native REPL grammar checks passed\n";
}
