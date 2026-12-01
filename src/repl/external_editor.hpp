#pragma once

#include <string>

namespace tracer_repl {
// Owns only automatically generated files; named files always belong to the user.
class EditedFile {
  std::string path_;
  std::string editor_;
  bool temporary_;

public:
  explicit EditedFile(const std::string &path = {});
  ~EditedFile();
  EditedFile(const EditedFile &) = delete;
  EditedFile &operator=(const EditedFile &) = delete;

  const std::string &path() const { return path_; }
  bool script() const;
  void edit() const;
  std::string source() const;
};
} // namespace tracer_repl
