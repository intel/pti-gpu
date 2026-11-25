//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// Unit tests for the Windows command-line helpers in utils/utils.h.
// Each case is checked twice: against a hand-written expected string, and by
// splitting it back with the CommandLineToArgvW rules (both readings of "" in
// a quoted argument). The argument count is checked too: a split argument is
// an injected option (CWE-88). Windows only (tests.txt: platform = Windows).

#include <iostream>
#include <string>
#include <vector>

#include "utils/utils.h"

namespace {

int failures = 0;

void Fail(const std::string& test, const std::string& detail) {
  ++failures;
  std::cerr << "[FAIL] " << test << ": " << detail << std::endl;
}

std::string Printable(const std::string& s) {
  std::string out;
  for (char c : s) {
    switch (c) {
      case '\t': out += "\\t"; break;
      case '\n': out += "\\n"; break;
      case '\v': out += "\\v"; break;
      default:   out += c;     break;
    }
  }
  return out;
}

std::string Join(const std::vector<std::string>& args) {
  std::string out;
  for (size_t i = 0; i < args.size(); ++i) {
    out += "[" + Printable(args[i]) + "]";
  }
  return out;
}

// Split a command line like CommandLineToArgvW. argv[0]: no escapes. Others:
// 2n backslashes + quote = n backslashes, quote toggles quoting; 2n+1 = n
// backslashes + literal quote; other backslashes are literal.
std::vector<std::string> SplitCommandLine(const std::string& cmdline,
                                          bool doubled_quote_is_literal) {
  std::vector<std::string> args;
  const size_t n = cmdline.size();
  size_t i = 0;

  if (i < n) {
    std::string arg;
    if (cmdline[i] == '"') {
      ++i;
      while (i < n && cmdline[i] != '"') {
        arg += cmdline[i++];
      }
      if (i < n) {
        ++i;  // closing quote
      }
    } else {
      while (i < n && cmdline[i] != ' ' && cmdline[i] != '\t') {
        arg += cmdline[i++];
      }
    }
    args.push_back(arg);
  }

  while (i < n) {
    while (i < n && (cmdline[i] == ' ' || cmdline[i] == '\t')) {
      ++i;
    }
    if (i >= n) {
      break;
    }

    std::string arg;
    bool in_quotes = false;
    while (i < n) {
      if (!in_quotes && (cmdline[i] == ' ' || cmdline[i] == '\t')) {
        break;
      }

      if (cmdline[i] == '\\') {
        size_t backslashes = 0;
        while (i < n && cmdline[i] == '\\') {
          ++backslashes;
          ++i;
        }
        if (i < n && cmdline[i] == '"') {
          arg.append(backslashes / 2, '\\');
          if (backslashes % 2 == 1) {
            arg += '"';  // the odd backslash escaped the quote
            ++i;
          }
          // Even run: the quote toggles quoting (handled below).
        } else {
          arg.append(backslashes, '\\');
        }
        continue;
      }

      if (cmdline[i] == '"') {
        if (in_quotes && doubled_quote_is_literal && i + 1 < n && cmdline[i + 1] == '"') {
          arg += '"';
          i += 2;
          continue;
        }
        in_quotes = !in_quotes;
        ++i;
        continue;
      }

      arg += cmdline[i++];
    }
    args.push_back(arg);
  }

  return args;
}

std::string BuildFrom(const std::vector<std::string>& args, bool null_terminate) {
  // Writable pointers, optionally null-terminated like execv() argv.
  std::vector<std::vector<char>> storage;
  storage.reserve(args.size());
  for (size_t i = 0; i < args.size(); ++i) {
    std::vector<char> chars(args[i].begin(), args[i].end());
    chars.push_back('\0');
    storage.push_back(chars);
  }

  std::vector<char*> argv;
  for (size_t i = 0; i < storage.size(); ++i) {
    argv.push_back(storage[i].data());
  }
  if (null_terminate) {
    argv.push_back(nullptr);
  }

  std::vector<char> cmdline = utils::BuildWindowsCommandLine(argv);

  if (cmdline.empty() || cmdline.back() != '\0') {
    Fail("buffer", "command line is not null terminated");
    return std::string();
  }
  return std::string(cmdline.data());
}

// Build from args, compare with expected, then split back and compare.
void Check(const std::string& name, const std::vector<std::string>& args,
           const std::string& expected) {
  for (int with_null = 0; with_null <= 1; ++with_null) {
    const std::string built = BuildFrom(args, with_null != 0);
    const std::string variant = with_null ? name + " (null terminated)" : name;

    if (built != expected) {
      Fail(variant, "built [" + Printable(built) + "], expected [" +
                        Printable(expected) + "]");
      continue;
    }

    for (int literal = 0; literal <= 1; ++literal) {
      const std::vector<std::string> split = SplitCommandLine(built, literal != 0);
      const std::string reading = literal ? "doubled quote literal" : "doubled quote toggles";
      if (split.size() != args.size()) {
        Fail(variant, "split into " + std::to_string(split.size()) + " arguments, expected " +
                          std::to_string(args.size()) + " (" + reading + "): " + Join(split));
        continue;
      }
      if (split != args) {
        Fail(variant, "round trip changed the arguments (" + reading + "): " + Join(args) +
                          " became " + Join(split));
      }
    }
  }
}

void RunCommandLineTests() {
  // Plain arguments pass through unchanged.
  Check("plain", {"app.exe", "-c"}, "app.exe -c");
  Check("options only", {"unitrace.exe", "-d", "-v", "--chrome-call-logging"},
        "unitrace.exe -d -v --chrome-call-logging");

  // Program path with a space (the ticket's case).
  Check("program path with space", {"C:\\Program Files\\app\\app.exe", "-c"},
        "\"C:\\Program Files\\app\\app.exe\" -c");
  Check("argument with space", {"app.exe", "--result-dir", "C:\\my results"},
        "app.exe --result-dir \"C:\\my results\"");
  Check("argument with several spaces", {"app.exe", "a b c d"}, "app.exe \"a b c d\"");
  Check("leading and trailing spaces", {"app.exe", "  padded  "}, "app.exe \"  padded  \"");

  // Option/value pairs. Values with spaces are re-quoted; embedded quotes are
  // kept, as execv() would on Linux.
  Check("option and value with a space", {"app.exe", "--name", "a b"},
        "app.exe --name \"a b\"");
  Check("several option and value pairs", {"app.exe", "--opt1", "v1", "--opt2", "v 2"},
        "app.exe --opt1 v1 --opt2 \"v 2\"");
  Check("option with the value joined on", {"app.exe", "--name=a b"},
        "app.exe \"--name=a b\"");
  Check("value that kept its quotes", {"app.exe", "--name", "\"a b\""},
        "app.exe --name \"\\\"a b\\\"\"");
  Check("empty value before another option", {"app.exe", "--name", "", "--opt2"},
        "app.exe --name \"\" --opt2");

  // An empty argument is kept.
  Check("empty argument", {"app.exe", ""}, "app.exe \"\"");
  Check("empty between arguments", {"app.exe", "", "-c"}, "app.exe \"\" -c");
  Check("only program", {"app.exe"}, "app.exe");
  Check("only program, with space", {"my app.exe"}, "\"my app.exe\"");

  // Other whitespace is quoted too.
  Check("tab", {"app.exe", "a\tb"}, "app.exe \"a\tb\"");
  Check("newline", {"app.exe", "a\nb"}, "app.exe \"a\nb\"");
  Check("vertical tab", {"app.exe", "a\vb"}, "app.exe \"a\vb\"");

  // Backslashes are only special before a quote.
  Check("backslashes alone", {"app.exe", "a\\\\b"}, "app.exe a\\\\b");
  Check("backslashes with space", {"app.exe", "a\\\\b c"}, "app.exe \"a\\\\b c\"");
  Check("trailing backslash", {"app.exe", "C:\\dir with space\\"},
        "app.exe \"C:\\dir with space\\\\\"");
  Check("two trailing backslashes", {"app.exe", "C:\\a b\\\\"}, "app.exe \"C:\\a b\\\\\\\\\"");
  Check("path ending in backslash, no space", {"app.exe", "C:\\dir\\"}, "app.exe C:\\dir\\");

  // Quotes are escaped; preceding backslashes are doubled.
  Check("embedded quote", {"app.exe", "say\"hi"}, "app.exe \"say\\\"hi\"");
  Check("quote only", {"app.exe", "\""}, "app.exe \"\\\"\"");
  Check("quote at end", {"app.exe", "abc\""}, "app.exe \"abc\\\"\"");
  Check("quoted phrase", {"app.exe", "\"quoted\""}, "app.exe \"\\\"quoted\\\"\"");
  Check("two backslashes then quote", {"app.exe", "a\\\\\"b"}, "app.exe \"a\\\\\\\\\\\"b\"");
  Check("backslash then quote", {"app.exe", "a\\\"b"}, "app.exe \"a\\\\\\\"b\"");
  Check("quote and space", {"app.exe", "a \"b\" c"}, "app.exe \"a \\\"b\\\" c\"");

  // A value that looks like options stays one argument (the injection case).
  Check("value looks like options", {"app.exe", "--result-dir", "out --chrome-call-logging"},
        "app.exe --result-dir \"out --chrome-call-logging\"");
  Check("shell metacharacters", {"app.exe", "a&b|c>d"}, "app.exe a&b|c>d");
  Check("percent is not expanded here", {"app.exe", "%PATH%"}, "app.exe %PATH%");

  // Non-ASCII bytes pass through unchanged.
  Check("high bytes", {"app.exe", "caf\xC3\xA9 au lait"}, "app.exe \"caf\xC3\xA9 au lait\"");

  // A realistic unitrace invocation.
  Check("realistic", {"C:\\Program Files\\app\\app.exe", "--input", "C:\\data\\my set\\a.bin",
                      "--tag", "run \"1\""},
        "\"C:\\Program Files\\app\\app.exe\" --input \"C:\\data\\my set\\a.bin\" "
        "--tag \"run \\\"1\\\"\"");

  // Long argument (no fixed-size buffers).
  {
    std::string spaced;
    for (int i = 0; i < 200; ++i) {
      spaced += "word ";
    }
    spaced += "end";
    Check("long argument", {"app.exe", spaced}, "app.exe \"" + spaced + "\"");
  }
}

void RunNullTerminatorTests() {
  // Nothing after the null terminator is used.
  std::vector<char> app(4);
  app[0] = 'a'; app[1] = 'p'; app[2] = 'p'; app[3] = '\0';
  std::vector<char> opt(3);
  opt[0] = '-'; opt[1] = 'c'; opt[2] = '\0';
  std::vector<char> extra(8);
  extra[0] = 'd'; extra[1] = 'r'; extra[2] = 'o'; extra[3] = 'p';
  extra[4] = 'p'; extra[5] = 'e'; extra[6] = 'd'; extra[7] = '\0';

  std::vector<char*> argv;
  argv.push_back(app.data());
  argv.push_back(opt.data());
  argv.push_back(nullptr);
  argv.push_back(extra.data());

  const std::vector<char> cmdline = utils::BuildWindowsCommandLine(argv);
  const std::string built(cmdline.data());
  if (built != "app -c") {
    Fail("null terminator", "built [" + built + "], expected [app -c]");
  }

  // Empty vector: valid empty buffer.
  const std::vector<char*> empty;
  const std::vector<char> empty_cmdline = utils::BuildWindowsCommandLine(empty);
  if (empty_cmdline.size() != 1 || empty_cmdline[0] != '\0') {
    Fail("empty vector", "expected a buffer holding just the terminator");
  }

  // Terminator only: same.
  std::vector<char*> only_null;
  only_null.push_back(nullptr);
  const std::vector<char> only_null_cmdline = utils::BuildWindowsCommandLine(only_null);
  if (only_null_cmdline.size() != 1 || only_null_cmdline[0] != '\0') {
    Fail("null-only vector", "expected a buffer holding just the terminator");
  }

  // The buffer must be writable (CreateProcess may modify it).
  std::vector<char> writable = utils::BuildWindowsCommandLine(argv);
  char* mutable_data = writable.data();
  mutable_data[0] = 'A';
  if (std::string(writable.data()) != "App -c") {
    Fail("writable buffer", "the returned buffer is not writable in place");
  }
}

void RunAppendTests() {
  // Appending keeps the existing content.
  std::string cmdline = "app.exe";
  cmdline += ' ';
  utils::AppendQuotedWindowsArg("a b", cmdline);
  cmdline += ' ';
  utils::AppendQuotedWindowsArg("-c", cmdline);
  if (cmdline != "app.exe \"a b\" -c") {
    Fail("append", "built [" + cmdline + "], expected [app.exe \"a b\" -c]");
  }
}

#if defined(_WIN32)
void RunCodePageTests() {
  // CP932: trail byte 0x5c (0x95 0x5c = U+8868) is not a backslash.
  const std::string arg = std::string("out ") + "\x95\x5c";
  std::string cmdline;
  utils::AppendQuotedWindowsArg(arg, cmdline, 932);
  const std::string expected = "\"" + arg + "\"";
  if (cmdline != expected) {
    Fail("CP932 trail byte", "built [" + cmdline + "], expected [" + expected + "]");
  }

  // A real trailing backslash is still doubled.
  cmdline.clear();
  utils::AppendQuotedWindowsArg("out \\", cmdline, 932);
  if (cmdline != "\"out \\\\\"") {
    Fail("CP932 trailing backslash", "built [" + cmdline + "]");
  }
}
#endif /* _WIN32 */

}  // namespace

int main() {
  RunCommandLineTests();
  RunNullTerminatorTests();
  RunAppendTests();
#if defined(_WIN32)
  RunCodePageTests();
#endif

  if (failures != 0) {
    std::cerr << failures << " check(s) failed" << std::endl;
    return 1;
  }
  std::cout << "all checks passed" << std::endl;
  return 0;
}
