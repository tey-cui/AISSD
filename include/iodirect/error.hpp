#pragma once

#include "iodirect/protocol.hpp"

#include <stdexcept>
#include <string>

namespace iodirect {

class Error : public std::runtime_error {
 public:
  explicit Error(Status status, const std::string& what)
      : std::runtime_error(what), status_(status) {}

  Status status() const noexcept { return status_; }

 private:
  Status status_;
};

inline void throw_if_bad(Status s, const char* ctx) {
  if (s != Status::Ok) {
    throw Error(s, std::string(ctx) + ": " + status_name(s));
  }
}

}  // namespace iodirect
