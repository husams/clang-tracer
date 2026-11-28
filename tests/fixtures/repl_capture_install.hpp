// Argument records that automatic value capture cannot encode (issue #182), passed beside a
// record it can encode. The functions count their calls.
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

// Members declared by the record that has them: nothing else can name their types.
#ifdef CAPI_SKEW
#define CAPI_PAD char pad[24] = {};
#else
#define CAPI_PAD
#endif
struct AnonStruct {
  struct {
    int x = 1;
  } inner;
  int tail = 3;
  CAPI_PAD
};
struct AnonGroup {
  struct {
    int x = 1;
  } a, b[2];
  int tail = 9;
};

// Types the schema accepts and the generated codec cannot spell.
class Owner {
  struct Secret {
    int v = 4;
  };

public:
  Secret secret;
  int tail = 6;
  CAPI_PAD
};
namespace {
struct Hidden {
  int v = 5;
};
} // namespace
struct Local {
  Hidden hidden;
  int tail = 8;
};

// Takes every record that capture reports by name, and the one it can encode.
int use_all(const Worker &, const Condition &, const Lock &free, const Lock &held,
            const Nested &, const AnonStruct &, const AnonGroup &, const Sibling &);
// Takes the records the schema accepts and the generated codec cannot spell.
int use_contained(const Owner &, const Local &, const Sibling &);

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
