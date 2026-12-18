// SPDX-License-Identifier: MIT
#include "core/diagnostics.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#ifdef ERROR
#undef ERROR
#endif
#else
#include <unistd.h>
#endif

namespace Elica::Core {

namespace {

constexpr const char *kReset = "\x1b[0m";
constexpr const char *kBold = "\x1b[1m";
constexpr const char *kRed = "\x1b[31;1m";
constexpr const char *kYellow = "\x1b[33;1m";
constexpr const char *kCyan = "\x1b[36;1m";
constexpr const char *kDim = "\x1b[2m";

bool streamIsColorTerminal(FILE *f) {
#ifdef _WIN32
    if (!f || _fileno(f) < 0) return false;
    HANDLE h = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(f)));
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode)) return false; // redirected / pipe
    if (!(mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
        if (!SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING))
            return false;
    }
    return true;
#else
    if (!f) return false;
    return isatty(fileno(f)) != 0;
#endif
}

bool readSourceLine(const fs::path &path, size_t lineNumber, std::string &out) {
    if (path.empty() || lineNumber == 0) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string line;
    for (size_t i = 1; i <= lineNumber; ++i) {
        if (!std::getline(in, line)) return false;
    }
    if (!line.empty() && line.back() == '\r') line.pop_back();
    out = std::move(line);
    return true;
}

const char *levelName(Diagnostic::Level level) {
    switch (level) {
        case Diagnostic::INFO:  return "note";
        case Diagnostic::WARN:  return "warning";
        case Diagnostic::ERROR: return "error";
    }
    return "error";
}

const char *levelColor(Diagnostic::Level level) {
    switch (level) {
        case Diagnostic::INFO:  return kCyan;
        case Diagnostic::WARN:  return kYellow;
        case Diagnostic::ERROR: return kRed;
    }
    return kRed;
}

} // namespace

bool colorsEnabled() {
    static int cached = -1;
    if (cached != -1) return cached == 1;

    if (std::getenv("NO_COLOR") != nullptr) { cached = 0; return false; }
    if (const char *fc = std::getenv("FORCE_COLOR")) {
        if (std::string(fc) != "0") { cached = 1; return true; }
    }
    if (const char *term = std::getenv("TERM"); term && std::string(term) == "dumb") {
        cached = 0; return false;
    }
    if (const char *cl = std::getenv("CLICOLOR"); cl && std::string(cl) == "0") {
        cached = 0; return false;
    }
    bool ok = streamIsColorTerminal(stderr) || streamIsColorTerminal(stdout);
    cached = ok ? 1 : 0;
    return ok;
}

void printDiagnostic(const Diagnostic &d, std::ostream &os, int forceColor) {
    const bool color = (forceColor == 1) ? true
                     : (forceColor == 0) ? false
                     : colorsEnabled();

    const auto sevColor = levelColor(d.level);
    const char *sev = levelName(d.level);

    if (!d.path.empty()) {
        if (color) os << kBold;
        os << d.path.string();
        if (d.position.line != 0) {
            os << ":" << d.position.line;
            if (d.position.column != 0) os << ":" << d.position.column;
        }
        if (color) os << kReset;
        os << ": ";
    }
    if (color) os << sevColor;
    os << sev;
    if (color) os << kReset;
    os << ": " << d.message << "\n";

    std::string srcLine;
    if (readSourceLine(d.path, d.position.line, srcLine)) {
        std::ostringstream num;
        num << d.position.line;
        const std::string numStr = num.str();
        const size_t gutter = numStr.size() + 1;
        if (color) os << kDim;
        os << "  " << numStr << " | ";
        if (color) os << kReset;
        os << srcLine << "\n";
        if (color) os << kDim;
        os << "  " << std::string(gutter - 1, ' ') << " | ";
        if (color) os << kReset;
        const size_t col = (d.position.column > 0) ? d.position.column : 1;
        if (color) os << sevColor;
        os << std::string(col > 1 ? col - 1 : 0, ' ') << "^";
        if (color) os << kReset;
        os << "\n";
    }
}

void DiagnosticEngine::error(const fs::path &file, size_t line, std::string msg, size_t column) {
    items_.emplace_back(Diagnostic::ERROR, file, line, std::move(msg), column);
}
void DiagnosticEngine::warning(const fs::path &file, size_t line, std::string msg, size_t column) {
    items_.emplace_back(Diagnostic::WARN, file, line, std::move(msg), column);
}
void DiagnosticEngine::note(const fs::path &file, size_t line, std::string msg, size_t column) {
    items_.emplace_back(Diagnostic::INFO, file, line, std::move(msg), column);
}
size_t DiagnosticEngine::errors() const {
    size_t n = 0;
    for (const auto &d : items_) if (d.level == Diagnostic::ERROR) ++n;
    return n;
}
size_t DiagnosticEngine::warnings() const {
    size_t n = 0;
    for (const auto &d : items_) if (d.level == Diagnostic::WARN) ++n;
    return n;
}
void DiagnosticEngine::printAll(std::ostream &os) const {
    for (const auto &d : items_) printDiagnostic(d, os);
}

} // namespace Elica::Core
