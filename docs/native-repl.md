# Native C++17 REPL

For runnable examples of structs/classes, strings, optionals, sequence
containers, maps, sets and nested containers, see
[`examples/native-repl-values`](../examples/native-repl-values/README.md).

`clang-tracer-repl` manages a tracing session from one prompt. Commands start
an owned local server, attach to a process, upload C++ interceptor source, and
collect and inspect events. Ordinary C++ input runs locally through Clang
Interpreter. Python is not required to run the console.

## Build

The new console, its controller, generated RPC bindings and command parser are
compiled as C++17. The `c++17` base branch still selects C++20 for the existing
backend; the REPL does not inherit that requirement. Build the client alone on
Linux or macOS:

```sh
cmake -S . -B build-repl -G Ninja -DTRACER_REPL_ONLY=ON \
  -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_DIR=/path/to/llvm/lib/cmake/llvm \
  -DClang_DIR=/path/to/llvm/lib/cmake/clang
cmake --build build-repl -j2
ctest --test-dir build-repl --output-on-failure
```

Supply a matching LLVM/Clang 21 or 22 development installation, the gRPC and
Protobuf development packages and compiler plugin, and the SQLite development
package. The implementation has separate
embedding paths for LLVM 21.1.8 and 22.1.8. Set `CMAKE_PREFIX_PATH` for dependencies
outside the system search path. The existing full Linux build includes the REPL
by default; `-DTRACER_BUILD_REPL=OFF` keeps the prior backend-only build.

The two new dependency downloads have exact archive checksums:

| Package | Version | SHA256 |
| --- | --- | --- |
| replxx | 0.0.4, tag `release-0.0.4` | `a22988b2184e1d256e2d111b5749e16ffb1accbf757c7b248226d73c426844c4` |
| ANTLR C++ runtime | 4.13.2 | `0ed13668906e86dbc0dcddf30fdee68c10203dea4e83852b4edb810821bee3c4` |

Use `FETCHCONTENT_SOURCE_DIR_TRACER_REPLXX` and
`FETCHCONTENT_SOURCE_DIR_TRACER_ANTLR` with pre-extracted versions for offline
builds. Their licenses are installed with the console. gRPC and Protobuf use
the build's existing package selection; the REPL does not impose new versions.

Stage an installation without changing the live installation:

```sh
cmake --install build-repl --prefix "$PWD/build-repl/stage" --component Runtime
```

The runtime includes the facade header under `share/clang-tracer/repl/api.hpp`.
Clang/LLVM libraries, builtin headers and a compatible C++ SDK must remain
available. `--cpp-arg ARG` adds an interpreter compiler argument; repeat it for
include directories or other options. The prelude uses the build compiler's
standard-library include roots. Installing the client alone does not install a
Linux server or agent.


## Live code replacement on Linux x86-64

Use `%live preview FILE...` to inspect the exact native entries. `%live update FILE...`
previews the same saved snapshot and automatically applies an admitted group.
`%live status` lists active entries. `%live revert` restores the parent revision,
and `%live revert 0` restores the build's original entries. Run
`%live watch source/checkout.cpp source/pricer.cpp` to preview and apply saved
edits as you test. Press Ctrl-C to return to the prompt.

At build time preserve the original project files under a separate snapshot root.
Record their relative paths and SHA-256 hashes alongside the executable and exact
compilation database hashes in `clang-tracer-live.textproto`. Example shape:

```textproto
source_root: "/project/src"
snapshot_root: "/project/live-build-snapshot"
module: "/project/build/app"
module_sha256: "<SHA-256 of app>"
compilation_database_sha256: "<SHA-256 of compile_commands.json>"
inputs { path: "app.cpp" sha256: "<SHA-256 of original app.cpp>" }
inputs { path: "pricing.hpp" sha256: "<SHA-256 of original pricing.hpp>" }
```

Build affected units with debug information, `-O0 -fno-inline`,
`-fpatchable-function-entry=16,0` and a GNU ELF build ID. The manifest must
cover project dependencies. A new translation unit uses its recorded compile
profile or inherits the common profile when the original units share one.
The REPL can select the database and manifest using `--compdb FILE` and
`--build FILE`.

The initial profile admits exact symbols in the main executable and checks
the original entry padding, source signature and lowered ABI before changing
text. Related entries need a drained stack or the managed registry gate.
Each submission publishes as a single group. When preview reports a blocker,
submit independent edits separately. Optimized targets and automatic
partitioning into independently publishable groups require further coverage
verification.
The ABI check covers SysV variadic bodies, fixed-argument Win64 bodies,
non-trivial returns, and compiler-emitted lifecycle variants. An unresolved
thunk, unproven alias, or missing call coverage requires a rebuild. Revisions
keep JIT code mapped for escaped pointers and active calls.
`--retention-limit N` sets the maximum number of retained JIT generations,
including reverted generations. Reconnect to the same server to inspect
the active revision.

Empty string literals and function-local literal arrays can change with
their code. A replacement that would expose a different address for a
compiler-generated constant requires a rebuild. Changes to existing static
storage or record ABI require a rebuild or a managed migration. The ABI check
includes changes to copy, move, and destruction triviality.
Translation-unit-local functions and data require an unambiguous ELF file
marker and exact symbol. Live replacements use a patchable native entry.
A body-only edit to an existing
lambda can update already-registered callbacks when its source identity and
capture ABI match the native entry, including which variables it captures
and their order. A live update can replace a lambda and its private template
instantiations together when every call stays within the enclosing function.
If adding or removing a lambda shifts an existing capture layout to a
different compiler symbol, the update must identify the closure at both positions.
Changes to an escaping lambda with unverified identity or captures require
a rebuild. The lifetime check can be inconclusive for calls through
`std::function`, `std::ref`, range adaptors, and C callbacks.
When a recorded unit initialized the
standard streams, replacement units can reuse them. Existing native storage
keeps its verified initialization and destruction code. Changes to module
initialization or destruction require a rebuild. Native updates can use
symbols exported by standard Linux runtime libraries in the target, including
definitions interposed in its dynamic lookup scope.

`--payload-limit BYTES` sets the maximum serialized source and dependency
snapshot sent to the target for a live operation. The default is 16 MiB.
The REPL does not impose an additional outgoing RPC size ceiling. Apply can reuse
the preview's plan for the same input and revision after rechecking the
saved files and executable mappings. Set `CLANG_TRACER_LIVE_COMPILE_JOBS`
in the server environment to choose how many translation units it compiles
concurrently. The default is half the reported hardware threads, rounded
down with a minimum of one. Large submissions and a busy host may need a
longer REPL `--timeout`.

```text
%live mock "ProductStore::load(int)" --file product_fixture.cpp --function load_fixture --fixture products.txt
%live update-data shared.cpp --discover-file discover.cpp --discover-function discover
%live scan-heap --type example::Cache --type example::Account
%live update update.hpp --after-file after.cpp --after-function fixture::after --for-each Cache
```

Live mocks use exact signatures, with source-style or demangled qualifiers.
`--bind "ALIAS=SIGNATURE"` binds a verified
application callable. `ctx.original(...)` calls the unmocked implementation,
including any active live update. Replacing a mock preserves that underlying
implementation. A direct source edit to a mocked callable replaces the mock
and reports this in the candidate row. Restoring an omitted callable to its
built body restores that body behind an installed mock. Use `--recursion original`
to route recursive calls through it. `%live revert` restores the previous dispatch.

Object callbacks use a discovery function with `clang_tracer::ObjectSink`
from `<clang_tracer/live.hpp>`. A callback may take shared owners, borrowed
pointers, or per-type reference overloads. Discovery supplies each object's
existing owner or guarded borrow. Heap scans report candidates and their
evidence. With libstdc++ and matching DWARF, the scanner also discovers static
`std::atomic<std::shared_ptr<T>>` roots and atomically loads their owners.
Automatic discovery admits recognized `make_shared` storage for the exact
pointee. Other owners can use an explicit discovery callback. For a write
using `--from-scan ID ...`, the updater reacquires each candidate's original
owner. Heap addresses with unknown ownership remain read-only.
For `%live update-data`, `--module MODULE` filters against the build
manifest's verified ELF. A different mapped module is rejected before
the callback runs.

Managed migration requires application storage using
`<tracer/live_migration.hpp>` and an exported
`extern "C" tracer::live::managed::Registry* clang_tracer_managed_registry_v1() noexcept`.
Submit a C++ recipe that exports `clang_tracer_managed_update_v1`, with the
after hook in its own file if needed. Use `%live update update.hpp --managed true`
for a recipe with no hook. Include ABI-compatible application source changes
and any new layout headers with the recipe to publish them together.
Recipe and hook files can live outside the recorded source root. An
application dependency outside that root requires a rebuild to update it.
The hook may return `void` or `bool` and supports C++17.

```text
%live update update.hpp cache_code.cpp state_v2.hpp --after-file after.cpp --after-function fixture::after --for-each Cache
```

Acquire the registry gate in a stable caller before entering a function that
will be replaced alongside the managed state. Pass the caller's
`Registry::Access` into the replaceable function. The tool drains managed access,
installs the verified native entries, and runs the hook against the migrated
instances before releasing access.
If the hook fails, the tool restores the prior entries and state under the
same gate.

If a managed publication reports `RESTORATION_REQUIRED`, run
`%live recover` in the same server session. Recovery reconciles any pending
result and restores verified entry bytes when necessary. The registry stays
gated if any overwrite window contains bytes outside the two verified
versions. A target stopped after an unverified native rollback, or a target
whose server session was lost, requires external recovery.

## Prepare a probe from a binary without headers

Build a module index from a Linux x86-64 ELF executable or shared library.
Embedded DWARF and matching separate debug files provide type and signature
information. ELF exports remain searchable in stripped modules.

```text
%module index --file ./libdemo.so
%module types --filter "demo::*"
%module symbols --exported --filter "demo::*"
%module show --type demo::Packet
%module show --symbol "demo::score(demo::Packet const&)"
%module emit --symbol "demo::score(demo::Packet const&)" --output recovered
%probe prepare "demo::score(demo::Packet const&)" --generated recovered --output prepared-score
```

The index defaults to `libdemo.so.tracer.sqlite`. Use `--output INDEX` to name
it or `--debug-file FILE` to supply a matching companion. To index a live module
using the REPL's local server, run `%modules --details` and pass its exact
module path and token to `%module index --module PATH --mapping TOKEN`.

Indexing selects the new index for the session. In another REPL,
`%module use INDEX` selects a saved index. With no headers or explicit
signature, preparation checks the explicit `--module-index` first, then
the `<ELF>.tracer.sqlite` sidecar when you pass `--module ELF`, then the
selected index, then `module-index.sqlite` in the command's working directory.
When `--module` is omitted, it uses the ELF path recorded in the index.

List commands accept glob filters, `--format json`, and optional
`--limit N` and `--page TOKEN`. Use the full C++ signature to select an
overload, or `--id ID` when a name is ambiguous. Symbols that share one address
and kind (the `C1` and `C2` constructors of a class, folded or aliased
functions) are one callable, so a lookup by name returns the one with debug
information instead of reporting `ambiguous_symbol`. The index preserves missing
type and layout information. Symbols with incomplete signatures can still be
looked up. Supported indexed signatures use scalar, pointer and borrowed
reference parameters and results. A record passed or returned by value is
prepared with a type context: `--include HEADER --compdb PATH` (and optionally
`--translation-unit FILE` and compiler arguments) on `%probe prepare`, or the
`includes`, `compilation_database`, `translation_unit` and `extra_arguments` of
`prepare_probe`. The headers define the types and need not declare the callable.
The preparer compiles the indexed parameter and result types in that context, checks
each by-value record against the size recorded in the debug information, and
builds the typed adapter that source preparation builds. Without a context the
error names the record that needs its definition. A selector written without ABI
tags selects the unique callable that carries them; the package keeps the tagged
selector. The generated `views.hpp` contains read-only
accessors for supported fixed-offset fields, and the manifest lists omitted
fields. `--generated` is optional. The preparer can regenerate the checked C++
from the index.

The prepared package embeds its declarations and accessors. A callback can
use them directly. This example reads a scalar field from the borrowed argument.

```cpp
template <> class Interceptor<int(const demo::Packet&)> {
public:
  long long pre(const Call& call) {
    return tracer_recovered::demo::PacketView::value(call.argument<0>());
  }
  long long post(const Call& call) { return call.result<int>(); }
};
```

In the attached REPL, validate and inject the package.

```text
%probe validate "demo::score(demo::Packet const&)" --callback observer.cpp --prepared prepared-score --prepared-mode require
%probe inject "demo::score(demo::Packet const&)" --callback observer.cpp --prepared prepared-score --prepared-mode require
```

The native C++ API uses the same index and preparation workflow.

```cpp
auto index = tracer.open_module_index("libdemo.so.tracer.sqlite");
auto score = index.find_symbol("demo::score(demo::Packet const&)");
auto packet = index.find_type("demo::Packet");
index.prepare_probe(score.id, {}, "prepared-score");
```

Standalone C++ callers can include `<tracer/module_index.hpp>` and link
`tracer_module_index`. Use `tracer_module::ModuleIndex::build` with
`tracer_module::ModuleSource::file(elf_path)` to build an index or
`ModuleIndex::open` to reuse one.

## Start and attach

On Linux x86-64 with the native server and agent installed:

```sh
clang-tracer-repl --attach 12345
# Optional explicit build-tree server:
clang-tracer-repl --server /path/to/build/clang-tracer-server --attach 12345
```

The console creates a private endpoint, starts its server in a separate process
session, waits for readiness, and attaches before returning to the prompt.
Agent discovery is performed by the server; `--agent PATH` is an override.
Server lookup checks an adjacent executable and then `PATH`.

For an existing server:

```sh
clang-tracer-repl --endpoint 127.0.0.1:50051 --attach 12345
```

An explicit endpoint, including `CLANG_TRACER_ENDPOINT`, connects to that service
and never silently starts a replacement. The PID belongs to the server host.
The existing tracing service's permissions and target/ABI restrictions apply.
The macOS client connects to a Linux server; it cannot start a Linux backend
locally.

With an owned local Linux server, `--process NAME` matches executable paths.
`%attach` without a PID opens the process picker; multiple matches require
choosing a displayed PID. The picker shows each candidate's executable and Linux
start time and checks the selected identity at attach. `%processes --filter TEXT`
lists the same local candidates. In scripts, use `%attach PID --start-time TICKS`
to attach only when the PID still has the displayed start time.
Remote process enumeration is not in the service API, so remote attach uses an
explicit PID.

### Launch a local application

Build the application with the installed C++17 `<tracer/launch.hpp>` header and add
a checkpoint at the start of `main`, before starting threads or calling the
code you want to trace. It returns immediately on an ordinary run. Treat a
failed checkpoint as a startup failure.

```cpp
#include <tracer/launch.hpp>

int main() {
  if (!tracer::launch::wait_for_resume())
    return 125;
  return run_application();
}
```

Use these commands in the native REPL on Linux x86-64. With the REPL's private
server, only that server may attach to the launched application. With any other
endpoint, including `CLANG_TRACER_ENDPOINT`, the server must run on the same
host as the REPL, and the launched application accepts any tracer the host's
tracing policy allows.
`%launch` selects the attached session and holds the application at the
checkpoint while you install probes.

```text
%launch ./app --arg "example input" --env MODE=test --cwd ./work --stdin ./input.txt --timeout 5
%probe inject "app::start()" --callback observer.cpp
%resume
%terminate
```

The earliest traceable work is the first eligible call after the checkpoint.
The loader, global constructors, and any earlier application code have already
run. Repeat `--arg` for arguments and `--env NAME=VALUE` for overrides to the
inherited environment. Relative paths are resolved from the REPL's working
directory. Standard input defaults to `/dev/null`. Use `--stdout NEW_FILE`
and `--stderr NEW_FILE` to choose output files. The REPL reports the paths and
otherwise creates private log files. Existing files are protected from overwrite.

`--timeout` bounds the wait for the checkpoint in seconds. It defaults to
the REPL timeout, which also applies separately to attach. Setup or attach
failure and readiness timeout terminate and reap the child. `%resume [PID]`
and `%terminate [PID]` use the selected target when PID is omitted.
`%terminate` kills and reaps the launched child whether paused or resumed.
The REPL retains ownership after detach and terminates any remaining owned
children on exit. Use `%status` to list owned targets and reap any that have
already exited. Only the launched process is managed.

If an attach reply fails or times out, the operation may still finish on the
server. The console reports the endpoint, PID and newly observed candidate
session IDs, blocks automatic retries for that PID, and reconciles again on
`%status` and exit. Inspect `%sessions` and explicitly `%detach SESSION` when
appropriate. Candidates are never assumed to belong to this console on an
external server; recovery information is retained until explicitly resolved.

### Call a registered function in the paused target

Register each callable at the startup checkpoint. The application compiler
checks the function pointer's argument and result types. The name is an exact
match to the name you register and can distinguish overloads.

```cpp
#include <tracer/launch.hpp>

double scale(int value, double factor) { return value * factor; }

int main() {
  using tracer::launch::named_call;
  if (!tracer::launch::wait_for_resume(named_call("app::scale", &scale)))
    return 125;
  // Continue normal application startup.
}
```

```text
%launch ./app
%call app::scale --arg 6 --arg 1.5
%resume
```

The result line shows the type and value, such as `type=double value=9`.
Registered functions accept up to eight arguments drawn from `bool`,
32-bit and 64-bit signed and unsigned integers, `float`, and `double`.
The same types and `void` are available for results. Enter decimal integers,
finite decimal floating-point values, and `true` or `false`. Wrong argument
counts and invalid values are rejected before execution. Pointers, references,
objects, variadic functions, and functions with an implicit receiver are
outside this interface.

Calls run one at a time on the thread that entered the checkpoint, before
`%resume`. Choose functions that are ready to run at that point in startup.
Their side effects remain in the target, and an escaping C++ exception is
reported as a failed call. Returned scalars are copied into the REPL's reply.
Calls require a target launched by this REPL with a registered checkpoint.

Use `--timeout SECONDS` to bound how long the REPL waits. Timeout or
interruption leaves the call pending and it may continue running. Use
`%call-result [--timeout SECONDS]` to collect its reply. A pending call
blocks another call, resume, or probe changes on that target.
`%terminate` still kills the owned target if it cannot finish.

## Browse a local C++ target

```text
%threads
%modules --filter libdemo.so --details
%symbols --filter Calculator --addresses
%symbols --address 0xADDRESS --mapping TOKEN
```

`%threads` shows thread IDs, names and start times for the selected process.
`%modules` lists application module paths from the selected attached process.
`--filter TEXT` matches a case-sensitive substring of the full path. Add
`--details` for file-backed executable address ranges, file offsets, device
and inode, and the ELF build ID when the backing file can be verified. The
mapping token describes the session's full snapshot, including when the
display is filtered.

Use the C++ API at the prompt or in a REPL script.

```cpp
auto paths = tracer.modules("libdemo.so");
auto module = tracer.module_info(paths.at(0));
for (const auto& entry : module.mappings) { std::cout << entry.begin_address << ' ' << entry.build_id << '\n'; }
```

Call `tracer.modules()` to list all application module paths. Its `ModuleList`
result supports iteration, `size()`, `empty()`, and `at()`. The paths are
also available as a vector in `.paths`. Pass an exact path from the list or a
unique exact filename to `tracer.module_info()`.
Missing or ambiguous names throw `std::invalid_argument`. The result includes
`path`, `mapping_token`, and `mappings`. Each mapping has `begin_address`,
exclusive `end_address`, `file_offset`, `device`, `inode`, and `build_id`.

`%symbols --addresses` shows runtime and ELF entries for supported C++ callables
when there is a unique verified mapping. For reverse lookup, copy a runtime
address and the `mapping=` token from the same session. Addresses inside a
supported callable also work. If the mappings or backing files change, take a
new snapshot before using an address. The token checks observed mapping
identity. An unload and reload of the same image at the same address between
snapshots can produce identical observations.

## Capture local syscalls or CPU samples

Attach to a running Linux x86-64 target using the REPL's own local server,
then choose a capture:

```text
%syscalls --timeout 2 --count 256
%sample cpu --timeout 2 --count 256
```

`%syscalls` reports separate entry and exit records with the syscall number
and the raw kernel return value on exit. `%sample cpu` reports user-space
instruction addresses at roughly one sample per 10 ms of scheduled CPU time.
Each record carries the process ID, thread ID, and a monotonic nanosecond
timestamp on the same clock as probe events. Use a current mapping snapshot
and `%symbols --address` to look up a sample address.

Each capture snapshots and verifies up to 64 existing target threads.
Threads created after that snapshot and child processes are outside the
capture. The command releases its kernel resources before printing records
in timestamp order. It stops on timeout, the record limit, Ctrl+C, or the
exit of all monitored threads. The defaults are two seconds and 256 records,
with ceilings of 60 seconds and 8192 records.

The summary reports kernel loss, throttle notifications, and samples
discarded at the requested limit separately. Kernels with a perf loss counter
include loss still pending at shutdown. On older kernels, `loss_accounting=records`
counts loss notifications the kernel wrote to the ring. Collection boundaries,
loss, and the record limit can leave individual syscall entries or exits
without a partner. These pilot records are printed by their capture command.

Syscall capture reads the raw syscall tracepoint IDs and formats from tracefs
and opens the events through perf for each target thread. It needs tracefs
read access and permission to open those events. CPU sampling uses a user-space
perf task-clock event and can work under a policy that denies syscall tracing.
Both modes report permission failures directly. Perf events allow the target
threads to continue running. A syscall-stop backend based on ptrace would stop
them at each syscall boundary and compete with the injector for ptrace ownership.
[Linux event tracing](https://docs.kernel.org/trace/events.html) ·
[Perf permissions](https://docs.kernel.org/admin-guide/perf-security.html) ·
[perf_event_open](https://man7.org/linux/man-pages/man2/perf_event_open.2.html) ·
[ptrace](https://man7.org/linux/man-pages/man2/ptrace.2.html)

The syscall integration test accepts an optional CMake
`TRACER_SYSCALL_TEST_LAUNCHER` path. `tests/perf_test_launcher.c` provides a Linux
launcher that keeps the calling user's UID and carries only `CAP_PERFMON` into
the test and its children. Install it root-owned, executable only by the intended
user/group, with `cap_perfmon=ep`. That group also needs traversal of tracefs and
read access to `events/raw_syscalls/{sys_enter,sys_exit}/{id,format}`; no trace
control write access is needed. This allows ordinary CTest execution without
sudo or lowering `kernel.perf_event_paranoid`. The default test command is
unchanged when no launcher is configured.

## Preview a bulk trace

```text
%trace preview --module 'libapp*' --include 'app::*' --exclude 'app::detail::*' --save trace.textproto
%trace preview --exact "Calculator::multiply(int, int) const"
%trace preview --manifest trace.textproto
```

Run the preview after attaching to a local Linux x86-64 C++ application.
Repeat `--module` to match any executable module by basename or path.
`--include` and `--exact` combine their selections, then `--exclude` removes
matches. Globs are case-sensitive and support `*`, `?` and bracket patterns.
They match either qualified names or full signatures. Use `--exact` to choose
an overload by its full C++ signature. Quote patterns at the REPL.

The dry run reads executable mappings, ELF symbols and DWARF, including matching
separate debug files. It reports a live entry when one can be verified.
`DWARF_SUPPORTED` means the entry passed static ABI checks. Callback compilation
and installation checks run separately. A virtual method with a body is a
concrete entry and reports `DWARF_SUPPORTED` like any other function.
Unsupported entries and ambiguous selections show a reason. Narrow a
duplicate signature with `--module`.

Several symbols can name the same code: an explicit alias, functions that the
linker folded (identical code folding), or the identical `C1` and `C2`
constructor bodies. When selected symbols share one runtime entry, the preview
picks the first `DWARF_SUPPORTED` one (in selector order) as the primary and
reports each other name as `ALIAS` with `reason="alias of <primary symbol>"`.
Rows show `symbol=` so the names can be told apart. One probe on the entry
observes every name, so aliases are not ambiguous and get no probe of their own. Select
the primary together with its aliases; an alias alone has no DWARF description
of its own and stays `UNSUPPORTED` in a bulk selection. Symbols at one entry
without a `DWARF_SUPPORTED` primary stay `AMBIGUOUS`. `%probe inject` accepts
an alias by its demangled signature or by its mangled linkage name (for example
`_ZNK4demo4Twin7aliasedEi`) and binds it to the DWARF subprogram at the same
address, so the probe sits on the shared entry and sees calls through every
name. A symbol that owns a subprogram of its own, as linker-folded functions do,
keeps that description.

Sharing code does not prove that two names have compatible typed contracts.
The preview checks every concrete DWARF description at a selected entry,
including names outside the selection. Different argument or result types,
receiver or object layouts, or unsupported peer descriptions make the entry
`AMBIGUOUS` with an incompatible-ABI diagnostic. Bulk apply and single-probe
injection refuse the entry before modifying code. Prepared injection performs
the same check when matching DWARF is available; packages remain usable without
DWARF. This check conservatively requires matching complete typed descriptions,
not merely identical instructions or register assignments.

The capacity line reports retained probes and `limit=unlimited`. Probe storage
grows as needed; allocation can still fail when process resources are exhausted.

Sessions, snapshot-watch method lists, shared-context hook registrations,
invocation bookkeeping, probe arguments, and named callback values use growing
storage. Callback source, compiler metadata, plugins, and prepared packages have
no separate application size ceiling; transport representation and allocation
failures still apply. Native event and callback-log queues grow with pending
work. Large native events use sealed file descriptors instead of truncating to
the inline datagram threshold. Log messages are not shortened to 192 bytes.

Existing configurable budgets and their defaults are unchanged: snapshot
sizes/depths, history and REPL retention, shared-context transport memory,
operation timeouts, and memory read/scan requests retain their settings.
Growing queues may use more memory when consumers are slow. Allocation,
transport, and callback failures still report through existing diagnostics.
The native bootstrap is version 34; update the server and agent together.

The preview runs without installing probes, stopping target threads or executing code inside
the target. `--save` creates a new versioned text-protobuf file with selection
rules. Reusing it resolves against the current session and mappings.

## Apply and remove a bulk trace

```text
%trace apply --manifest trace.textproto
%trace apply --manifest trace.textproto --callback observer.cpp
%trace remove BATCH_ID
```

Apply re-resolves the manifest against the selected session. The default
Clang JIT observer records typed PRE and POST events. With `--callback`, the
same C++ source is compiled for each matched function. Every match must be
DWARF-supported. There is no fixed probe-count limit. Ambiguous or
unmatched selections, entries requiring prepared packages, and entries with
active probes block installation. An `ALIAS` row gets no probe of its own: apply installs
one probe on the primary and reports the alias as `ALIASED` with that probe, so
calls through any of the names produce events. The events carry the primary's
selector, because the entry cannot tell which name the caller used.

The REPL prints the batch ID before applying and reports the status of each
entry. Apply has a 120-second default deadline. Starting the REPL with
`--timeout SECONDS` overrides it. If installation fails or is cancelled, the
server restores this batch's probes in reverse order. If apply loses its reply
after a timeout or interruption, the REPL uses a separate deadline to confirm
restoration or retry it. Use the same batch ID with `%trace remove` to retry
any pending restoration. Removal is repeatable for a retained batch in its
original session.
Removal and rollback restore entry bytes. The agent still retains compiled
slots until the target exits.

## Observe constructors and destructors

Constructors and destructors are ordinary callables with several entry points.
The Itanium ABI gives one source constructor a complete-object entry (`C1`) and
a base-object entry (`C2`), and one destructor a complete-object (`D1`),
base-object (`D2`) and deleting (`D0`) entry. A compiler often emits one body
for both names (aliases at one address). A class with virtual bases needs
distinct code: its base-object entries receive a hidden second argument, the
VTT pointer, and `delete` through a base pointer reaches `D0` through a virtual
thunk.

```text
%probe inject "app::Account::Account(int)"
%probe inject _ZN3app4LeafC1Ei
%probe inject _ZN3app4LeafD0Ev
%trace preview --include 'app::Leaf::*'
```

On the DWARF path a selector that names one entry point installs like any
other callable. When one declaration has several entry points at different
addresses the selector is ambiguous and the error lists each entry point with
its linkage symbol (`void app::Leaf::Leaf(int) [_ZN3app4LeafC1Ei]`). Pass that
symbol as the selector to probe exactly that entry point. Naming the other
variant of an aliased pair (for example `C1` when DWARF describes the shared
body as `C2`) selects the same code. Every variant can be probed this way,
including `D0` for a destructor reached through a base pointer.

The hidden VTT pointer is a real register argument. Events show it ahead of the
declared arguments (`__vtt_parm=0x401810, x=35` with GCC, `vtt` with Clang) so
`Call::argument<N>()` keeps the machine argument order, but it is not part of
the selector. Nested construction fires one PRE/POST pair per level for one
object: `Leaf::Leaf` (`C1`) calls `Mid::Mid` (`C2`), which calls
`VBase::VBase` (`C2`).

`%trace preview` reports a selector with several entry points as one
`DWARF_SUPPORTED` row each (`reason="constructor/destructor variant SYMBOL"`),
and one row for names that share a body. `%trace apply` installs one probe per
row and tells the rows apart with `reason="constructor/destructor entry SYMBOL"`.
A virtual destructor is concrete here, like any virtual method with a body.

A prepared package binds the complete-object entry point (`C1` or `D1`) of the
C++ selector, the one called for a most-derived object, and spells constructors
without a return type. A constructor or destructor of a class template is
selected from an explicit instantiation, for example
`%probe prepare "app::Box<int>::Box(int)" --include box.hpp`. The receiver of a
constructor is raw storage on entry, so the built-in receiver snapshot is taken
when the constructor returns (`receiver_sampled_at_return`) and there is none in
the PRE event. The deleting destructor (`D0`) and the base-object entries
(`C2`/`D2`) cannot be called from source; preparing a linkage symbol for one is
refused with a message that points to `%probe inject SYMBOL` on the DWARF path.
`%probe prepare ... --signature ... --member` accepts a constructor or
destructor from ELF symbols; two names for the same code are one callable and
entry points at different addresses stay ambiguous.

Constructors and destructors that the compiler inlined have no symbol and
cannot be observed.

## Probe virtual methods

A virtual method with a body (a base implementation or an override) is a concrete
function at its own address. `%symbols`, `%trace preview`, `%probe inject`, the
module index and prepared packages treat it like a non-virtual method, and the
probe fires for calls through a base reference or pointer because the vtable slot
points at the patched entry. An override that is reached through an adjusting or
covariant-return thunk is called through a separate thunk symbol with no debug
information of its own; the thunk is not probed, and selecting it by linkage name
says so.

What decides is whether the module defines a body, not whether the method is
marked pure. A pure virtual method that is defined (`virtual int rank() const = 0;`
with `int Shape::rank() const { ... }`, or a pure virtual destructor, which always
has a body) is an ordinary callable on every route. A virtual declaration that
nothing defines has no entry to patch, and selecting it reports `no concrete
implementation entry` with the declaration's name:

- on the DWARF route, when the module is named (for example `--module libdemo`)
  so that its debug information is read;
- in the module index, where such a declaration is listed with kind `declaration`
  and diagnostic `no_concrete_entry`. A function with the same name wins a lookup
  by bare name;
- with `--include`/`--compdb` and `--module`: preparation is refused and the error
  lists the concrete overrides the supplied headers define. Only those headers are
  searched, never the loaded modules. None is chosen for you: prepare the override
  you want by its full selector, one package per override. Without `--module`
  nothing says whether a body exists, so the package is written with a note that
  lists the same overrides, and installing it fails where no module defines the
  method.

`%object-probe` accepts a polymorphic receiver, including its non-virtual
methods. Derived classes are looked for in the debug information of the selected
module and of the main executable. A class with none there keeps the
complete-object proof from its constructor callers: a construction counts as a
complete object only when it is called from a verified ordinary caller, so a base
subobject built by a derived class in another module is reported as
`LIFETIME_UNCERTAIN`, not as a created object. A polymorphic class with derived
classes there cannot prove that a constructor or destructor call is for a complete
object, because a derived class runs the same entries for its base subobject.
Start still succeeds and reports `object identities remain provisional`; the
lifetime sites are listed as provisional instead of complete-object entries.
Clang emits the deleting destructor of an abstract class as a bare trap that
nothing can run; that one is not a lifetime entry. GCC emits a real one, which is.
A non-polymorphic class with derived classes is still refused.

## Read and scan mapped memory

```text
%memory maps
%memory read 0xADDRESS --mapping TOKEN --count 32
%memory read 0xADDRESS --mapping TOKEN --type i64
%memory scan 0xADDRESS --mapping TOKEN --count 4096 --pattern "48 8? ?? ff" --limit 16
```

Run these commands after attaching to a local Linux x86-64 target. Copy the
token after `memory mapping=` and use an address from one of the listed
ranges. Ranges include anonymous and file-backed mappings, with permissions
shown as reported by Linux. The memory token is specific to the attached
session and its memory map.

Use `--count` for a hex and ASCII dump of 1 to 65536 bytes. Use `--type`
for one little-endian `u8`, `u16`, `u32`, `u64`, `i8`, `i16`, `i32`, `i64`,
`f32` or `f64` value. Reads can cross page and mapping boundaries when the
entire span is readable. A gap, inaccessible page, or short kernel read
fails the request at the first affected address and returns no bytes.

The server checks the mapping snapshot and target identity around each
read or scan. Run `%memory maps` again after any mapping or permission change.
The target keeps running during inspection, so bytes can change while
they are copied. An unmap and remap with identical visible metadata between
checks can produce the same snapshot.

Scans accept 1 to 1048576 bytes and nonempty patterns. Separate hex
bytes with spaces. Use `??` for an entire wildcard byte, or `8?` or `?f`
for a wildcard nibble. To choose individual bits, append a colon and a
same-length hex mask, as in `"13 37 : 1f ff"`. A bit participates only
if the explicit mask enables it and the bit belongs to a non-wildcard nibble.

Matches are reported in ascending address order and can overlap or cross
adjacent readable mappings. The default match limit is 64 and the maximum
is 1024. `truncated=true` means the scan found at least one more match.
A scan fails without returning matches if any part of its requested range
is unreadable or the snapshot changes during inspection. The scan uses the
configured operation timeout and supports Ctrl+C.

## Preview a verified function entry

```text
%memory maps
%probe entry "Calculator::multiply(int, int) const" --mapping TOKEN
%probe entry --module /absolute/path/to/app --elf-address 0xELF_VA --abi linux-x86-64-sysv --mapping TOKEN
```

Use the token from the attached session's memory snapshot. A named entry
uses DWARF. The explicit form requires the exact mapped module path and a
link-time ELF virtual address. It accepts an exact function symbol start
or an exact `.eh_frame` range start in a stripped image. The ABI label in
that form is supplied by the caller. The preview verifies executable
mapping identity and compares the live bytes with the ELF file, which
must be a readable regular file of at most 128 MiB.

The preview disassembles up to 64 verified entry bytes and follows direct
branches within that window. Call targets are reported without following
them. Indirect targets are shown as unresolved. `patch_size` shows the
instruction-aligned window accepted by the current copy-only detour policy.
If the policy rejects the entry, the preview shows the reason. It performs
no installation or writes.

## Probe a variadic function

A function or method that ends in `...` (`int log(const char *fmt, ...)`)
can be probed when its debug information is available. The preview marks it
`DWARF_SUPPORTED` with the note `variadic, fixed arguments only`.

```text
%probe inject "gaps::vlog(const char*, ...)" --callback observer.cpp
```

`pre()` receives the fixed arguments only. The variadic tail is forwarded,
never captured: an entry stub saves every argument register, including the
vector registers and the `%al` count, runs `pre()`, restores them and jumps to
the original with its stack untouched, so integer, floating-point and stack
arguments reach the original unchanged. Nothing is copied, so no size limit
applies.

Because the original runs after the probe, its return cannot be observed. The
agent refuses, with a precise message, a `post()` that is not empty, argument,
result or replacement control, calling the original, exception tracing,
receiver sampling at return, `--stack-depth`, shared-context callbacks,
prepared packages and a call-site patch. Only SysV x86-64 is covered; other
targets need their own forwarding proof. The trampoline page of a removed
variadic probe stays mapped, because a late thread can still be inside the
stub.

## Probe a short getter

`%probe inject` uses the `auto` backend by default. It keeps the verified
entry jump when the overwrite window and relocation fit. The installed
probe reports its backend, selection reason, and patch address.

```text
%probe inject "demo::Circle::get_radius() const" --backend auto --caller "demo::call_radius(const demo::Circle &)" --stack-depth 6
%record getter.db --sqlite --phase POST --probe PROBE_ID --count 4 --timeout 30
%detach
```

For a supported short integer getter, `--caller` selects a named function
in the same module. The call-site backend requires one verified five-byte
direct call to the getter and an executable relay within rel32 range of the
next instruction. It traces calls through that site. Use `--backend entry`
to require an entry jump.

When auto has no verified caller or no reachable relay, the trap backend
copies the complete getter and installs one `INT3` at its verified entry.
The server redirects owned traps to the normal wrapper, leaving the
application's return address on its stack. The initial supported body is
a 32-bit load from the receiver followed by `ret`. An existing ENDBR64
stays in place and selects the trap path. The trap owns execution control for its session and
restores its byte at stop, detach, or a thread or process creation stop.
Remove a fallback probe before replacing it.

## Register a C++ type for object probing

`%object-probe` prepares a package, binds it to a Linux x86-64 process,
and controls its admitted lifetime hooks and typed method observers under one
registration ID. The target's ELF remains on disk and the tracer verifies live
patch windows before activation.

Prepare without an executable or an attachment. Pass the original header,
compilation database and translation unit and select each exact method with
`--method`. The package embeds the callback source and prepared method
adapters. For example, an interceptor for a `Counter` method can use the
registered lifetime ID alongside its ordinary call ID.

```cpp
template <> class Interceptor<tracer::ResolvedSignature> {
public:
  long long pre(const Call& call) {
    return static_cast<long long>(call.object_id());
  }
  long long post(const Call& call) {
    return static_cast<long long>(call.object_generation());
  }
};
```

```text
%object-probe prepare demo::Counter --include ./counter.hpp --compdb ./compile_commands.json --translation-unit ./counter.cpp --method "demo::Counter::add(int)" --callbacks ./callbacks.cpp --output ./counter.object
%attach PID
%object-probe preview --package ./counter.object
%object-probe start --package ./counter.object
%object-probe status REGISTRATION_ID
%object-probe stop REGISTRATION_ID
```

The preview shows verified lifecycle and method patch windows. A method-only
package can use the attached process's uniquely mapped method image. Use
`--method-module` to disambiguate. Start revalidates the binding, stages the
patches, and admits callbacks only after publication. Record lifetime and write events with `%record --probe
REGISTRATION_ID`. Start also prints the member probe IDs for selecting normal
PRE and POST events. Callback failures record the call ID and phase.
Use `--callback-errors only` or `--callback-errors exclude` with `%collect`,
`%record`, or `%events open`. C++ analysis can read
`Event::callback_error()` and `Event::callback_error_message()`.
Each callback sees the object ID and generation copied at entry. Borrowed receiver views follow the usual interceptor lifetime.

For individual writes, prepare a field and its writer. Omit `--code` to use
writer discovery from the original compilation database. When the writer is
already known, select it explicitly and use `--dwarf-writers` for a write-only
package prepared without a compilation database.

```text
%object-probe prepare demo::Counter --field value --code "demo::Counter::set(int)" --dwarf-writers --output ./writes.object
%object-probe preview --package ./writes.object
%object-probe start --package ./writes.object
```

For a writer in an attached shared library, pass its mapped name with
`--module`. `--follow-calls` is available for write-only packages.
Use `--first-seen` with a write-only package and a standalone executable writer. Follow the
coverage counts in status when the writer reaches native callees. A combined
registration requires disjoint method and writer patch windows. A verified
identity requires evidence that the constructor built a complete object and
that the watch covers its destruction. Evidence can come from a distinct
complete-constructor entry, a verified caller outside constructors and destructors,
or a call through a verified PLT entry for the complete-constructor symbol.
Caller proof for a shared constructor entry relies on debug information that
describes inlined construction. `__attribute__((nodebug))`,
`-gno-inline-line-tables`, or link-time inlining from a unit without debug
information can hide an initializer and make base-subobject construction
appear complete.
An incomplete application type in the caller's debug information can leave
identity provisional, including when a pointer could refer to a derived heap
object. For application classes, caller proof ignores standard C++ library
records whose DWARF shows only built-in or standard-library template arguments.
It also ignores pointers and references to the glibc records for `FILE`, `tm`
and `DIR`. Incomplete template argument information keeps identity provisional.
A receiver can have provisional identity when construction predates attach
or bypasses a watched constructor, as with a trivial copy. Ambiguous
construction, duplicate lifetime symbols and incomplete destructor coverage
can also leave identity provisional. Its callback reports
`identity_verified() == false` with zero object ID and generation. An observed
destructor in a registration with methods can report zero-ID teardown for a
receiver already observed with provisional identity at the same address.
Duplicate lifetime checks use the application mappings present at binding.
An unreadable mapped application file leaves coverage incomplete. A fresh
binding evaluates libraries the target loaded later.
Live method and code-cache events arrive independently. JSON export orders
each grouped registration's retained events by monotonic observation time.
The event sequence remains the server's arrival cursor. Correlate verified
observations by registration, object ID and generation.
Choose a fresh output path for each preparation.

## Trace object lifetimes and state in a prebuilt binary

Use the full Linux build on x86-64 or AArch64, with the REPL, server, and agent from the same build. Supply the existing ELF and its matching DWARF, either embedded or in a matching separate debug file. The watch installs patches in process memory. The application executable and source files stay intact.

On `c++17`, use that branch's preparation tools to generate typed adapters and object watch plans from the existing binary and its original compile commands. Regenerate typed adapters created on `main` before preparing a watch on `c++17`.

The plan records the capture mode you select during preparation.

- **Individual writes.** Select one `--field` and a writer with `--code`. Use `--backend code-cache` to run supported stores in the target without a ptrace stop for every write. `--backend ptrace` is the default and steps verified stores for diagnostic runs. By default, the watch samples values and reports changes. Start a saved write plan with `--no-values` to record `FIELD_WRITTEN` for each completed admitted store, including same-value stores, without field samples. The backend is part of the saved plan.
- **Method snapshots.** Use `--on` with the original header and compile command to compare the receiver at verified entry and return boundaries. A snapshot delta describes the net change during one call. Supply the synchronization policy that protects the sampled state. See [method snapshots](#prepare-an-object-watch-for-method-snapshots).

### Run a scalar write watch on x86-64

From the repository root on Linux x86-64, use a full build in `build` with tests enabled. Build the demonstration fixture once and start it in the first terminal. It prints its PID and waits for input.

```sh
cmake --build build --target repl-object-plan-target
sh -c 'printf "PID=%s\n" "$$"; exec "$1"' _ ./build/repl-object-plan-target
```

From the same directory in a second terminal, open the REPL. Use a fresh package directory and SQLite path for each run.

```sh
./build/clang-tracer-repl --server ./build/clang-tracer-server --agent ./build/libclang_tracer_agent.so --fail-fast
```

Prepare the plan before attaching. Then replace `PID` with the printed PID and check that preview reports `binding=same-build` and a verified store site. Start installs the redirects and prints the watch ID.

```text
%object prepare demo::PlanRecord --module ./build/repl-object-plan-target --field value --code "demo::write_value(demo::PlanRecord &)" --backend code-cache --output ./record-watch
%attach PID
%object preview --plan ./record-watch
%object start --plan ./record-watch --stack-depth 4
%record object-writes.db --sqlite --name object.trace --probe WATCH_ID --count 2 --timeout 30
```

Replace `WATCH_ID` with the ID printed by start. While `%record` is waiting, enter `g` in the first terminal. The fixture prints `value=23`. The recorder should report `received=2` and `complete=true` for the creation and the write from 17 to 23.

```text
%object status WATCH_ID
%object stop WATCH_ID
%detach
%events open object-writes.db --as saved
%events list saved
%events show saved --index 1
%events stack saved --index 1
```

Stop restores the verified instruction bytes. Check `active=no` and `restoration_pending=no` before detaching. If restoration is pending, retry stop using the same ID. Replay works after detach, including in a fresh REPL. Enter `q` in the first terminal to exit the fixture. To repeat with `--no-values`, restart the fixture, reuse the write plan, add the flag to `%object start`, and use a fresh recording path. The two events are still creation and a store, with the store shown as `FIELD_WRITTEN`.

For a writer in a shared library, prepare against both the main executable and
the library that contains the writer. A lone `--module` path that names a shared
object is not an executable and is rejected. For example:

```text
%object prepare demo::Record --executable ./build/app --module ./build/libdemo.so --field value --code "demo::write_value(demo::Record &)" --backend code-cache --follow-calls --output ./record-watch
```

Use the same `--module` when starting or previewing the plan if the mapped
library has a different path. Without `--module`, writer lookup first checks
the main executable; if the writer is found in exactly one mapped shared ELF,
the error names that module and the option to use. Shared writers with calls
need `--follow-calls`; the diagnostic names the selected module and the flag.
Call following is available only for standalone writes: it cannot be combined
with owner or collection scopes, `--caller`, `--writer-entry`, or `--first-seen`
unless first-seen has a supported structured value layout.

### Read coverage and cleanup status

- Review the resolved fields, writer sites, and binding status in preview. Preview is read-only. A same-build restart resolves fresh live addresses. A compatible rebuild requires verifiable field and code bindings. Missing or mismatched evidence can prevent a watch from starting.
- Lifecycle events require observable, unambiguous construction and teardown. An out-of-line copy of an inline constructor or destructor can provide the boundary if its ABI is verified. A fully inlined or optimized-away call can leave a partial timeline. `--first-seen` can scope a supported standalone write watch to one verified writer invocation when construction is unavailable.
- On x86-64, a short lifetime boundary can use verified alignment NOPs after the function. A short destructor return can also jump through the relocated entry window. If the mapped ELF lacks a safe redirect for a required entry or exit, use `--backend ptrace` for the lifetime trace.
- When completion must be observed after a direct call, a tail jump into the lifetime boundary requires a verified continuation. Preview and start reject unverified tail callers because they can bypass the return hook.
- Ptrace can observe stores in a writer that ends in an indirect call or jump when every block in the writer is decoded and any gaps contain only alignment NOPs. It observes the selected writer's stores. An indirect jump with unverified blocks, such as an unresolved jump table, is refused.
- When the complete and base constructors share an entry, a verified direct call from outside constructor and destructor frames can identify a complete construction. When a known derived type can initialize its base as an aggregate, these shared entries remain uncertain unless stronger evidence is available.
- On x86-64, scalar watches admit verified 32-bit integer arithmetic, bitwise and shift updates. For locked atomic instructions without a returned old value, code-cache records the write and reports that the values could not be verified. Ptrace can sample the values while target peers are parked.
- Collection and pointee watches require verified mutation boundaries and supported identities. Unverified inline paths can leave coverage gaps. Tagged-union decoding uses a verified integral or enum discriminator and declared cases. Untagged union stores retain the overlapping bytes.
- Native capture covers admitted code and threads. Generated helper windows can leave signal or stack gaps, including AArch64 scalable signal records that exceed the fixed Linux signal frame. Shared-file identity correlates recordings across processes, where ordering can remain partial.
- Use `%object status` to check drops, unsupported sites, coverage gaps, and capture limits. Use `%object stop` or `%detach` to retire the watch and restore patches. See the [verification record](../object-watch-progress.md) for the exercised cases and limits.

## Prepare an object watch for method snapshots

Prepare from the original headers and compile command. The package contains the generated adapter and the verified ELF entry. Declare the synchronization that protects the receiver and any storage the adapter follows. Use `thread-confined` when that graph is accessed from a single thread. Use `caller-lock` when the caller holds the application's lock over the method and both samples. Use `stable-at-boundaries` when the application establishes safe entry and return samples, for example by joining a child writer before return. For the Portfolio commands below, run the rebalance while `%record` is waiting and substitute the PID and watch ID from your run.

```text
%object prepare demo::Portfolio --module ./portfolio --include ./portfolio.hpp --policy ./snapshot-policy.hpp --compdb ./compile_commands.json --translation-unit ./portfolio.cpp --on "demo::Portfolio::rebalance()" --field legs --field risk --key legs=id --key risk=key --synchronization thread-confined --output ./portfolio-watch --emit-source ./generated
%attach PID
%object preview --plan ./portfolio-watch
%object start --plan ./portfolio-watch --stack-depth 8
%record portfolio.db --sqlite --name object.trace --probe WATCH_ID --count 2 --timeout 30
%object stop WATCH_ID
%detach
%events open portfolio.db --as saved
```

Snapshot deltas describe the interval between a method's entry and return. Fields select the reported paths. The generated receiver codec reads the receiver and the pointees authorized by the preparation policy. A failed sample yields a coverage gap. A missing return yields a coverage gap when the probe retires. Set `--max-elements`, `--max-string-bytes`, `--max-depth`, `--max-snapshot-bytes`, and `--max-instances` to bound capture and observation.

Choose method snapshots for changes to strings, private nested records,
containers, variants, or registered pointees. For example, the Portfolio
watch pairs entries by leg ID and map key and can report a leaf change such
as `risk_["AAPL"].limits_[0]`. An added or removed map entry or keyed vector
element includes its captured record or sequence on the corresponding side
of the delta. Use `%events show saved --index N` to inspect the typed values,
or `%events export saved --format json --output changes.json` to export them.
In JSON, `snapshotBefore` and `snapshotAfter` carry recursive `children` for
composite values, with `fieldName` on record children. The capture limits
also apply to values replayed from SQLite.
When no key identity is available, the watch retains both captured entry
sequences in the coverage gap and withholds individual adds and removals.

Method snapshots support up to 65,536 encoded bytes per value, 65,536 elements, and a depth of 64. The default byte and element budgets are 4,096 and the default depth is 32. The element budget is shared by the captured containers in each value. A field selection captures the selected top-level receiver members and their contents. A nested path filters which changes to report within its selected member.

For method snapshots, `--max-instances` limits receivers with an outstanding sample. Completed calls release their receiver slots. The watch detects overlapping calls on a receiver and relies on the declared synchronization policy across separate invocations.

For constructor-based watches, `--max-instances` limits live observed objects. Retirement releases the slot. The watch retains each observed address's generation counter until the watch ends so that address reuse remains distinguishable in replay.

A compatible rebuilt ELF can reuse a prepared method watch when DWARF confirms the receiver layout and the original void, scalar, or pointer signature. Pass `--module` to preview and start if the rebuilt image has a new name.

On AArch64 the native agent samples the receiver at a verified entry and at each verified return instruction. The original method executes in its application mapping, and CFI stack capture starts at its original entry. An exception that leaves the method can produce a missing-return gap when the watch retires.

An `AnyPayloads<Record>` specialization can register named record payloads for a direct `std::any` field. Name the field with a type alias to a tuple of the admitted types. The typed projection appears as `extension_snapshot` for the example below.

```cpp
namespace tracer_snapshot {
template <class Record> struct AnyPayloads;
template <> struct AnyPayloads<demo::Portfolio> {
  using extension = std::tuple<demo::RiskState>;
};
}
```

## Follow logical collection entries during writes

```text
%object start --type demo::Portfolio --field quantity --vector legs --element-key id=12 --code "demo::Portfolio::rebalance()" --mutation _ZNSt6vectorIN4demo3LegESaIS1_EE7reserveEm
```

The watch validates the writer's first receiver argument and the selected libstdc++ vector layout from DWARF. It binds a unique element by its 32-bit unsigned key and suspends that address during the selected mutation. A verified return can admit a new storage generation. Add `--backend code-cache --synchronization thread-confined` to translate the admitted fragments of a nonleaf writer and its selected mutation. On either backend, use `--first-seen` for a standalone scalar receiver whose constructor was inlined, absent, or ran before attaching. The provisional identity lasts for one writer invocation.

Repeat `--mutation` when the writer uses more than one storage-changing function. Each selected function must accept the verified container as its first argument. Native capture verifies direct calls and their return continuations. For an inlined function, the watch verifies the receiver and the control-flow edges into and out of its matching DWARF ranges. An inline instance can span disjoint ranges. With declared synchronization and value capture, `RANGE_BOUND` includes the verified value at binding. A rebind includes the prior value when it was sampled safely before suspension.

Use `--map risk --map-key AAPL --field exposure.limit` to follow a nested field in a `std::map` entry. For `std::unordered_map<int, T>`, use a numeric key such as `--map-key "-7"`. Both containers require a verified libstdc++ layout and default key equivalence. Use `--field value` when the mapped value is itself numeric. Select a mutation such as insert, erase or rehash that takes the map as its first argument. The watch suspends the old binding and verifies the new generation on return, even when the matching node keeps its address. Rehash alone emits no field change. With the default write mode, missing, duplicate or unreadable keys and exhausted traversal budgets produce coverage gaps.

Use `--mode logical-writes` with `--vector` or `--map` and declare `--synchronization thread-confined` or `caller-lock` to record the logical effect of each selected mutation. Repeat `--mutation` for insert, erase, move, swap and resize functions that take the selected container as their first argument. If a directly called function ends the selected container's lifetime, declare it with `--mutation "destroy=SYMBOL"`. A verified return records destruction from the pre-call sample and retires the watch for that container within the writer invocation.

A `LOGICAL_UPDATE` includes the mutation selector, the change, available before and after sizes, vector indices, and typed field values. An entry swapped out of the selected container is erased from that container's view, and a subsequent insertion starts a new binding. Vector reallocation and hash rehashing alone leave the logical entry unchanged. A duplicate key, unreadable layout or exceeded traversal budget still produces a coverage gap. With `--no-values`, logical shape changes remain visible and field samples are omitted. Actual stores continue to report their own source instruction.

Individual field watches capture admitted stores to integers, booleans, enums, floats, doubles and verified libstdc++ `std::string`, `std::variant` and `std::any` storage. They can follow a nested field within a private record, keyed vector, ordered or unordered map, or verified pointee. Replay shows the original store PC, source location and the before and after bytes for complex values. It retains successive writes that restore the original contents before the function returns.

```text
%object prepare demo::Portfolio --module ./portfolio --field summary.caption --code "demo::Portfolio::refresh()" --first-seen --synchronization thread-confined --backend code-cache --output ./caption-watch
%attach PID
%object preview --plan ./caption-watch
%object start --plan ./caption-watch
```

Declare `thread-confined` or `caller-lock` for complex writes. A `storageWrite` event identifies the affected byte range in the value representation, character buffer, or verified out-of-line `std::any` payload. A string's inline and heap buffers are eligible. The active variant index selects any string buffer to follow. For `std::any`, the app's matching ELF and DWARF identify admitted managers and their payload layouts. An unknown manager leaves its payload opaque. When an instruction touches part of a field, only the intersecting bytes appear in the event. With `--no-values`, replay retains the location and range.

Capture covers the selected writer and, with code cache and `--follow-calls` for a standalone watch, its admitted callees. Check preview and status for gaps. A newly allocated buffer becomes eligible when a verified live layout points to it. Use typed method snapshots for a whole string, the active variant value, a registered `std::any` projection, or a recursive value tree.

`std::list`, `std::deque`, `std::set` and `std::unordered_set` have typed snapshot codecs. Keyed individual writes and structural tracking use the verified vector and map adapters. Pointee writes follow a verified raw, default-deleter `std::unique_ptr`, or `std::shared_ptr` path to the static pointee layout. Polymorphic snapshots can resolve derived fields from validated RTTI. Derived-field write attribution requires a separately verified concrete receiver.

## Trace a Shape through Image

Build the fixture once with a Linux x86-64 GCC 8.5 compiler and matching
embedded DWARF. Run it in one terminal and leave it at `READY`.

```sh
"$GXX85" -std=c++17 -O2 -g -fno-omit-frame-pointer -fcf-protection=none \
  -fPIE -pie -pthread -Wl,--build-id=sha1 tests/fixtures/repl_object_watch.cpp -o shapes
./shapes
```

Attach from the native REPL and start the watch. Enter `g` in the target
terminal while the REPL is recording. The fixture builds, mutates, and
removes two Circles in the same allocation slot.

```text
%attach PID
%object start --type demo::Circle --base demo::Shape --owner demo::Image --field radius --collection _shapes --snapshot-field _description --code borrowed_write --stack-depth 5
%record shapes.db --sqlite --name object.trace --count 15 --timeout 30
%object stop
%detach
%events open shapes.db --as shapes
%events list shapes --limit 15
%events stack shapes --index 4
```

The diagnostic backend admits existing target threads and one writer function
in the main executable. It uses ELF linkage for the complete constructor and
destructor and the `add`, `get`, `remove`, and `set_description` boundaries.
It verifies the mapped build ID, live instruction bytes, DWARF layouts and
RTTI. The supported layout uses a verified fixed base offset, an `int32`
field, the libstdc++ C++11 string ABI and a vector of default-sized unique
pointers. The remove boundary checks the watched entries against the verified
membership after return. Use `--owner-add`, `--owner-get`, `--owner-remove`, and
`--owner-snapshot` to select differently named methods with the supported ABI.
The default selectors use `add`, `get`, `remove`, and `set_description` on the
declared owner or base. Preview verifies the receiver and callable shape.

The server owns the breakpoints until stop or detach. It parks peers while
the writer steps each admitted instruction. The effective destination must
equal the selected field of a live generation. An interrupted store emits a
coverage gap. A successful retry can produce a fresh delta at the same PC.
Enter `f` instead of `g` and record 16 events to exercise that path.
The string delta comes from the verified setter boundary. Stack depth defaults
to zero. Enabled write stacks walk available frame pointers in the main executable.
Use `--max-elements` and `--max-string-bytes` to set snapshot limits.

Add `--no-values` to record `FIELD_WRITTEN` for every completed store,
including a same-value store. This skips pre/post value reads and omits
value samples from lifecycle and fault records. Status shows `values=off`.
The default captures value changes and verified boundary snapshots.

Coverage is partial. Stores outside the selected function, unsupported
instructions and optimized-away lifetime boundaries are outside this draft.
New threads in the same process can enter the diagnostic watch. An exec or
fork boundary that changes the observed process reports partial coverage.
Use `%object status` for counts and restoration state. Unsupported sites,
reported gaps, or dropped observations mark coverage partial. If restoration
needs a retry, the watch keeps its ID and the target remains stopped.
Use `--tid` to select the thread whose stores are reported. The diagnostic backend restores its patches when `--max-events` or `--timeout` is reached. Native code-cache and method watches cap observations at those limits and keep their patches until stop or detach.
Set `--event-buffer` to size the native code-cache event queue. The default is 4096 observations. When the queue fills, `--overflow drop` counts and drops the new observation. `--overflow stop` ends capture at the first overflow and reports that reason. Application stores continue in either mode.

For a standalone scalar with all its writers covered by the code-cache watch, set `--serialize-wait-us N` to serialize the observed stores and event publication for each field address. The wait is bounded by the supplied number of microseconds. If writers overlap after the wait or tracing is interrupted by re-entry, the event reports unavailable ordering and withholds the old value. A mismatch between consecutive value samples reports an intervening change outside the observed store sequence. The default uses concurrent capture.

Use `--shared-file PATH` on each process's native `std::atomic<int>` watch to correlate writes to a writable shared file mapping. A scalar watch can also use this option when the application protects the field with a process-shared lock and the watch declares `--synchronization caller-lock`. The server holds the file open, and the agent checks the live device, inode and byte offset. Recordings expose those three values as `sharedStorage` across overlapping watches on the same host. An atomic read-modify-write can report its own previous value. Coverage remains partial because other writers and their ordering are unknown. Both capture modes retain the shared storage identity.

Use `--pointee "routes.head->node" --field state.quantity` to follow a pointer path within a verified writer invocation. Dots select embedded members and arrows follow raw data pointers, verified libstdc++ default-deleter `std::unique_ptr`, and verified libstdc++ `std::shared_ptr`. Supply `--mutation` for the owner operation that changes the path and declare `thread-confined` or `caller-lock` synchronization. Each successful rebind starts a storage generation, even when the final address repeats. A null or unreadable path suspends write attribution and produces a coverage gap.

## Trace a direct integer assignment

To find direct writes in source during preparation, pass `--discover-writers`, `--compdb`, and one or more `--translation-unit` arguments. The command saves source candidates with the ELF plan and can select their verified writer functions. Repeat `--code` to select additional verified writers, including writers that reach the field through aliases.

Build the `tests/fixtures/person` sources as separate translation units with
`-O2 -g` and LTO disabled. Run the prebuilt fixture until it prints `READY`.
The standalone watch binds a signed 32-bit field using the record layout
from the writer's DWARF and a verified constructor return.

```text
%attach PID
%memory maps
%probe entry "demo::update(demo::Person &)" --mapping TOKEN
%memory read PC --mapping TOKEN --count SIZE
%object start --type demo::Person --field age --code "demo::update(demo::Person &)" --stack-depth 4
%memory maps
%memory read PC --mapping PATCHED_TOKEN --count SIZE
%record age.db --sqlite --name object.trace --count 2 --timeout 30
%detach
%attach PID
%memory maps
%memory read PC --mapping RESTORED_TOKEN --count SIZE
%events open age.db --as ages
%events show ages --index 1
%detach
```

Use the address and instruction size of the store shown by `%probe entry`.
Enter `g` in the fixture terminal while recording to construct the Person
with age 42 and assign 1 twice. The watch records the original writer PC
and DWARF source line. With `--no-values`, record three events to include
the constructor and both writes. After verifying the restored instruction,
enter `r` to read the live value. After the last detach, enter `v` to run
the assignment again, then `q` to exit.

## Trace atomic integer updates

For a DWARF-verified libstdc++ `std::atomic<int>` field, the watch admits
32-bit `mov`, `lock xadd`, and `lock cmpxchg` in the selected function.
With values enabled, a store takes its new value from the source operand
and displays `old=unavailable`. Fetch-add uses the returned old value and
the input increment. Compare-and-exchange emits a write only when the
post-instruction zero flag is set, including in `--no-values` mode.
The diagnostic backend steps the complete instruction, including LOCK.
At detach it restores the full original bytes and rewinds any owned trap
that has yet to execute.

## Trace individual writes to a nested union

Select the union itself with a path such as `--field envelope.state.payload`. A path through one of its alternatives resolves to the enclosing union storage. The plan verifies the full extent from DWARF. An untagged watch records only the affected bytes at each original store instruction and leaves the active member unknown.

For a tagged union, supply `--union-tag FIELD`, a `--union-case TAG=MEMBER` for each known alternative, and `--synchronization thread-confined` or `caller-lock`. Use a verified nonoverlapping 8-, 16-, 32- or 64-bit integral or enum tag. Within a vector entry, map value or pointee, specify the tag relative to that entry, value or pointee.

```text
%object prepare union_test::Cell --module ./fixture --field envelope.state.payload --code "union_test::Cell::tagged()" --union-tag envelope.state.kind --union-case 4294967297=number --union-case 4294967298=real --first-seen --synchronization thread-confined --backend code-cache --output watch
```

A mapped case can name a record alternative, or a typed leaf such as `wide.last`. When a store touches a supported numeric, enum or bool member under a stable tag, replay includes the typed sample and the affected bytes. Record and array alternatives keep their member name and affected bytes. Unknown or unreadable tags retain bytes without a typed sample. A discriminator store records the switch. After a switch, the next full write to the new scalar exposes its new value, and subsequent writes can pair both values. Replay includes the full tag in `storageWrite`. `--no-values` retains the store and affected range while skipping value reads. Existing four-byte member watches retain their event format.

## Trace writes in the native code cache

```text
%object start --backend code-cache --type demo::Person --field age --code person_write_many
%object status
%record age.db --sqlite --name object.trace --count 4000 --timeout 30
%detach
```

`ptrace` is the default. Select `code-cache` to translate verified leaf
functions or independently verified writer fragments into executable
memory in the target. Standalone signed 32-bit fields and `std::atomic<int>` use
complete constructor and destructor boundaries in the main executable.
On x86-64, a standalone leaf writer with a visible function pointer or
virtual entry uses a verified entry redirect. This covers direct calls,
function pointers, and vtable dispatch into that writer. Use
`--writer-entry` to require this coverage for every selected leaf, including
with repeated `--code`. An entry redirect needs a verified overwrite
window. Short leaves can use verified alignment padding. A symbol export
alone allows a fallback to direct call sites when no entry window verifies.
Preview and status report partial coverage for direct call sites alone.
For a shared writer, `--module` takes a unique mapped ELF basename or
absolute path. A shared writer containing calls requires `--follow-calls`;
otherwise code-cache setup rejects it before translating the writer and tells
you which module and flag to use. A shared leaf that uses an entry redirect needs a verified
nonfaulting overwrite window.
Native watches capture virtual destruction at the destructor entry, including
deleting destructors that inline the complete destructor. A watch fails to
start if its virtual destructor has no verified redirect. When code-cache
capture relies on direct calls or return continuations, preview and start
reject unverified call sites, including sites behind unresolved jump tables.
Supported ELF exception tables let the planner verify calls in cleanup
blocks, including direct branches into a matching cold partition. The
diagnostic backend rejects writers with an unresolved indirect branch,
such as a jump table.
Inlined lifetimes, forked children, and unadmitted store instructions are
outside coverage.

Application threads run the original store encoding once in the translated
function. The agent reads the effective address and operands around that
instruction and publishes to a shared event queue. `--no-values` skips
value sampling and still checks the outcome of compare-and-exchange.
`%object status` reports each redirect, the number of completed translated
store instructions, and event drops. The store count includes failed
compare-and-exchanges and stores to untracked addresses.

Events use the original application PC. For a synchronous SIGSEGV, SIGBUS,
SIGFPE, or SIGILL on a copied instruction, a chained application handler
sees that PC and can retry or skip the instruction. If the signal takes its
default action and the original instruction is covered by a redirect or
cannot be verified, the kernel delivers the fault at the translated PC.
Keep fault signal dispositions stable during tracing. Use `--async-signal N`
for a signal with an existing application handler. At a copied application instruction the handler sees
the original PC and can resume or select another original instruction.
The x86-64 and AArch64 hooks defer these signals during supported capture
callbacks and runtime call resolution when system calls are unfiltered.
The handler sees the original callee and caller return address after
ordinary and tail call resolution. For AArch64 scalable state that fits
the fixed Linux signal frame, the agent restores the spilled SVE or SME
records before invoking the handler. Delivery in an uncovered helper
window records a coverage gap.
Optional stacks use
available application frame pointers. The hooks use application stack
space to save registers and extended processor state.
`--stack-cfi` with `--stack-depth N` unwinds from the saved application
registers and original store PC. The emitted stack reports whether CFI
reached the root, hit the depth limit, or stopped at a missing rule.
Unwinding directly through generated helper code remains unavailable.

Stop or detach restores the complete redirect instructions and drains
queued observations. The agent releases retired translated bodies after
active executions have drained. Stable entry and exit stubs and the
associated signal metadata remain available for delayed execution.
When the process replaces its executable image, status closes the watch
with a mapping-change coverage gap after confirming the old redirects
and translated code are absent.

### Trace scalar writes on Linux AArch64

Use the normal REPL with the AArch64 object server. Offline preparation,
preview, lifecycle and scalar write events, SQLite recording, and replay
use the same commands and event types as on x86-64. The diagnostic backend
uses four-byte breakpoint instructions. The code-cache backend installs
four-byte branches to relocated instructions and releases ptrace control
after arming.

```text
%attach PID
%object start --type arm_test::Record --field value --code arm_write_value --backend code-cache
%record writes.db --sqlite --name object.trace --count 10 --timeout 30
%object stop
```

Live installation selects an application thread at a verified idle
sleep or a userspace rendezvous. For a rendezvous, pass
`--rendezvous SYMBOL` and select an existing main-image function where
the thread can safely enter the loader. Threads created after installation
can execute the redirects. The backend supports 32-bit
STR/STUR, release stores, LSE fetch-add with a returned prior value, and
LSE compare-and-exchange. An admitted writer in a loaded shared library
can be selected with `--module`. CFI capture follows saved link registers,
including signed return addresses. In-process capture preserves SVE
vector, predicate, and first-fault registers. Injection and capture also
preserve SME streaming state, ZA, TPIDR2 and, on SME2, ZT0.

### Follow live callees

```text
%object start --type demo::Record --field value --backend code-cache --code dispatch --follow-calls
```

The selected executable or mapped shared-library scope supplies the call sites. A verified direct
or indirect call enters a native gateway with its original return
address. Calls already covered by lifetime boundaries retain those redirects. Verified direct edges can extend the selected scope to nested
functions in the same image that keep executing at their original PCs. A runtime
gateway checks live targets against their ELF bytes and translates
supported leaf instructions and tail calls. For a discovered nonleaf
scope, the controller verifies and installs its call and store redirects
before the first covered execution. Its original call sites keep their
return PCs. Ordinary stores run without controller stops.
Stores match the
watched address and lifetime even when the callee receives it through an
alias. Replayed stores include the mapped ELF identity and the runtime
module generation. A shared library can load after arming and unload
between calls.

On x86-64, a verified PLT stub can lead to a leaf translation in any bound ELF.
In-place redirects for a nonleaf callee reached through a PLT call are limited
to the ELF that owns that PLT stub and the process executable. Nonleaf callees
with dynamically exported weak symbols run natively to keep process-wide
runtime entry points safe for the tracer and other callers. These scope limits
produce explicit coverage gaps. An unbound lazy PLT
slot also runs natively and produces one explicit gap for that slot while the
loader binds it; subsequent calls use the current GOT target. These lazy-binding
gaps have their own diagnostic. Other dispatch gaps are reported once per call
site and reason. `runtime_gap_hits` tracks every occurrence, and
`helper_reentries` counts tracer-internal traffic. On AArch64, PLT stubs that
cannot be translated produce coverage gaps.

On x86-64, an entry redirect requires a verified five-byte nonfaulting patch
window. A trivial one-store constructor in a library can have a shorter entry,
which prevents the watch from starting.

Use `--runtime-limit N` to bound nested scope discovery and retained translations. The default is
1,024. When a callee exceeds the limit or its code cannot be verified and
translated, the original call runs and the watch records a coverage gap.
Stopping restores the redirects and closes entry to cached callees. The
agent releases each retired callee mapping after its active executions
have drained. A shared scope selected with `--module` keeps a loader
reference through patch restoration and drain. `%object status` reports
runtime translation and release counts.

### Observe startup before main

`clang-tracer-object-watch launch definition.json ./target [ARGS...]`
starts a selected prebuilt ELF under the diagnostic backend and arms the
watch at the Linux exec stop. The definition is a JSON object watch
request with `concreteType`, `field`, and `codeSymbol`. The command emits
JSON event lines and the `exec-stop` coverage marker to stdout. The
target's output goes to stderr and its stdin reads EOF. SIGINT requests
live detachment and exact patch restoration.

For a native code-cache definition, run
`clang-tracer-object-watch launch --agent ./libclang_tracer_agent.so definition.json ./target [ARGS...]`
with the agent built for the target architecture. This arms at the verified
ELF executable entry after the dynamic loader transfers control. The
`executable-entry` marker identifies the start of coverage, which includes
constructors run by the executable startup code and `main`.

On an eligible glibc target, add `--loader-ready` after the agent path to
arm after relocation and before preinit and dependency constructors.
The launcher verifies the loader mapping and its consistent-state
notification. Set `codeModule` in the JSON definition to select a shared
library already present in the initial loader link map.

Use `--syscall-output --synchronization thread-confined` on a diagnostic
scalar watch to observe `read` and `pread` when the destination is the
exact 32-bit field. A short, overlapping, or unreadable output records a
coverage gap and withholds the values. These events identify the verified
syscall instruction and its mapped image.

### Trace a virtual write through a borrowed reference

```text
%object start --backend code-cache --type demo::Circle --base demo::Shape --owner demo::Image --collection _shapes --field radius --caller borrowed_resize --module libct-shapes-gcc85.so --code "demo::Circle::resize(int)"
%record radius.db --sqlite --name object.trace --count 2 --timeout 30
%object status
%detach
```

The named main-executable caller must call the leaf getter directly, then
reach one register- or memory-indirect near call along a straight-line path
with a stable stack pointer and no intervening stores. The call executes
in place and resolves its target normally. A verified entry jump at the
selected writer preserves the original call frame and any ENDBR64 landing
instruction. Other targets execute through their original entries.

The watch starts before construction. A verified return from the complete
constructor registers a lifetime ID and advances the generation at its
address. The constructor may use relocatable RIP-relative loads or address
computations. A leaf `Image::add` returns the inserted pointer in RAX, and
the agent confirms membership in the DWARF-verified vector of unique
pointers. The getter and writer check that owner, the primary-base RTTI,
and the live lifetime ID. Each operation also carries a `borrow_id`.

The deleting and complete destructor entries retire the lifetime before
their original bodies continue. A deleting destructor that invokes the
complete destructor produces one retirement. If the owner has already
cleared the slot, the same boundary emits `OWNER_REMOVED`. The fixture uses
`unique_ptr::reset` for that ordering and a class allocator that reuses one
aligned slot. Each lifetime has its own ID even when the object address
and name repeat.

The verified lifecycle path covers a concrete type with an unambiguous
complete-constructor entry, including aliases for a final type. It needs
a leaf constructor and add, safe entry windows, and a stable owner during
the borrowed operation. Ambiguous base construction, inlined boundaries,
arbitrary owner mutations, and string snapshots are outside coverage.
Destruction reports its start. The fixture independently checks completed
deallocation and reuse.

The loader pins the selected shared image at its verified load bias for
the lifetime of the retained translation. Patch installation and restoration
verify the live file-backed mappings while the target threads are stopped.
This supports uniquely mapped, loader-managed ELF images in the base
namespace. Manual unmapping, alternate loader namespaces, and indirect
tail jumps at the borrow site are outside coverage.

## Interceptor upload

```text
%server status
%sessions
%modules
%symbols --filter Calculator --limit 20
%probe resolve "Calculator::multiply(int, int) const"
%interceptor load method.cpp --as multiply_hook
%interceptor show multiply_hook
%interceptor validate multiply_hook --target "Calculator::multiply(int, int) const"
%interceptor upload multiply_hook --target "Calculator::multiply(int, int) const" --stack-depth 16
%probes
```

`load` reads the file on the console machine. `upload` sends its source by value
through ResolveProbe/AddProbe and reports success only for an active probe.
The draft remains available after deployment errors. Use
`--stack-depth full --stack-application-only false` to capture through the
thread root and include runtime and JIT frames. A numeric depth caps the
unwind at that many frames before filtering. For large shared events, pass
`--context-event-bytes 25165824 --context-transport-memory-bytes 234881024`
to the REPL at launch or to `%server start` for 24 MiB events. Pass the same
options to `clang-tracer-server` when starting an external server. For REPL collections,
`--buffer-bytes` controls how much space is available for the retained event
and its projected stack. The short equivalent is:

```text
%probe inject "Calculator::multiply(int, int) const" --callback method.cpp
```

Omit `--callback` to use the built-in observer for event capture, including
receiver snapshots when class layout is available.

Use `%interceptor edit NAME` for a multiline draft, `.end` to save, and `.cancel`
to discard. `%probe validate SELECTOR --callback FILE` requests validation.
Resolution/deployment options include `--include`, `--compdb`, `--module` and
repeatable `--compile-option`. Headers and compilation-database paths refer to
the server host. Source files are limited to 4 MiB. Uploaded interceptors are
compiled by the server/agent; local REPL variables, pointers and lambdas are not
implicitly transferred into the target.

For non-prepared probes using `--include` with a compilation database, the
selected command's compiler options now apply to the callback as well as the
header. This includes warning policies: a legacy callback that previously
compiled may fail with donor flags such as `-Wextra -Werror` if it has an unused
parameter. Omit an unused parameter's name (`const TraceContext&`) or explicitly
use it (`(void)context;`). To relax that specific policy for a probe, append
`--compile-option -Wno-error=unused-parameter`; explicit options follow the
database options. Generated interpreter initialization does not change the
callback's warning policy.

With a receiver header, callbacks may call accessible receiver methods such as
getters, including another overload of the probed method's name. Direct calls
and address-taking of the exact probed method are rejected. Receiver method
bodies in the header are treated as application implementation code, including
out-of-class definitions. Other classes and free functions in that receiver
header are application code too. Callback source and separately included helper
files are checked; rejected method references report their file, line and column.
If another receiver method calls the probed method while a hook is running, the
application call executes with the existing
thread-local suppression of nested callbacks and events. Its side effects still
occur. Receiver construction, allocation, destruction and static data member
guards continue to apply to callback code.

### Standard-library records without headers

A callable that takes, returns or belongs to a standard-library record (`std::string`,
`std::vector<Person>`, `std::array<int, 4>`, ...) needs that record's real definition: its
layout and calling convention come from the compiler, never from a rebuilt class. When a probe
names no header (no `--include`, no `#include` in the callback, no forced include), the agent
chooses the real standard headers itself:

- the records come from the target's DWARF, including the records its template arguments
  name, so `std::chrono::duration` inside a `std::vector` brings in `<chrono>` too;
- each record is mapped to its public header through a table (`std::basic_string` to `<string>`,
  `std::vector` to `<vector>`, `std::map` to `<map>`, `std::unique_ptr` to `<memory>`, ...). The
  key is the primary template without template arguments and without inline ABI namespaces
  (`std::__cxx11`, `std::__1`), so the header's own ABI macros pick the namespace;
- the headers are compiled with the agent's own toolchain, as a plain `#include` in the callback
  source, then the compiler's specialization is compared with the DWARF description (template
  arguments by kind, layout, size) before it is used.

A record the callable names directly (its receiver, an argument or its result) must have a
mapping. One the table does not cover is reported with the exact entry that maps it:

```text
error: ... standard-library record std::uniform_real_distribution (argument 0) has no header
mapping: map it with --std-header std::uniform_real_distribution=<header>, or supply its real
header with --include or an #include in the callback
```

A standard-library record that is only a template argument does not need an entry of its own:
the header of the record that names it normally defines it (`<chrono>` defines the clock of a
`time_point` and the `std::ratio` of a `duration`). If the type cannot be built after all, the
message lists the argument records without a mapping, each with its `--std-header` entry.

`--std-header RECORD=HEADER` (repeatable) extends or overrides the table for one probe. `RECORD`
is a qualified record name without template arguments or inline ABI namespaces, in `std::`,
`__gnu_cxx::` or `__cxxabiv1::`; `HEADER` is `<name>` or an absolute path. It is accepted by
`%probe resolve`, `%probe inject`, `%probe validate` and `%interceptor validate|upload`, not by
`%probe prepare`. It belongs to the automatic selection only: a probe that has headers of its
own (`--include`, `--compdb`, a forced include, an `#include` in the callback, or a prepared
context) rejects it instead of ignoring it.

**The program's own types as template arguments.** The standard headers supply the standard
record but not the program types it is instantiated with, so those come from DWARF:

| Argument | What happens |
|---|---|
| A record DWARF describes in full (`std::vector<Person>`, `Person` holding builtin members) | recovered from DWARF, as for any other program record |
| An enumeration at namespace scope (`std::vector<Status>`, `std::optional<Level>`) | declared from DWARF with its name, `enum class` or `enum`, and underlying type; its enumerators are not declared |
| A record DWARF describes only as opaque (it has a `std::string`, virtual functions, ...) | declared, not defined: enough where the standard type only points at it (`std::vector<Order>`, `std::shared_ptr<Order>`, `std::unique_ptr<Order>` by reference or as a result); a type that holds it by value (`std::optional<Order>`, `std::pair<int, Order>`, a by-value `std::vector<Order>` argument) is rejected with a message that names `Order` |
| A class template specialization (`std::vector<Box<int>>`), a type in an anonymous namespace, an enumeration declared inside a class | rejected with a message that names the type |

For the rejected cases the remedy is the explicit route: the program's real header through
`--include` with `--compdb`, or an `#include` in the callback.

**Enumerations and member pointers in the signature itself.** A DWARF-resolved callable may take
or return an enumeration, by value or behind a pointer or reference (`State set(State)`,
`int by_ref(const State&)`). The callback source needs the enumeration's name, so it is declared
from DWARF like the template-argument enumerations above: its qualified name, `enum class` or
`enum`, and underlying type, without enumerators, at namespace scope or inside the class it is
nested in. An enumeration nested in the receiver's class is declared inside that class, which is
still one recovered class. A by-value enumeration is captured through the carrier of its
underlying type, as the integer type is (see
[Narrow integers in DWARF signatures](#narrow-integers-in-dwarf-signatures)): a signed type up to
32 bits as int32, a signed 64-bit type as int64, an unsigned type of any width as uint64, and
`bool` as bool. The generated wrapper declares the enumeration at the width of its underlying
type (an enumeration over `unsigned char` is a byte, over `unsigned int` four bytes), not at the
carrier's, so the call keeps the target's ABI. An `Interceptor<Signature>` must name the same
enumeration; `int` in its place is rejected.

A standard-library enumeration (`std::errc`, `std::launch`, `std::ios_base::fmtflags`,
`std::memory_order`, ...) is not rebuilt: on the automatic route its real header is chosen from
the signature, like the header of a standard-library record (`<system_error>` for `std::errc`),
and `--std-header std::NAME=<header>` maps one the table lacks. A callback's own `#include`s do
not disable the declarations of the program's enumerations: the ones its headers do not declare
are still declared from DWARF. If an enumeration the signature names is not declared for the
callback after all (a standard header that was not included, a program header that lacks it),
the error names it and says which header to add, instead of reporting that the `Interceptor`
argument is not a function signature.

The table lists what is supported and what is not. A rejected type gets a message that names it,
its role and its callable (`unsupported debug type for parameter 0 'field' of shop::Order::read:
pointer to data member int shop::Order::* (DW_TAG_ptr_to_member_type); member pointers are not
supported`), and the callable previews as `UNSUPPORTED`:

| Type | Result |
|---|---|
| An enumeration over any integer type of the previous section (`int`, `long`, `long long`, `short`, `unsigned char`, `unsigned int`, `unsigned long`, `char16_t`, `bool`, ...) | supported by value, pointer and reference |
| An enumeration whose underlying type has no carrier (a size that is not the LP64 size of its spelling, an unsupported builtin) | rejected by value: `underlying type X (N bytes) has no exact DWARF trace value type`; behind a pointer or reference it is still declared |
| An enumeration without a name, in an anonymous namespace, in an unnamed class, in a function, in a class template specialization, or whose underlying type DWARF does not record | rejected with the reason |
| A pointer to a data member or to a member function | rejected: `pointer to data member int shop::Order::*` or `pointer to member function int (shop::Order::*)(int)` |

A class that the callback's real headers already define cannot gain an enumeration: if the
headers lack the enumeration the callable names, the error names both.

**Language mode.** The automatic headers are compiled as C++20, or as a newer standard when the
target is known to use one: its `DW_AT_producer` names it (GCC writes `GNU C++23 ...`; a recorded
command line has `-std=`), or it uses a record that only exists from that standard on (the
table marks `std::expected` as C++23, `std::span` as C++20, ...). `--compile-option -std=c++NN`
always wins. A record newer than the agent's own standard library has no header there and is
reported as a missing standard header; such a target needs the explicit route with its own
headers.

**libstdc++ string ABI.** It follows the target: DWARF that shows `std::__cxx11::basic_string`
(or another class libstdc++ keeps in two ABIs: `std::list`, the string streams) selects
`_GLIBCXX_USE_CXX11_ABI=1`, and DWARF that shows `std::basic_string` selects `0`, whatever the
agent's own default is. A callable that uses none of these classes (only `std::string_view`,
say) says nothing about the ABI and nothing is selected or checked for it. A
`--compile-option -D_GLIBCXX_USE_CXX11_ABI=...` that disagrees with the target, an option such
as `-D_GLIBCXX_DEBUG` that makes the headers define a different type, or a standard library
whose definition differs from the target's all end in a message that names the headers chosen,
the agent toolchain (libstdc++ release, default ABI, runtime), the compiler that built the
target and the ways out: the target's own headers through `--include` with `--compdb`, or a
different `--std-header`. A header the agent's toolchain does not have is reported as a missing
standard header, not as a type mismatch. Options the selection adds (`-D_GLIBCXX_USE_CXX11_ABI=`,
`-std=`) are listed with the effective options of `%probe validate`.

Explicit headers remain the baseline: with `--include`, an `#include` in the callback or a
forced include, nothing is chosen automatically, no option is added, and the same checks
(including the libstdc++ ABI check against the headers' own `_GLIBCXX_USE_CXX11_ABI`) apply.
The identity check of a standard-library specialization is the structured one on this route
too, so a header type is matched by its template arguments rather than by its printed name.

`%probe resolve` prints what the resolver read from DWARF. For a template specialization the
record carries `template_arguments`, one entry per DW_TAG_template_type_parameter,
DW_TAG_template_value_parameter (with its type and integral value),
DW_TAG_GNU_template_template_param and DW_TAG_GNU_template_parameter_pack (with its elements).
Types are described structurally: builtin, enumeration (with its underlying type and whether it
is scoped), record (itself described the same way), pointer, reference, array and function
types keep their qualifiers and shape. An array has one level per dimension and no count when
its bound is unknown (`int[]`). An integral value is read through the parameter's type: its
signedness and width come from the type, not from the DWARF form, which only says how many
bytes the producer needed to write it. The identity check that selects the compiler's record
compares these by kind; a record whose arguments DWARF does not describe (for example only a
declaration of it exists in the program) is compared by its display name, in which the
spellings of one builtin type (`long int` and `long`, `long unsigned int` and `unsigned long`)
are the same type.

`DebugInfo.template_arguments` and `DebugInfo.producer` describe the records a probe is built
from. They are not part of an entry's ABI contract: two definitions of one function are
compared without them, as are the discovery commands. On the wire they are optional fields, but
a server and an agent must still come from the same build, as for any change to `DebugInfo`:
the agent resolves the callable again and compares its whole description with the server's.

### Narrow integers in DWARF signatures

A callable resolved from DWARF can take and return `char`, `signed char`, `unsigned char`,
`short`, `unsigned short`, `unsigned int`, `wchar_t`, `char16_t` and `char32_t`, besides `bool`,
`int`, `long`, `long long`, their unsigned forms, `float` and `double`. A typedef or a by-value
`const` of one of them is the type it names. The probe keeps the declared type: the generated
wrapper takes and returns `unsigned char` or `short`, not a wider integer, so the call keeps the
target's ABI, and `%probe resolve` shows it in `cpp_type` and `result_cpp_type`.

The value is carried as the header-prepared route carries it: a signed type up to 32 bits as
`int32`, a signed 64-bit type as `int64`, and an unsigned type of any width as `uint64`.
`call.arg<T>(index)`, `call.result<T>()`, `call.argument<N>()` and `call.result()` take the
declared type, so `call.arg<unsigned char>(0)` and `Interceptor<unsigned char(unsigned char)>`
validate, while `Interceptor<int(int)>` for the same function does not. A type that cannot hold
the carried value, `call.arg<short>(0)` on an `int` slot holding 70000, throws instead of
truncating. Events show signed values as `signedValue` and unsigned ones as `unsignedValue`.

An override writes through the carrier: `call.override_argument<int>(0, -300)` for a `short`
parameter, `call.override_result<unsigned long>(250)` for an `unsigned char` result, and the
same for `replace_with` and `call_original`. The function receives the low bytes in its own
type; `call_original<int>()` returns a `short` result with its sign.

`long double`, `__int128`, `char8_t`, bit-precise integers and a size that is not the LP64 size
of the spelled type are not supported. The message names the type and its role, for example
`unsupported debug builtin for parameter 0 'x' of gaps::f_i128: __int128` or
`unsupported debug builtin for the result of gaps::f_ldouble: long double`.

### Receiver layouts without headers

A callback on a DWARF-resolved method reads the receiver's members through `call.self()` with no
header. The agent rebuilds the class from the target's debug data and accepts it only when Clang
lays the rebuilt class out exactly as DWARF says: the offset, width and type of every member, the
offset of every base, the size and the alignment. These shapes are rebuilt:

* non-virtual base classes at a fixed offset, including a base of a base and several bases;
* unions, as the receiver and as a member;
* members that are classes, structs or unions (named, nested in the receiver, or of an unnamed
  type), arrays of any dimension, and anonymous struct and union members;
* bit-fields, signed and unsigned, including the padding an unnamed bit-field leaves;
* a declared alignment of the class (`alignas(16) struct`) and of a member.

A receiver that DWARF does not let the agent rebuild stays observable but opaque, and says why in
`record_opaque_reason`: a virtual base class, a class with virtual functions (it has a vtable
pointer), an enumeration member, a pointer or reference to a class, a member whose type is a class
template specialization, a standard-library type or a type in an anonymous namespace, a class
that this module's debug data only declares (GCC emits a class with a vtable only where it emits
the vtable), and a layout that Clang does not reproduce (a packed class, a base whose tail padding
is reused). The probe installs, and a callback that does not read members (it can still use the
arguments, the result and the receiver address) compiles. A callback that reads a member of such
a receiver is refused with the receiver and the reason, for example

```text
receiver gaps::VD has no members on the headerless DWARF route: virtual base class gaps::VB: its
location is found at run time and is not rebuilt from debug data; the probe can still observe the
call and the receiver address, but this callback needs the class's members; supply its header with
--include (and --compdb) or an #include in the callback
```

Supplying the class's header with `--include` (and `--compdb`) reads any member of it. The class
then comes from the header, and its size (and its declared alignment, when it has one) is checked
against DWARF.

### Probe working directory

Add `--cwd DIRECTORY` to any `%probe` subcommand or to `%probes`.
Relative paths for that command use the specified directory on the REPL host.
This includes callbacks, prepared packages, supplemental include paths, and
preparation inputs and output. Backtick expansions also run in that directory.
For server-side headers, databases and translation units, the resulting paths
must be accessible on the server host. Paths inside raw `--compile-option`
arguments follow the compiler's working directory. A plain module name still
works as a filter. Later commands use their own working directory.

```text
%probe prepare "demo::compute(int)" --include src/compute.cpp --output prepared --cwd /work/demo
%probe inject "demo::compute(int)" --callback hook.cpp --prepared prepared --cwd /work/demo
```

Preparation looks for `compile_commands.json` in the command's working directory
by default. With either a database file or a directory supplied through
`--compdb`, it prefers a unique recorded command for the first include. If the
include has no entry, it uses the first source beside it. Use a unique
`--translation-unit` or a narrower database when the included source has
multiple commands.

### Supplemental probe compiler arguments

Use `--extra-arg` for one compiler argument and `--extra-args` for a list.
Backticks run a command on the REPL host and split its stdout into arguments.
A failed shell command stops the probe command.

```text
%probe prepare "Calculator::multiply(int, int) const" --include calculator.hpp --output multiply --extra-args `my-conf --cxxflags`
%probe inject "Calculator::multiply(int, int) const" --callback method.cpp --prepared multiply --extra-args "-I/opt/project/include -DTRACE_EXTRA=1"
```

Set defaults for preparation and agent compilation at REPL startup.

```bash
clang-tracer-repl --attach 12345 --extra-arg=-DTRACE_EXTRA=1
clang-tracer-repl --attach 12345 --extra-args "$(my-conf --cxxflags)"
```

Supplemental `-I`, `-isystem`, and `-idirafter` directories are searched
after the selected toolchain and compilation database directories. Supplemental
`-D` accepts new object-like macros and rejects names defined or undefined by
the compilation database. The clang-cl spellings `/I` and `/D` are also
accepted. The selected driver, language standard, target,
sysroot, and ABI remain authoritative. Preparation extras apply while reading
the original headers. Pass callback-specific extras to injection or at startup.
Relative supplemental include paths are resolved from the probe command's working
directory, which defaults to the REPL's working directory. These paths must be visible to the agent during callback compilation.

Attach checks the loaded agent's bootstrap protocol and ELF build ID against
the server and its configured agent file before accepting the session. Use
`%sessions` to see the process start time and target JIT runtime profile.
The reported libstdc++ header release and C++11 ABI flag describe the agent
build defaults. Probe-specific flags and target signature ABI checks still apply.
Successful installs report resolve, target JIT compile and patch durations
in nanoseconds when the server supports them.

### Reload an observer

```text
%probe reload PROBE_ID --callback observer-v2.cpp
```

Use the ID of the active probe. Reload keeps its target binding, ABI and
deployment options. The agent prepares the new observer before switching the
entry. A rejected callback or a switch that rolls back leaves the existing
observer in place. Cancellation is checked up to the entry switch. Use
`%probes` to identify the current generation if the reply is interrupted.

The entry switches directly to the new wrapper. Calls that already entered
the previous wrapper finish there, with both PRE and POST tagged by the
previous probe ID. A successful reload reports the new ID and retained
count. There is no fixed probe-count limit; retired wrappers stay
resident for safe late arrivals, so repeated reloads consume memory. Remove the
active generation to restore the original entry. Removing a superseded generation drains it while leaving the
successor in place. Detach drains all generations.

Borrow target pointers and references only during the callback. Use owned
snapshots for REPL inspection and replay.

### Opt in to scalar overrides

Mark an eligible free-function definition in the application and build it with
Clang and DWARF. The marker declares the ordinary Linux x86-64 SysV ABI.
Use it on functions that follow the standard register preservation rules.
The agent verifies the marked ELF section, mapped entry, calling convention,
and complete scalar signature before installing a detour.

```cpp
#include <tracer/override_target.hpp>

TRACER_SCALAR_OVERRIDE_TARGET int compute(int input) { return input * 2; }
```

In the callback, request an argument change in `pre()` or a return change in
`post()`. Indexes start at zero.

```cpp
struct Interceptor {
  void pre(const Call &call) {
    if (call.arg<int>(0) == 10)
      call.override_argument(0, 12);
  }
  void post(const Call &call) {
    if (call.result<int>() == 24)
      call.override_result(25);
  }
};
```

```text
%probe validate "compute(int)" --callback override.cpp --allow-arg-overrides --allow-result-override
%probe inject "compute(int)" --callback override.cpp --allow-arg-overrides --allow-result-override
```

Each flag enables only its corresponding hook operation. Overrides require a
local Unix control socket and a DWARF binding. Use `--prepared-mode off` if a
prepared package would otherwise be selected. Supported values are `bool`,
signed 32- and 64-bit integers, unsigned 64-bit integers, `float`, and
`double`. Match the slot's type and width exactly. A slot of a narrower integer
type (`short`, `unsigned char`, `unsigned int`, ...) is written and read through
its carrier, `int` for a signed type and `unsigned long` for an unsigned one,
and the function receives it as its own type (see
[Narrow integers in DWARF signatures](#narrow-integers-in-dwarf-signatures)).
A `void` function can use argument overrides.

The original function runs with the committed arguments. An escaping hook
exception discards its staged writes. An exception from the original function
propagates to its caller without running `post()`. Overrides apply per call,
including recursion, and preserve the original function's `errno` behavior.
PRE events show the incoming arguments. POST events show the arguments used
by the function and its original return value. Reload retains the permissions
of the active generation. Removing the probe or detaching restores the
function entry.

## Collect and inspect

Missing semicolons inside loops or conditionals are syntax errors. They are
rejected by the isolated checker before the live interpreter parses the cell;
earlier variables, sessions and background collectors remain usable. Bare
top-level void calls retain their optional trailing semicolon. Temporary
collections can be inspected directly, including `live.snapshot().size()`.

Bare array expressions, including string literals such as `"banking"`, are
rejected before execution because Clang's array value capture is unsupported.
The rejected cell does not change existing variables or require `%cpp reset`;
`1 + 1` and later C++ input remain usable. Add `;` to discard the value, or use
`std::cout << "banking" << '\n';` to print a string explicitly.

### C++17 event ranges

Synchronous collection waits for the count, timeout (30 seconds by default),
or Ctrl+C, then returns an iterable snapshot range:

```cpp
auto captured = tracer.events(session, 100, 10);
for (const auto &event : captured) tracer.print(event);
```

Background collection returns immediately so the prompt remains usable:

```cpp
auto live = tracer.events_async(session, 100, 10);
// Enter other REPL commands while collection continues.
auto data = live.snapshot();
for (const auto &event : live) tracer.print(event);
live.running();
live.error();
live.stop();
```

Iteration streams. Each loop starts at the oldest retained event, then waits
for later ones and yields each as the agent sends it. The loop ends when the
collector finishes (count, timeout, `stop()` or a stream error) or on Ctrl+C,
which leaves the collector running. Iterating a finished range visits its
retained events without waiting, and no loop consumes events, so later loops
can include the same ones. A range with neither count nor timeout is iterated
until Ctrl+C or `stop()`. `snapshot()` never waits; it returns a `Collection`
of the currently retained events with received/evicted counters and completion,
cancellation and timeout flags. Stream failures appear in `error()` in either
mode; partial results remain inspectable. `events_async(session, 100, 10)` stops
at 100 events or 10 seconds; zero count/timeout means no corresponding limit.
Synchronous counts and timeouts must be positive. Both modes use C++17, without
coroutines or C++20 ranges.

A range reserves the remaining shared event-count and byte budget. While it is
retained, another capture may have no room; release all copies of the range
(for example, with `%cpp reset`) to free that reservation. Snapshots can retain
their owned events beyond that point. The oldest events are evicted at the
budget limit. Stopping preserves the range and its reservation. The last range
copy's destruction, session detach, disconnection and console shutdown cancel
and join its worker. Workers never execute user C++ or print into the prompt.
The controller/facade remains a foreground API; use these range handles rather
than calling the facade from user-created threads.

Use `%help api EventRange` for the range API. Existing `tracer.collect(...)` and
named collection commands retain their behavior.

### C++17 collection adaptors

Use `%help api adaptors` for an overview, or look up an individual operation
with `%help api drop`, `%help api filter`, or any other adaptor name.

`take`, `drop`, `filter`, `take_while`, `drop_while`, `transform`, `stride`,
`enumerate`, `reverse`, `to_vector`, and `first` are available directly in
the REPL. They also work with `Collection` values from `collect`, `batch`, and
`snapshot`:

```cpp
auto events = tracer.events(session, 100, 10);
for (const auto& e : events | take(10)) tracer.print(e);
auto is_post = [](const auto& e) { return e.phase() == "POST"; };
for (const auto& e : events | filter(is_post) | take(10)) tracer.print(e);
for (const auto& e : events | drop(5) | take(10)) tracer.print(e);
auto early = [](const auto& e) { return e.sequence() < 50; };
for (const auto& e : events | take_while(early)) tracer.print(e);
auto first_post = events | filter([](const auto& e) {
  return e.phase() == "POST";
}) | first();
if (first_post) tracer.print(*first_post);
auto names = events | transform([](const auto& e) {
  return e.function_name();
}) | to_vector();
for (const auto& [index, e] : events | stride(2) | enumerate()) {
  std::cout << index << ": " << e.function_name() << std::endl;
}
auto newest_first = events | reverse();
auto tail = events | drop_while([](const auto& e) {
  return e.sequence() < 50;
}) | to_vector();
```

`take(n)` returns at most the first n events; `drop(n)` skips the first n;
`filter(predicate)` keeps matching events; `take_while(predicate)` stops at the
first non-match. `first()` is a terminal adaptor returning an owned
`std::optional<Event>`, empty when there is no match. Counts must be nonnegative.
Predicates are evaluated lazily during iteration, and pipe order matters:
`filter(p) | take(10)` takes ten matches, while `take(10) | filter(p)` tests only
the first ten events. `take(0)` does not evaluate predicates.

Declare predicates before using them in a top-level REPL loop, or store the
pipeline in a variable first. Clang Interpreter can crash while mangling an
inline lambda inside a top-level loop; ordinary compiled C++ accepts it.

`drop_while(p)` skips only the initial matching prefix. `transform(f)` lazily
projects each event into an owned value, such as its name, sequence or typed
argument. `stride(n)` selects every nth element, starting with the first; n
must be positive. `enumerate()` pairs each element with a zero-based index in
the current pipeline. `to_vector()` materializes the selected values into an
owned vector; `reverse()` materializes a vector in reverse order. These two
operations evaluate their input immediately. Materialized results and views
can be piped into further adaptors. Exceptions from predicates/projections
propagate on the foreground thread.

Views own their input: lvalue collections are copied and temporaries are moved,
so stored pipelines remain valid. An event-range view retains its collector
handle and streams from the oldest retained event at each loop's start, without
consuming events. Thus `live | take(10)` yields ten events, waiting for those
that have not arrived yet, and returns as soon as the tenth is read; it does
not limit background collection. Use `live.snapshot() | take(10)` to inspect
only **currently retained** events, and `tracer.events_async(session, 10, 5)`
to limit collection itself. Other C++ code
can include `event_ranges.hpp` and use the `tracer_repl` namespace explicitly.

### Console commands

```text
%events
%collect --as live
%collect --count 100 --timeout 10 --as batch
%events list batch --limit 20
%events show batch --index 0
%events stack batch --index 0
%events calls batch
%events stats batch
%record capture.pb --count 1000
%record capture.db --sqlite --count 1000
%events open capture.pb --as saved
%events open capture.db --as stored
%events stats saved
%events export saved --format json --output events.json
%events clear saved
```

`%events`, `%collect`, and `%record` run until Ctrl+C when no count is supplied.
Ctrl+C cancels the stream, returns to the prompt, and leaves probes and the
server running. Counted streams default to a 30-second total timeout; explicit
`--timeout` overrides it. Partial batches survive cancellation, timeout, or a
service error and report their completion state and last cursor.

Filter with `--probe ID`, `--phase PRE|POST`, repeatable `--name SELECTOR`,
`--session ID`, `--all`, and `--after CURSOR`. Selection defaults to the current
session. Name/session/sequence filters go to the service; probe and phase
filters are applied locally, and counts refer to matching events.

All named collections share the configured event-count and Protobuf resident
allocation budget (defaults: 4096 events, 64 MiB, plus bounded container overhead). A collecting ring
evicts its oldest events when full and reports local evictions separately from
agent/server loss counters. Existing named collections reserve their capacity;
clear them to make room. C++ snapshots keep their own shared references and can
retain events after the console releases them.
Collecting again under the same name releases that collection before receiving
new events. Offline replay requires an unused name or an explicit `%events clear`
first, so a corrupt recording cannot overwrite an existing capture.

Detail inspection shows typed arguments/results, receiver fields, stack frames,
and raw metadata. `%events stack NAME --index N` prints the capture status and
each retained stack frame directly, including frames from replayed events.
In C++, `event.stack()` returns an owned vector of frames in capture order.
It is empty when the event has no stored frames.

```cpp
auto event = tracer.batch("batch").at(0);
for (const auto& frame : event.stack()) { std::cout << frame.pc << ' ' << frame.function << '\n'; }
```

Shared-state payloads are decoded with their attached schema when available.
Native PRE/POST pairing includes server lifetime, session,
probe, thread and call identity, and marks missing halves. Shared-context
invocation/task identities remain available in event details.
Loss statistics sum the latest observed cumulative agent counter per probe and
server counter per server lifetime, without counting repeated samples twice.
Unknown native phases remain inspectable and are counted outside PRE/POST pairs.

`%events stats NAME` uses the same summary for captured and replayed collections.
Each function row counts distinct observed calls for a probe in its process and
session. A call with just one phase contributes to `missing_pre` or
`missing_post`. Only a pair with one unambiguous timestamp per phase and a
nonnegative interval contributes to `timed` and the histogram. Histogram
labels are inclusive nanosecond ranges, with empty buckets omitted and a final
bucket for one second or longer. Durations measure the elapsed interval between
the two trace timestamps, including tracing overhead.

Caller edges count calls with evidence of the direct native caller in either
phase's entry stack. Caller labels use the function and module when available,
then the module offset or native PC. `caller_unknown` counts calls whose stack
does not establish that edge. Enable stack capture with `--stack-depth 8` when
installing a single probe. For a bulk manifest, pass this observer with
`%trace apply --manifest trace.textproto --callback observer.cpp` to capture
the stack on PRE and retain both phases for timing.

```cpp
struct Interceptor {
  void pre(const Call& call) { call.capture_stack(8, false); }
  void post(const Call&) {}
};
```

Agent and server loss counters are cumulative samples from retained events.
They and local buffer evictions are reported separately from incomplete calls.

By default, `%record` uses four-byte little-endian lengths and Protobuf
TraceEvent frames, bounded by the Protobuf representation rather than a separate 32 MiB policy. Framed recording and export
create new files exclusively. `%record FILE --sqlite` creates or appends to a
SQLite recording and deduplicates events by server instance and sequence.
Replay rejects truncated headers/bodies and invalid messages. A failed
recording keeps its partial file. Offline loading retains the configured
bounded window.

### Query a recording offline

Open the native console without attaching to a process. To browse a SQLite
recording from `clang-tracer drain --sqlite`, use the same commands as for
a framed Protobuf recording.

```text
%events open capture.db --as saved
%events list saved --limit 10
%events show saved --index 0
```

Use `tracer.replay` to filter the recording before loading a collection.

```cpp
tracer_repl::EventQuery query;
query.names = {"demo::compute(int)"};
query.phase = "POST";
query.count = 20;
auto matches = tracer.replay("capture.db", query);
for (const auto& event : matches) std::cout << event.result_as<int>() << '\n';
```

Set `pid` or `session_id` to narrow a capture that contains multiple processes
or sessions. Names match exact function selectors or custom event names. A
list of names matches any of them, and the other filters are combined. A
positive count reads up to that many matches in recording order. Zero reads
all matches and retains the latest events that fit the memory budget.
`received` and `evicted` show how much of the query was retained. Replay opens
SQLite read-only and works after the target and tracing server have exited.
The results support the same typed accessors and C++ adaptors as live events.

The native SQLite recorders (`%record FILE --sqlite`, `tracer.record()`, `clang-tracer events
--sqlite`, and `clang-tracer drain --sqlite`) save the standalone C++ type bundle for
prepared probes with custom state. Opening the database or calling
`tracer.replay` makes those types and their generated mappings available at
the next prompt. A fresh REPL can reconstruct the recorded C++ value without
access to the application headers:

```text
tracer_repl::EventQuery query;
query.names = {"account.adjusted"};
query.count = 1;
auto matches = tracer.replay("capture.db", query);
auto reading = matches.at(0).state_as<prepared_demo::Reading>();
```

Earlier recordings and recordings without a standalone type bundle still
support `state_snapshot()` and explicit C++ imports. Replay checks the saved
declarations before loading them. If a declaration is unsupported or conflicts
with a type already loaded in the REPL, the recorded fields remain inspectable.

To record from C++, call `tracer.record` while attached.

```cpp
tracer_repl::RecordOptions options;
options.names = {"account.adjusted"};
options.count = 12;
options.timeout_seconds = 15;
auto saved = tracer.record("capture.db", options);
```

This creates or appends to the SQLite recording. By default it uses the
selected session. Set `options.session` to another session handle or
`options.all_sessions` to record from all sessions. The filters also include
`phase`, `probe_id`, and `after_sequence`. `saved.complete` reports whether
the requested count was reached. Use `saved.received`, `saved.cursor`,
`saved.cancelled`, and `saved.timed_out` to inspect the outcome. See
`%help api tracer.record` for the native REPL topic.

## Analyze in C++

Discover the API from the prompt before writing analysis:

```text
%help
%help probe inject
%help api
%help api tracer
%help api Event
%help api tracer.events_async
%complete "tracer."
```

The command index groups commands by task. Look up a command or subcommand for
its usage, options, and examples. The C++ API index lists types and operations.
Individual API topics explain when to use them and show C++ examples. Type topics
also show the public signatures from the loaded declarations. Shortcuts such
as `%help Event` still work. Help uses syntax highlighting on color terminals
and plain text for redirected output or when `NO_COLOR` is set.

Tab completes commands, subcommands, options, known option values, help topics,
and C++ keywords and members. For example, `%collect --ph` completes to
`--phase`, and `%collect --phase PO` completes to `POST`. In a path argument
such as `%cpp load ./` or `%probe prepare "demo()" --cwd ./`, Tab lists local
matches. Directories end in `/` so you can continue completing the path.
Quoted C++ includes also complete local paths.

Press Tab after `#incl`, `if`, `for`, `while`, `%cpp load`, or
`%probe prepare` to insert a template. Type to replace the current placeholder
and press Tab or Shift+Tab to move between placeholders. Use Alt+/ to complete
a value while editing a placeholder. For `%probe inject`, Tab moves from the
selector to an optional arguments field. Type `%probe inject --callback` or
`%probe inject --prepared` before Tab to start with a path placeholder. The editor closes brackets and quotes as you type,
and Enter indents continued C++ input. Inside an empty brace pair, Enter
opens an indented line between the braces.

Member completion for expressions such as `tracer.`, `data.`, and
`data.at(0).` uses Clang and the session's accepted inputs. `%complete "data.at(0)."` prints the same candidates
when `data` has been declared. Completion parses code without executing it or
issuing tracing operations. It runs on Tab, rather than on each keystroke;
longer sessions can increase completion time. `%cpp reset` clears that session.
Declarations remain discoverable after an execution exception. After a C++
parse error, use `%cpp reset` to restore synchronized completion and bare
expressions; tracing commands, API help and statements terminated with `;`
remain available. Ambiguous bare input reports recovery guidance instead of
silently dropping a call.

Use `%type SYMBOL` to inspect a declaration in the current C++ session.
The command accepts simple names, qualified names such as `ns::function`,
and members such as `tracer.events_async`. It lists function overloads and
shows readable types such as `std::string` and `std::map<std::string, int>`.
It looks up declarations without evaluating C++ expressions.

Color terminals distinguish preprocessor directives, include headers, C++
keywords, strings, numbers, operators, percent commands, options, and
comments. The prompt, help examples, and `%type` output share the palette.

Ordinary C++ checks retain accepted syntax in a separate, syntax-only compiler
process. Each new input is checked in a disposable fork, so rejected declarations
and macros cannot corrupt the retained state or execute initializers. Later inputs
avoid reparsing the API and earlier cells; first use still initializes both
compilers. `%cpp reset` releases this checker along with the local C++ state.
Cancellation and the existing 15-second check deadline terminate only the owned
checker process group. Completion and header generation use separate helpers.

```cpp
auto data = tracer.batch("batch");
data.size()
data.at(0).argument(0)
std::cout << data.at(1).result() << std::endl;
tracer.print(data.at(0))
tracer.print(data)
int argument = data.at(0).argument_as<int>(0);
for (const auto &event : data) { if (event.has_result()) std::cout << event.result_as<int>() + argument << std::endl; }
for (const auto &event : data) tracer.print(event);
auto captured_session = session;
auto more = tracer.collect(captured_session, 100, 10);
more.complete
more.timed_out
```

`argument_as<T>(index)` and `result_as<T>()` return owned C++ values for
live and replayed events, including shared-context events. For a function with
a captured boolean argument/result:

```cpp
bool input = event.argument_as<bool>(0);
bool output = event.result_as<bool>();
if (output && input) std::cout << "both true" << std::endl;
```

Bool access requires a captured `BOOL`; integral access requires `INT32`,
`INT64`, or `UINT64`; floating access requires `FLOAT32` or `FLOAT64`.
Integer conversions check the destination range, including signed/unsigned
boundaries. Floating conversions check range and round to the requested
precision; NaN and infinity are preserved. Mismatched types, missing/invalid
payloads and void throw `std::invalid_argument`. Addresses without a captured
snapshot cannot become a string or local object.
Out-of-range numeric conversions and argument indices throw `std::out_of_range`.
A missing result throws `std::runtime_error`; use `has_result()` to check
presence before accessing it. Native PRE events normally have no result.

`result_value()` and `argument_value(index)` return a `ScalarValue`, defined as
`std::variant<bool, std::int64_t, std::uint64_t, double>`, for generic analysis
with `std::get`, `std::get_if`, or `std::visit`. The existing `result()` and
`argument(index)` methods remain text formatters. Inspect a complete event with
`tracer.print(event)` or `%events show batch --index 1`.

### Strings and class/struct values

New captures copy string and record contents while the target objects are
alive. `argument_as<std::string>(index)` and `result_as<std::string>()` return
owned strings, preserving empty strings, embedded NUL and arbitrary bytes.
Reference/value arguments are snapshotted at entry; POST events retain that
entry snapshot even if the function mutates or frees the original contents.
Return objects are captured at return, before leaving their valid lifetime.

A `std::wstring`, `std::u16string`, `std::u32string` and a `std::wstring_view`,
`std::u16string_view` or `std::u32string_view` member is captured too, as its
code units exactly as stored: no conversion and no check, so an embedded NUL, an
unpaired surrogate and a UTF-32 value that is not a character are kept. A view
is captured as an owned copy of the characters it viewed when the call was made.
Only the standard traits are captured; the allocator can be any (see
[Container policies](#container-policies)). The value is a record of
four parts:

| Part | Content |
| --- | --- |
| `encoding` | `utf-16le`, `utf-16be`, `utf-32le` or `utf-32be`: the width of the code unit (`sizeof` of the character type in the target) and the byte order of the target. `wchar_t` is `utf-32le` on Linux x86-64. |
| `unit_bytes` | The width of a code unit, 2 or 4. |
| `units` | The code units, in order, `unit_bytes` each, in the byte order `encoding` names. |
| `size` | The number of code units the string held. It is larger than the number in `units` only when a limit cut the string. |

`cpp_type()` is `std::wstring`, `std::u16string`, `std::u32string` or the
`_view` name, whichever route captured it. Read the exact units with
`as<std::wstring>()`, `as<std::u16string>()` or `as<std::u32string>()`. The
conversion goes by the width of the code unit, not by the name: a `std::wstring`
captured with 4-byte units converts to `std::u32string`, and `as<std::wstring>()`
needs the same `wchar_t` width in the REPL as in the target. A different width
throws `std::invalid_argument`
(`event string has 2-byte code units; std::u32string needs 4`). `as<std::string>()`
on a wide string throws and names these conversions. `as<std::u16string_view>()`
(any `std::basic_string_view`) is refused when the code is compiled: a view into
the event would dangle, so ask for the `std::basic_string` type.

`text()` returns a string as UTF-8, for display: a narrow string unchanged, a wide
string transcoded, with U+FFFD for every code unit that is not part of a valid
sequence (an unpaired surrogate, a UTF-32 value above U+10FFFF or in the
surrogate range). It is not the exact content; use the `as<>` conversions for
that. `is_string()` is true for a narrow or a wide string.

```cpp
auto order = e.argument_snapshot(0);
std::u16string title = order.field("title").as<std::u16string>();
std::cout << order.field("title").text() << ' ' << order.field("title").field("size").as<int>() << '\n';
```

#### Container policies

A standard container, a string and a `std::unique_ptr` are captured whatever
their policies are: a custom allocator (`std::vector<int, Arena<int>>`), a
comparator (`std::map<K, V, std::greater<K>>`, `std::less<>`, a function pointer or
a functor, stateful or not), a hash or equality for `std::unordered_set` and
`std::unordered_map` (a functor, or your own `std::hash` specialization) and a
`std::unique_ptr` deleter (a class, a reference to one or a function pointer).
The capture only reads: it iterates the container, reads the characters of the
string and the address of the pointer, and never calls a comparator, hash,
equality, allocator or deleter. The policy type is part of the type the capture
code is generated for and is otherwise ignored. It is not in the value you read: a
container member has an empty `cpp_type()` (only `container_role()` says which
container it is, as for a container with the default policies), and a wide string
is named `std::u16string`, `std::wstring` or `std::u32string` whatever its
allocator. The full name shows in `cpp_type()` of a smart pointer member on the
prepared route (`std::unique_ptr<int, cap::IntDeleter>`) and in the reasons the
capture gives for a member it refuses. The container itself must still be the standard one: a
user's explicit specialization of a standard template is refused, as are a map key
that is not a number, boolean, enum or string, and the other limits above.

Two policies change how the storage is read, so they are refused, with the member
named:

- `unsupported string allocator 'A': it stores the pointer type 'P', and the
  characters are read only through an ordinary pointer: text`: the allocator of a
  string declares a member type `pointer` (itself or in a base) that is not a
  pointer type, as an allocator for shared memory does. A `std::vector`,
  `std::deque`, `std::list`, `std::set` or `std::map` with such an allocator is
  captured, except that the checked read of followed members does not follow a
  vector whose allocator stores such a pointer.
- `std::unique_ptr deleter 'D' stores the pointer type 'P' (only an ordinary
  pointer to the owned type is captured): p`: the deleter declares a member type
  `pointer` that is not an ordinary pointer to the owned type.

On the prepared route (`%probe prepare`) the package has no access to the code of
your program, so it declares a policy type from its declarations alone: its member
types, its call operators, `allocate` and `deallocate`, a `rebind` of the usual
form, and your own `std::hash`, `std::less` and `std::equal_to` specializations.
It ends with compile-time checks against the layout that the target's headers give
each such container, so a package that could not reproduce a policy fails in
`%probe prepare` instead of reading wrong data. Three policies are refused there,
naming the type and telling you to inject with `--include` instead:

- an allocator of a container or string whose `pointer` is a class: `cannot prepare
  standalone type 'A': its 'pointer' type 'P' is not an ordinary pointer and its
  operations are code of the program, which a prepared package cannot declare:
  inject with --include instead`;
- a call operator template whose signature is more than template parameters and
  plain types (an `auto` result, `decltype`, a conditional `noexcept`, default
  template arguments): `its call operator template cannot be declared in a
  prepared package`;
- an unusual `rebind`: `its rebind member cannot be declared in a prepared
  package`.

With `--include` (the direct route) the program's own headers are used, and a
vector with a fancy-pointer allocator is captured. Its elements are read with the
container's own iterators, which run the inline operators of that pointer type
(`++`, `-`, `*`) inside the probe; those are code of the program's headers. A
prepared package refuses such an allocator, as above.

Only a value that a probe captures is read this way. A retained shared state
(`tracer::shared_state`) and a generic context payload (`init_scope<Scope>(payload)`)
are copied and decoded back into typed objects inside the target, where the
policies of the program would run, so they keep accepting only the standard
allocator, comparator, hash, equality and deleter.

The typed conversion is separate from the capture. `as<std::map<K, V, Compare>>()`
and the other container conversions default-construct the container, and with it
the comparator, hash, equality and allocator; the capture holds nothing of them.
So they compile only for a policy with no state that can be default-constructed
(`std::less<K>`, `std::greater<K>`, an empty functor, `std::allocator`). For a
policy that holds state, a function pointer or a policy that has no default
constructor, the code fails to compile with a message saying so. Read the
elements instead (`elements()`, or `field("key")` and `field("value")` of each
entry, which never need the policies), or build the container with its policy
objects and let the event fill it:

```cpp
std::set<int, bool (*)(int, int)> ordered(descending);
event.argument_snapshot(0).field("ids").into(ordered);   // adds the decoded elements
```

`EventValue::into(container)` adds the decoded elements to a container you
constructed, using its own policy objects, and returns it; pass an empty one. The
same holds for a string with a custom allocator and for `%cpp import`: an
imported record maps a container member only when each of its policies is an
empty class with a public default constructor, and otherwise the import says which
policy has state or cannot be default-constructed. A `std::unique_ptr` with a
custom deleter has no typed conversion, because its deleter would run on a local
copy of the object; read `field("address")` and `field("value")`.

For a raw pointer to a record with layout metadata, add
`--snapshot-return-pointee` to `%probe inject`. The built-in observer copies
the fields immediately after the function returns. Use a type declaration that
matches the target build and ensure each non-null pointer refers to a live
object whose fields are stable during capture.
Read the fields with `event.result_snapshot()` or decode an owned `T` with
`event.result_as<T>()` after importing a mapping for `T`. `event.result()`
still shows the address, including `0x0` for null returns.

For a polymorphic pointer return, preparation discovers eligible implementations
from the matching source inputs. RTTI selects a prepared concrete layout during
capture. Other live objects use the declared base layout. Pass an
implementation's `.cpp` with `--include` if its definition is in that file.
For typed local decoding of a polymorphic snapshot, supply an `EventCodec<T>`
for the value you want to construct.

For source-prepared probes, Clang also discovers the raw pointer and reference
members of every captured record (arguments, receivers, and results, including
members declared by public non-virtual bases) and follows them. A field such as
`_imp` holds the original address and `_imp_snapshot` holds the copied fields
of the live pointee; a reference member is captured the same way. For a
polymorphic pointee the admitted layouts are the declared class, when it is
concrete, and concrete derived classes available from the supplied source, and
a checked RTTI read selects the matching layout. A non-polymorphic pointee is
captured by its exact static type, so no policy is needed, provided everything
the capture must read is checkable: scalars, enums, arrays, strings, `vector`,
`array`, `optional`, `pair`, `tuple`, `variant`, smart pointers to such types,
and records of those. A pointee holding anything else (`list`, `map`, `set`,
`unordered_*`, `deque`, `std::any`, `std::function`, `weak_ptr`) is followed
automatically only when it is polymorphic and its RTTI matches a derived class,
or the declared class of an owner-held implementation pointer; otherwise it
stays address-only unless a `FollowPointers` policy names it. Because there is
no RTTI to check, only the pointer's alignment and the readability of the whole
object are verified, and the target must keep the pointee valid and stable
through POST. A `char` pointer is captured as a bounded (`--string-bytes`,
longer text is truncated), readability-checked C string and a pointer to an
arithmetic or enum value as one element; both are stored as `<field>_snapshot`.
The same rules apply to the pointer and reference members of every captured
pointee, of records held by value inside a captured record, and of the pointees
of `std::unique_ptr` and `std::shared_ptr` members, to `--follow-depth` levels.
A link back to an object that is already captured above it is not followed
again, and a link cut by the depth bound stays address-only. Null, unreadable,
unmapped, abstract, incomplete, `std::` and function pointees remain
address-only, and pointers stored inside standard containers are not followed.
All roots are encoded before any followed member, shallowest members first, so
a member that does not fit the per-thread snapshot storage is dropped and never
displaces a root. Smart pointer members (`std::unique_ptr`, `std::shared_ptr`)
are captured inline as their address plus a copy of the pointee. Pass
`--no-automatic-members` to `%probe prepare` or to
`clang-tracer-prepare-injectors-native`, or set
`TRACER_PREPARE_AUTOMATIC_MEMBERS=off` in the environment of the prepare tool,
to follow no members automatically. If a package cannot be built with the fuller
captures, preparation falls back to narrower ones and reports each step on
stderr. The agent, the REPL, and the prepare tool must come from the same
build: an older REPL cannot read nested member snapshots and an older agent
lacks the readability checks a newer package calls. Followed members are
encoded in a checked mode: strings are copied out with a checked read, a
vector's storage and a smart pointer's pointee must be wholly readable first,
and a shared pointer's control block is never read, so a pointer the target
left stale makes that member address-only instead of crashing the target. This
relies on `process_vm_readv`; a seccomp filter that kills that call would kill
the target. Policy-named members get the same checks, but a `FollowPointers`
policy on a type the checks cannot cover (node-based containers, `std::any`,
`std::function`, virtual bases, custom encoders) is your own assertion that the
pointee is valid. Records with virtual bases, pairs and tuples with reference
elements, `vector<bool>` and `weak_ptr` are never followed automatically. A
pointee that needs a custom `tracer_snapshot::encode` is followed automatically
only when its RTTI matches. Every limit on this capture is an option
(see [Followed-member limits](#followed-member-limits)); none is hard-coded. A
pointer or reference to a private nested implementation class
(`class Widget { class Impl; Impl *impl_; };`) is followed too, because the
prepared adapter republishes nested class names. If the capture code that
follows members does not compile, the probe is built without them and the
validation report says so; setting `TRACER_TEST_BREAK_FOLLOWED_MEMBERS` in the
target's environment forces that fallback for testing. The same fallback drops
partial record capture (below), and `TRACER_TEST_BREAK_PARTIAL_CAPTURE` forces
it. In a followed member a
`weak_ptr` is always recorded as expired, and a smart pointer whose pointee was
left out by the checks or the read budget looks the same as one with no
pointee.

A value that automatic capture cannot encode never keeps the probe from
installing, and neither does a member of one (see partial snapshots below): a
standard-library record without a codec (such as `std::thread`, `std::mutex` or
`std::condition_variable`) is left out with its reason, and the timing, the other
arguments and the result are kept. A member of an unnamed struct type is not left
out: it is captured (see the table of members below). If the
generated capture code does not compile even after followed members and partial
records are dropped, the probe is still installed: every captured value is
reported `UNSUPPORTED` with the compiler's first error, and the validation
report says that automatic value capture was disabled
(`TRACER_TEST_BREAK_CAPTURE` forces this for testing). A callback that does not
compile, a header whose layout differs from the target's and an invalid
prepared package are still rejected.

Prepared packages of probes that share application types each declare those
types. One REPL session keeps the first declaration of a type and drops the
repeats from later packages, reporting them as `reused imported types: ...`,
so several prepared probes on the same classes can be injected in one session.

A reusable record policy can follow specific raw pointer or reference fields wherever that
record is captured as an argument, receiver, or result. Define the policy in
a C++ header and supply it through the existing `%probe prepare --include`
option alongside the matching application definitions. An explicit policy
selects the member set for that record and can include non-polymorphic records.

```cpp
namespace tracer_snapshot {
template<class Record> struct FollowPointers;

template<> struct FollowPointers<HFW::Item> {
  static constexpr const char* fields[] = {"_imp", "_other"};
};
}
```

Each configured field must refer to a live object with stable fields at the
capture point. The record snapshot keeps its address field and adds an owned
snapshot named `<field>_snapshot` for each captured pointee. For example,
`event.result_snapshot().field("_imp_snapshot")` reports its concrete type
from `cpp_type()`. A null member or a type absent from the prepared package
has only the address. Pointer returns use `--snapshot-return-pointee` at
injection. Reference returns already capture the referenced object.

#### Followed-member limits

Every bound on followed-member capture is an option. Nothing is hard-coded: the
defaults below live in one place (`SnapshotLimits` in `src/snapshot_limits.hpp`),
each option is validated against the same table, and when a limit cuts something
the event or the prepare output says which option to raise.

| Option | Environment variable | Set with | Default | Range | Meaning |
| --- | --- | --- | --- | --- | --- |
| `--follow-depth` | `TRACER_PREPARE_FOLLOW_DEPTH` | prepare tool, `%probe prepare`, `%probe inject` | 3 | 0-40 | Levels of pointees followed below a captured record; `0` follows none. |
| `--follow-members` | `TRACER_PREPARE_FOLLOW_MEMBERS` | prepare tool, `%probe prepare`, `%probe inject` | 48 | 0-4294967295 | Followed members per probe, policy-named ones first. Each adds about 160 bytes of stack to the generated wrapper. |
| `--record-members` | `TRACER_PREPARE_RECORD_MEMBERS` | prepare tool, `%probe prepare` | 32 | 0-4294967295 | Pointer members discovered automatically per record. |
| `--nested-depth` | `TRACER_PREPARE_NESTED_DEPTH` | prepare tool, `%probe prepare` | 2 | 0-4294967295 | Levels of by-value records and smart pointers searched for pointer members. |
| `--string-bytes` | `TRACER_PREPARE_STRING_BYTES` | prepare tool, `%probe prepare`, `%probe inject` | 4000 | 0-65536 | Bytes kept of one string (`char *`, `std::string` or a wide string) in a followed member. A wide string counts the bytes of its code units and is cut at a whole code unit. At most the slice minus 96 bytes of framing. |
| `--vector-elements` | `TRACER_PREPARE_VECTOR_ELEMENTS` | prepare tool, `%probe prepare`, `%probe inject` | 4096 | 0-4294967295 | Elements of a `std::vector` in a followed member; a larger vector is left out. The captured bytes must also fit `--snapshot-slice` (5000 `int` elements need `--vector-elements 5000 --snapshot-slice 32768`). |
| `--checked-reads` | `TRACER_PREPARE_CHECKED_READS` | prepare tool, `%probe prepare`, `%probe inject` | 256 | 1-4294967295 | Checked memory reads (system calls) one followed member may spend. |
| `--snapshot-reserve` | `TRACER_PREPARE_SNAPSHOT_RESERVE` | prepare tool, `%probe prepare`, `%probe inject` | 8192 | 0-4294967295 | Bytes of the per-thread storage that members captured at entry leave for the roots encoded later (a result, nested calls). |
| `--snapshot-arena` | `TRACER_PREPARE_SNAPSHOT_ARENA` | prepare tool, `%probe prepare`, `%probe inject` | 16384 | 16384-4294967295 | Per-thread storage for all snapshots of a call. Never shrinks: the largest request of any installed probe wins. At least one slice. |
| `--snapshot-slice` | `TRACER_PREPARE_SNAPSHOT_SLICE` | prepare tool, `%probe prepare`, `%probe inject` | 4096 | 4096-65536 | Bytes of one snapshot payload. Never shrinks: the largest request wins. |
| `--snapshot-depth` | `TRACER_PREPARE_SNAPSHOT_DEPTH` | prepare tool, `%probe prepare`, `%probe inject` | 32 | 1-64 | Nested levels (records, containers, smart pointers) one snapshot payload may hold. Each record, container and smart pointer counts one level, and so does the scalar at the bottom: with the default, a chain of 31 records ending in an `int` is captured and one more record is `LIMIT_EXCEEDED`. An object a smart pointer owns below the limit is left out instead. |

Besides these, `--no-automatic-members` (prepare tool flag, `%probe prepare`
option, or `TRACER_PREPARE_AUTOMATIC_MEMBERS=off`) follows no member
automatically, and `TRACER_REPL_DERIVED_CANDIDATES` (environment of the REPL,
default 15) sets how many derived records are tried per polymorphic pointer
when the REPL builds its local mappings; a pointer with more candidates is
reported in the mapping notes.

A value is a number, `unlimited` (the largest value in the Range column) or,
where the range starts at 0, `off` (0). A value outside the range is refused
with the range, for example `--follow-depth must be between 0 and 40 (or
unlimited): 99`. A prepare-time option shapes the package, so `%probe inject`
can only lower what the package discovered; the other options can be given at
either step, and the one given at `%probe inject` wins. The maxima that are
not "as large as the option holds" are forced by something else:

- `--snapshot-slice` 65536 and, through it, `--string-bytes`: a payload is one
  string field of the event, which the event writer bounds at 64 KiB
  (`limits.string_bytes` in `src/context_capture.cpp`). The whole event is also
  bounded by the server's `--context-event-bytes` (default 256 KiB).
- `--snapshot-depth` 64: the capture writer nests at most 64 messages
  (`max_capture_depth` in `src/bounded_proto.hpp`), and the protobuf parser, which
  reads the payload in the REPL, refuses more than 100 nested messages. The
  capture path and the reader are sized for it. A type nested by value more than
  64 levels deep is `UNSUPPORTED` when the probe is installed: `schema nesting
  limit exceeded: a snapshot carries at most 64 nested levels`. A chain of 63
  records ending in an `int` is 64 levels and is captured; 64 records and an
  `int` are refused. A map takes two levels for each map (the member and the
  value).
- `--follow-depth` 40: every followed level nests two protobuf messages in the
  event, and the protobuf parser refuses more than 100 levels when the server
  and the REPL read it. Measured end to end, a chain arrives up to 49 levels in
  a result and 48 in an argument and the event is lost beyond that; 40 keeps
  eight levels of slack for the receiver and state roots that were not measured.
- `--snapshot-arena` and `--snapshot-slice` have the built-in sizes as their
  minimum because the per-thread storage only grows.
- `--snapshot-arena` accepts up to 4294967295 bytes, but the storage is one
  anonymous mapping per thread of the target, so `unlimited` asks every thread
  for 4 GiB of address space. If a mapping fails the storage keeps its size and
  the capture reports `no snapshot storage was left for a followed member`.

Tune them where the data lives. The depth and the `char *` size, for the
handle example (`examples/prepared-injectors/handle`):

```text
%probe prepare "HFW::HfwManager::getItem(int)" --include item.hpp --include item-impl.hpp --output prepared --follow-depth 5
%probe inject "HFW::HfwManager::getItem(int)" --prepared prepared --prepared-mode require --string-bytes 6000 --snapshot-slice 8192 --snapshot-arena 65536
```

or `TRACER_PREPARE_FOLLOW_DEPTH=5` in the environment of the REPL or of
`clang-tracer-prepare-injectors-native`.

What you see when a limit cuts something (the `--snapshot-depth` rows are on
the next lines; the size of a whole record is covered in
[Wide and deeply nested records](#wide-and-deeply-nested-records)):

| Cut | Where | Text |
| --- | --- | --- |
| Pointer members of a record are beyond `--follow-depth` (prepare) | prepare stderr, once per record | `prepare: pointer members of NAME are address-only: it is N levels below a captured record (--follow-depth, TRACER_PREPARE_FOLLOW_DEPTH)` |
| More pointer members than `--record-members` (prepare) | prepare stderr, once per record | `prepare: NAME has more followable members than --record-members (N); the rest stay address-only` |
| Pointer members nested deeper than `--nested-depth` (prepare) | prepare stderr, once per record | `prepare: NAME has pointer members nested more than --nested-depth (N) levels inside it; they stay address-only` |
| Derived records beyond `TRACER_REPL_DERIVED_CANDIDATES` | mapping notes of the REPL | `derived records of NAME beyond N are not tried (TRACER_REPL_DERIVED_CANDIDATES)` |
| A member's own pointer members were not followed (`--follow-depth`) | field `<field>_snapshot_cut` of the parent | `its pointer members were not followed: raise --follow-depth` |
| Members dropped by `--follow-members` below a member | field `<field>_snapshot_cut` of the parent | `some of its pointer members were not followed: raise --follow-members` |
| Members dropped by `--follow-members` at a root | field `snapshot_cut` of the root | `N pointer members were not followed: raise --follow-members` |
| String shortened (`--string-bytes`, or the slice bounds it) | field `<field>_snapshot_cut` | `a C string was shortened: raise --string-bytes (and --snapshot-slice, which also bounds it)` (`a string was ...` for a `std::string` or a wide string; a wide string keeps whole code units, so a limit that falls inside one keeps the units before it, and `size` of the copy is still the length of the source) |
| Vector larger than `--vector-elements` | field `<field>_snapshot_cut` | `a vector was left out because it is larger than the limit: raise --vector-elements` |
| Checked reads ran out | field `<field>_snapshot_cut` | `the checked reads of a followed member ran out: raise --checked-reads` |
| Member does not fit the slice | field `<field>_snapshot_cut` | `a followed member does not fit the snapshot payload: raise --snapshot-slice or --snapshot-arena` |
| No storage left for a member | field `<field>_snapshot_cut` | `no snapshot storage was left for a followed member: raise --snapshot-arena or lower --snapshot-reserve` |
| Member does not fit the event (shared-context events) | field `<field>_snapshot_cut` | `the followed member did not fit the event: raise --context-event-bytes of the server` |
| An object a smart pointer owns is nested deeper than the snapshot depth limit | field `snapshot_cut` of the root (`<field>_snapshot_cut` in a followed member); `omitted` of the pointer is `depth` | `objects owned by smart pointers were left out at the snapshot depth limit (their pointers say omitted: depth): raise --snapshot-depth` |
| An object a smart pointer owns does not fit the payload | same; `omitted` is `bytes` | `objects owned by smart pointers did not fit the snapshot payload and were left out (their pointers say omitted: bytes): raise --snapshot-slice or --snapshot-arena` |
| An object a smart pointer owns holds more elements, or a longer string, than the snapshot allows | same; `omitted` is `elements` or `string` | `objects owned by smart pointers were left out at the snapshot element limit (their pointers say omitted: elements)`; in a followed member the text names `--vector-elements` or `--string-bytes` |

`<field>_snapshot_cut` is a string field next to `<field>_snapshot`, so
`event.result_snapshot().field("_chain_snapshot_cut")` reads it; a cut inside a
nested member sits in that member's record.

#### Wide and deeply nested records

A record of any number of fields is captured, on the direct and on the prepared
route, as an argument, a receiver or a result. The number of fields (counted
over the whole value, so three members of 64, 64 and 4 fields are as good as one
record of 132), the size of the generated descriptor, the length of the names and
the number of containers have no limit of their own. A value is bounded by
the size of what it holds, and each of those bounds is an option:

| What ran out | Option | What the event says |
| --- | --- | --- |
| Payload bytes (the record needs about 3 to 5 bytes per `int` field) | `--snapshot-slice` (largest 65536) and `--snapshot-arena` | `LIMIT_EXCEEDED`: `snapshot exceeds byte budget: raise --snapshot-slice (and --snapshot-arena)` |
| Levels of nesting | `--snapshot-depth` (1-64, default 32) | `LIMIT_EXCEEDED`: `snapshot exceeds depth budget: raise --snapshot-depth` |
| Bytes of the event (shared-context events) | `--context-event-bytes` of the server (default 256 KiB) | the value is replaced by `LIMIT_EXCEEDED`: `the value did not fit the event: raise --context-event-bytes of the server`; the rest of the event is kept |

Measured: a record of 4096 `int` fields takes about 14 KB of payload
(`--snapshot-slice 14848` captured it, 12288 did not); 5000 fields take about
18 KB (18432 captured it, 17920 did not). Raise both on `%probe inject`, for
example `--snapshot-slice 20480 --snapshot-arena 40960`.

The descriptor, the container roles and the record types of the value travel in
every event that carries it, so a record with thousands of fields makes a larger
event than its values alone: raise `--context-event-bytes` of the server when a
shared-context event carries one.

Two bounds come from the wire format and have no option. A type nested by value
more than 64 levels deep (counted as for `--snapshot-depth`; 64 records and an
`int` are 65) is `UNSUPPORTED` when the probe is installed (see
`--snapshot-depth` above). On the direct route the server also sends the DWARF
description of each record to the REPL, and protobuf refuses a message nested
more than 100 levels; a record takes two (field and record), so a record nested
more than 44 records deep (`kMaxDescribedRecordNesting`, with slack for the
messages that wrap it) is described by its size and alignment only, and its
members are not compared with the header. It is still captured. A record has field numbers 1 to 18999, because
protobuf reserves 19000 to 19999 for itself, and every member takes one,
including the members left out and those of its base classes: a record with more
is `UNSUPPORTED` with `record has more members than protobuf field numbers below
19000 allow: TYPE`.

#### Records that contain themselves

A record may contain itself: a tree node with a `std::vector` of its own type,
a list node that owns the next one through `std::unique_ptr`, nodes that share
each other through `std::shared_ptr`, or records that contain each other. The
type does not bound such a value, so the capture is bounded by what it copies:
the nesting depth (`--snapshot-depth`, 32 levels by default), the element and
byte budgets and the payload size. A record nested by value (`std::vector<Node> kids`, a
`std::map` of the record) is captured on both routes; one that recurs through a
smart pointer needs a prepared package, like every smart pointer member.

A captured smart pointer is a record with four fields:

| Field | Meaning |
| --- | --- |
| `address` | The address of the object in the target; `0` for an empty pointer. |
| `value` | The copy of the object, or null when there is none. |
| `suppressed` | True when the pointer owns an object whose copy was left out. |
| `omitted` | Why it was left out; empty otherwise. |

`omitted` is one of:

| Value | Meaning | Snapshot |
| --- | --- | --- |
| `cycle` | The object is being captured around this pointer: it is the argument itself or an owner of this pointer. The pointer closes a cycle and the capture stops there. | complete; `address` names the object |
| `alias` | The object was captured earlier in the same snapshot, through another pointer. It is copied once. | complete; `address` equals the `address` of the pointer that carries the copy |
| `depth`, `bytes`, `elements`, `string` | The object did not fit that limit. What had been written for it is dropped, everything captured before and after it is kept, and the snapshot carries a `snapshot_cut` note. | cut at this pointer |

For example, a chain of 40 list nodes arrives as the first 11 nodes; the `next`
of the eleventh has `address` of the twelfth, no `value` and `omitted` `depth`,
and the argument has `snapshot_cut`. Each list node takes three levels (the
pointer, its optional value and the node), a tree node nested by value takes
one. A value nested by value deeper than the depth limit has no pointer to cut
at and is reported as `LIMIT_EXCEEDED` (`snapshot exceeds depth budget: raise
--snapshot-depth`).

A string longer than the string limit of the snapshot is reported as
`LIMIT_EXCEEDED` too: `snapshot exceeds string budget: a string holds more than N
bytes`, with `: raise --max-string-bytes` where the probe has that option. The
limit counts bytes of storage, so a `std::u16string` of 3000 units holds 6000
bytes, and `std::u32string` of 1100 units is over a 4096-byte limit.

`event.argument_as<T>(0)` rebuilds trees, lists and graphs whose snapshot is
whole: a `std::shared_ptr` captured as an alias shares the object rebuilt for
the first pointer again. A value that cannot be the captured graph is refused
with `std::runtime_error` instead of being shortened: a pointer whose `omitted`
is `cycle` (a typed value cannot own itself), a limit, or an alias a
`std::unique_ptr` would have to share. The message names the object's address,
the pointer type and the reason; read the fields (`argument_snapshot(0)`) in
that case. `std::filesystem::path` members are still unsupported: a path is not
captured through its private list of components.

To choose the captured fields for one implementation, pass a C++ file with
`--callback` to `%probe inject`. Define an overload of `tracer_snapshot::encode`
for that concrete type. The probe encodes the returned record using the same
bounded snapshot codec and reports the original implementation type. Other
implementations use automatic field capture.

```cpp
namespace tracer_snapshot {
struct ItemV2Fields { int revision; };

ItemV2Fields encode(const HFW::ItemV2& item) noexcept {
  return {item.revision};
}
}
```

The encoder executes in the target process and takes the live implementation by
const reference. It must be `noexcept` and return a named record by value. An
encoder-only file can be injected directly. If the file also defines an
invocation-scoped `Interceptor`, it needs a `post()` hook.

Inspect a record without declaring a local C++ type:

```cpp
auto value = event.argument_snapshot(0);
value.cpp_type()
int id = value.field("id").as<int>();
std::string name = value.field("name").as<std::string>();
auto fields = value.fields();
auto samples = value.field("samples").as<std::vector<int>>();
```

Import application headers to generate mappings from Clang's AST, including
nested records and record types inside standard containers:

```text
%cpp options add "-I/path/to/application/include" "-DAPP_FEATURE=1"
%cpp options
%cpp import "application/types.hpp"
```

After collecting events, `event.argument_as<application::Order>(0)` constructs a
local C++ object. Standard strings, vectors, arrays, lists, deques, maps, sets
and optionals decode recursively without registrations; a container member whose
comparator, hash, equality or allocator holds state is not mapped (see
[Container policies](#container-policies)). The header is parsed
with the same local compiler options as ordinary C++ input. At startup,
repeatable `--cpp-arg ARG` remains available; for example
`clang-tracer-repl --cpp-arg -I/path/to/include --cpp-arg -DAPP_FEATURE=1`.

Bulk import maps eligible non-system application records visible after the
include. Use `%cpp import HEADER --type application::Order` to select a type;
repeat `--type` for more roots. Nested dependencies are generated automatically,
including named, nondependent template instantiations and aliases. Existing
explicit `EventRecord<T>` and `EventCodec<T>` definitions are preserved.
Structurally unsupported records are reported and skipped; an explicitly
selected unsupported type rejects the import. Generated conversions are checked in the disposable helper
before entering the live interpreter. Header/generation errors retain previous
variables and tracing sessions. An accepted header has normal C++ semantics,
including execution of its static initializers.

The native REPL applies Clang's `-fno-access-control` to all local C++ input,
checking, and mapping generation. This lets you inspect private and protected
members directly and lets generated decoders include them. Pass
`-fno-access-control` when compiling a generated header with non-public
members outside the REPL.

The REPL can generate a factory when Clang can map every argument of a unique
constructor to a captured field. It recognizes direct member initialization
and forwarding through supported base constructors. The factory constructs
the value and copies any remaining assignable fields. This also covers const
fields initialized by the constructor. A prepared adapter can retain the
verified initializer list. Constructor code that transforms values or depends
on application state needs a custom `EventCodec<T>`. The factory requires
usable local lifetime definitions and does not reconstruct raw-pointer
ownership from captured addresses.

Eligible derived records decode inherited fields as well as their own fields.
Use `DeclaringType::field` for field names shared by multiple base or derived
declarations. A shared virtual base contributes its fields once. Polymorphic
records need locally usable construction, destruction, and virtual function
definitions. With the REPL's own local Linux x86-64 server, a prepared probe
can resolve an out-of-line destructor from a shared library already mapped in
the target. With a server the REPL did not start, the library is used only when
the target is a process on this host, owned by the REPL's user, whose
`/proc/PID/maps` confirms the reported mappings; otherwise the record is
rebuilt field by field, as described below. The REPL checks the mapped ELF identity and requires one
library exporting the required C++ ABI symbols. It loads that library into the
REPL process and binds those symbols before generating the typed decoder. No
additional probe options are required. Library initializers run in the REPL
when the loader opens the library.

A record that cannot be constructed locally is decoded as
`tracer_repl::Reconstructed<T>`; use `->` to reach the record. This covers
records with raw pointer or reference members, records whose constructor,
virtual functions, or destructor are unavailable or cannot be inferred, and
records that contain such a record by value or through a `std::unique_ptr`.
Records that map normally keep doing so. A reconstructed record's fields are
rebuilt without running its constructors or destructor and its vptr is null, so
read fields and call non-virtual members only. A pointer member refers to a
local copy of its captured pointee, which is itself rebuilt the same way, so a
captured chain of pointers can be followed with `->`. It is null when the
pointee was not captured or its captured type is neither the declared pointee
nor one of the imported application records derived from it (at most 15 derived
records are considered); a captured pointee that fails to decode raises the
decode error. A `char` pointer points at a copy of the captured string and a
pointer to a scalar at a copy of the value. A reference member needs its
referent: decoding throws `std::runtime_error` naming the record and field when
it was not captured. Smart pointer members point at the local copy of the
pointee, or are empty when it was not captured; a pointee the capture left out
(`omitted` is set, see [records that contain themselves](#records-that-contain-themselves))
raises instead. Other raw pointers are null. Do
not move, copy, assign or destroy the reconstructed record itself; it owns the
pointees, so do not move from, reset or assign its `std::unique_ptr` members
either, because those only view the copies. Records with virtual bases cannot
be reconstructed. Define your own `EventCodec<T>` before first use to replace
the generated reconstruction.

Use `result_snapshot()` for field inspection when only the captured layout is
available. If additional definitions are needed for a typed result, prepare
the package in one session, then import the application definitions and
inject the saved package in a fresh session.

If a generated decoder fails to compile (for example, a set element lacks its
required comparison operator), the entire import is rejected without changing
live state. Retry with `--type` to select supported roots; no partial mappings
are installed from the failed import.

Configure options before the first accepted C++ cell. Help/completion alone do
not lock them; `%cpp options clear` restores the default profile at that point.
After C++ input, changing options is rejected without dropping variables.
An explicit `%cpp reset` clears C++ variables and unlocks configuration while
retaining tracing sessions. Local options do not change remote probe settings:
`--include`, `--compile-option` and `--compdb` still refer to the server.

Use `tracer.prepare` with a header path, a braced list, or a
`std::vector<std::string>`. Put the probed function's declaration header
first, followed by headers for types used by the callback.

```cpp
tracer.prepare("demo::compute(int)", {"demo.hpp", "state.hpp"}, "prepared");
```

Successful injection with a typed package prepared in the same REPL imports
eligible mappings from its standalone adapter. For `tracer.inject(...)`,
the mappings become available at the next input after the call. The import
uses the local compiler profile. If the mapping import fails, the probe stays
installed and snapshots remain available. For a package reused from another
session, `%cpp import` can load its exported `generated/adapter.hpp`.

Named `tracer::Context` events expose their state as owned C++ values.
`event.state_snapshot(index)` returns an `EventValue` for field inspection.
`event.state_as<T>(index)` uses the same conversions and record mappings as
`argument_as<T>`. The index defaults to the first state. Select the custom
event with `%collect --name NAME`. See the
[prepared method example](../examples/prepared-injectors/README.md#typed-custom-event)
for a nested record captured from typed arguments.

### Save and reuse generated wrappers

`%cpp import` saves its generated `EventRecord<T>` mappings and prints the
header's absolute path. Independent imports reuse an unchanged mapping across
sessions. The default directory is `$XDG_CACHE_HOME/clang-tracer/repl/mappings`,
or `~/.cache/clang-tracer/repl/mappings` when XDG_CACHE_HOME is unset. Cache keys
include the include name, selected types, compiler profile, working directory,
generator binary and compiler include-path environment settings. Checksums
cover the generated source and all physical
headers seen by the AST, including transitive dependencies. Include-search
lookups are also recorded, so newly created higher-priority headers and changes
to `__has_include` results invalidate reuse. Changed or missing dependencies
cause regeneration; unusual header-map/framework lookups that cannot be
represented reliably are regenerated. Imports after user C++ declarations generate
against the live declaration history and save a session-specific mapping.
Such imports may depend on earlier C++ declarations. Use `generate` for a
self-contained mapping header based on the application include alone.
Profiles with forced includes, precompiled headers, modules or VFS overlays
are regenerated rather than taking a potentially stale automatic cache hit.

Generate an entire include without loading it into the interpreter:

```text
%cpp options add "-I/path/to/application/include" "-DAPP_FEATURE=1"
%cpp generate "application/types.hpp" --output "application-events.hpp"
```

Omit `--type` to generate every eligible application record in the include;
repeat `--type QualifiedType` to select roots. `--output` also works with
`%cpp import`. Generation uses only Clang's syntax-only AST helper: it does not
start a JIT, link application symbols, run static initializers or execute user
constructors. Headers containing declarations of unavailable application
functions can therefore be analyzed. Structural eligibility and generated
decoder bodies are still checked by the compiler.
`generate` ignores live C++ variables and declarations; `import` honors them.

The saved header includes the resolved application header and the local event
API. Reuse it with `#include "/absolute/path/application-events.hpp"` in a
later REPL session with compatible compiler settings. Ordinary C++ loading and
decoding still require any function definitions they actually use. Automatic
cache lookup verifies dependencies; explicitly including a saved header has
normal C++ include semantics. Writes replace generated headers atomically;
unrelated existing files and application dependencies are never overwritten.

### Shell output and compilation databases

```text
%shell "pkg-config --cflags some-library"
%cpp options add `pkg-config --cflags some-library`
%cpp options add `cat ./compiler-flags.txt` "-DLOCAL_FEATURE=1"
%cpp options compdb "/path/to/build/compile_commands.json" --file "/path/to/app/types.hpp"
```

Backticks must occupy a complete argument to `options add`. Their stdout is
split into compiler arguments with quoted paths and escaped characters
preserved; it is never evaluated as a second shell command. Stderr is displayed
separately. `%shell` takes one quoted command and displays captured stdout and
stderr. Commands run locally with closed stdin, a ten-second deadline and a
64-KiB limit per output stream. Cancellation, timeout, malformed flag quoting,
or a nonzero exit leaves compiler options unchanged. Remaining background
children of a shell command are stopped when that command finishes.

`options compdb` accepts a database file or its containing directory and
**replaces** the local user compiler profile. It first selects an exact file
entry. If none exists, it chooses a C++ source entry in the requested file's
same directory, reporting the source selected. Multiple fallback files are
ordered by normalized filename; multiple exact entries use database order.
There is no fallback to another directory. Relative paths use the selected
entry's working directory. Source inputs, compiler launchers, output,
dependency-generation, language-action and linker arguments are removed;
defines, include paths, language-standard and other compile settings remain.
Compiler commands in JSON are parsed, never executed. Response-file arguments
must be expanded before loading the profile. Invalid profiles retain the
previous options; the existing before-first-C++-cell configuration rule applies.

Automatic mappings require accessible default/move construction and destruction,
public assignable supported fields, and no inheritance, unions or bit-fields.
Generation is bounded to 128 records; select fewer roots with `--type` when
necessary. A record may have any number of fields and the generated source has
no size limit. Use `%help cpp` for commands.

Manual mappings remain available when you want explicit control:

```cpp
struct Order { int id; std::string name; std::vector<int> samples; };
template<> struct tracer_repl::EventRecord<Order> {
  static constexpr const char* type_name = "Order"; // canonical target type
  static auto fields() {
    return std::make_tuple(
      tracer_repl::event_member("id", &Order::id),
      tracer_repl::event_member("name", &Order::name),
      tracer_repl::event_member("samples", &Order::samples));
  }
};
Order order = event.argument_as<Order>(0);
Order returned = event.result_as<Order>();
```

The mapping checks the remote record name, required field names, field kinds,
and numeric ranges. For classes with constructor-only/const members, specialize
`EventCodec<T>` with `static T decode(const EventValue&)` and return an object
from your constructor or factory. This custom conversion runs locally.

Automatic target capture uses complete ABI-validated layouts and serializable
fields, including nested records and supported STL members. Both capture routes,
`%probe inject --include header.hpp` and `%probe prepare` followed by
`%probe inject --prepared`, read a record with the same rules:

| Member | Captured as |
| --- | --- |
| A private or protected member, and the members of a private or protected base | Its value, like a public member. |
| A member whose type is declared private or protected in its class (a nested struct, class template or enumeration) | Its value. A bit-field of an unnamed enumeration is left out. |
| A bit-field of up to 64 bits (`bool`, integer or enumeration) | Its value. An unnamed bit-field is padding and is skipped. |
| A member whose type is an unnamed struct or class (`struct { int x; } inner;`, also `struct { ... } a, b[2];`, one declared inside another unnamed struct, and a private one) | A message with the members of the struct. Nothing can spell the type, so the generated code reaches it through the member that declares it (the first declarator, `a` here); both members share one message. `cpp_type()` is `Owner::(unnamed struct inner)` (`class` for a class) with no file or line, and a named type declared inside it is `Owner::(unnamed struct inner)::Name`. Two unnamed structs of one record are two messages. A value of an unnamed type itself, and an unnamed struct no member declares (only a pointer to it), are refused with `unnamed record type cannot be captured automatically`; a retained `State<T>` still refuses every unnamed struct. The typed conversions `%cpp import` writes skip a record that holds one (`unnamed record`): read it through `field()`. On the prepared route a template argument that is such an unnamed type (`std::vector<decltype(a)>`) cannot be prepared: the prepared adapter reports "an unnamed struct without a typedef name for linkage is unsupported"; the direct route captures it. A class template specialization over such a type (`Box<decltype(a)>`), and a base or a nested type of one, is left out with the unnamed reason. |
| An anonymous struct member (`struct { int a; float b; };`, a GNU extension) | A message in the field `__anonymous_struct_0` of its owner (`_1` for the next one), named `Owner::(anonymous struct #0)`. Its members are numbered from 1 inside the message and stay members of the owner in the code, so a private anonymous struct or a bit-field in it is read like any other. |
| A built-in array of any dimension | Every element. |
| A raw pointer, a function pointer or a reference | The address it holds. The object it points to is not read. |
| `std::pair`, `std::tuple` | `first` and `second`; `item_0`, `item_1`, ... |
| `std::variant` | `index` and the active `alternative_N`. |
| `std::unique_ptr` (with any deleter, see *Container policies*), `std::shared_ptr` | `address`, a copy of the owned object in `value`, and `omitted` when the copy was left out. A `std::unique_ptr<T[]>` stores no length, so only its address is captured. |
| `std::weak_ptr` | `expired`. |
| `std::any` | `kind` and the `int`, `bool` or `std::string` it holds, or the name of its type. |
| `std::string_view` | The characters it refers to. A wide view is captured as a wide string (see *Strings and class/struct values* above). |

Volatile class storage, strings of a character type other than `char`,
`wchar_t`, `char16_t` and `char32_t`, strings with custom traits or an
allocator whose pointer is a class, and standard types without a codec (such as `std::mutex` or
`std::ostringstream`) are unavailable for general automatic record capture. The
reason names the member:
`unsupported string character type 'unsigned char' (char, wchar_t, char16_t and
char32_t are captured): text`, `unsupported string traits 'T' (only
std::char_traits is captured): text`, `unsupported string allocator 'A': it stores
the pointer type 'P', and the characters are read only through an ordinary
pointer: text`, and for a view
`unsupported string_view traits (only std::char_traits is captured): text`.

Two things still need a prepared package. A method's receiver is captured only
on the prepared route. A raw pointer or reference member is followed to the
object it points to only by the policy a prepared package carries (see
*Followed-member limits* above); the direct route keeps the address.

On the direct route the record definition comes from the header you pass, so it
is compared with the target's debug data before it is used. A record whose
members are all built-in types is compared member by member when the probe is
resolved, and a difference rejects the probe. A record whose debug data
describes bases, arrays, nested records or bit-fields is compared member by
member (name, offset, size and bit-field width) before capture; on a difference
its snapshot is `UNSUPPORTED` and the detail names the member, for example
`the header's layout of app::Order does not match the target's debug data:
member app::Order::total is at bit 64 in the header and at bit 32 in the
target`. A record the debug data does not describe member by member (it has a
standard-library member, a pointer to a class, an enumeration or virtual
functions, or this module's debug data only declares it) is compared by size
and alignment only.

Capturing private members makes a snapshot larger than its public part. A value
that no longer fits the payload is a `LIMIT_EXCEEDED` snapshot; raise
`--snapshot-slice` (and `--snapshot-arena`) on `%probe inject`.

One member that cannot be captured does not take the other members with it. A record that has
members it cannot capture, and members it can, is captured as a `PARTIAL`
snapshot: the members that can be captured keep their values and their field
numbers, and each member that was left out is listed with the reason, in the
event (`unavailable` on the snapshot, `status: PARTIAL`), when the probe is
installed (`capture note:` lines after `installed probe=`) and in
`%probe validate` (diagnostics of stage `snapshot` and severity `note`). In C++,
`EventValue::unavailable()` maps each member left out to its reason,
`is_partial()` is true for a record or any record nested in it, and
`field("m")` on a member left out throws `std::out_of_range` ("event field was
not captured: m: REASON"). A conversion that needs such a member, such as an
`EventRecord<T>` mapping that names it, is rejected the same way; a mapping that
names only captured members converts. The same holds for records inside
vectors and maps, bases, results and, on the prepared route, receivers. A
member left out is a fact about the code that was generated at install time,
so it is missing from every event of the probe, unlike a value that a limit cuts
at run time (that stays a `LIMIT_EXCEEDED` snapshot, or a note in `detail`). A
record that captures nothing at all, such as `struct Blocked { std::mutex m; }`,
stays `UNSUPPORTED` with the reason of its first member. If the generated code
that captures partial records does not compile, the probe is built with the
whole-record capture instead (the fallback above), and the validation report
says so.

Some member types have no scalar form in an event. Both capture routes store
them as a small record of named parts, which `EventValue::field` reads like any
other record:

| Member type | Captured parts | Typed read |
| --- | --- | --- |
| A union: named, unnamed or anonymous | `bytes` (the object representation), `size`, `active_member` (always `unknown`: a union does not store which member is active, so none is read) and `alternatives` (the members, as `"int i; float f"`). An anonymous union is the field `__anonymous_union_0` of its owner (`_1` for the next one). | None. Decode `bytes` yourself where the record has a tag that says which member is active. |
| `long double` | `format` (`x87-extended-80`, `ieee-binary128`, `ieee-binary64` or `ibm-double-double`) and `bytes`: the value in that format, least significant byte first, without the padding of its storage. | `as<long double>()` is exact when the local format is the same; `as<double>()` gives the nearest double. |
| `__int128`, `unsigned __int128` | `low` (unsigned 64 bits) and `high` (signed for `__int128`); the value is `high * 2^64 + low`. | `as<__int128>()`, `as<unsigned __int128>()`, with a range check. |
| An enumeration whose underlying type is wider than 32 bits, or with an enumerator outside the `int32` range | One integer of the underlying width and signedness. `cpp_type()` names the enumeration. The schema carries the type and each `name=value` enumerator as the field options 50181 and 50182. | `as<Enum>()` |
| A wide string or view: `std::wstring`, `std::u16string`, `std::u32string`, `std::wstring_view`, `std::u16string_view`, `std::u32string_view` | `encoding`, `unit_bytes`, `units` (the code units as stored) and `size` (the number of code units). `cpp_type()` is the type's name, a view included. | `as<std::wstring>()`, `as<std::u16string>()`, `as<std::u32string>()` (exact units; a view converts to the owning type); `text()` for UTF-8. |
| A pointer to a data member | `abi` (`itanium`), `null` and `offset` (-1 when null). | `as<M C::*>()` |
| A pointer to a member function | `abi` (`itanium`, or `itanium-arm` on AArch64), `null`, `is_virtual`, `address` (a non-virtual function), `vtable_offset` (a virtual one) and `this_adjustment`. | Only a null pointer has a local value. |
| `std::nullptr_t` | `null`, which is true. | `as<std::nullptr_t>()` |

A volatile scalar member is loaded once, as its declared type, and captured as
that type. A volatile member of class type is left out with that reason, like
any other member that cannot be captured.

Value types of the standard library are read through their public interface,
never through their private members. Both capture routes store them the same
way, as a member of a record, inside a container or `std::optional`, and as an
argument or result that is itself such a value:

| Type | Captured as | Typed read |
| --- | --- | --- |
| `std::chrono::duration<Rep, Period>` | `count` in the representation `Rep`, and the period as `period_num` / `period_den` seconds. `Rep` must be an arithmetic type. | `as<D>()` for the same period; another period throws, so that a conversion is a `duration_cast` you write. |
| `std::chrono::time_point<Clock, Duration>` | `clock` (`std::chrono::system_clock`, `std::chrono::steady_clock`, or the type of the clock) and `time_since_epoch`, a duration. A steady-clock value is not a date. | `as<TP>()` for the same duration; the clock is not compared. |
| `std::complex<T>` | `real` and `imag`. | `as<std::complex<T>>()` |
| `std::bitset<N>` | `size` (N) and `bytes`: every bit, bit i in bit `i % 8` of byte `i / 8`. A set of at most 64 bits also has `value`, the number. | `as<std::bitset<N>>()` |
| `std::atomic<T>` | The value one relaxed load returns, as `T`: an integer, `bool`, enumeration, `float`, `double` or pointer (its address) whose load is lock-free. The members beside it are read without synchronisation, so the record is not one consistent state. | `as<T>()` |
| `std::reference_wrapper<T>` | The address of the object it refers to. | `as<std::uint64_t>()` |
| `std::function<Sig>` | `empty`, `signature` (`int (int)`) and `target_type`, which is `unavailable` when a target is stored: neither the target nor the wrapper's manager is called. | None. |
| `std::error_code`, `std::error_condition` | `value`, `category` (`generic` or `system` for the categories of the library, `unknown` for any other) and `category_address`, which identifies the category inside the target process. `name()` and `message()` are virtual functions of the program and are not called. | None. |
| `std::exception_ptr` | `null`. The exception is not rethrown or read. | None. |
| `std::thread::id` | `bytes` (the object representation, which two ids of one session can be compared by) and `is_thread` (false for an id that names no thread). It is not the thread id of the operating system. | None. |
| `std::filesystem::path` | Its native string, byte for byte. | `as<std::string>()` |
| `std::any` | `kind` and one value: `int_value`, `bool_value`, `string_value`, or for the other arithmetic types (`kind` is `double`, `float`, `long`, `unsigned long long`, `char`, ...) `float_value`, `signed_value` or `unsigned_value`. A payload of any other type is not copied: `kind` is `opaque` and `type_name` names its type. An empty one has the kind `empty`. | None. |

A `std::atomic` whose load is not lock-free (a struct of three words, for
example) would take a lock of the target, so it is left out with that reason.
A `std::mutex`, `std::condition_variable`, stream, `std::thread` and
`std::future` hold no value to copy: each is left out by name, the record is
`PARTIAL`, and no lock is taken. Shared-context state (`State<T>`) does not
admit these types.

A `std::map` or `std::unordered_map` is read as a list of entries, each with a `key` and a
`value`, and its key can be any type that is captured itself: a record, a floating-point number,
a wide string, a `std::optional`, a `std::pair`, `std::tuple` or `std::variant` (wherever those
are captured), or a container. A container key reads as a sequence (an empty one as an empty
sequence), and the key of a disengaged `std::optional` reads as null. `as<std::map<K, V>>()`
converts such keys with the codecs of `K`, and the entries keep the order the map iterates in.
Shared-context state (`State<T>`) and retained context payloads still need a key that is an
integer, a `bool`, an enumeration or a `std::string`.

Standard containers are captured as repeated values of their elements, as a
member of a record, inside another container or `std::optional`, and as an
argument or result. `std::array`, `std::vector`, `std::deque`, `std::list`,
`std::set`, `std::unordered_set`, `std::map` and `std::unordered_map` were the
only ones; the containers below are captured the same way. Each field has a
`container_role()`, which says how its elements are ordered and what a typed
read gives back:

| Container | `container_role()` | Captured as | Order | Typed read |
| --- | --- | --- | --- | --- |
| `std::multimap<K, V>` | `multimap` | Entries `{key, value}`, one for each element. A key that occurs twice has two entries. | Ascending by key; equal keys in the order they are stored. | `as<std::multimap<K, V>>()`; equal keys keep that order. |
| `std::multiset<T>` | `multiset` | The elements, duplicates included. | Ascending; equal elements adjacent. | `as<std::multiset<T>>()` |
| `std::unordered_multimap<K, V>` | `unordered_multimap` | Entries, as `multimap`. | The bucket order of the target's library: compare as a multiset. | `as<std::unordered_multimap<K, V>>()` |
| `std::unordered_multiset<T>` | `unordered_multiset` | The elements, duplicates included. | Bucket order. | `as<std::unordered_multiset<T>>()` |
| `std::forward_list<T>` | `forward_list` | The elements. | Front to back. | `as<std::forward_list<T>>()` |
| `std::valarray<T>` | `valarray` | The elements. | Index order. | `as<std::valarray<T>>()` |
| `std::stack<T, C>` | `stack:deque`, `stack:vector` or `stack:list` | The storage of the adaptor, `C`, as it is stored. | Bottom to top: the last element is `top()`. | `as<std::stack<T, C>>()` |
| `std::queue<T, C>` | `queue:deque` or `queue:list` | The storage. | Front to back: the first element is `front()` and the last is `back()`. | `as<std::queue<T, C>>()` |
| `std::priority_queue<T, C, Compare>` | `priority_queue:vector` or `priority_queue:deque` | The storage. | The heap order of the target's comparator: the first element is `top()`. It is neither sorted nor the order the queue pops in. | `as<std::priority_queue<T, C, Compare>>()` restores the storage exactly. |

The keys of a `std::multimap` and a `std::unordered_multimap` follow the rule of
`std::map` and `std::unordered_map` (above): in a value snapshot any key that is
captured itself, in a retained context payload an integer, a `bool`, an
enumeration or a `std::string`. A truncation inside the value of such an entry
names the entry by its index, not by its key, because two entries can share a
key. `std::multiset` and `std::multimap` need `std::less` and
`std::unordered_multiset` and `std::unordered_multimap` need `std::hash` and
`std::equal_to` of the key, and every container the standard allocator; a
custom one is left out with the reason, naming the member, as it is for the
containers that were captured before. A `std::unordered_multiset` of records is
refused like a `std::unordered_set` of records. An adaptor is captured over a
`std::deque`, `std::vector` or `std::list` (`std::stack`: any of the three;
`std::queue`: `std::deque` or `std::list`; `std::priority_queue`:
`std::vector` or `std::deque`) of its element type with the standard
allocator; any other container is left out as `unsupported adaptor container
'C': member`. The adaptor is read through the storage it holds: nothing is
copied, popped or sorted, and the object is not changed.

The comparator of a `std::priority_queue` is not captured. A queue with any
comparator is captured, and read generically, but the typed read of one whose
comparator is not an empty, default-constructible class (a lambda, or a class
with data members) is refused: the import says `std::priority_queue with a
stateful comparator has no automatic codec: its comparator state is not
captured (issue #174)`, and `as<>()` fails to compile with the same text. For a
comparator that is such a class (`std::less`, `std::greater`, a function
object without state) `as<>()` checks that the storage is a heap under it and
throws `event priority_queue is not a heap under the requested comparator`
otherwise. A value of a multimap or multiset that does not convert names the
entry: `event multimap entry 3: ...`.

A `std::forward_list` has no size: it is walked once and never counted. A list
with more elements than the element limit of a snapshot (4096; `--vector-elements`
for a member followed through a pointer, `--max-elements` for an object watch)
makes the snapshot `LIMIT_EXCEEDED` with the detail `a std::forward_list holds
more elements than the element limit (its total is unknown)`; a retained
context payload that can record a truncation says so with the total `unknown`
(the maximum `uint64`, `kUnknownTotalItems`) instead of a number. Nothing that
lost elements is reported `COMPLETE`.

These containers are captured in value snapshots (arguments, results and
receivers, on both routes) and in generic context payloads. Shared-context state
(`State<T>`) does not admit them: it is refused with `unsupported shared state
member m: std::multimap is captured in value snapshots and context payloads
only`. In a member that is followed through a pointer (checked reads), a
`std::stack`, `std::queue` or `std::priority_queue` over a `std::vector` and a
`std::valarray` of such a type are verified before they are read, like a
`std::vector`; the node-based ones (`std::multimap`, `std::multiset`, the
unordered ones, `std::forward_list` and an adaptor over a `std::deque` or a
`std::list`) are not, and a member that holds one is not followed unless the
object is known to be live, as for the containers that were node based before.

There is a 4-KiB payload limit per value, a 16-KiB thread-local capture arena,
and bounded schema/item/depth limits. Missing, unsupported, truncated, malformed
or over-budget snapshots throw; a partial snapshot never pretends to hold the
member it left out.
Older recordings containing only object addresses need a new capture to supply
contents. The old scalar variant/text APIs remain available.

Snapshots survive detach, target exit, collection clearing and recording replay.
Both native and shared-context event envelopes carry the same owned data.
Use `%help api EventValue` for the loaded inspection API and Tab on
`event.argument_snapshot(0).` for its methods. Install the server and agent
together so their bootstrap protocols match.

The prelude provides `tracer` and a selected-session reference named `session`.
Copying `session` makes a handle that retains that server/session identity;
later selection changes do not redirect it. Detached/stale handles fail before
tracing operations. The facade also provides `attach`, `inject`, and `detach`.
The interpreter initializes only for C++ input, so command-only startup does
not initialize Clang.

`tracer.print(event)` writes the full event immediately. `tracer.print(collection)`
prints its retention/completion summary and every retained event, including a
visible summary for an empty collection. Bare void calls work with or without
a trailing semicolon; the console works around Clang's void value-printing
behavior without executing calls twice. For text returned by `describe()` or
the text accessors, use `std::cout << value << std::endl` to display its contents
consistently across LLVM versions. Typed getters also decode owned string,
container and mapped record snapshots as described above.

Enter continues an unfinished C++ block, parenthesis, bracket, string, or block
comment in the multiline editor. Ctrl+C discards the entire pending input;
earlier variables and tracing sessions remain available. Ctrl+J always inserts
a newline; `%cpp load FILE` submits a multiline source file.

Use `%edit [FILE]` to open the editor configured by `$EDITOR`, wait for it to
close, and load the saved contents into the current session. For example,
set `EDITOR='code --wait'` or `EDITOR=vim` before starting the REPL.

```text
%edit
%edit "my snippet.cpp"
%edit setup.repl
```

C++ files (`.cpp`, `.cc`, `.cxx`, `.c++`, `.C`, `.cp`, `.CPP`) are compiled as one input;
their declarations remain available to subsequent input. A `.repl` file runs
the same C++ input and percent commands as stdin, including command continuations
and nested `%edit` commands. `--fail-fast` applies to edited input too.
Without a filename, the REPL creates a unique `.cpp` file in `$TMP`, falling
back to the system temporary directory, and deletes it after compilation or
failure. Explicitly named files, including newly created ones, are preserved.
An empty file does nothing; a nonzero editor exit status prevents loading.

End a `%` command line with `\` between arguments to continue on the next
line. The final line submits the command. The same syntax works in piped input
and `--startup` files.

```text
%module index \
  --file ./app
```

In an interactive terminal the editor history persists in
`$HOME/.clang-tracer-history` (mode 0600) and reloads at startup. Each accepted
entry is merged into the file as it is entered, so concurrent REPLs share it and
a crash loses nothing; a multiline cell stays one entry. Piped input and an
unset or empty `HOME` leave history in memory only.

Every submitted C++ cell is checked in a disposable `clang-tracer-repl-check`
process before the live interpreter parses or executes it. The checker parses
the accepted cells in their original order without executing them, preserving
macro state and incremental source context. A rejected cell cannot change live
variables or macros, and completion and expressions remain available without
`%cpp reset`. The checker stops at the first compiler error. Ctrl+C cancels a
pending check; analysis also has a 15-second deadline and a 64-KiB output limit.
Tab completion runs in the same isolated, bounded helper. Install the helper
alongside `clang-tracer-repl` (CMake installs both).

Checks require the session's working directory and previously included headers
to remain unchanged. If either changes, input is rejected before live parsing:
restore those inputs to keep using the existing variables, or explicitly reset
to adopt the new compilation context. After C++ itself changes the working
directory, reset adopts that directory. Other compiler inputs, including header
search results and conditional include availability, must also remain stable;
the file checks detect ordinary size/timestamp changes to loaded headers.

`%cpp reset` explicitly destroys C++ declarations and values while preserving
the tracing controller and sessions; it is no longer routine error recovery.
Executed native C++ still runs in the console's process: runtime side effects
cannot be rolled back, and arbitrary native loops or crashes do not have
guaranteed interruption. Ctrl+C also cancels tracing operations.
Completion covers command names and local C++ declarations/members. Dynamic
completion of remote tracing symbols remains follow-up work.

## Install a local C++ plugin package

Copy the trusted `examples/repl-public-plugin` directory to
`~/.local/share/clang-tracer/plugins/my-api/`. If `XDG_DATA_HOME` is set,
use `$XDG_DATA_HOME/clang-tracer/plugins/my-api/`. Keep `plugin.toml`,
`src/`, and `include/` together. Launch `clang-tracer-repl` normally and
enter C++ at the prompt.

```cpp
#include <my_api/my_type.hpp>
my_api::my_instance.add(3);
my_api::MyType local{};
local.add(5);
std::cout << my_api::my_instance.count << " " << local.count << std::endl;
```

The first startup reports `compiled` and prints `3 5` for the sample.
A fresh startup with the same compiler inputs reports `cache hit` and
starts with fresh plugin state. The REPL loads the manifest’s `[repl]`
`sources` into one private JIT scope. Its public `include/` directory
provides C++ declarations to the REPL and its checker. External definitions
declared in those headers can link to the plugin’s code and storage.
The class in `src/plugin.cpp` registers commands and stays in the plugin scope.

The package manifest supports `id`, `[repl]` `sources`, and optional
`compile_commands`, `translation_unit`, and `extra_flags` in that section.
Paths to sources and compilation databases are relative to the manifest
unless a database path is absolute. Keep the entire package owned by the REPL
user, with group and other write permissions disabled. Package symlinks must
resolve within the package. Use trusted paths for external compiler inputs.
Restart the REPL to replace a package with public headers. A live C++ expression can retain addresses from that
generation.

## Load local C++ plugins

Load a trusted C++ source file with `%plugin load FILE --as NAME`. The REPL
compiles it with its current local C++ compiler profile, so include paths and
defines can come from `--cpp-arg` or `%cpp options compdb`. Use
`%plugin enable FILE --as NAME` to load a plugin now and on future launches.

```text
%plugin enable examples/jit-plugin-globals/plugin_a.cpp --as a
%plugin enable examples/jit-plugin-globals/plugin_b.cpp --as b
%plugin commands a
%plugin run a tick
%plugin run b tick
%plugin reload a
%plugin run a value
%plugin run b value
```

Enabled plugins load before the prompt or any `--startup` script. The REPL
saves absolute source paths under `$XDG_CONFIG_HOME/clang-tracer/repl/enabled-plugins`
or `~/.config/clang-tracer/repl/enabled-plugins`. Startup uses the launcher's
C++ options, including any `--cpp-arg` flags. A plugin that fails to load is
reported by name and startup continues. `%plugin disable NAME` removes its
startup registration and the current session can keep using the loaded plugin.
Use `%plugin load FILE --as NAME` for a single session.

The first load reports `compiled`. A later load of the same source and compiler
inputs reports `cache hit`. The REPL preprocesses the source to check the
effective inputs, then reuses native code generation on a hit. Cached objects
live under `$XDG_CACHE_HOME/clang-tracer/repl/plugins` or
`~/.cache/clang-tracer/repl/plugins` when XDG_CACHE_HOME is unset. Each load
links into a fresh JIT scope. A successful reload resets that plugin's globals
and leaves peer plugins active. A failed reload keeps the prior generation.

Include `clang_tracer_repl_plugin.hpp` and define `tracer::repl::Plugin` in
one C++ source file. List your commands in a static array. The SDK supplies
the entry point and dispatches each command to the same instance of your
class.

```cpp
#include "clang_tracer_repl_plugin.hpp"

class tracer::repl::Plugin : public tracer::repl::PluginInterface<Plugin> {
  uint64_t count_ = 0;

public:
  uint64_t tick() noexcept { return ++count_; }
  uint64_t value() const noexcept { return count_; }

  static constexpr Command commands[] = {
      command<&Plugin::tick>("tick", "Increment the count."),
      command<&Plugin::value>("value", "Read the count."),
  };
};
```

Commands are `noexcept`, take no arguments, and return a value convertible
to `uint64_t`. Use constant initialization and trivial destruction for plugin
state. Each load creates a fresh instance. Existing plugins using the V1 C entry point
in `clang_tracer_repl_plugin.h` can still load.

A plugin JIT scope resolves definitions from its own compiled sources. Calls
that require symbols from libc, the C++ runtime, the host process, or another
plugin fail with the unresolved symbol names. Header-only C++ operations work
when they generate self-contained code. Mark local helpers `noexcept`. A
potentially throwing call at `-O0` can introduce C++ exception runtime symbols.
For code that requires no exception handling, `-fno-exceptions` can avoid those
references. Optimization can also inline a helper. Use trusted plugin sources
because they execute native code in the REPL or target process.

## Install an agent extension for automatic attachment

On the REPL machine, copy a trusted extension package to
`~/.local/share/clang-tracer/plugins/agent-counter/` (or the corresponding
`XDG_DATA_HOME` path). Save `examples/jit-plugin-globals/plugin_b.cpp` as
`src/plugin.cpp` in that package. Put the following `plugin.toml` at its
root and set the executable to the exact absolute path reported by the
target's Linux host.

```toml
id = "agent-counter"
sdk = 1

[agent]
sources = ["src/plugin.cpp"]

[agent.target]
executable = "/absolute/path/to/application"
```

Start the server with `CLANG_TRACER_ALLOW_AGENT_PLUGINS=1` in its environment
and attach to the application as usual. A new matching attachment activates
the package before returning to the REPL prompt. Selecting an existing
attachment preserves its plugin state. Approval or load failures identify the
package and leave the attachment available.

Single-file extensions use the existing REPL-object compatibility check.
The agent compiles from source on a cache miss. Multi-file packages send
their translation units and bundled headers for compilation in one target JIT
scope. Optional `compile_commands`, `translation_unit`, and `extra_flags`
under `[agent]` apply to target compilation. Use target-host paths for
external build inputs. The agent caches the resulting objects and links a fresh
instance for each matching attachment.

The latency extension in `examples/repl-agent-observer` registers its return
observer on attach. Add native probes after the observer loads. Reload an
installed observer with `%plugin agent reload NAME`. The manifest supplies
the sources and compiler settings for the new generation.

## Load plugins in an injected agent

Start a local managed server with agent plugins enabled and attach to a Linux
x86-64 target. For a remote REPL, set the same environment variable on the
server before starting it.

```sh
CLANG_TRACER_ALLOW_AGENT_PLUGINS=1 clang-tracer-repl --attach "$pid"
```

```text
%plugin agent load examples/jit-plugin-globals/plugin_a.cpp --as a
%plugin agent load examples/jit-plugin-globals/plugin_b.cpp --as b
%plugin agent run a tick
%plugin agent run b tick
%plugin agent reload a examples/jit-plugin-globals/plugin_a.cpp
%plugin agent run a value
%plugin agent run b value
```

On a Linux x86-64 REPL, loading or reloading automatically offers an object
from the REPL cache or compiles one if needed. The agent checks the compiler
profile, target and CPU, resolved source and headers, and object integrity
before linking an offer. It reports `REPL object` when it accepts the offer,
`cache hit` when it uses its own cache, or `compiled` when it compiles the
source in the target. The same commands handle all three cases.

The C++17 build uses the same default language, SDK/sysroot, include and access
options for REPL compilation and agent validation. Resource directory paths are
canonicalized so installed paths also match. User compiler options remain part
of the cache identity; incompatible profiles still fall back to target compilation.

The same V1 command descriptor works in both runtimes. The agent supplies
the SDK header and resolves other includes from its compiler environment.
The target's cache is under
`$XDG_CACHE_HOME/clang-tracer/agent/plugins` or
`~/.cache/clang-tracer/agent/plugins` when XDG_CACHE_HOME is unset.

The server opt-in authorizes its clients to supply trusted plugin source and
objects that execute with the target process's permissions. Each attachment
owns its plugin instances. A reload links a fresh generation of the named plugin and
preserves its peers. Detaching releases the attachment's instances, and the
compiled objects remain available for reuse.

## Cleanup and scripted use

```text
%probe remove 1
%detach
%server stop
%quit
```

Use the actual returned probe ID. Removing a probe reports restoration status.
EOF/quit detaches sessions this console created and stops only its owned server.
Selecting a pre-existing session does not transfer ownership. `%server stop`
waits for server restoration and is unavailable for an external service. A
shutdown timeout preserves the PID, endpoint and private directory for recovery;
the console never force-kills a restoring server.
On Linux, the owned server also receives a graceful termination signal if its
console dies unexpectedly, allowing it to restore hooks before exiting.

Piped input returns a nonzero status if any command or C++ input fails.
`--fail-fast` stops at the first failure and still performs cleanup. The parser
requires full-input acceptance and rejects malformed quotes, trailing garbage,
duplicate/conflicting options, integer overflow and invalid limits before
dispatch. Console commands use `%`; C++ input uses Clang's parser.

## Regenerate the grammar

The lexer/parser and visitor interfaces are generated from
`src/repl/TracerCommands.g4` with ANTLR 4.13.2. Generated sources ship with the
repository, so neither Java nor Python is needed to run the console.

```sh
scripts/regenerate-repl-parser.sh /path/to/antlr-4.13.2-complete.jar
scripts/regenerate-repl-parser.sh /path/to/antlr-4.13.2-complete.jar --check
```

The script verifies the jar's SHA256
`eae2dfa119a64327444672aff63e9ec35a20180dc5b8090b7a6ab85125df4d76`.
Set `TRACER_REPL_JAVA` to a Java executable when it is not on `PATH`. The
generated parser builds a typed command; semantic validation precedes execution.
Generated grammar actions never perform target operations.

## Validation

The native client was built and tested on macOS with LLVM 22.1.8 and on Linux
x86-64 with LLVM 21.1.8. All six client CTests pass on both hosts. A separate
real Linux integration check covers owned-server startup, PID/name attach,
interceptor deployment, live event collection/inspection, local C++ analysis,
recording/replay, probe restoration and cleanup. Typed-value tests cover bools,
integers, floating values, type/payload errors and range boundaries. The Linux
check also verifies native bool arguments/results and typed recording replay.
Terminal tests exercise the user's bare `tracer.print(data.at(0))` spelling,
batch printing, actual Tab insertion for methods/fields, and in-prompt API help.
Staged installations on both
hosts evaluate C++ through the installed facade header. See
`NATIVE_REPL_PROGRESS.md` for evidence and the exact validation scope.
