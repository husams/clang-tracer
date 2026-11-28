#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>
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
} // namespace generic_payload
