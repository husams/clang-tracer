#pragma once
// Record types that contain themselves, for the automatic capture tests.
#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace recursive_fixture {

// By value, through a container.
struct TreeNode {
  int v = 0;
  std::string name;
  std::vector<TreeNode> kids;
};

// Through an owning pointer.
struct ListNode {
  int v = 0;
  std::unique_ptr<ListNode> next;
};

// Through shared pointers: cycles and objects reached twice are possible.
struct SharedNode {
  int v = 0;
  std::shared_ptr<SharedNode> other;
  std::shared_ptr<SharedNode> next;
  std::string text;
};

// Two records that contain each other.
struct Folder;
struct Entry {
  std::string name;
  std::unique_ptr<Folder> folder;
};
struct Folder {
  int id = 0;
  std::vector<Entry> entries;
  std::map<std::string, Folder> named;
};

// Private members and a base that holds the derived record.
class Hidden;
class HiddenBase {
  std::vector<Hidden> kids_;

public:
  std::vector<Hidden> &kids() { return kids_; }
};
class Hidden : public HiddenBase {
  int v_ = 0;

public:
  explicit Hidden(int v = 0) : v_(v) {}
  int v() const { return v_; }
};

// Types that only the class can name: the generated capture code reaches them through
// aliases.
class Vault {
  struct Slot {
    int id = 0;
    std::string label;
  };
  template <class T> struct Boxed {
    T item;
    int copies = 0;
  };
  enum class Mode : unsigned char { off, slow, fast };
  enum Level { low, mid, high };

public:
  Vault() {
    slot_ = {1, "one"};
    slots_ = {{2, "two"}, {3, "three"}};
    boxed_.item = {4, "four"};
    boxed_.copies = 40;
    mode_ = Mode::fast;
    level_ = high;
    flag_ = true;
    off_ = false;
  }
  int shown = 0;

private:
  Slot slot_;
  std::vector<Slot> slots_;
  Boxed<Slot> boxed_;
  std::atomic<Mode> gate_{Mode::slow};
  Mode mode_ : 3;
  Level level_ : 2;
  bool flag_ : 1;
  bool off_ : 1;
};

// Through containers of containers.
struct Grid {
  int id = 0;
  std::vector<std::vector<Grid>> cells;
  std::map<int, std::vector<Grid>> index;
};

// A record that does not contain itself but holds records that do.
struct Holder {
  std::shared_ptr<SharedNode> left;
  std::shared_ptr<SharedNode> right;
  std::unique_ptr<Folder> folder;
  int tail = 0;
};

// The deepest nesting the capture holds through maps: a chain of maps by value takes three steps
// of the capture path for two levels of depth (MapChain31: 31 maps, their values, the root and an
// int are 64 levels).
struct MapChain0 { int v = 0; };
struct MapChain1 { std::map<int, MapChain0> m; };
struct MapChain2 { std::map<int, MapChain1> m; };
struct MapChain3 { std::map<int, MapChain2> m; };
struct MapChain4 { std::map<int, MapChain3> m; };
struct MapChain5 { std::map<int, MapChain4> m; };
struct MapChain6 { std::map<int, MapChain5> m; };
struct MapChain7 { std::map<int, MapChain6> m; };
struct MapChain8 { std::map<int, MapChain7> m; };
struct MapChain9 { std::map<int, MapChain8> m; };
struct MapChain10 { std::map<int, MapChain9> m; };
struct MapChain11 { std::map<int, MapChain10> m; };
struct MapChain12 { std::map<int, MapChain11> m; };
struct MapChain13 { std::map<int, MapChain12> m; };
struct MapChain14 { std::map<int, MapChain13> m; };
struct MapChain15 { std::map<int, MapChain14> m; };
struct MapChain16 { std::map<int, MapChain15> m; };
struct MapChain17 { std::map<int, MapChain16> m; };
struct MapChain18 { std::map<int, MapChain17> m; };
struct MapChain19 { std::map<int, MapChain18> m; };
struct MapChain20 { std::map<int, MapChain19> m; };
struct MapChain21 { std::map<int, MapChain20> m; };
struct MapChain22 { std::map<int, MapChain21> m; };
struct MapChain23 { std::map<int, MapChain22> m; };
struct MapChain24 { std::map<int, MapChain23> m; };
struct MapChain25 { std::map<int, MapChain24> m; };
struct MapChain26 { std::map<int, MapChain25> m; };
struct MapChain27 { std::map<int, MapChain26> m; };
struct MapChain28 { std::map<int, MapChain27> m; };
struct MapChain29 { std::map<int, MapChain28> m; };
struct MapChain30 { std::map<int, MapChain29> m; };
struct MapChain31 { std::map<int, MapChain30> m; };

} // namespace recursive_fixture
