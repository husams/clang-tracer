#include <any>
#include <atomic>
#include <bitset>
#include <chrono>
#include <complex>
#include <cstddef>
#include <deque>
#include <exception>
#include <forward_list>
#include <functional>
#include <initializer_list>
#include <list>
#include <map>
#include <queue>
#include <set>
#include <stack>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <valarray>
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

// Wide strings and views (issue #177), with the units that are not text.
inline std::u16string units16(std::initializer_list<char16_t> units) {
  return std::u16string(units.begin(), units.end());
}
inline std::u32string units32(std::initializer_list<char32_t> units) {
  return std::u32string(units.begin(), units.end());
}
struct Wide {
  std::wstring wide = L"wide \u00e9 \U0001F600";
  std::u16string ascii = u"hello";
  std::u16string bmp = u"caf\u00e9 \u4e2d";
  std::u16string supplementary = u"a\U0001F600b";
  std::u16string with_nul = std::u16string(u"a\0b", 3);
  std::u16string empty;
  std::u16string high_surrogate = units16({0xD800, u'x'});
  std::u16string low_surrogate = units16({u'x', 0xDC00});
  std::u32string supplementary32 = U"a\U0001F600b";
  std::u32string invalid32 = units32({0x110000, 0xD800, U'x'});
  std::u16string_view view = u"borrowed";
  std::wstring_view wide_view = L"wv";
  std::vector<std::u32string> many{U"one", U"t\U0001F600o"};
};
using Texts = Wide;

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

// Containers that capture admits in payloads (issue #175): multi containers, forward_list,
// valarray and the adaptors, with the records they hold.
struct Descending {
  bool operator()(int left, int right) const { return left > right; }
};
struct Biased {
  int bias = 0;
  bool operator()(int left, int right) const { return left + bias < right + bias; }
};
// A record only the containers hold: a generated codec is emitted once for each payload type that
// reaches the record, so one that Object also holds would be defined twice.
struct Entry {
  int id = 0;
  std::string label;
};
struct Containers {
  std::multimap<int, int> multimap{{1, 2}, {1, 3}, {0, 9}};
  std::multiset<int> multiset{3, 1, 1};
  std::unordered_multimap<int, std::string> umultimap{{1, "a"}, {1, "b"}};
  std::unordered_multiset<int> umultiset{4, 4, 5};
  std::forward_list<int> forward{1, 2, 3};
  std::forward_list<int> empty_forward;
  std::valarray<int> numbers{1, 2};
  std::valarray<double> reals{0.5, -1.5};
  std::stack<int> stack{std::deque<int>{1, 2, 3}};
  std::stack<int, std::vector<int>> stack_vector{std::vector<int>{4, 5}};
  std::stack<int, std::list<int>> stack_list{std::list<int>{6}};
  std::queue<int> queue{std::deque<int>{1, 2, 3}};
  std::queue<int, std::list<int>> queue_list{std::list<int>{7, 8}};
  std::priority_queue<int> heap{std::less<int>(), std::vector<int>{1, 5, 3}};
  std::priority_queue<int, std::deque<int>, std::greater<int>> heap_deque{
      std::greater<int>(), std::deque<int>{4, 2, 9}};
  std::priority_queue<int, std::vector<int>, Descending> heap_custom{
      Descending(), std::vector<int>{3, 8, 1}};
  // The comparator is not captured; the storage is.
  std::priority_queue<int, std::vector<int>, Biased> heap_biased{Biased{2},
                                                                std::vector<int>{4, 1, 3}};
  std::multimap<int, Entry> by_record{{1, {10, "x"}}, {1, {11, "y"}}};
  std::forward_list<Entry> records{{1, "one"}, {2, "two"}};
  std::stack<Entry> stacked{std::deque<Entry>{{3, "three"}}};
  std::vector<std::forward_list<int>> nested{{1}, {}, {2, 3}};
  // Duplicate keys whose values a limit cuts: a truncation names such an entry by its index.
  std::multimap<int, std::vector<int>> cut{{1, {1, 2, 3}}, {1, {4, 5, 6}}};
  std::unordered_multimap<int, std::vector<int>> ucut{{2, {7, 8, 9}}, {2, {1, 2, 3}}};
};
using Contained = Containers;
} // namespace generic_payload
