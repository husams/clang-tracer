#include <any>
#include <atomic>
#include <bitset>
#include <chrono>
#include <complex>
#include <cstddef>
#include <exception>
#include <functional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace generic_payload {
struct Scope {};
struct Record {
  int id = 0;
  std::string label;
};
using Text = std::string;
using Values = std::vector<int>;
using Object = Record;

// Values the wire format has no scalar for (issue #181).
union Number {
  int i;
  float f;
};
enum class Big : unsigned long long { large = 1ull << 40, top = ~0ull };
enum class Low : long long { low = -9223372036854775807LL - 1 };
struct Key {
  int a = 1;
  int b = 2;
  virtual ~Key() = default;
  int twice(int n) { return 2 * n; }
  virtual int scaled(int n) { return 3 * n; }
};
struct Scalars {
  Number number{5};
  union {
    int i = 6;
    float f;
  };
  long double extended = 1.0L + 0x1p-60L;
  __int128 wide = -((static_cast<__int128>(1) << 100) + 5);
  unsigned __int128 uwide = ~static_cast<unsigned __int128>(0) - 1;
  Big big = Big::top;
  Low low = Low::low;
  int Key::*data = &Key::b;
  int Key::*no_data = nullptr;
  int (Key::*function)(int) = &Key::twice;
  int (Key::*virtual_function)(int) = &Key::scaled;
  std::nullptr_t null = nullptr;
  volatile int counter = 7;
  std::vector<Number> numbers{Number{8}};
};
using Abi = Scalars;

// Value types of the standard library that are read through their public interface
// (issue #176).
struct OwnCategory final : std::error_category {
  const char *name() const noexcept override { return "own"; }
  std::string message(int) const override { return "own"; }
};
inline const OwnCategory own_category{};
enum class Mode { off, on };
struct Standard {
  int target = 5;
  std::chrono::milliseconds elapsed{-1500};
  std::chrono::duration<double, std::ratio<60>> minutes{2.5};
  std::chrono::system_clock::time_point wall{std::chrono::seconds(100)};
  std::chrono::steady_clock::time_point steady{std::chrono::nanoseconds(7)};
  std::complex<double> z{1.0, -2.0};
  std::bitset<16> flags{5};
  std::bitset<130> many;
  std::atomic<int> counter{5};
  std::atomic<bool> ready{true};
  std::atomic<Mode> mode{Mode::on};
  std::atomic<int *> current{&target};
  std::reference_wrapper<int> ref{target};
  std::function<int(int)> callback{[](int v) { return v; }};
  std::function<void()> nothing;
  std::error_code error{std::make_error_code(std::errc::invalid_argument)};
  std::error_code system{5, std::system_category()};
  std::error_code own{7, own_category};
  std::error_condition condition{std::errc::timed_out};
  std::exception_ptr no_failure;
  std::exception_ptr failure{std::make_exception_ptr(std::runtime_error("boom"))};
  std::thread::id nobody;
  std::thread::id owner{std::this_thread::get_id()};
  // One std::any: the receiver of shared-context payloads admits a message that has
  // optional fields at one place of a payload only.
  std::any real{1.5};
  std::vector<std::chrono::seconds> history{std::chrono::seconds(1), std::chrono::seconds(-2)};
  Standard() {
    many.set(0);
    many.set(64);
    many.set(129);
  }
};
using Std = Standard;
} // namespace generic_payload
