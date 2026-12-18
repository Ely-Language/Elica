// SPDX-License-Identifier: MIT
#pragma once

// Unified diagnostics system for Elica (Ely, C, C++).
//
// One Diagnostic type is used by the lexer, preprocessor, jumper, parser and
// semantic analyzer. Printing is compiler-style (Python/Rust inspired):
//
//   file.ely:12:7: error: unknown type 'Foo'
//      12 | Foo x = 1;
//         |       ^
//
// ANSI colors are enabled automatically when the current console supports
// them (Windows: ENABLE_VIRTUAL_TERMINAL_PROCESSING; POSIX: isatty), and are
// disabled when output is redirected or NO_COLOR is set.

#include <filesystem>
#include <iosfwd>
#include <string>
#include <vector>

// Some Windows headers define ERROR as a macro; our severity enum uses it.
#ifdef ERROR
#undef ERROR
#endif
#ifdef WARN
#undef WARN
#endif

namespace fs = std::filesystem;

namespace Elica::Core {

struct Position {
    size_t line;
    size_t column;

    Position(size_t l = 0, size_t c = 0) : line(l), column(c) {}
};

struct Diagnostic {
    enum Level { INFO, WARN, ERROR };

    Level level = ERROR;
    fs::path path;
    Position position;
    std::string message;

    Diagnostic() = default;

    // Unified constructor: level + file (string/path) + line (+ column) + msg.
    Diagnostic(Level lvl, const std::string &file, size_t line,
               std::string msg, size_t column = 1)
        : level(lvl), path(file), position(line, column), message(std::move(msg)) {}

    Diagnostic(Level lvl, const fs::path &file, size_t line,
               std::string msg, size_t column = 1)
        : level(lvl), path(file), position(line, column), message(std::move(msg)) {}

    // Backward-compatible Error constructor: line, column, path, message.
    Diagnostic(size_t line, size_t column, const fs::path &p, std::string msg)
        : level(ERROR), path(p), position(line, column), message(std::move(msg)) {}
};

// Core::Error is kept as an alias for existing call sites.
using Error = Diagnostic;

// True when ANSI escapes may be written to the console.
bool colorsEnabled();

// Prints one diagnostic in a human-readable form (source line + caret when
// the file/line is available). `forceColor` overrides auto-detection.
void printDiagnostic(const Diagnostic &d, std::ostream &os, int forceColor = -1);

// Collects diagnostics and prints them in one place.
class DiagnosticEngine {
public:
    void add(const Diagnostic &d) { items_.push_back(d); }
    void error(const fs::path &file, size_t line, std::string msg, size_t column = 1);
    void warning(const fs::path &file, size_t line, std::string msg, size_t column = 1);
    void note(const fs::path &file, size_t line, std::string msg, size_t column = 1);

    const std::vector<Diagnostic> &items() const { return items_; }
    size_t errors() const;
    size_t warnings() const;
    bool hasErrors() const { return errors() > 0; }
    void clear() { items_.clear(); }
    void printAll(std::ostream &os) const;

private:
    std::vector<Diagnostic> items_;
};

} // namespace Elica::Core
