#include "external_editor.hpp"

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace tracer_repl {
EditedFile::EditedFile(const std::string &path) : temporary_(path.empty()) {
  const auto *editor = std::getenv("EDITOR");
  if (!editor || std::string(editor).find_first_not_of(" \t\r\n") == std::string::npos)
    throw std::invalid_argument("%edit requires $EDITOR to be set (for example, vi or code --wait)");
  editor_ = editor;
  if (temporary_) {
    const auto *tmp = std::getenv("TMP");
    const auto directory = tmp && *tmp ? std::filesystem::path(tmp)
                                     : std::filesystem::temp_directory_path();
    const auto pattern = (directory / "clang-tracer-XXXXXX.cpp").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    const int fd = ::mkstemps(name.data(), 4);
    if (fd < 0)
      throw std::runtime_error("cannot create edit file: " + std::string(std::strerror(errno)));
    ::close(fd);
    path_ = name.data();
  } else {
    const auto extension = std::filesystem::path(path).extension().string();
    if (extension != ".repl" && extension != ".cpp" && extension != ".cc" &&
        extension != ".cxx" && extension != ".c++" && extension != ".C" &&
        extension != ".cp" && extension != ".CPP")
      throw std::invalid_argument("%edit expects a C++ source file (.cpp, .cc, .cxx, .c++, .C, .cp, .CPP) or .repl file");
    path_ = std::filesystem::absolute(path).string();
    const int fd = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd >= 0)
      ::close(fd);
    else if (errno != EEXIST)
      throw std::runtime_error("cannot create edit file: " + path_ + ": " + std::strerror(errno));
    if (!std::filesystem::is_regular_file(path_))
      throw std::invalid_argument("edit path is not a regular file: " + path_);
  }
}

EditedFile::~EditedFile() {
  if (temporary_) {
    std::error_code ignored;
    std::filesystem::remove(path_, ignored);
  }
}

bool EditedFile::script() const {
  return std::filesystem::path(path_).extension() == ".repl";
}

void EditedFile::edit() const {
  // Pass the filename separately, so spaces and shell metacharacters are literal.
  // Editors inherit the terminal and have no execution timeout.
  const std::string command = "exec " + editor_ + " \"$1\"";
  const char *argv[] = {"/bin/sh", "-c", command.c_str(), "clang-tracer-edit", path_.c_str(), nullptr};
  posix_spawnattr_t attributes;
  int error = ::posix_spawnattr_init(&attributes);
  if (error)
    throw std::runtime_error("cannot initialize editor: " + std::string(std::strerror(error)));
  sigset_t defaults;
  sigemptyset(&defaults);
  sigaddset(&defaults, SIGINT);
  sigaddset(&defaults, SIGQUIT);
  error = ::posix_spawnattr_setsigdefault(&attributes, &defaults);
  if (!error)
    error = ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF);
  pid_t pid;
  if (!error)
    error = ::posix_spawn(&pid, "/bin/sh", nullptr, &attributes,
                          const_cast<char **>(argv), environ);
  ::posix_spawnattr_destroy(&attributes);
  if (error)
    throw std::runtime_error("cannot start editor: " + std::string(std::strerror(error)));
  int status;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR)
      throw std::runtime_error("cannot wait for editor: " + std::string(std::strerror(errno)));
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    throw std::runtime_error("editor failed (status " +
        std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status)) +
        "); file was not loaded");
}

std::string EditedFile::source() const {
  std::ifstream input(path_, std::ios::binary);
  if (!input)
    throw std::runtime_error("cannot read edited file: " + path_);
  std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  if (input.bad())
    throw std::runtime_error("cannot read edited file: " + path_);
  return text;
}
} // namespace tracer_repl
