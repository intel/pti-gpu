//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// Unit test of LoggerFactory::SanitizePathComponent: the application name and
// MPI rank taken from the target become exactly one safe path component.

#include <iostream>
#include <string>

#include "logger_factory.h"

static int failures = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::cerr << "[FAILED] " << __FILE__ << ":" << __LINE__ << ": " #cond      \
                << std::endl;                                                    \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

// The function is protected; a derived type is the documented way to reach it.
struct Access : LoggerFactory {
  static std::string Sanitize(const std::string& v) { return SanitizePathComponent(v, "fallback"); }
};

int main() {
  // Allowed characters pass through unchanged.
  CHECK(Access::Sanitize("ze_gemm") == "ze_gemm");
  CHECK(Access::Sanitize("App-1.2_x") == "App-1.2_x");
  CHECK(Access::Sanitize("42") == "42");

  // Separators and traversal never produce a new path component.
  CHECK(Access::Sanitize("../../etc") == ".._.._etc");  // dots stay, separators do not
  CHECK(Access::Sanitize("..\\..\\win") == ".._.._win");
  CHECK(Access::Sanitize("/abs/path") == "_abs_path");
  CHECK(Access::Sanitize("a/b") == "a_b");
  CHECK(Access::Sanitize("a\\b") == "a_b");

  // "." and ".." pass the character filter but still traverse: fallback.
  CHECK(Access::Sanitize(".") == "fallback");
  CHECK(Access::Sanitize("..") == "fallback");
  CHECK(Access::Sanitize("") == "fallback");
  // "..." is a plain name.
  CHECK(Access::Sanitize("...") == "...");

  // NUL, control characters, spaces, shell metacharacters, non-ASCII.
  CHECK(Access::Sanitize(std::string("a\0b", 3)) == "a_b");
  CHECK(Access::Sanitize("a\nb\tc") == "a_b_c");
  CHECK(Access::Sanitize("a b") == "a_b");
  CHECK(Access::Sanitize("$(rm -rf x)") == "__rm_-rf_x_");
  CHECK(Access::Sanitize("caf\xc3\xa9") == "caf__");
  CHECK(Access::Sanitize("%s%n") == "_s_n");

  // Length is preserved (one output character per input byte).
  const std::string longname(600, '/');
  CHECK(Access::Sanitize(longname) == std::string(600, '_'));

  if (failures == 0) {
    std::cout << "[PASSED] sanitize_path_test" << std::endl;
    return 0;
  }
  std::cerr << "[FAILED] sanitize_path_test: " << failures << " check(s)" << std::endl;
  return 1;
}
