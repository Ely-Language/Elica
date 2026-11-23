// SPDX-License-Identifier: MIT
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "lexer/token.h"
#include "lexer/lexer.h"
#include "parser/ast_nodes.h"
#include "parser/earley_core.h"
#include "parser/grammars.h"

namespace Elica::Parsing {

// ---------------------------------------------------------------------------
// Token pre-processing before parsing
// ---------------------------------------------------------------------------

// Ely: collapse `cCode { ... }` / `cppCode { ... }` blocks (produced by the
// lexer as a brace-wrapped token run) into single NATIVE_CODE tokens.
// The collapsed token's lexeme carries a marker plus the reconstructed raw
// block text. Blocks are reported via `langs` ("c"/"cpp" per block).
std::vector<::Elica::Lexer::Token> collapseNativeBlocks(
    const std::vector<::Elica::Lexer::Token> &tokens,
    std::vector<std::string> &langs);

// C/C++: pull preprocessor directive groups (lines starting with '#',
// detected by column == 1) out of the token stream. The remaining stream is
// parser-ready; directive lines are returned verbatim (reconstructed).
std::vector<::Elica::Lexer::Token> extractDirectives(
    const std::vector<::Elica::Lexer::Token> &tokens,
    std::vector<std::string> &directives);

// Removes END_OF_FILE from the stream. EarleyParser::parse requires it
// (see earley_core.h), but Lexer::tokenize() always emits it. This is a
// production preprocessing step — call it before parseTokens.
// Returned vector keeps token order; the removed token is always the last,
// so tokenIndex values from ParseNode remain valid against the original.
std::vector<::Elica::Lexer::Token> stripEof(
    const std::vector<::Elica::Lexer::Token> &tokens);

// ---------------------------------------------------------------------------
// Parse driver
// ---------------------------------------------------------------------------

// Parses `tokens` with the grammar of `lang`. Returns nullptr on failure.
std::shared_ptr<::Elica::Parsing::Earley::ParseNode> parseTokens(
    const std::vector<::Elica::Lexer::Token> &tokens,
    ::Elica::Lexer::LexerLanguage lang);

// Project-level step, runs AFTER all per-file buildProgram calls.
// Extracts every top-level `var x = init` from every Ely program, lowers
// them to `x = init;` statements (with dict/arr expansion), merges into a
// single __ely_init() function, and prepends it to `entryProgram`.
//
// Clears `initExpr` on affected Decl::VARIABLE nodes.
//
// Native programs MUST NOT be passed here — C/C++ top-level init stays in
// place; moving it into Ely's __ely_init would break the native translation
// unit.
//
// If entryProgram is null, falls back to the first non-empty Ely program.
// Safe to call with empty vector (does nothing).
void buildProjectInit(
    std::vector<std::shared_ptr<Program>> &elyPrograms,
    const std::shared_ptr<Program> &entryProgram);

// Builds the AST for one file from its parse tree.
std::shared_ptr<Program> buildProgram(
    const ::Elica::Parsing::Earley::ParseNode &tree,
    const std::vector<::Elica::Lexer::Token> &tokens,
    const std::string &fileName);

// Human-readable AST dump (used by `elica dev`).
void printProgram(const Program &prog, std::ostream &os);

} // namespace Elica::Parsing