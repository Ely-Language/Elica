// SPDX-License-Identifier: MIT
#pragma once

#include <memory>
#include <vector>

#include "core/diagnostics.h"
#include "parser/ast_nodes.h"

namespace Elica::Semantic {

// Dedicated flow-sensitive use-after-free / double-free pass.
//
// Tracks GC-heap allocation identities through variables, aliases, member
// fields, globals and inter-procedural call summaries:
//   * `new` allocates a token;
//   * assignment copies/share the token (heap is thread-shared);
//   * `free`/`delete` invalidates the token for all aliases;
//   * any later read of an alias is use-after-free;
//   * freeing an already freed token is double-free;
//   * function summaries record which parameters a callee frees and whether
//     it returns a fresh allocation / an alias of a parameter.
//
// Returns the number of newly emitted errors.
size_t checkUseAfterFree(
    const std::vector<std::shared_ptr<::Elica::Parsing::Program>> &programs,
    std::vector<::Elica::Core::Diagnostic> &diagnostics);

} // namespace Elica::Semantic
