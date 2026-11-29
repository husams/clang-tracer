#include "repl_capture_install.hpp"

namespace capi {

Calls calls;

__attribute__((noinline)) int use_all(const Worker &, const Condition &, const Lock &,
                                      const Lock &, const Nested &, const AnonStruct &,
                                      const AnonGroup &, const Owner &, const Sibling &) {
  ++calls.all;
  return 1;
}

__attribute__((noinline)) int use_contained(const Local &, const Sibling &) {
  ++calls.contained;
  return 1;
}

// A class that no header declares: a callback that reads its members makes the agent rebuild
// the class from the target's debug data and import it. Plain is a member so that the rebuilt
// class declares it before the method that takes it.
struct Plain {
  int a = 1;
  int b = 2;
};
struct Holder {
  Plain keep;
  int total = 3;
  __attribute__((noinline)) int use(const Plain &value) {
    ++calls.receiver;
    return total + value.a;
  }
};

void run_once() {
  const Sibling sibling;
  const Worker worker;
  const Condition condition;
  const Lock free;
  const Lock held;
  // The second mutex is locked while the probe runs: capture never takes it.
  const std::lock_guard<std::mutex> hold(held.m);
  const Nested nested;
  const AnonStruct anon_struct;
  const AnonGroup anon_group;
  use_all(worker, condition, free, held, nested, anon_struct, anon_group, Owner(), sibling);
  use_contained(Local(), sibling);
  Holder().use(Plain());
}

} // namespace capi
