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

} // namespace recursive_fixture
