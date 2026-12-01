#include "external_editor.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
using tracer_repl::EditedFile;

void require(bool condition) {
  if (!condition) throw std::runtime_error("external editor assertion failed");
}

template<class F> void rejects(F action) {
  try { action(); }
  catch (const std::exception &) { return; }
  throw std::runtime_error("expected external editor failure");
}

int main() {
  char directory[] = "/tmp/tracer-editor-test-XXXXXX";
  if (!::mkdtemp(directory)) return 1;
  const fs::path root(directory);
  struct Cleanup {
    fs::path root;
    ~Cleanup() { std::error_code error; fs::remove_all(root, error); }
  } cleanup{root};
  try {
    const auto tmp = root / "temp files";
    fs::create_directory(tmp);
    ::setenv("TMP", tmp.c_str(), 1);
    const auto editor = root / "fake editor.sh";
    std::ofstream(editor) << "test \"$1\" = 'argument with spaces' || exit 9\n"
                             "printf 'int edited = 42;\\n' >> \"$2\"\n";
    const auto command = "/bin/sh '" + editor.string() + "' 'argument with spaces'";
    ::setenv("EDITOR", command.c_str(), 1);
    std::string generated;
    {
      EditedFile file;
      generated = file.path();
      require(fs::path(generated).parent_path() == tmp);
      require(fs::path(generated).extension() == ".cpp");
      require(file.source().empty());
      require(!file.script());
      file.edit();
      require(file.source() == "int edited = 42;\n");
      require(fs::exists(generated));
      EditedFile other;
      require(other.path() != generated);
    }
    require(!fs::exists(generated));
    require(fs::is_empty(tmp));
    // Named files survive, are not truncated, and their names never become shell code.
    for (const auto *name : {"saved.cpp", "new.cc", "new.cxx", "new.c++", "new.C", "new.cp", "new.CPP",
                             "saved.repl", "quotes' $(touch injected) ; file.cpp"}) {
      const auto path = root / name;
      std::ofstream(path) << "// existing\n";
      {
        EditedFile file(path.string());
        require(file.script() == (path.extension() == ".repl"));
        file.edit();
        require(file.source() == "// existing\nint edited = 42;\n");
      }
      require(fs::exists(path));
    }
    require(!fs::exists("injected"));
    {
      EditedFile file((root / "created.cpp").string());
      require(file.source().empty());
    }
    require(fs::exists(root / "created.cpp"));
    rejects([&] { EditedFile file((root / "unsupported.txt").string()); });
    require(!fs::exists(root / "unsupported.txt"));
    fs::create_directory(root / "directory.cpp");
    rejects([&] { EditedFile file((root / "directory.cpp").string()); });
    rejects([&] { EditedFile file((root / "missing" / "file.cpp").string()); });
    for (const auto *failure : {"/usr/bin/false", "/nonexistent/editor"}) {
      ::setenv("EDITOR", failure, 1);
      rejects([&] { EditedFile file; generated = file.path(); file.edit(); });
      require(!fs::exists(generated));
      rejects([&] { EditedFile file((root / "saved.cpp").string()); file.edit(); });
      require(fs::exists(root / "saved.cpp"));
      require(fs::is_empty(tmp));
    }
    ::unsetenv("EDITOR");
    rejects([] { EditedFile file; });
    ::setenv("EDITOR", " \t", 1);
    rejects([] { EditedFile file; });
    require(fs::is_empty(tmp));
    ::setenv("EDITOR", "/usr/bin/true", 1);
    ::unsetenv("TMP");
    {
      EditedFile file;
      generated = file.path();
      require(fs::equivalent(fs::path(generated).parent_path(), fs::temp_directory_path()));
    }
    require(!fs::exists(generated));
    ::setenv("TMP", (root / "missing").c_str(), 1);
    rejects([] { EditedFile file; });
    std::cout << "external editor tests passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
