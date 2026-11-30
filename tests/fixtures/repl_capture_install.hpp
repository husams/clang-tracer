// Argument records that automatic value capture cannot encode (issue #182), passed beside
// records it can encode, among them the ones whose members have an unnamed struct type (issue
// #171). The functions count their calls.
#pragma once

#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace capi {

// The record every case passes beside the one that cannot be captured.
struct Sibling {
  int id = 7;
  std::string name = "ada";
};

// Standard-library records without a codec: they hold no value to copy. (A std::thread::id,
// a std::error_code and a std::exception_ptr, which stood here first, are captured since
// issue #176.)
struct Worker {
  std::thread worker;
  int tail = 5;
};
struct Condition {
  std::condition_variable ready;
};
struct Lock {
  mutable std::mutex m;
};
struct Middle {
  std::thread worker;
};
struct Nested {
  int head = 1;
  Middle middle;
};

// Members declared by the record that has them: only the member that declares such a type can
// name it, and automatic capture reaches it through that member. The values differ so that a
// snapshot shows each member is read from where it is.
#ifdef CAPI_SKEW
#define CAPI_PAD char pad[24] = {};
#else
#define CAPI_PAD
#endif
struct AnonStruct {
  struct {
    int x = 21;
  } inner;
  int tail = 3;
  CAPI_PAD
};
struct AnonGroup {
  struct {
    int x = 1;
  } a, b[2] = {{2}, {3}};
  int tail = 9;
};

// A type only its class can name: the generated codec reaches it through an alias.
class Owner {
  struct Secret {
    int v = 4;
  };

public:
  Secret secret;
  int tail = 6;
  CAPI_PAD
};
// A type the schema accepts and no generated code can spell: it is in an anonymous namespace.
namespace {
struct Hidden {
  int v = 5;
};
} // namespace
struct Local {
  Hidden hidden;
  int tail = 8;
};

// Takes every record that capture reports by name, a private nested type it can encode, and the
// one it can encode.
int use_all(const Worker &, const Condition &, const Lock &free, const Lock &held,
            const Nested &, const AnonStruct &, const AnonGroup &, const Owner &,
            const Sibling &);
// Takes the record that the schema accepts and the generated codec cannot spell.
int use_contained(const Local &, const Sibling &);

// How often each function ran.
struct Calls {
  int all = 0;
  int contained = 0;
  int receiver = 0; // Holder::use, a class that only the fixture source declares
};
extern Calls calls;

// Calls every function once.
void run_once();

} // namespace capi
