// SPDX-License-Identifier: MIT
#include "parser/ast_maker.h"

#include <cctype>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

#include "lexer/token.h"
#include "parser/grammars.h"

namespace Elica::Parsing {

using Earley::ParseNode;
namespace Lex = ::Elica::Lexer;

namespace {

struct Ctx {
    const std::vector<Lex::Token> &tokens;
    std::string file;
    const ParseNode *child(const ParseNode &n, size_t i) const {
        return (i < n.children.size()) ? n.children[i].get() : nullptr;
    }
    const ParseNode *expect(const ParseNode &n, size_t i) const {
        const ParseNode *c = child(n, i);
        if (!c) throw std::runtime_error("AST: missing child " + std::to_string(i) + " of " + n.symbol);
        return c;
    }
};

::Elica::Core::Position firstPos(const ParseNode &n, const Ctx &ctx) {
    if (n.tokenIndex >= 0 && n.tokenIndex < static_cast<int>(ctx.tokens.size()))
        return ctx.tokens[static_cast<size_t>(n.tokenIndex)].position;
    for (const auto &ch : n.children) {
        auto p = firstPos(*ch, ctx);
        if (p.line != 0 || p.column != 0) return p;
    }
    return {};
}

::Elica::Core::Position posOf(const ParseNode &n, const Ctx &) {
    if (n.tokenIndex >= 0) return {}; // legacy helper kept for compatibility
    return {};
}

void stampExpr(Expr &e, const ParseNode &n, const Ctx &ctx) {
    auto p = firstPos(n, ctx);
    if (e.pos.line == 0 && e.pos.column == 0) e.pos = p;
    if (e.origin.file.empty())
        e.origin = {ctx.file, static_cast<uint32_t>(p.line), static_cast<uint32_t>(p.column)};
}
void stampStmt(Stmt &s, const ParseNode &n, const Ctx &ctx) {
    auto p = firstPos(n, ctx);
    if (s.pos.line == 0 && s.pos.column == 0) s.pos = p;
    if (s.origin.file.empty())
        s.origin = {ctx.file, static_cast<uint32_t>(p.line), static_cast<uint32_t>(p.column)};
}
void stampDecl(Decl &d, const ParseNode &n, const Ctx &ctx) {
    auto p = firstPos(n, ctx);
    if (d.pos.line == 0 && d.pos.column == 0) d.pos = p;
    if (d.origin.file.empty())
        d.origin = {ctx.file, static_cast<uint32_t>(p.line), static_cast<uint32_t>(p.column)};
}

std::string leafText(const ParseNode &n, const Ctx &ctx) {
    if (n.tokenIndex >= 0 && n.tokenIndex < static_cast<int>(ctx.tokens.size()))
        return ctx.tokens[static_cast<size_t>(n.tokenIndex)].lexeme;
    return n.symbol;
}

// Concatenated lexeme text of an op_sym node (handles "[]", "()", etc.).
std::string opSymText(const ParseNode &n, const Ctx &ctx) {
    auto rec = [&](auto &&self, const ParseNode &node) -> std::string {
        if (node.children.empty()) return leafText(node, ctx);
        std::string out;
        for (const auto &ch : node.children) out += self(self, *ch);
        return out;
    };
    return rec(rec, n);
}

// Descend single-child nonterminal chains to the terminal and return its text.
std::string opText(const ParseNode &n) {
    const ParseNode *cur = &n;
    while (cur->children.size() == 1 && !cur->children[0]->children.empty()) {
        cur = cur->children[0].get();
    }
    if (cur->children.size() == 1) return cur->children[0]->symbol;
    return cur->symbol;
}

// Text of a terminal leaf (possibly under single-child chains).
std::string terminalLeafText(const ParseNode &n, const Ctx &ctx) {
    const ParseNode *cur = &n;
    while (true) {
        if (cur->children.size() == 1) {
            const ParseNode *ch = cur->children[0].get();
            cur = ch;                               // descend
            if (ch->children.empty() && ch->tokenIndex >= 0) break; // terminal found
            continue;
        }
        break;
    }
    return leafText(*cur, ctx);
}

TypeRef toType(const ParseNode &n, const Ctx &ctx);

std::string collectTemplateArgs(const ParseNode &n, const Ctx &ctx) {
    std::string out;
    auto walk = [&](auto &&self, const ParseNode &node) -> void {
        if (node.children.empty()) return;
        // template_arg wraps type | num: handle it BEFORE generic descent so
        // that its single-child chain is not swallowed.
        if (node.symbol == "template_arg") {
            if (!node.children.empty()) {
                const ParseNode &inner = *node.children[0];
                if (!out.empty()) out += ", ";
                if (inner.symbol == "type") out += toType(inner, ctx).toString();
                else if (inner.symbol == "num") out += leafText(inner, ctx);
                else out += leafText(inner, ctx);
            }
            return;
        }
        if (node.symbol == "template_args") {
            if (node.children.size() == 3) {
                self(self, *node.children[0]);
                self(self, *node.children[2]);
            } else if (!node.children.empty()) {
                self(self, *node.children[0]);
            }
            return;
        }
        for (const auto &ch : node.children) self(self, *ch);
    };
    walk(walk, n);
    return out;
}

// Collect template parameter names (`<typename T, class U>` / Ely `<T, U>`).
void collectTemplateParamNames(const ParseNode &n, const Ctx &ctx,
                               std::vector<std::string> &out) {
    if (n.symbol == "template_param") {
        const ParseNode *idNode = nullptr;
        bool isPack = false;
        for (const auto &ch : n.children) {
            if (ch->symbol == "id") idNode = ch.get();
            else if (ch->symbol == "...") isPack = true;
        }
        if (idNode) out.push_back(leafText(*idNode, ctx) + (isPack ? "..." : ""));
        return;
    }
    for (const auto &ch : n.children) collectTemplateParamNames(*ch, ctx, out);
}

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

std::string idPathText(const ParseNode &n, const Ctx &ctx, bool dotAsScope = false) {
    if (n.children.empty()) return leafText(n, ctx);
    if (n.children.size() == 1) return idPathText(*n.children[0], ctx, dotAsScope);
    if (n.children.size() < 3) return idPathText(*n.children[0], ctx, dotAsScope);

    std::string lhs = idPathText(*n.children[0], ctx, dotAsScope);
    std::string sep = n.children[1]->symbol;
    if (dotAsScope && sep == ".") sep = "::";
    return lhs + sep + leafText(*n.children[2], ctx);
}

void collectTypeWord(TypeRef &t, const ParseNode &n, const Ctx &ctx) {
    if (n.children.empty()) {
        const std::string w = leafText(n, ctx);
        if (w == "const") t.isConst = true;
        else if (w != "volatile") t.words.push_back(w);
        return;
    }
    const std::string &s0 = n.children[0]->symbol;
    
    if (s0 == ".") {
        t.words.push_back(".");
        if (n.children.size() > 1) t.words.push_back(idPathText(*n.children[1], ctx, true));
    } else if (s0 == "::") {
        t.words.push_back("::");
        if (n.children.size() > 1) t.words.push_back(idPathText(*n.children[1], ctx, true));
    } else if (s0 == "type_kw") {
        t.words.push_back(terminalLeafText(*n.children[0], ctx));
    } else if (s0 == "id_path") {
        if (n.children.size() >= 4 && n.children[1]->symbol == "<") {
            std::string path = idPathText(*n.children[0], ctx, true);
            std::string args = collectTemplateArgs(*n.children[2], ctx);
            t.words.push_back(path + "<" + args + ">");
        } else {
            t.words.push_back(idPathText(*n.children[0], ctx, true));
        }
    } else if (s0 == "const") {
        t.isConst = true;
    } else if (s0 == "volatile") {
        t.words.push_back("volatile");
    } else if (s0 == "struct" || s0 == "enum" || s0 == "class" || s0 == "typename") {
        t.words.push_back(s0);
        t.words.push_back(idPathText(*n.children[1], ctx, true));
    } else {
        t.words.push_back(leafText(*n.children[0], ctx));
    }
}

void collectTypeTail(TypeRef &t, const ParseNode &n, const Ctx &ctx) {
    if (n.children.empty()) return;
    collectTypeWord(t, *n.children[0], ctx);
    if (n.children.size() == 2) collectTypeTail(t, *n.children[1], ctx);
}

void collectPtrTail(TypeRef &t, const ParseNode &n, const Ctx &ctx) {
    if (n.children.empty()) return;
    const std::string &s0 = n.children[0]->symbol;
    if (s0 == "*") { t.pointerDepth++; collectPtrTail(t, *n.children[1], ctx); }
    else if (s0 == "&" || s0 == "&&") { t.isReference = true; collectPtrTail(t, *n.children[1], ctx); }
}

TypeRef toType(const ParseNode &n, const Ctx &ctx) {
    TypeRef t;
    if (n.children.size() >= 1) collectTypeTail(t, *n.children[0], ctx);
    if (n.children.size() >= 2) collectPtrTail(t, *n.children[1], ctx);
    return t;
}

// ---------------------------------------------------------------------------
// Expressions
// ---------------------------------------------------------------------------

std::vector<ExprPtr> interpParts(const std::string &raw, Lex::LexerLanguage lang);
ExprPtr toExpr(const ParseNode &n, const Ctx &ctx);
ExprPtr toExprImpl(const ParseNode &n, const Ctx &ctx);
std::vector<StmtPtr> toStmts(const ParseNode &n, const Ctx &ctx);
StmtPtr wrapBlock(std::vector<StmtPtr> &&list);

ExprPtr toDictInit(const ParseNode &n, const Ctx &ctx);
ExprPtr toArrayInit(const ParseNode &n, const Ctx &ctx);

ExprPtr makeLeaf(Expr::Kind k, const ParseNode &n, const Ctx &ctx) {
    auto e = Expr::make(k, leafText(n, ctx), ::Elica::Core::Position());
    return e;
}

std::vector<ExprPtr> toArgs(const ParseNode &n, const Ctx &ctx) {
    std::vector<ExprPtr> out;
    if (n.children.empty()) return out;                    // args -> ε
    const ParseNode &list = *n.children[0];                // args_list
    // args_list -> args_list ',' expr | expr
    if (list.children.size() == 1) {
        out.push_back(toExpr(*list.children[0], ctx));
    } else if (list.children.size() == 3) {
        auto prev = toArgs(list, ctx);
        out = std::move(prev);
        out.push_back(toExpr(*list.children[2], ctx));
    }
    return out;
}

ExprPtr toExpr(const ParseNode &n, const Ctx &ctx) {
    auto e = toExprImpl(n, ctx);
    if (e) stampExpr(*e, n, ctx);
    return e;
}

ExprPtr toExprImpl(const ParseNode &n, const Ctx &ctx) {
    const std::string &s = n.symbol;
    if (s == "dict_init") return toDictInit(n, ctx);
    if (s == "array_init") return toArrayInit(n, ctx);

    // ------- terminal leaves -------------------------------------------------
    if (n.children.empty()) {
        if (s == "id") return makeLeaf(Expr::IDENT, n, ctx);
        if (s == "num") {
            bool isFlt = false;
            if (n.tokenIndex >= 0 && n.tokenIndex < static_cast<int>(ctx.tokens.size())) {
                const auto &t = ctx.tokens[static_cast<size_t>(n.tokenIndex)];
                if (std::holds_alternative<Lex::CommonToken>(t.type)
                    && std::get<Lex::CommonToken>(t.type) == Lex::CommonToken::FLT_LITERAL) isFlt = true;
            }
            return makeLeaf(isFlt ? Expr::FLT_LIT : Expr::INT_LIT, n, ctx);
        }
        if (s == "str_lit") {
            if (n.tokenIndex >= 0 && n.tokenIndex < static_cast<int>(ctx.tokens.size())) {
                const auto &t = ctx.tokens[static_cast<size_t>(n.tokenIndex)];
                bool isF = false;
                if (std::holds_alternative<Lex::CommonToken>(t.type)) {
                    const auto ct = std::get<Lex::CommonToken>(t.type);
                    isF = (ct == Lex::CommonToken::F_STR_LITERAL
                        || ct == Lex::CommonToken::F_MULTILINE_STR_LITERAL);
                }
                if (isF) {
                    auto e = Expr::make(Expr::INTERP_STR, t.lexeme, t.position);
                    e->parts = interpParts(t.lexeme, Lex::LexerLanguage::ELY);
                    return e;
                }
            }
            return makeLeaf(Expr::STR_LIT, n, ctx);
        }
        if (s == "char_lit") return makeLeaf(Expr::CHAR_LIT, n, ctx);
        if (s == "true" || s == "false") return makeLeaf(Expr::BOOL_LIT, n, ctx);
        if (s == "this") return makeLeaf(Expr::THIS, n, ctx);
        if (s == "nullptr") return makeLeaf(Expr::NULLPTR, n, ctx);
        if (s == "cpp_code") return makeLeaf(Expr::NATIVE, n, ctx);
        if (s == "arg_item") {
        if (n.children.size() == 1)
            return toExpr(*n.children[0], ctx);
            auto e = Expr::make(Expr::ASSIGN, "named=", ::Elica::Core::Position());
            e->target = makeLeaf(Expr::IDENT, *n.children[0], ctx);
            e->value  = toExpr(*n.children[2], ctx);
            return e;
        }
        return makeLeaf(Expr::IDENT, n, ctx);
    }

    const Ctx &C = ctx;

    // ------- wrapper / composite rules ---------------------------------------
    if (s == "expr") return toExpr(*C.expect(n, 0), ctx);

    if (s == "arg_item") {
        if (n.children.size() == 1) return toExpr(*n.children[0], ctx);   // позиционный
        // P1.4: arg_item -> id '=' expr
        auto e = Expr::make(Expr::ASSIGN, "named", ::Elica::Core::Position());
        e->target = makeLeaf(Expr::IDENT, *n.children[0], ctx);
        e->value  = toExpr  (*n.children[2], ctx);
        return e;
    }
    if (s == "assign_expr") {
        if (n.children.size() == 1) return toExpr(*n.children[0], ctx);
        auto e = Expr::make(Expr::ASSIGN, opText(*n.children[1]), ::Elica::Core::Position());
        e->target = toExpr(*n.children[0], ctx);
        e->value  = toExpr(*n.children[2], ctx);
        return e;
    }
    if (s == "ternary") {
        if (n.children.size() == 1) return toExpr(*n.children[0], ctx);
        auto e = Expr::make(Expr::TERNARY, "?:", ::Elica::Core::Position());
        e->cond       = toExpr(*n.children[0], ctx);
        e->thenBranch = toExpr(*n.children[2], ctx);
        e->elseBranch = toExpr(*n.children[4], ctx);
        return e;
    }
    if (s == "logical_or" || s == "logical_and" || s == "bit_or" || s == "bit_xor"
        || s == "bit_and" || s == "equality" || s == "relational" || s == "shift"
        || s == "additive" || s == "multiplicative") {
        if (n.children.size() == 1) return toExpr(*n.children[0], ctx);
        auto e = Expr::make(Expr::BINARY, opText(*n.children[1]), ::Elica::Core::Position());
        e->lhs = toExpr(*n.children[0], ctx);
        e->rhs = toExpr(*n.children[2], ctx);
        return e;
    }
    if (s == "unary") {
        if (n.children.size() == 2) {
            auto e = Expr::make(Expr::UNARY, opText(*n.children[0]), ::Elica::Core::Position());
            e->lhs = toExpr(*n.children[1], ctx);
            return e;
        }
        return toExpr(*n.children[0], ctx);          // new_expr | sizeof_expr | delete_expr | postfix
    }
    if (s == "delete_expr") {                        // delete X | delete[] X
        auto e = Expr::make(Expr::UNARY, "delete", ::Elica::Core::Position());
        const ParseNode *operand = (n.children.size() == 2) ? n.children[1].get()
                                                            : n.children[3].get();
        e->lhs = toExpr(*operand, ctx);
        e->newBrackets = (n.children.size() == 4);   // delete[]
        return e;
    }
    if (s == "new_expr") {
        auto e = Expr::make(Expr::NEW_EXPR, "new", ::Elica::Core::Position());
        const ParseNode &body = *C.expect(n, 1);     // new_body
        // P0.4: `new Foo(args)` / `new a.b.Ctor(args)` via id_path
        if (body.children[0]->symbol == "id_path") {
            TypeRef t;
            t.words.push_back(idPathText(*body.children[0], ctx));
            e->newType = std::move(t);
            if (body.children.size() >= 4) e->args = toArgs(*body.children[2], ctx);
            return e;
        }
        if (body.children[0]->symbol == "type") {
            e->newType = toType(*body.children[0], ctx);
            const ParseNode *arr = C.child(body, 1);
            if (arr && arr->symbol == "(" && body.children.size() >= 4) {
                e->args = toArgs(*body.children[2], ctx);
            } else if (arr && arr->children.size() == 3) { e->newBrackets = true; e->arraySize = toExpr(*arr->children[1], ctx); }
            else if (arr && arr->children.size() == 2) { e->newBrackets = true; }
        } else if (body.children[0]->symbol == "id_path") {
            // new id_path(args) — constructor call with qualified name
            e->target = Expr::make(Expr::IDENT, idPathText(*body.children[0], ctx), ::Elica::Core::Position());
            if (body.children.size() == 4) {
                e->args = toArgs(*body.children[2], ctx);
            }
        } else {
            e->target = toExpr(*body.children[0], ctx);
            if (body.children.size() == 4) {           // primary ( args )
                e->args = toArgs(*body.children[2], ctx);
            }
        }
        if (e->newType.empty() && e->target && e->target->kind == Expr::IDENT) {
            e->newType.words.push_back(e->target->text);
            e->target.reset();
        }
        return e;
    }
    if (s == "new_body") {
        // reached only via new_expr -> handled there; direct fallthrough
        return toExpr(*n.children[0], ctx);
    }
    if (s == "sizeof_expr") {
        auto e = Expr::make(Expr::SIZEOF, "sizeof", ::Elica::Core::Position());
        if (n.children.size() == 4) { e->newType = toType(*n.children[2], ctx); }
        else { e->lhs = toExpr(*n.children[1], ctx); }
        return e;
    }
    if (s == "postfix") {
        if (n.children.size() == 1) return toExpr(*n.children[0], ctx);
        const std::string &op = n.children[1]->symbol;
        if (n.children.size() == 4 && op == "(") {         // call
            auto e = Expr::make(Expr::CALL, "call", ::Elica::Core::Position());
            e->callee = toExpr(*n.children[0], ctx);
            e->args   = toArgs(*n.children[2], ctx);
            return e;
        }
        if (n.children.size() == 4 && op == "[") {         // index
            auto e = Expr::make(Expr::INDEX, "[]", ::Elica::Core::Position());
            e->base  = toExpr(*n.children[0], ctx);
            e->index = toExpr(*n.children[2], ctx);
            return e;
        }
        if (n.children.size() == 4 && op == "?") {          // postfix ? . id
            auto e = Expr::make(Expr::MEMBER, "?.", ::Elica::Core::Position());
            e->base      = toExpr(*n.children[0], ctx);
            e->isSafeNav = true;
            e->members.push_back(leafText(*n.children[3], ctx));
            return e;
        }
        if (n.children.size() == 3 && (op == "." || op == "->" || op == "::")) {
            auto e = Expr::make(Expr::MEMBER, op, ::Elica::Core::Position());
            e->base = toExpr(*n.children[0], ctx);
            e->isArrow = (op == "->");
            e->members.push_back(leafText(*n.children[2], ctx));
            return e;
        }
        if (n.children.size() == 2 && (op == "++" || op == "--")) {
            auto e = Expr::make(Expr::INC_DEC, op, ::Elica::Core::Position());
            e->lhs = toExpr(*n.children[0], ctx);
            e->isPrefix = false;
            return e;
        }
        if (n.children.size() == 7) {
            auto e = Expr::make(Expr::CALL, "call", ::Elica::Core::Position());
            auto callee = toExpr(*n.children[0], ctx);
            if (callee->kind == Expr::IDENT) {
                std::string targs = collectTemplateArgs(*n.children[2], ctx);
                callee->text = callee->text + "<" + targs + ">";
            } else if (callee->kind == Expr::MEMBER && !callee->members.empty()) {
                std::string targs = collectTemplateArgs(*n.children[2], ctx);
                callee->members.back() += "<" + targs + ">";
            }
            e->callee = callee;
            e->args = toArgs(*n.children[5], ctx);
            return e;
        }
        return toExpr(*n.children[0], ctx);
    }
    if (s == "primary") {
        if (n.children.size() == 3) return toExpr(*n.children[1], ctx);   // ( expr )
        
        // ::id_path — absolute scope resolution in C/C++ (e.g. ::std::string)
            if (n.children.size() == 2 && n.children[0]->symbol == "::") {
            std::string path = idPathText(*n.children[1], ctx);
            return Expr::make(Expr::IDENT, "::" + path, ::Elica::Core::Position());
        }
        
        // .id_path — relative path in Ely (e.g. .str, .__YS.ystr)
        if (n.children.size() == 2 && n.children[0]->symbol == ".") {
            std::string path = idPathText(*n.children[1], ctx);
            return Expr::make(Expr::IDENT, "." + path, ::Elica::Core::Position());
        }
        
        if (n.children.size() == 7 && n.children[1]->symbol == "<") {
            // cast like static_cast<int>(x)
            auto e = Expr::make(Expr::CALL, "cast", ::Elica::Core::Position());
            e->callee = Expr::make(Expr::IDENT, leafText(*n.children[0], ctx), ::Elica::Core::Position());
            e->target = std::make_shared<Expr>();
            e->target->kind = Expr::RAW;
            e->target->text = toType(*n.children[2], ctx).toString();
            e->args.push_back(toExpr(*n.children[5], ctx));
            return e;
        }
        return toExpr(*n.children[0], ctx);
    }
    if (s == "lambda_arrow" || s == "lambda_single") {
        auto e = Expr::make(Expr::LAMBDA, "<lambda>", firstPos(n, ctx));
        if (s == "lambda_single") {
            const ParseNode *idNode = ctx.child(n, 0);
            e->lambdaParams.emplace_back(TypeRef{}, idNode ? leafText(*idNode, ctx) : std::string{});
            const ParseNode *body = ctx.child(n, 3);
            if (body) {
                const ParseNode *real = body->children.empty() ? body : body->children[0].get();
                if (real && real->symbol == "block") {
                    e->lambdaBody = wrapBlock(toStmts(*real, ctx));
                } else if (real) {
                    e->lambdaExpr = toExpr(*real, ctx);
                    e->lambdaExprBody = true;
                }
            }
            return e;
        }
        const ParseNode *params = ctx.child(n, 1);
        if (params && !params->children.empty()) {
            std::function<void(const ParseNode &)> walk = [&](const ParseNode &node) {
                if (node.symbol == "lambda_param") {
                    const ParseNode *a = ctx.child(node, 0);
                    const ParseNode *b = ctx.child(node, 1);
                    const ParseNode *c = ctx.child(node, 2);
                    if (c && b && b->symbol == ":") {
                        // `x: Type` (TS-like annotation)
                        e->lambdaParams.emplace_back(toType(*c, ctx), a ? leafText(*a, ctx) : std::string{});
                    } else if (a && a->symbol == "type" && b) {
                        // `Type x` (Elya/Go-like)
                        e->lambdaParams.emplace_back(toType(*a, ctx), leafText(*b, ctx));
                    } else if (a) {
                        e->lambdaParams.emplace_back(TypeRef{}, leafText(*a, ctx));
                    }
                    return;
                }
                for (const auto &ch : node.children) if (ch) walk(*ch);
            };
            walk(*params);
        }
        const ParseNode *body = ctx.child(n, 5);
        if (body) {
            const ParseNode *real = body->children.empty() ? body : body->children[0].get();
            if (real && real->symbol == "block") {
                e->lambdaBody = wrapBlock(toStmts(*real, ctx));
            } else if (real) {
                e->lambdaExpr = toExpr(*real, ctx);
                e->lambdaExprBody = true;
            }
        }
        return e;
    }
    if (s == "lambda_expr") {                 // [caps](params) -> ret { block }
        auto e = Expr::make(Expr::RAW, "<lambda>", ::Elica::Core::Position());
        return e;
    }
    // args / args_list handled by toArgs
    return makeLeaf(Expr::IDENT, n, ctx);
}

ExprPtr toDictInit(const ParseNode &n, const Ctx &ctx) {
    auto e = Expr::make(Expr::DICT_LIT, "{}", ::Elica::Core::Position());
    if (n.children.size() < 2) return e;
    const ParseNode &items = *n.children[1];
    auto walk = [&](auto &&self, const ParseNode &node) -> void {
        if (node.symbol == "dict_item") {
            if (node.children.size() >= 3) {
                e->dictItems.emplace_back(
                    toExpr(*ctx.expect(node, 0), ctx),
                    toExpr(*ctx.expect(node, 2), ctx));
            }
            return;
        }
        if (node.symbol == "dict_items") {
            if (node.children.size() == 3) {
                self(self, *node.children[0]);
                self(self, *node.children[2]);
            } else if (!node.children.empty()) {
                self(self, *node.children[0]);
            }
            return;
        }
        for (const auto &ch : node.children) self(self, *ch);
    };
    walk(walk, items);
    return e;
}

ExprPtr toArrayInit(const ParseNode &n, const Ctx &ctx) {
    auto e = Expr::make(Expr::ARRAY_LIT, "[]", ::Elica::Core::Position());
    if (n.children.size() < 2) return e;
    const ParseNode &items = *n.children[1];
    auto walk = [&](auto &&self, const ParseNode &node) -> void {
        if (node.children.empty()) return;
        if (node.children.size() == 3) {
            self(self, *node.children[0]);
            e->arrayItems.push_back(toExpr(*node.children[2], ctx));
            return;
        }
        if (node.children.size() == 1) {
            e->arrayItems.push_back(toExpr(*node.children[0], ctx));
            return;
        }
        self(self, *node.children[0]);
    };
    walk(walk, items);
    return e;
}

// ---------------------------------------------------------------------------
// Statements
// ---------------------------------------------------------------------------

std::vector<StmtPtr> toStmts(const ParseNode &n, const Ctx &ctx);

StmtPtr makeStmt(Stmt::Kind k, const ParseNode &n) {
    auto s = std::make_shared<Stmt>();
    s->kind = k;
    return s;
}

StmtPtr wrapBlock(std::vector<StmtPtr> &&list) {
    if (list.size() == 1) return list[0];
    auto b = std::make_shared<Stmt>();
    b->kind = Stmt::BLOCK;
    b->body = std::move(list);
    return b;
}

struct Declarator {
    TypeRef type;
    std::string name;
    ExprPtr init;
    bool hasArr = false;
};

// extracts (type, declarators..) from a var_decl / c_field parse node
std::vector<Declarator> parseVarDecl(const ParseNode &n, const Ctx &ctx) {
    // var_decl -> type init_declarator decl_rest ';'
    std::vector<Declarator> out;
    TypeRef base = toType(*ctx.expect(n, 0), ctx);

    auto parseDeclarator = [&](const ParseNode &d) {
        // init_declarator -> ptrs id arr_suffix init_part
        Declarator dl;
        dl.type = base;
        const ParseNode *ptrs = ctx.child(d, 0);
        if (ptrs) {
            for (const auto &child : ptrs->children) {
                if (child->symbol == "*") dl.type.pointerDepth++;
                else if (child->symbol == "&") dl.type.isReference = true;
            }
        }
        const ParseNode *idNode = ctx.child(d, 1);
        dl.name = idNode ? leafText(*idNode, ctx) : "?";
        const ParseNode *arr = ctx.child(d, 2);
        if (arr && !arr->children.empty()) dl.hasArr = true;
        const ParseNode *init = ctx.child(d, 3);
        if (init && !init->children.empty()) {
            if (init->children[0]->symbol == "=") {
                dl.init = toExpr(*init->children[1], ctx);
            } else { // '(' args ')' — call-style init (C++)
                auto call = Expr::make(Expr::CALL, "call", ::Elica::Core::Position());
                call->callee = Expr::make(Expr::IDENT, dl.name, ::Elica::Core::Position());
                call->args = toArgs(*init->children[1], ctx);
                dl.init = call;
            }
        }
        out.push_back(std::move(dl));
    };

    parseDeclarator(*ctx.expect(n, 1));
    const ParseNode *rest = ctx.child(n, 2);
    if (rest) {
        for (const auto &ch : rest->children) {
            if (ch->symbol == "init_declarator") parseDeclarator(*ch);
        }
    }
    return out;
}

bool isTypeOf(const TypeRef &t, const std::string &base) {
    if (t.words.empty()) return false;
    const std::string &w = t.words[0];
    if (w == base) return true;
    return w.size() > base.size() + 1
        && w.compare(0, base.size(), base) == 0
        && w[base.size()] == '<';
}

TypeRef resolveDefault(TypeRef t, const std::string &base) {
    if (!t.words.empty() && t.words[0] == base)
        t.words[0] = base + "<any>";
    return t;
}

TypeRef extractTemplateArg(const TypeRef &t, const std::string &base) {
    if (t.words.empty()) return {};
    const std::string &w = t.words[0];
    if (w.size() <= base.size() + 2) return {};
    if (w.compare(0, base.size(), base) != 0) return {};
    if (w[base.size()] != '<') return {};
    if (w.back() != '>') return {};
    TypeRef r;
    r.words.push_back(w.substr(base.size() + 1, w.size() - base.size() - 2));
    return r;
}

std::string inferLiteralType(const ExprPtr &e) {
    if (!e) return "any";
    switch (e->kind) {
        case Expr::INT_LIT:   return "int";
        case Expr::FLT_LIT:   return "flt";
        case Expr::STR_LIT:   return "str";
        case Expr::CHAR_LIT:  return "char";
        case Expr::BOOL_LIT:  return "bool";
        case Expr::INTERP_STR: return "str";
        default: return "any";
    }
}

std::string inferCollectionElemType(const std::vector<ExprPtr> &vals) {
    std::string t;
    for (const auto &v : vals) {
        std::string vt = inferLiteralType(v);
        if (vt == "any") return "any";
        if (t.empty()) t = vt;
        else if (t != vt) return "any";
    }
    return t.empty() ? "any" : t;
}

ExprPtr prepareDictInit(ExprPtr lit) {
    if (!lit) return lit;
    lit->isInitList = true;
    for (auto &[k, v] : lit->dictItems) {
        if (!k) continue;
        if (k->kind == Expr::IDENT) {
            auto ks = Expr::make(Expr::STR_LIT, k->text, k->pos);
            ks->origin = k->origin;
            k = ks;
        }
    }
    return lit;
}

ExprPtr prepareArrayInit(ExprPtr lit) {
    if (lit) lit->isInitList = true;
    return lit;
}

TypeRef typedCollection(TypeRef t, const std::string &base,
                        const std::string &elemInferred) {
    if (t.words.empty()) return t;
    if (t.words[0] == base) {
        t.words[0] = base + "<" + (elemInferred.empty() ? "any" : elemInferred) + ">";
    }
    return t;
}

void emitAssignExpand(
    std::vector<StmtPtr> &out,
    ExprPtr target,
    ExprPtr value,
    const TypeRef &declaredType)
{
    auto makeAssign = [&](ExprPtr t, ExprPtr v) {
        auto a = Expr::make(Expr::ASSIGN, "=", ::Elica::Core::Position());
        a->target = t;
        a->value = v;
        auto s = std::make_shared<Stmt>();
        s->kind = Stmt::EXPR_STMT;
        s->expr = a;
        out.push_back(s);
    };

    TypeRef eff = declaredType;
    if (eff.words.empty() || eff.words[0] == "any") {
        if (value && value->kind == Expr::DICT_LIT)  eff.words = {"dict<any>"};
        else if (value && value->kind == Expr::ARRAY_LIT) eff.words = {"arr<any>"};
    }

    // ---- dict literal -> C++ init-list `{{"key", value}, ...}` ----
    if (value && value->kind == Expr::DICT_LIT && isTypeOf(eff, "dict")) {
        makeAssign(target, prepareDictInit(value));
        return;
    }

    // ---- arr literal -> C++ init-list `{v1, v2, ...}` ----
    if (value && value->kind == Expr::ARRAY_LIT && isTypeOf(eff, "arr")) {
        makeAssign(target, prepareArrayInit(value));
        return;
    }

    makeAssign(target, value);
}

std::vector<StmtPtr> lowerTopInit(
    const std::string &name,
    const TypeRef &type,
    const ExprPtr &init)
{
    std::vector<StmtPtr> out;
    auto target = Expr::make(Expr::IDENT, name, ::Elica::Core::Position());
    emitAssignExpand(out, target, init, type);
    return out;
}

std::vector<StmtPtr> toStmtsImpl(const ParseNode &n, const Ctx &ctx);
std::vector<DeclPtr> toDecls(const ParseNode &n, const Ctx &ctx);

std::vector<StmtPtr> toStmts(const ParseNode &n, const Ctx &ctx) {
    auto v = toStmtsImpl(n, ctx);
    for (auto &s : v) if (s) stampStmt(*s, n, ctx);
    return v;
}

std::vector<StmtPtr> toStmtsImpl(const ParseNode &n, const Ctx &ctx) {
    const std::string &s = n.symbol;
    if (s == "stmt") return toStmts(*ctx.expect(n, 0), ctx);

    if (s == "ely_class_decl" || s == "struct_decl" || s == "ely_enum_decl") {
        std::vector<StmtPtr> out;
        for (auto &d : toDecls(n, ctx)) {
            if (!d) continue;
            auto st = makeStmt(Stmt::DECL, n);
            st->decl = d;
            out.push_back(st);
        }
        return out;
    }

    if (s == "expr_stmt") {
        auto st = makeStmt(Stmt::EXPR_STMT, n);
        st->expr = toExpr(*ctx.expect(n, 0), ctx);
        // Earley may prefer the expression derivation of `Box<Cat> value = ...`
        // as `((Box < Cat) > value) = ...`. Recover declaration form.
        if (st->expr) {
            auto typeName = [&](const Expr &e, auto &&self) -> std::string {
                if (e.kind == Expr::IDENT) return e.text;
                if (e.kind == Expr::MEMBER && e.base && !e.members.empty())
                    return self(*e.base, self) + "::" + e.members.front();
                return {};
            };
            auto makeGenericVar = [&](const Expr &gt, ExprPtr init) -> StmtPtr {
                auto opOf = [](const Expr &e) { return e.op.empty() ? e.text : e.op; };
                if (gt.kind != Expr::BINARY || opOf(gt) != ">" || !gt.lhs || !gt.rhs ||
                    gt.rhs->kind != Expr::IDENT) return nullptr;
                const Expr &lt = *gt.lhs;
                if (lt.kind != Expr::BINARY || opOf(lt) != "<" || !lt.lhs || !lt.rhs)
                    return nullptr;
                const std::string base = typeName(*lt.lhs, typeName);
                const std::string arg = typeName(*lt.rhs, typeName);
                if (base.empty() || arg.empty()) return nullptr;
                auto v = makeStmt(Stmt::VAR_DECL, n);
                v->type.words.push_back(base + "<" + arg + ">");
                v->name = gt.rhs->text;
                v->initExpr = init;
                return v;
            };
            if (st->expr->kind == Expr::ASSIGN && st->expr->target && st->expr->value) {
                if (auto v = makeGenericVar(*st->expr->target, st->expr->value))
                    return {v};
            } else if (auto v = makeGenericVar(*st->expr, nullptr)) {
                return {v};
            }
        }
        if (st->expr && st->expr->kind == Expr::ASSIGN && st->expr->value) {
            if (st->expr->value->kind == Expr::DICT_LIT)
                st->expr->value = prepareDictInit(st->expr->value);
            else if (st->expr->value->kind == Expr::ARRAY_LIT)
                st->expr->value = prepareArrayInit(st->expr->value);
        }
        return {st};
    }
    if (s == "block") {
        auto st = makeStmt(Stmt::BLOCK, n);
        st->body = toStmts(*ctx.expect(n, 1), ctx);   // stmt_list
        if (n.children.size() >= 4) {
            const ParseNode *tailExpr = ctx.child(n, 2);
            if (tailExpr && tailExpr->symbol != "}") {
                auto e = toExpr(*tailExpr, ctx);
                if (e) {
                    auto es = makeStmt(Stmt::EXPR_STMT, *tailExpr);
                    es->expr = e;
                    st->body.push_back(es);
                }
            }
        }
        return {st};
    }
    if (s == "stmt_list") {
        std::vector<StmtPtr> out;
        if (n.children.size() >= 2) {
            auto prev = toStmts(*n.children[0], ctx);
            auto tail = toStmts(*n.children[1], ctx);
            out.reserve(prev.size() + tail.size());
            out.insert(out.end(), prev.begin(), prev.end());
            out.insert(out.end(), tail.begin(), tail.end());
        }
        return out;
    }
    if (s == "loc_var_decl") {
        const std::string loc = leafText(*ctx.expect(n, 0), ctx);
        auto v = toStmts(*ctx.expect(n, 1), ctx);
        for (auto &st : v) if (st && st->kind == Stmt::VAR_DECL) st->storage = loc;
        return v;
    }
    if (s == "var_decl") {
        std::vector<StmtPtr> out;

        auto isTypeOf = [](const TypeRef &t, const std::string &base) {
            if (t.words.empty()) return false;
            const std::string &w = t.words[0];
            if (w == base) return true;
            return w.size() > base.size() + 1
                && w.compare(0, base.size(), base) == 0
                && w[base.size()] == '<';
        };
        auto resolveDefault = [](TypeRef t, const std::string &base) {
            if (!t.words.empty() && t.words[0] == base)
                t.words[0] = base + "<any>";
            return t;
        };

        for (auto &d : parseVarDecl(n, ctx)) {
            const bool plainPtr = (d.type.pointerDepth == 0 && !d.type.isReference);

            // ---- dict d = {"k": v, ...}  ->  dict<T> d = {{"k", v}, ...};
            if (plainPtr && d.init && d.init->kind == Expr::DICT_LIT
                && isTypeOf(d.type, "dict")) {
                std::vector<ExprPtr> vals;
                for (const auto &[k, v] : d.init->dictItems) {
                    (void)k;
                    vals.push_back(v);
                }
                TypeRef t = typedCollection(d.type, "dict",
                                            inferCollectionElemType(vals));
                auto declStmt = makeStmt(Stmt::VAR_DECL, n);
                declStmt->type = t;
                declStmt->name = d.name;
                declStmt->initExpr = prepareDictInit(d.init);
                out.push_back(declStmt);
                continue;
            }

            // ---- arr a = [x, y]  ->  arr<T> a = {x, y};
            if (plainPtr && d.init && d.init->kind == Expr::ARRAY_LIT
                && isTypeOf(d.type, "arr")) {
                TypeRef t = typedCollection(d.type, "arr",
                                            inferCollectionElemType(d.init->arrayItems));
                auto declStmt = makeStmt(Stmt::VAR_DECL, n);
                declStmt->type = t;
                declStmt->name = d.name;
                declStmt->initExpr = prepareArrayInit(d.init);
                out.push_back(declStmt);
                continue;
            }

            // ---- обычное объявление
            auto st = makeStmt(Stmt::VAR_DECL, n);
            st->type = d.type;
            st->name = d.name;
            st->initExpr = d.init;
            out.push_back(st);
        }
        return out;
    }
    if (s == "if_stmt") {
        auto st = makeStmt(Stmt::IF, n);
        st->cond = toExpr(*ctx.expect(n, 2), ctx);
        st->thenBranch = wrapBlock(toStmts(*ctx.expect(n, 4), ctx));
        if (n.children.size() == 7) st->elseBranch = wrapBlock(toStmts(*ctx.expect(n, 6), ctx));
        return {st};
    }
    if (s == "while_stmt") {
        auto st = makeStmt(Stmt::WHILE, n);
        st->cond = toExpr(*ctx.expect(n, 2), ctx);
        st->body.push_back(wrapBlock(toStmts(*ctx.expect(n, 4), ctx)));
        return {st};
    }
    if (s == "do_stmt") {                     // do stmt while ( expr ) ;
        auto st = makeStmt(Stmt::DO, n);
        st->body.push_back(wrapBlock(toStmts(*ctx.expect(n, 1), ctx)));
        st->cond = toExpr(*ctx.expect(n, 4), ctx);
        return {st};
    }
    if (s == "switch_stmt") {                 // switch ( expr ) stmt
        auto st = makeStmt(Stmt::SWITCH, n);
        st->cond = toExpr(*ctx.expect(n, 2), ctx);
        st->body.push_back(wrapBlock(toStmts(*ctx.expect(n, 4), ctx)));
        return {st};
    }
    if (s == "case_label") {                  // case expr : stmt | default : stmt
        auto st = makeStmt(Stmt::LABEL, n);
        if (n.children[0]->symbol == "default") st->label = "default";
        else st->label = "case:";
        auto tail = toStmts(*ctx.expect(n, n.children.size() - 1), ctx);
        st->body = tail;
        return {st};
    }
    if (s == "goto_stmt") {
        auto st = makeStmt(Stmt::GOTO, n);
        st->label = leafText(*ctx.expect(n, 1), ctx);
        return {st};
    }
    if (s == "label_stmt") {                  // id : stmt
        auto st = makeStmt(Stmt::LABEL, n);
        st->label = leafText(*ctx.expect(n, 0), ctx);
        st->body = toStmts(*ctx.expect(n, 2), ctx);
        return {st};
    }
    if (s == "try_stmt") {                    // try block catch_clause_list
        auto st = makeStmt(Stmt::BLOCK, n);
        st->body.push_back(wrapBlock(toStmts(*ctx.expect(n, 1), ctx)));
        // catch clauses: flatten into the same block-like list
        const ParseNode *catches = ctx.child(n, 2);
        if (catches) {
            std::vector<StmtPtr> extra;
            auto collectCatches = [&](auto &&self, const ParseNode &node) -> void {
                if (node.children.empty()) return;
                if (node.children.size() == 1) return;     // single catch -> handled by caller pattern below
                if (node.symbol == "catch_clause_list") {
                    if (node.children.size() == 2) { self(self, *node.children[1]); }
                    self(self, *node.children[0]);
                    return;
                }
                if (node.symbol == "catch_clause") {
                    auto st2 = makeStmt(Stmt::BLOCK, node);
                    const ParseNode *param = ctx.child(node, 3);
                    st2->name = (node.children[1]->symbol == "(") ? "" : "";
                    const ParseNode *bodyNode = ctx.child(node, 4);
                    if (bodyNode) st2->body = toStmts(*bodyNode, ctx);
                    extra.push_back(st2);
                }
            };
            collectCatches(collectCatches, *catches);
            st->body.insert(st->body.end(), extra.begin(), extra.end());
        }
        return {st};
    }
    if (s == "raise_stmt") {
        auto st = makeStmt(Stmt::RAISE, n);
        const ParseNode *eo = ctx.child(n, 1);
        if (eo && !eo->children.empty()) st->expr = toExpr(*eo->children[0], ctx);
        return {st};
    }
    if (s == "for_in_stmt") {
        auto st = makeStmt(Stmt::FOR_IN, n);
        st->type = toType(*ctx.expect(n, 2), ctx);
        st->name = leafText(*ctx.expect(n, 3), ctx);
        st->expr = toExpr  (*ctx.expect(n, 5), ctx);
        st->body.push_back(wrapBlock(toStmts(*ctx.expect(n, 7), ctx)));
        return {st};
    }
    if (s == "for_stmt") {
        auto st = makeStmt(Stmt::FOR, n);
        // for ( for_init expr_opt ; expr_opt ) stmt
        const ParseNode *initNode = ctx.child(n, 2);
        if (initNode && !initNode->children.empty()) {
            const ParseNode *inner = initNode->children[0].get();
            if (inner->symbol == "var_decl") {
                auto decls = toStmts(*inner, ctx);
                if (!decls.empty()) st->init = decls[0];
            } else if (inner->symbol == "expr") {
                st->init = makeStmt(Stmt::EXPR_STMT, n);
                st->init->expr = toExpr(*inner, ctx);
            }
        }
        const ParseNode *condNode = ctx.child(n, 3);
        if (condNode && !condNode->children.empty()) st->cond = toExpr(*condNode->children[0], ctx);
        const ParseNode *incrNode = ctx.child(n, 5);
        if (incrNode && !incrNode->children.empty()) {
            st->incr = makeStmt(Stmt::EXPR_STMT, n);
            st->incr->expr = toExpr(*incrNode->children[0], ctx);
        }
        st->body.push_back(wrapBlock(toStmts(*ctx.expect(n, 7), ctx)));
        return {st};
    }
    if (s == "return_stmt") {
        auto st = makeStmt(Stmt::RETURN, n);
        const ParseNode *eo = ctx.child(n, 1);
        if (eo && !eo->children.empty()) st->expr = toExpr(*eo->children[0], ctx);
        if (st->expr && st->expr->kind == Expr::DICT_LIT)
            st->expr = prepareDictInit(st->expr);
        else if (st->expr && st->expr->kind == Expr::ARRAY_LIT)
            st->expr = prepareArrayInit(st->expr);
        return {st};
    }
    if (s == "break_stmt")    return {makeStmt(Stmt::BREAK, n)};
    if (s == "continue_stmt") return {makeStmt(Stmt::CONTINUE, n)};
    if (s == "empty_stmt")    return {makeStmt(Stmt::EMPTY, n)};
    if (s == "cpp_code") {
        auto st = makeStmt(Stmt::NATIVE_CODE, n);
        const std::string full = leafText(n, ctx);
        st->nativeLang = (full.rfind("<cppCode>", 0) == 0) ? "cpp" : "c";
        st->nativeCode = full;
        return {st};
    }
    return {};
}

// ---------------------------------------------------------------------------
// Declarations
// ---------------------------------------------------------------------------

std::vector<DeclPtr> toDecls(const ParseNode &n, const Ctx &ctx);

std::vector<std::string> collectMods(const ParseNode &n, const Ctx &ctx) {
    std::vector<std::string> out;
    auto walk = [&](auto &&self, const ParseNode &node) -> void {
        if (node.children.empty()) return;
        if (node.symbol == "ely_mod" || node.symbol == "c_mod"
            || node.symbol == "cpp_mod" || node.symbol == "cv") {
            out.push_back(terminalLeafText(node, ctx));
            return;
        }
        for (const auto &ch : node.children) self(self, *ch);
    };
    walk(walk, n);
    return out;
}

std::vector<std::pair<TypeRef, std::string>> toParams(const ParseNode &n, const Ctx &ctx,
                                                      std::vector<ExprPtr> &defaults,
                                                      bool *isVariadic = nullptr) {
    std::vector<std::pair<TypeRef, std::string>> out;
    auto walkList = [&](auto &&self, const ParseNode &node) -> void {
        if (node.children.empty()) return;
        if (node.children.size() == 1) { self(self, *node.children[0]); return; }
        if (node.children.size() == 3) {
            self(self, *node.children[0]);
            self(self, *node.children[2]);
            return;
        }
    };
    // param_list -> ε | param | param_list ',' param ; c_param_list similar
    auto addParam = [&](const ParseNode &p) {
        // Variadic parameter: `args ...T` (Go) or `T ...args` (C++).
        if (p.children.size() >= 3) {
            const ParseNode *ell = ctx.child(p, 1);
            if (ell && ell->symbol == "...") {
                const ParseNode *first = ctx.child(p, 0);
                const ParseNode *second = ctx.child(p, 2);
                auto isTypeNode = [](const ParseNode *n) {
                    return n && (n->symbol == "type" || n->symbol == "type_word" ||
                                 n->symbol == "type_tail" || n->symbol == "id_path");
                };
                auto nodeText = [&](const ParseNode *n) -> std::string {
                    if (!n) return {};
                    if (n->symbol == "id") return leafText(*n, ctx);
                    if (isTypeNode(n)) return toType(*n, ctx).toString();
                    return leafText(*n, ctx);
                };
                const std::string firstText = nodeText(first);
                const std::string secondText = nodeText(second);
                auto typeLike = [](const std::string &s) {
                    if (s.empty()) return false;
                    if (std::isupper(static_cast<unsigned char>(s.front()))) return true;
                    static const std::set<std::string> types = {
                        "any", "str", "int", "uint", "short", "ushort", "more", "umore",
                        "flt", "double", "noised", "byte", "ubyte", "char", "bool", "void",
                        "sentinel", "atom", "arr", "dict", "Ptr", "auto", "sizeT"
                    };
                    return types.count(s) != 0;
                };
                TypeRef t;
                std::string name;
                bool reverse = isTypeNode(first) && !isTypeNode(second);
                // The parser may resolve `Args ...args` through the Go rule
                // because `Args` is also a valid id_path. Disambiguate by
                // type-like name: `Args` (type) + `args` (variable) is reverse.
                if (!reverse && isTypeNode(second) && typeLike(firstText) && !typeLike(secondText))
                    reverse = true;
                if (reverse) {
                    if (isTypeNode(first)) t = toType(*first, ctx);
                    else { t.words.push_back(firstText); }
                    name = secondText;
                } else {
                    name = firstText;
                    if (isTypeNode(second)) t = toType(*second, ctx);
                    else { t.words.push_back(secondText); }
                }
                out.emplace_back(t, name);
                defaults.push_back(nullptr);
                if (isVariadic) *isVariadic = true;
                return;
            }
        }
        // param -> type id | type id '=' expr | type | type init_declarator
        TypeRef t = toType(*ctx.expect(p, 0), ctx);
        std::string name;
        ExprPtr def;
        const ParseNode *rest = ctx.child(p, 1);
        if (rest) {
            if (rest->symbol == "id") name = leafText(*rest, ctx);
            else if (rest->symbol == "init_declarator") {
                // take id from declarator, propagate ptrs
                const ParseNode *idNode = ctx.child(*rest, 1);
                if (idNode) name = leafText(*idNode, ctx);
                const ParseNode *ptrs = ctx.child(*rest, 0);
                if (ptrs) for (const auto &ch : ptrs->children) {
                    if (ch->symbol == "*") t.pointerDepth++;
                    else if (ch->symbol == "&") t.isReference = true;
                }
                const ParseNode *init = ctx.child(*rest, 3);
                if (init && !init->children.empty()
                    && init->children[0]->symbol == "=") def = toExpr(*init->children[1], ctx);
            }
        }
        if (p.children.size() == 4) {            // type id = expr
            def = toExpr(*ctx.expect(p, 3), ctx);
        }
        out.emplace_back(t, name);
        defaults.push_back(def);
    };

    if (n.children.empty()) return out;
    if (n.children[0]->symbol == "void") return out;
    // walk the comma-list
    auto collect = [&](auto &&self, const ParseNode &node) -> void {
        if (node.symbol == "c_param" || node.symbol == "param") { addParam(node); return; }
        if (node.children.empty()) return;
        if (node.children.size() == 1) { self(self, *node.children[0]); return; }
        if (node.children.size() == 3) {
            self(self, *node.children[0]);
            self(self, *node.children[2]);
            return;
        }
    };
    collect(collect, n);
    return out;
}

std::vector<DeclPtr> toDeclsImpl(const ParseNode &n, const Ctx &ctx);

std::vector<DeclPtr> toDecls(const ParseNode &n, const Ctx &ctx) {
    auto v = toDeclsImpl(n, ctx);
    for (auto &d : v) if (d) stampDecl(*d, n, ctx);
    return v;
}

std::vector<DeclPtr> toDeclsImpl(const ParseNode &n, const Ctx &ctx) {
    std::vector<DeclPtr> out;
    const std::string &s = n.symbol;

    // ---- program lists ------------------------------------------------------
    if (s == "ely_top_list" || s == "c_top_list" || s == "cpp_top_list"
        || s == "ely_class_members" || s == "cpp_members" || s == "c_field_list"
        || s == "var_decl_list") {
        if (n.children.size() >= 2) {
            auto prev = toDecls(*n.children[0], ctx);
            auto tail = toDecls(*n.children[1], ctx);
            out.reserve(prev.size() + tail.size());
            out.insert(out.end(), prev.begin(), prev.end());
            out.insert(out.end(), tail.begin(), tail.end());
        }
        return out;
    }
    if (s == "ely_top" || s == "c_top" || s == "cpp_top"
        || s == "ely_class_member" || s == "cpp_member") {
        return toDecls(*ctx.expect(n, 0), ctx);
    }
    if (s == "access_spec") return {};   // public:/private:/protected: — no node for now

    // ---- top-level native block (parsed later by Clang) --------------------
    if (s == "cpp_code") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::NATIVE_BLOCK;
        const std::string full = leafText(n, ctx);
        d->nativeLang = (full.rfind("<cppCode>", 0) == 0) ? "cpp" : "c";
        d->nativeCode = full;
        out.push_back(d);
        return out;
    }

    // ---- using --------------------------------------------------------------
    if (s == "using_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::USING;
        const ParseNode *t = ctx.child(n, 1);
        if (t) d->modulePath = (t->children.empty()) ? leafText(*t, ctx) : idPathText(*t, ctx);
        out.push_back(d);
        return out;
    }
    if (s == "cpp_using_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::USING;
        if (n.children.size() >= 3 && n.children[1]->symbol == "namespace") {
            d->modulePath = "namespace " + idPathText(*n.children[2], ctx);
        } else if (n.children.size() >= 2 && n.children[0]->symbol == "using") {
            d->modulePath = idPathText(*n.children[1], ctx);
        } else if (n.children.size() >= 4) {
            d->kind = Decl::ALIAS;
            d->name = idPathText(*n.children[1], ctx);
            d->aliasType = toType(*n.children[3], ctx);
        }
        out.push_back(d);
        return out;
    }

    // ---- variables ----------------------------------------------------------
    if (s == "var_decl" || s == "c_field") {
        for (auto &dl : parseVarDecl(n, ctx)) {
            auto d = std::make_shared<Decl>();
            d->kind = Decl::VARIABLE;
            d->name = dl.name;
            d->ret = dl.type;
            d->initExpr = dl.init;
            d->pos = ::Elica::Core::Position();
            if (dl.hasArr) d->ret.words.push_back("[]");
            d->modifiers.push_back("var");
            out.push_back(d);
        }
        return out;
    }
    // P0.1: Ely field declaration `[mods] var_decl` (wait/unwait/...)
    if (s == "ely_var_decl") {
        const ParseNode *mods = ctx.child(n, 0);
        const ParseNode *vd = ctx.child(n, 1);
        std::vector<DeclPtr> result;
        if (vd) result = toDecls(*vd, ctx);
        if (mods) {
            auto modList = collectMods(*mods, ctx);
            for (auto &d : result) {
                d->modifiers.insert(d->modifiers.end(), modList.begin(), modList.end());
            }
        }
        return result;
    }
    if (s == "ely_var_decl_list") {
        if (n.children.size() >= 2) {
            auto prev = toDecls(*n.children[0], ctx);
            auto tail = toDecls(*n.children[1], ctx);
            out.reserve(prev.size() + tail.size());
            out.insert(out.end(), prev.begin(), prev.end());
            out.insert(out.end(), tail.begin(), tail.end());
        }
        return out;
    }

    // ---- functions ----------------------------------------------------------
    if (s == "ely_func_decl" || s == "c_func_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::FUNCTION;
        const bool ely = (s == "ely_func_decl");
        d->isElyFuncStyle = ely;
        d->modifiers = collectMods(*ctx.expect(n, 0), ctx);
        d->ret = toType(*ctx.expect(n, 1), ctx);
        
        const bool hasFuncKw = ely && ctx.child(n, 2) && ctx.child(n, 2)->symbol == "func";
        size_t nameIdx = ely ? (hasFuncKw ? 3 : 2) : 2;
        size_t paramsIdx = ely ? (hasFuncKw ? 6 : 5) : 4;  // сдвинуто из-за ely_template_params
        
        const ParseNode *nameNode = ctx.expect(n, nameIdx);
        d->name = leafText(*nameNode, ctx);
        
        // Extract template params for Ely
        if (ely) {
            const ParseNode *tpl = ctx.child(n, hasFuncKw ? 4 : 3);  // ely_template_params
            if (tpl && !tpl->children.empty()) {
                collectTemplateParamNames(*tpl, ctx, d->templateParams);
            }
        }
        
        const ParseNode *pl = ctx.child(n, paramsIdx);
        if (pl) {
            std::vector<ExprPtr> defaults;
            d->params = toParams(*pl, ctx, defaults, &d->variadic);
            d->defaultArgs = std::move(defaults);
        }
        if (d->variadic && !d->params.empty()) {
            // Ely-idiomatic implicit pack: `Args ...args` (without an explicit
            // `<Args...>` list) declares the `Args...` template pack itself.
            // Concrete types stay concrete and are rejected by semantics
            // (`args ...any` must be an error).
            const std::string vt = d->params.back().first.toString();
            static const std::set<std::string> concrete = {
                "any", "str", "int", "uint", "short", "ushort", "more", "umore",
                "flt", "double", "noised", "byte", "ubyte", "char", "bool", "void",
                "sentinel", "atom", "arr", "dict", "Ptr", "auto", "sizeT"
            };
            if (!vt.empty() && vt.find('<') == std::string::npos && vt.find('.') == std::string::npos &&
                vt.find(':') == std::string::npos && !concrete.count(vt)) {
                bool found = false;
                for (auto &tp : d->templateParams) {
                    const std::string base = (tp.size() > 3 && tp.compare(tp.size() - 3, 3, "...") == 0)
                        ? tp.substr(0, tp.size() - 3) : tp;
                    if (base == vt) {
                        found = true;
                        if (tp.size() <= 3 || tp.compare(tp.size() - 3, 3, "...") != 0) tp += "...";
                        break;
                    }
                }
                if (!found) d->templateParams.push_back(vt + "...");
            }
        }
        const ParseNode *bodyNode = nullptr;
        for (const auto &ch : n.children) {
            if (ch && ch->symbol == "block") { bodyNode = ch.get(); break; }
        }
        if (ely) {
            // trailing `const` qualifier on an Ely method
            for (size_t i = 8; i < n.children.size(); ++i) {
                if (n.children[i] && n.children[i]->symbol == "const") {
                    d->modifiers.push_back("const");
                    break;
                }
            }
        }
        if (bodyNode) d->body = wrapBlock(toStmts(*bodyNode, ctx));
        out.push_back(d);
        return out;
    }
    if (s == "cpp_func_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::FUNCTION;
        d->modifiers = collectMods(*ctx.expect(n, 0), ctx);
        const std::string &second = ctx.expect(n, 1)->symbol;
        const ParseNode *pl = nullptr;

        if (second == "~") {                        // destructor
            d->isDtor = true;
            d->name = leafText(*ctx.expect(n, 2), ctx);
        } else if (second == "operator") {          // operator overload (no return type)
            d->isOperator = true;
            d->operatorString = opSymText(*ctx.expect(n, 2), ctx);   // op_sym
            pl = ctx.child(n, 4);
        } else if (second == "type") {              // regular function or operator overload
            const ParseNode *third = ctx.child(n, 2);
            if (third && third->symbol == "operator") {
                // `ret operator op_sym ( params ) cv block`
                d->isOperator = true;
                d->ret = toType(*ctx.expect(n, 1), ctx);
                d->operatorString = opSymText(*ctx.expect(n, 3), ctx);   // op_sym
                pl = ctx.child(n, 5);
            } else {
                d->ret = toType(*ctx.expect(n, 1), ctx);
                d->name = idPathText(*ctx.expect(n, 2), ctx);
                pl = ctx.child(n, 4);
            }
        } else {                                    // constructor
            d->isCtor = true;
            d->name = leafText(*ctx.expect(n, 1), ctx);
            pl = ctx.child(n, 3);
        }
        if (pl) {
            std::vector<ExprPtr> defaults;
            d->params = toParams(*pl, ctx, defaults);
            d->defaultArgs = std::move(defaults);
        }
        // body: direct `block` child (ely/c) or wrapped in `block_or_semi` (cpp)
        for (const auto &ch : n.children) {
            if (ch->symbol == "block") { d->body = wrapBlock(toStmts(*ch, ctx)); break; }
            if (ch->symbol == "block_or_semi" && !ch->children.empty()
                && ch->children[0]->symbol == "block") {
                d->body = wrapBlock(toStmts(*ch->children[0], ctx));
                break;
            }
        }
        out.push_back(d);
        return out;
    }

    if (s == "ely_fieldop_decl") {              // [mods] Ret fieldop OP ( params ) block
        auto d = std::make_shared<Decl>();
        d->kind = Decl::OPERATOR;
        d->isOperator = true;
        d->isElyFuncStyle = true;
        d->modifiers = collectMods(*ctx.expect(n, 0), ctx);
        d->ret = toType(*ctx.expect(n, 1), ctx);
        d->operatorString = opSymText(*ctx.expect(n, 3), ctx);
        d->name = "fieldop " + d->operatorString;
        const ParseNode *pl = ctx.child(n, 5);
        if (pl) {
            std::vector<ExprPtr> defaults;
            d->params = toParams(*pl, ctx, defaults);
            d->defaultArgs = std::move(defaults);
        }
        const ParseNode *body = ctx.child(n, 7);
        if (body && body->symbol == "block") d->body = wrapBlock(toStmts(*body, ctx));
        out.push_back(d);
        return out;
    }

    // ---- classes / structs --------------------------------------------------
    if (s == "ely_class_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::CLASS;
        d->modifiers = collectMods(*ctx.expect(n, 0), ctx);
        const bool leadingBase = ctx.child(n, 2) && ctx.child(n, 2)->symbol == "class";
        if (leadingBase) {
            const ParseNode *bn = ctx.child(n, 1);
            std::string b = idPathText(*bn, ctx);
            if (!b.empty()) {
                d->bases.push_back(b);
                d->baseAccesses.push_back("public");
                d->baseName = b;
            }
        }
        d->name = leafText(*ctx.expect(n, leadingBase ? 3 : 2), ctx);
        
        // Extract template params
        const ParseNode *tpl = ctx.child(n, leadingBase ? 4 : 3);  // ely_template_params
        if (tpl && !tpl->children.empty()) {
            collectTemplateParamNames(*tpl, ctx, d->templateParams);
        }
        
        // ely_class_bases at index 4 (normal) or 5 (leading base)
        const ParseNode *bases = ctx.child(n, leadingBase ? 5 : 4);
        if (bases && !bases->children.empty()) {
            const ParseNode *bl = ctx.expect(*bases, 1);
            auto collectBases = [&](auto &&self, const ParseNode &node) -> void {
                if (node.symbol == "ely_base_list") {
                    if (node.children.size() == 3) { self(self, *node.children[0]); self(self, *node.children[2]); return; }
                    self(self, *node.children[0]);
                    return;
                }
                if (node.symbol == "ely_base") {
                    const ParseNode *name = node.children.back().get();
                    std::string b = (name->symbol == "id_path") ? idPathText(*name, ctx) : leafText(*name, ctx);
                    std::string access = "public";
                    if (!node.children.empty()) {
                        const std::string a = node.children.front()->symbol;
                        if (a == "public" || a == "protected" || a == "private") access = a;
                    }
                    if (!b.empty()) {
                        d->bases.push_back(b);
                        d->baseAccesses.push_back(access);
                    }
                }
            };
            collectBases(collectBases, *bl);
            if (!d->bases.empty()) d->baseName = d->bases.front();
        }
        
        const ParseNode *members = ctx.child(n, leadingBase ? 7 : 6);  // сдвинуто из-за template params
        if (members) d->members = toDecls(*members, ctx);
        out.push_back(d);
        return out;
    }
    if (s == "struct_decl") {                       // Ely struct (class-like members)
        auto d = std::make_shared<Decl>();
        d->kind = Decl::STRUCT;
        d->isStruct = true;
        d->modifiers = collectMods(*ctx.expect(n, 0), ctx);
        d->name = leafText(*ctx.expect(n, 2), ctx);
        const ParseNode *tpl = ctx.child(n, 3);
        if (tpl && !tpl->children.empty()) {
            collectTemplateParamNames(*tpl, ctx, d->templateParams);
        }
        const ParseNode *bases = ctx.child(n, 4);
        if (bases && !bases->children.empty() && bases->children.size() > 1 && bases->children[1]) {
            const ParseNode *bl = bases->children[1].get();
            auto collectBases = [&](auto &&self, const ParseNode &node) -> void {
                if (node.symbol == "ely_base_list") {
                    if (node.children.size() == 3) {
                        self(self, *node.children[0]);
                        self(self, *node.children[2]);
                        return;
                    }
                    if (!node.children.empty()) self(self, *node.children[0]);
                    return;
                }
                if (node.symbol == "ely_base") {
                    const ParseNode *name = node.children.back().get();
                    std::string b = (name->symbol == "id_path") ? idPathText(*name, ctx)
                                                                 : leafText(*name, ctx);
                    std::string access = "public";
                    if (!node.children.empty()) {
                        const std::string a = node.children.front()->symbol;
                        if (a == "public" || a == "protected" || a == "private") access = a;
                    }
                    if (!b.empty()) {
                        d->bases.push_back(b);
                        d->baseAccesses.push_back(access);
                    }
                }
            };
            collectBases(collectBases, *bl);
            if (!d->bases.empty()) d->baseName = d->bases.front();
        }
        const ParseNode *members = ctx.child(n, 6);
        if (members) d->members = toDecls(*members, ctx);
        out.push_back(d);
        return out;
    }
    if (s == "ely_enum_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::ENUM;
        d->modifiers = collectMods(*ctx.expect(n, 0), ctx);
        d->name = leafText(*ctx.expect(n, 2), ctx);
        const ParseNode *items = ctx.child(n, 4);
        if (items) {
            std::function<void(const ParseNode &)> walk = [&](const ParseNode &node) {
                if (node.symbol == "ely_enum_item") {
                    const ParseNode *idNode = ctx.child(node, 0);
                    if (!idNode) return;
                    d->enumItems.push_back(leafText(*idNode, ctx));
                    if (node.children.size() >= 4 && node.children[1] &&
                        node.children[1]->symbol == "=" && node.children[2]) {
                        d->enumValues.push_back(toExpr(*node.children[2], ctx));
                    } else {
                        d->enumValues.push_back(nullptr);
                    }
                    return;
                }
                for (const auto &ch : node.children) if (ch) walk(*ch);
            };
            walk(*items);
        }
        out.push_back(d);
        return out;
    }
    if (s == "cpp_class_decl" || s == "cpp_struct_decl" || s == "c_struct_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::CLASS;
        d->isStruct = (s != "cpp_class_decl");
        if (s == "cpp_class_decl" || s == "cpp_struct_decl") {
            const ParseNode &head = *ctx.expect(n, 0);      // cpp_class_head
            d->modifiers = collectMods(*ctx.expect(head, 0), ctx);
            const ParseNode *kw = ctx.child(head, 1);
            d->isStruct = (kw && kw->symbol == "struct");
            d->name = leafText(*ctx.expect(head, 2), ctx);
            const ParseNode *bases = ctx.child(head, 3);
            if (bases && !bases->children.empty()) {
                // collect ALL direct bases (base_list -> base_list ',' base | base)
                const ParseNode *bl = ctx.expect(*bases, 1);
                auto collectBases = [&](auto &&self, const ParseNode &node) -> void {
                    if (node.children.empty()) return;
                    if (node.symbol == "base_list") {
                        if (node.children.size() == 3) {       // base_list , base
                            self(self, *node.children[0]);
                            self(self, *node.children[2]);
                            return;
                        }
                        self(self, *node.children[0]);
                        return;
                    }
                    if (node.symbol == "base") {
                        // ['public'|'protected'|'private'|'virtual'] id_path
                        const ParseNode *name = node.children.back().get();
                        std::string b = (name->symbol == "id_path")
                            ? idPathText(*name, ctx)
                            : leafText(*name, ctx);
                        std::string access = d->isStruct ? "public" : "private";
                        for (const auto &ch : node.children) {
                            const std::string a = ch ? ch->symbol : std::string();
                            if (a == "public" || a == "protected" || a == "private")
                                access = a;
                        }
                        if (!b.empty()) {
                            d->bases.push_back(b);
                            d->baseAccesses.push_back(access);
                        }
                    }
                };
                collectBases(collectBases, *bl);
                if (!d->bases.empty()) d->baseName = d->bases.front();   // legacy
            }
            const ParseNode *members = ctx.child(n, 2);
            if (members) d->members = toDecls(*members, ctx);
        } else { // c_struct_decl
            d->name = leafText(*ctx.expect(n, 1), ctx);
            const ParseNode *members = ctx.child(n, 3);
            if (members) d->members = toDecls(*members, ctx);
        }
        out.push_back(d);
        return out;
    }

    // ---- function and classes generic params -------------------------------

    if (s == "ely_template_params") {
        std::vector<std::string> params;    
        if (n.children.size() == 3) {  // < template_param_list >
            const ParseNode &list = *n.children[1];
            auto collect = [&](auto &&self, const ParseNode &node) -> void {
                if (node.children.empty()) return;
                if (node.children.size() == 1) {
                    self(self, *node.children[0]);
                    return;
                }
                if (node.children.size() == 3) {  // list , param
                    self(self, *node.children[0]);
                    self(self, *node.children[2]);
                    return;
                }
                // template_param leaf
                const ParseNode *idNode = ctx.child(node, 0);
                if (idNode && idNode->symbol == "id") {
                    params.push_back(leafText(*idNode, ctx));
                }
            };
            collect(collect, list);
        }
        // Store params in a thread-local or return via out param
        // For now, we'll extract them directly in ely_func_decl/ely_class_decl
        return {};  // placeholder — actual extraction happens inline
    }

    // ---- namespace / enum / typedef / template / extern ---------------------
    if (s == "ely_namespace_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::NAMESPACE;
        if (n.children.size() >= 4 && n.children[2]->symbol == "{") {
            // namespace (id | id_path) { ely_top_list }
            const ParseNode &nameNode = *n.children[1];
            d->name = (nameNode.symbol == "id_path") ? idPathText(nameNode, ctx)
                                                       : leafText(nameNode, ctx);
            const ParseNode *body = ctx.child(n, 3);
            if (body) d->nested = toDecls(*body, ctx);
        } else {
            // namespace id = id_path ;
            d->name = leafText(*ctx.expect(n, 1), ctx);
            d->modulePath = leafText(*ctx.expect(n, 3), ctx);
        }
        out.push_back(d);
        return out;
    }
    if (s == "ely_template_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::TEMPLATE;
        const ParseNode *params = ctx.child(n, 2);          // ely_template_params
        if (params) collectTemplateParamNames(*params, ctx, d->templateParams);
        const ParseNode *inner = ctx.child(n, 4);
        if (inner) d->nested = toDecls(*inner, ctx);
        out.push_back(d);
        return out;
    }
    if (s == "namespace_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::NAMESPACE;
        d->name = leafText(*ctx.expect(n, 1), ctx);
        const ParseNode *body = ctx.child(n, 3);
        if (body) d->nested = toDecls(*body, ctx);
        out.push_back(d);
        return out;
    }
    if (s == "c_enum_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::ENUM;
        d->name = leafText(*ctx.expect(n, 1), ctx);
        out.push_back(d);
        return out;
    }
    if (s == "c_typedef_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::TYPEDEF;
        d->aliasType = toType(*ctx.expect(n, 1), ctx);
        const ParseNode *decl = ctx.expect(n, 2);      // init_declarator
        // init_declarator: ptrs id ... | ptrs ( * id ) ( params ) cv | ...
        const ParseNode *idNode = nullptr;
        if (decl && !decl->children.empty()) {
            // search the declarator tree for the id that is the typedef name
            std::function<const ParseNode*(const ParseNode&)> findName =
                [&](const ParseNode &node) -> const ParseNode* {
                if (node.children.empty()) {
                    return node.symbol == "id" ? &node : nullptr;
                }
                if (node.symbol == "id") return &node;
                for (const auto &ch : node.children) {
                    if (const ParseNode *r = findName(*ch)) return r;
                }
                return nullptr;
            };
            idNode = findName(*decl);
        }
        d->name = idNode ? leafText(*idNode, ctx) : "?";
        out.push_back(d);
        return out;
    }
    if (s == "template_decl") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::TEMPLATE;
        const ParseNode *params = ctx.child(n, 2);
        if (params) collectTemplateParamNames(*params, ctx, d->templateParams);
        const ParseNode *inner = ctx.child(n, 4);
        if (inner) d->nested = toDecls(*inner, ctx);
        out.push_back(d);
        return out;
    }
    if (s == "extern_block") {
        auto d = std::make_shared<Decl>();
        d->kind = Decl::EXTERN_BLOCK;
        const ParseNode *body = ctx.child(n, 3);
        if (body) d->nested = toDecls(*body, ctx);
        out.push_back(d);
        return out;
    }

    if (s == ";") return {};
    return {};
}

} // namespace

// ===========================================================================
// Token pre-processing
// ===========================================================================

std::vector<Lex::Token> collapseNativeBlocks(
    const std::vector<Lex::Token> &tokens,
    std::vector<std::string> &langs) {
    std::vector<Lex::Token> out;
    langs.clear();
    size_t i = 0;
    const size_t n = tokens.size();
    while (i < n) {
        const auto &t = tokens[i];
        bool isBlockKw = false;
        std::string lang;
        if (std::holds_alternative<Lex::ElyToken>(t.type)) {
            const auto et = std::get<Lex::ElyToken>(t.type);
            if (et == Lex::ElyToken::KW_cppCode) { isBlockKw = true; lang = "cpp"; }
            else if (et == Lex::ElyToken::KW_cCode) { isBlockKw = true; lang = "c"; }
        }
        if (!isBlockKw) { out.push_back(t); ++i; continue; }

        // find matching '}' (lexer emits { ... } around the block)
        size_t j = i + 1;
        int brace = 0;
        while (j < n) {
            if (std::holds_alternative<Lex::CommonToken>(tokens[j].type)) {
                const auto ct = std::get<Lex::CommonToken>(tokens[j].type);
                if (ct == Lex::CommonToken::LBRACE) brace++;
                else if (ct == Lex::CommonToken::RBRACE) {
                    if (brace == 0) break;      // unbalanced — stop here
                    brace--;
                    if (brace == 0) break;     // this RBRACE closes the block
                }
            }
            ++j;
        }
        // j is at the closing RBRACE (never consumed)
        // Reconstruct the block body preserving source lines/spacing as far as
        // token positions allow.  This matters for Clang: `#include <x>` must
        // stay `#include <x>`, not become `# include < x >`.
        std::string raw;
        for (size_t k = i + 1; k < j; ++k) {
            const auto &tk = tokens[k];
            if (k > i + 1) {
                const auto &pv = tokens[k - 1];
                size_t prevNewlines = 0;
                for (char ch : pv.lexeme) if (ch == '\n') ++prevNewlines;
                const long prevEndLine = static_cast<long>(pv.position.line) +
                                         static_cast<long>(prevNewlines);
                const long curLine = static_cast<long>(tk.position.line);
                if (tk.position.line > 0 && curLine > prevEndLine) {
                    const long nl = curLine - prevEndLine;
                    raw.append(static_cast<size_t>(std::min<long>(nl, 64)), '\n');
                    if (tk.position.column > 1)
                        raw.append(static_cast<size_t>(std::min<size_t>(tk.position.column - 1, 200)), ' ');
                } else if (tk.position.column > 0 && pv.position.column > 0 &&
                           prevNewlines == 0) {
                    const long prevEndCol = static_cast<long>(pv.position.column) +
                                            static_cast<long>(pv.lexeme.size());
                    const long curCol = static_cast<long>(tk.position.column);
                    if (curCol > prevEndCol)
                        raw.append(static_cast<size_t>(std::min<long>(curCol - prevEndCol, 200)), ' ');
                } else {
                    raw += ' ';
                }
            }
            std::string lex = tk.lexeme;
            if (std::holds_alternative<Lex::CommonToken>(tk.type)) {
                const auto ct = std::get<Lex::CommonToken>(tk.type);
                if (ct == Lex::CommonToken::STR_LITERAL ||
                    ct == Lex::CommonToken::MULTILINE_STR_LITERAL)
                    lex = "\"" + lex + "\"";
                else if (ct == Lex::CommonToken::CHAR_LITERAL)
                    lex = "'" + lex + "'";
            }
            raw += lex;
        }
        Lex::Token collapsed(Lex::TokenVariant(Lex::CommonToken::NATIVE_CODE),
                             "<" + lang + "Code>" + raw, t.position);
        out.push_back(collapsed);
        langs.push_back(lang);
        i = (j < n) ? j + 1 : n;   // skip past '}'
    }
    return out;
}

std::vector<Lex::Token> extractDirectives(
    const std::vector<Lex::Token> &tokens,
    std::vector<std::string> &directives) {
    std::vector<Lex::Token> out;
    directives.clear();
    size_t i = 0;
    const size_t n = tokens.size();
    while (i < n) {
        const auto &t = tokens[i];
        const bool isHash = std::holds_alternative<Lex::CommonToken>(t.type)
            && std::get<Lex::CommonToken>(t.type) == Lex::CommonToken::HASH
            && t.position.column == 1;
        if (!isHash) { out.push_back(t); ++i; continue; }

        // directive line: consume until the line number changes
        std::string line;
        const size_t startLine = t.position.line;
        while (i < n && tokens[i].position.line == startLine) {
            if (!line.empty()) line += ' ';
            line += tokens[i].lexeme;
            ++i;
        }
        directives.push_back(line);

        // lose the consumed directive tokens — hmm they are not in `out`
    }
    return out;
}

std::string stripNativeDirectives(const std::string &source,
                                  std::vector<std::string> &directives) {
    directives.clear();
    std::string out;
    out.reserve(source.size());
    size_t i = 0;
    const size_t n = source.size();
    while (i < n) {
        // current physical line bounds
        size_t le = source.find('\n', i);
        if (le == std::string::npos) le = n;
        size_t p = i;
        while (p < le && (source[p] == ' ' || source[p] == '\t' || source[p] == '\r')) ++p;
        const bool isDirective = (p < le && source[p] == '#');
        if (!isDirective) {
            out.append(source, i, le - i);
            if (le < n) out.push_back('\n');
            i = (le < n) ? le + 1 : n;
            continue;
        }

        // collect logical directive line, handling backslash continuations
        std::string logical;
        size_t j = i;
        while (j < n) {
            size_t end = source.find('\n', j);
            if (end == std::string::npos) end = n;
            std::string seg = source.substr(j, end - j);
            // replace directive physical line with spaces (keep newlines)
            out.append(seg.size(), ' ');
            if (end < n) out.push_back('\n');
            bool cont = false;
            size_t cut = seg.size();
            if (cut > 0 && seg[cut - 1] == '\r') --cut;
            if (cut > 0 && seg[cut - 1] == '\\') {
                cont = true;
                --cut;
            }
            logical += seg.substr(0, cut);
            j = (end < n) ? end + 1 : n;
            if (!cont) break;
        }
        directives.push_back(logical);
        i = j;
    }
    return out;
}

void addNativeDefineDeclarations(Program &program,
                                 const std::vector<std::string> &directives) {
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t\r\n");
        size_t b = s.find_last_not_of(" \t\r\n");
        return (a == std::string::npos) ? std::string() : s.substr(a, b - a + 1);
    };
    for (const auto &rawDir : directives) {
        std::string d = trim(rawDir);
        if (d.empty() || d[0] != '#') continue;
        std::string rest = trim(d.substr(1));
        if (rest.rfind("define", 0) != 0) continue;
        if (rest.size() > 6 && (std::isalnum(static_cast<unsigned char>(rest[6])) || rest[6] == '_'))
            continue;
        rest = trim(rest.substr(6));
        if (rest.empty()) continue;
        size_t k = 0;
        while (k < rest.size() &&
               (std::isalnum(static_cast<unsigned char>(rest[k])) || rest[k] == '_')) k++;
        const std::string name = rest.substr(0, k);
        if (name.empty()) continue;

        auto addDecl = [&](const std::string &body) {
            auto decl = std::make_shared<Decl>();
            decl->kind = Decl::VARIABLE;
            decl->name = name;
            decl->ret.words.push_back("any");
            decl->macroBody = body;
            decl->modifiers = {"native", "macro"};
            program.decls.push_back(decl);
        };

        // Function-like macro: `#define NAME(a, b) body`
        if (k < rest.size() && rest[k] == '(') {
            int depth = 0;
            size_t close = std::string::npos;
            for (size_t i = k; i < rest.size(); ++i) {
                if (rest[i] == '(') depth++;
                else if (rest[i] == ')') {
                    depth--;
                    if (depth == 0) { close = i; break; }
                }
            }
            if (close == std::string::npos) continue;
            const std::string paramsStr = rest.substr(k + 1, close - k - 1);
            const std::string body = trim(rest.substr(close + 1));
            std::vector<std::string> paramNames;
            bool variadic = false;
            size_t p = 0;
            while (p <= paramsStr.size()) {
                size_t comma = paramsStr.find(',', p);
                if (comma == std::string::npos) comma = paramsStr.size();
                std::string pn = trim(paramsStr.substr(p, comma - p));
                if (pn == "...") variadic = true;
                else if (!pn.empty()) paramNames.push_back(pn);
                if (comma == paramsStr.size()) break;
                p = comma + 1;
            }
            if (variadic) continue;   // variadic macros are stripped, not declared

            auto decl = std::make_shared<Decl>();
            decl->kind = Decl::FUNCTION;
            decl->name = name;
            decl->ret.words.push_back("any");
            for (const auto &pn : paramNames) {
                TypeRef pt;
                pt.words.push_back("any");
                decl->params.emplace_back(pt, pn);
            }
            decl->modifiers = {"native", "macro"};
            // Presence fact only: never expanded in Ely. Raw text is kept for
            // native-side stages.
            decl->macroBody = body;
            program.decls.push_back(decl);
            continue;
        }

        std::string value = trim(rest.substr(k));
        if (value.empty()) continue;
        // Presence fact only: object-like macro is declared as `any` with raw
        // body; it is not substituted/expanded in Ely code.
        addDecl(value);
    }
}

std::vector<Lex::Token> stripEof(const std::vector<Lex::Token> &tokens) {
    std::vector<Lex::Token> out;
    out.reserve(tokens.size());
    for (const auto &t : tokens) {
        const bool isEof = std::holds_alternative<Lex::CommonToken>(t.type)
            && std::get<Lex::CommonToken>(t.type) == Lex::CommonToken::END_OF_FILE;
        if (isEof) continue;
        out.push_back(t);
    }
    return out;
}

// ===========================================================================
// Parse driver
// ===========================================================================

std::shared_ptr<Earley::ParseNode> parseTokens(
    const std::vector<Lex::Token> &tokens,
    Lex::LexerLanguage lang,
    const std::filesystem::path &file
) {
    std::vector<Lex::Token> input;
    input.reserve(tokens.size());
    for (const auto &t : tokens) {
        const bool isEof = std::holds_alternative<Lex::CommonToken>(t.type)
            && std::get<Lex::CommonToken>(t.type) == Lex::CommonToken::END_OF_FILE;
        if (isEof) continue;
        input.push_back(t);
    }

    Earley::Grammar g;
    switch (lang) {
        case Lex::LexerLanguage::ELY: g = buildElyGrammar(); break;
        case Lex::LexerLanguage::C: g = buildCGrammar();   break;
        default: g = buildCppGrammar(); break;
    }

    Earley::EarleyParser p;
    auto tree = p.parse(input, g, 4'000'000, file);
    if (!tree) return nullptr;
    return *tree;
}

// ===========================================================================
// Parse driver / program building
// ===========================================================================

namespace {
// P1.5: parse an interpolation `{expr}` fragment (f-strings). We lex the raw
// text with the Ely lexer and parse it against the shared `expr` rule.
ExprPtr parseElyInterpolated(const std::string &frag, Lex::LexerLanguage lang) {
    auto simple = Expr::make(Expr::RAW, frag, ::Elica::Core::Position());
    if (frag.empty()) return simple;

    Lex::Lexer lx(frag, lang);
    auto tokens = lx.tokenize();
    std::vector<Lex::Token> input;
    input.reserve(tokens.size());
    for (const auto &t : tokens) {
        bool isEof = std::holds_alternative<Lex::CommonToken>(t.type)
            && std::get<Lex::CommonToken>(t.type) == Lex::CommonToken::END_OF_FILE;
        if (isEof) break;
        input.push_back(t);
    }
    if (input.empty()) return simple;

    // Build the right grammar and re-target the start symbol onto `expr`.
    Earley::Grammar g;
    switch (lang) {
        case Lex::LexerLanguage::ELY: g = buildElyGrammar(); break;
        case Lex::LexerLanguage::C: g = buildCGrammar(); break;
        default: g = buildCppGrammar(); break;
    }

    g.start = "expr";

    Earley::EarleyParser p;
    auto tree = p.parse(input, g);
    if (!tree) return simple;
    const auto &root = *tree;
    if (!root || root->children.empty()) return simple;
    Ctx cctx{input, ""};
    return toExpr(*root->children[0], cctx);
}

// split "hello {name}!" into ["hello ", Name, "!"] — recursive, brace-bounded.
std::vector<ExprPtr> interpParts(const std::string &raw, Lex::LexerLanguage lang) {
    std::vector<ExprPtr> parts;
    std::string lit;
    size_t i = 0;
    auto flush = [&] {
        if (!lit.empty()) {
            auto s = Expr::make(Expr::STR_LIT, lit, ::Elica::Core::Position());
            parts.push_back(s);
            lit.clear();
        }
    };
    while (i < raw.size()) {
        if (raw[i] == '{') {
            // find matching '}' (brace-bounded; nested braces supported)
            int depth = 0; size_t j = i;
            for (; j < raw.size(); ++j) {
                if (raw[j] == '{') depth++;
                else if (raw[j] == '}') { depth--; if (depth == 0) break; }
            }
            if (depth == 0 && j < raw.size()) {
                flush();
                parts.push_back(parseElyInterpolated(raw.substr(i+1, j-i-1), lang));
                i = j + 1;
                continue;
            }
        }
        lit.push_back(raw[i++]);
    }
    flush();
    return parts;
}
} // namespace

void buildProjectInit(
    std::vector<std::shared_ptr<Program>> &elyPrograms,
    const std::shared_ptr<Program> &entryProgram)
{
    std::vector<StmtPtr> initStmts;

    for (auto &prog : elyPrograms) {
        if (!prog) continue;
        for (auto &d : prog->decls) {
            if (d->kind != Decl::VARIABLE || !d->initExpr) continue;

            const Expr &init = *d->initExpr;

            const bool isCtorCall = (init.kind == Expr::CALL
                                     && init.callee
                                     && init.callee->kind == Expr::IDENT
                                     && init.callee->text == d->name);
            if (isCtorCall) continue;

            bool isConstVar = d->ret.isConst;
            for (const auto &mod : d->modifiers) if (mod == "const") isConstVar = true;
            if (isConstVar) continue;

            auto stmts = lowerTopInit(d->name, d->ret, d->initExpr);
            initStmts.insert(initStmts.end(), stmts.begin(), stmts.end());
            d->initExpr = nullptr;
        }
    }

    // Choose target program for __ely_init().
    std::shared_ptr<Program> target = entryProgram;
    if (!target) {
        for (auto &p : elyPrograms) {
            if (p && !p->decls.empty()) { target = p; break; }
        }
    }
    if (!target) {
        for (auto &p : elyPrograms) { if (p) { target = p; break; } }
    }
    if (!target) return;

    auto initFn = std::make_shared<Decl>();
    initFn->kind = Decl::FUNCTION;
    initFn->name = "__ely_init";
    initFn->ret.words.push_back("void");
    initFn->pos = ::Elica::Core::Position();
    auto initBody = std::make_shared<Stmt>();
    initBody->kind = Stmt::BLOCK;
    initBody->body = std::move(initStmts);
    initFn->body = initBody;

    target->decls.insert(target->decls.begin(), initFn);
}

std::shared_ptr<Program> buildProgram(
    const Earley::ParseNode &tree,
    const std::vector<Lex::Token> &tokens,
    const std::string &fileName) {
    Ctx ctx{tokens, fileName};
    auto prog = std::make_shared<Program>();
    prog->fileName = fileName;
    if (tree.children.empty()) return prog;
    const ParseNode &list = *tree.children[0];
    std::vector<const ParseNode*> topNodes;
    auto collect = [&](auto &&self, const ParseNode &node) -> void {
        if (node.children.size() >= 2) {
            self(self, *node.children[0]);
            topNodes.push_back(node.children[1].get());
        } else if (node.children.size() == 1) {
            topNodes.push_back(node.children[0].get());
        }
    };
    collect(collect, list);
    for (const ParseNode *top : topNodes) {
        auto decls = toDecls(*top, ctx);
        for (auto &d : decls) prog->decls.push_back(d);
    }

    // ---- F3OPL constructor synthesis -------------------------------------
    // Every class/struct with `wait` fields gets a synthesized constructor:
    // params = wait fields (base fields first, then own; no-default before
    // defaulted, declaration order preserved). `unwait` fields are assigned
    // from their initializers instead of becoming parameters.
    std::map<std::string, Decl*> classByName;
    std::function<void(const std::vector<DeclPtr> &)> indexClasses =
        [&](const std::vector<DeclPtr> &list) {
        for (const auto &d : list) {
            if (!d) continue;
            if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) classByName[d->name] = d.get();
            indexClasses(d->members);
            indexClasses(d->nested);
        }
    };
    indexClasses(prog->decls);

    auto hasMod = [](const Decl &d, const std::string &m) {
        for (const auto &x : d.modifiers) if (x == m) return true;
        return false;
    };
    struct WaitField { TypeRef type; std::string name; ExprPtr def; std::string owner;
                       bool wait = false, unwait = false, temp = false, heap = false; };
    std::function<void(const Decl &, std::set<std::string> &, std::vector<WaitField> &)>
    collectFields = [&](const Decl &cls, std::set<std::string> &seen, std::vector<WaitField> &out) {
        if (seen.count(cls.name)) return;
        seen.insert(cls.name);
        for (const auto &b : cls.bases) {
            auto it = classByName.find(b);
            if (it != classByName.end()) collectFields(*it->second, seen, out);
        }
        for (const auto &m : cls.members) {
            if (!m || m->kind != Decl::VARIABLE) continue;
            if (hasMod(*m, "static")) continue;   // static init is not ctor work
            // const fields keep their in-class initializer; assigning them
            // from a synthesized constructor is both invalid C++ and
            // unnecessary.
            if (hasMod(*m, "const") || m->ret.isConst) continue;
            bool isWait = hasMod(*m, "wait");
            bool isUnwait = hasMod(*m, "unwait");
            bool hasInit = static_cast<bool>(m->initExpr);
            // wait/unwait fields always participate; plain fields only if initialized
            if (!isWait && !isUnwait && !hasInit) continue;
            WaitField wf;
            wf.type = m->ret;
            wf.name = m->name;
            wf.def = m->initExpr;
            wf.owner = cls.name;
            wf.wait = isWait;
            wf.unwait = isUnwait && !isWait;
            wf.temp = hasMod(*m, "temp");
            wf.heap = hasMod(*m, "heap");
            if (wf.unwait) {
                // `unwait` redeclares a wait field from an ancestor and removes
                // its constructor request; replace the inherited wait entry.
                out.erase(std::remove_if(out.begin(), out.end(),
                                         [&](const WaitField &prev) {
                                             return prev.name == wf.name &&
                                                    (prev.wait || prev.unwait);
                                         }),
                          out.end());
            }
            out.push_back(std::move(wf));
        }
    };
    std::function<void(const std::vector<DeclPtr> &)> synth;
    std::function<void(const StmtPtr &)> synthLocalStmts;
    synthLocalStmts = [&](const StmtPtr &s) {
        if (!s) return;
        if (s->kind == Stmt::DECL && s->decl &&
            (s->decl->kind == Decl::CLASS || s->decl->kind == Decl::STRUCT)) {
            std::vector<DeclPtr> one{s->decl};
            synth(one);
            return;
        }
        for (const auto &b : s->body) synthLocalStmts(b);
        synthLocalStmts(s->thenBranch);
        synthLocalStmts(s->elseBranch);
        synthLocalStmts(s->init);
        synthLocalStmts(s->incr);
    };
    synth =
        [&](const std::vector<DeclPtr> &list) {
        for (const auto &d : list) {
            if (!d) continue;
            if (d->kind == Decl::CLASS || d->kind == Decl::STRUCT) {
                bool hasExplicitCtor = false;
                for (const auto &m : d->members)
                    if (m && m->kind == Decl::FUNCTION && m->isCtor) { hasExplicitCtor = true; break; }
                std::set<std::string> seen;
                std::vector<WaitField> fields;
                collectFields(*d, seen, fields);
                bool needCtor = false;
                for (const auto &f : fields)
                    if (f.wait || f.def || f.unwait) { needCtor = true; break; }
                if (needCtor && !hasExplicitCtor) {
                    std::vector<WaitField> ordered;
                    for (const auto &f : fields) if (f.wait && !f.def) ordered.push_back(f);
                    for (const auto &f : fields) if (f.wait && f.def) ordered.push_back(f);
                    auto ctor = std::make_shared<Decl>();
                    ctor->kind = Decl::FUNCTION;
                    ctor->isCtor = true;
                    ctor->name = d->name;
                    ctor->modifiers = {"public", "synthesized"};
                    ctor->pos = d->pos;
                    ctor->origin = d->origin;
                    auto body = std::make_shared<Stmt>();
                    body->kind = Stmt::BLOCK;
                    body->origin = d->origin;
                    for (const auto &f : ordered) {
                        ctor->params.emplace_back(f.type, f.name);
                        ctor->paramsHeap.push_back(f.heap);
                        ctor->defaultArgs.push_back(f.def);
                        // temp = constructor-only stack value: parameter only, not a member.
                        // Inherited fields are initialized by the base constructor.
                        if (f.temp || f.owner != d->name) continue;
                        // this.<f> = <f>;
                        auto tgt = Expr::make(Expr::MEMBER, ".", f.def ? f.def->pos : d->pos);
                        tgt->origin = d->origin;
                        auto self = Expr::make(Expr::THIS, "this", d->pos);
                        self->origin = d->origin;
                        tgt->base = self;
                        tgt->members.push_back(f.name);
                        auto val = Expr::make(Expr::IDENT, f.name, d->pos);
                        val->origin = d->origin;
                        auto asg = Expr::make(Expr::ASSIGN, "=", d->pos);
                        asg->origin = d->origin;
                        asg->target = tgt;
                        asg->value = val;
                        auto st = std::make_shared<Stmt>();
                        st->kind = Stmt::EXPR_STMT;
                        st->expr = asg;
                        st->pos = d->pos;
                        st->origin = d->origin;
                        body->body.push_back(st);
                    }
                    // plain initialized fields: `this.<field> = <initExpr>;`
                    for (const auto &f : fields) {
                        if (f.wait || f.unwait || !f.def || f.temp || f.owner != d->name) continue;
                        auto tgt = Expr::make(Expr::MEMBER, ".", f.def->pos);
                        tgt->base = Expr::make(Expr::THIS, "this", d->pos);
                        tgt->base->origin = d->origin;
                        tgt->members.push_back(f.name);
                        tgt->origin = d->origin;
                        auto asg = Expr::make(Expr::ASSIGN, "=", d->pos);
                        asg->origin = d->origin;
                        asg->target = tgt;
                        asg->value = f.def;
                        auto st = std::make_shared<Stmt>();
                        st->kind = Stmt::EXPR_STMT;
                        st->expr = asg;
                        st->origin = d->origin;
                        body->body.push_back(st);
                    }
                    // unwait fields: assign their initializer/default in ctor
                    for (const auto &f : fields) {
                        if (!f.unwait || f.owner != d->name) continue;
                        auto tgt = Expr::make(Expr::MEMBER, ".", d->pos);
                        tgt->base = Expr::make(Expr::THIS, "this", d->pos);
                        tgt->base->origin = d->origin;
                        tgt->members.push_back(f.name);
                        tgt->origin = d->origin;
                        auto val = f.def ? f.def : Expr::make(Expr::INT_LIT, "0", d->pos);
                        if (!f.def) val->origin = d->origin;
                        auto asg = Expr::make(Expr::ASSIGN, "=", d->pos);
                        asg->origin = d->origin;
                        asg->target = tgt;
                        asg->value = val;
                        auto st = std::make_shared<Stmt>();
                        st->kind = Stmt::EXPR_STMT;
                        st->expr = asg;
                        st->origin = d->origin;
                        body->body.push_back(st);
                    }
                    ctor->body = body;
                    d->members.push_back(ctor);
                }
            }
            synth(d->members);
            synth(d->nested);
            if (d->kind == Decl::FUNCTION && d->body) synthLocalStmts(d->body);
        }
    };
    synth(prog->decls);

    return prog;
}

// Human-readable AST dump
// ===========================================================================

namespace {

std::string exprStr(const Expr &e);

std::string typeToString(const TypeRef &t) { return t.toString(); }

std::string joinArgs(const std::vector<ExprPtr> &args) {
    std::string s;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i) s += ", ";
        s += exprStr(*args[i]);
    }
    return s;
}

std::string exprStr(const Expr &e) {
    // Nodes built via Expr::make() store their operator in `text`; be robust
    // and prefer `op`, falling back to `text`.
    const std::string &op = e.op.empty() ? e.text : e.op;
    switch (e.kind) {
        case Expr::INT_LIT: case Expr::FLT_LIT: case Expr::BOOL_LIT:
        case Expr::IDENT: return e.text;
        case Expr::CHAR_LIT: return e.text == "\0" ? "'\\0'" : "'" + e.text + "'";
        case Expr::INTERP_STR: {
            std::string s = "f\"";
            for (const auto &p : e.parts) {
                if (p->kind == Expr::STR_LIT) s += p->text;
                else s += "{" + exprStr(*p) + "}";
            }
            return s + "\"";
        }
        case Expr::STR_LIT: return "\"" + e.text + "\"";
        case Expr::DICT_LIT: {
            if (e.isInitList) {
                std::string s = "{";
                for (size_t i = 0; i < e.dictItems.size(); ++i) {
                    if (i) s += ", ";
                    s += "{" + exprStr(*e.dictItems[i].first) + ", " +
                         exprStr(*e.dictItems[i].second) + "}";
                }
                return s + "}";
            }
            std::string s = "{";
            for (size_t i = 0; i < e.dictItems.size(); ++i) {
                if (i) s += ", ";
                s += exprStr(*e.dictItems[i].first) + ": " + exprStr(*e.dictItems[i].second);
            }
            return s + "}";
        }
        case Expr::ARRAY_LIT: {
            if (e.isInitList) {
                std::string s = "{";
                for (size_t i = 0; i < e.arrayItems.size(); ++i) {
                    if (i) s += ", ";
                    s += exprStr(*e.arrayItems[i]);
                }
                return s + "}";
            }
            std::string s = "[";
            for (size_t i = 0; i < e.arrayItems.size(); ++i) {
                if (i) s += ", ";
                s += exprStr(*e.arrayItems[i]);
            }
            return s + "]";
        }
        case Expr::THIS: return "this";
        case Expr::NULLPTR: return "nullptr";
        case Expr::BINARY: return "(" + exprStr(*e.lhs) + " " + op + " " + exprStr(*e.rhs) + ")";
        case Expr::UNARY:
            if (e.newType.words.empty() && op == "sizeof") return "sizeof(" + exprStr(*e.lhs) + ")";
            if (op == "delete") return e.newBrackets ? "delete[] " + exprStr(*e.lhs)
                                                     : "delete " + exprStr(*e.lhs);
            if (op == "sizeof") return "sizeof(" + typeToString(e.newType) + ")";
            return op + exprStr(*e.lhs);
        case Expr::ASSIGN:
            if (op == "named") return exprStr(*e.target) + "=" + exprStr(*e.value);
            return exprStr(*e.target) + " " + op + " " + exprStr(*e.value);
        case Expr::TERNARY: return "(" + exprStr(*e.cond) + " ? " + exprStr(*e.thenBranch) + " : " + exprStr(*e.elseBranch) + ")";
        case Expr::CALL: return exprStr(*e.callee) + "(" + joinArgs(e.args) + ")";
        case Expr::INDEX: return exprStr(*e.base) + "[" + exprStr(*e.index) + "]";
        case Expr::MEMBER: {
            std::string s = exprStr(*e.base);
            const char *sep = e.isSafeNav ? "?."
                            : e.isArrow   ? "->"
                            : (op == "::") ? "::" : ".";
            for (const auto &m : e.members) s += std::string(sep) + m;
            if (e.isCached) s += " [cached]";
            return s;
        }
        case Expr::INC_DEC: return e.isPrefix ? op + exprStr(*e.lhs) : exprStr(*e.lhs) + op;
        case Expr::NEW_EXPR: {
            if (!e.newType.empty()) {
                std::string s = "new " + typeToString(e.newType);
                if (e.newBrackets) s += e.arraySize ? "[" + exprStr(*e.arraySize) + "]" : "[]";
                else s += "(" + joinArgs(e.args) + ")";
                return s;
            }
            return "new " + exprStr(*e.target) + "(" + joinArgs(e.args) + ")";
        }
        case Expr::SIZEOF:
            if (!e.newType.empty()) return "sizeof(" + typeToString(e.newType) + ")";
            return "sizeof(" + exprStr(*e.lhs) + ")";
        case Expr::LAMBDA: return "<lambda>";
        case Expr::NATIVE: return "<native>";
    }
    return "?";
}

void printExpr(std::ostream &os, const Expr &e) { os << exprStr(e); }

void printStmt(std::ostream &os, const Stmt &s, int depth) {
    const std::string pad(static_cast<size_t>(depth) * 2, ' ');
    switch (s.kind) {
        case Stmt::BLOCK:
            os << pad << "{\n";
            for (const auto &st : s.body) printStmt(os, *st, depth + 1);
            os << pad << "}\n";
            return;
        case Stmt::EXPR_STMT:
            os << pad; printExpr(os, *s.expr); os << ";\n"; return;
        case Stmt::VAR_DECL:
            os << pad << typeToString(s.type) << " " << s.name;
            if (s.initExpr) {
                // Foo a(1); — constructor-call initializer, not assignment
                const Expr &init = *s.initExpr;
                const bool isCallInit = init.kind == Expr::CALL && init.callee
                    && init.callee->kind == Expr::IDENT && init.callee->text == s.name;
                if (isCallInit) {
                    os << "(" << joinArgs(init.args) << ")";
                } else {
                    os << " = ";
                    printExpr(os, init);
                }
            }
            os << ";\n"; return;
        case Stmt::IF: {
            os << pad << "if (";
            if (s.cond) printExpr(os, *s.cond);
            os << ") ";
            printStmt(os, *s.thenBranch, depth);
            if (s.elseBranch) {
                os << pad << "else ";
                printStmt(os, *s.elseBranch, depth);
            }
            return;
        }
        case Stmt::WHILE:
            os << pad << "while (";
            if (s.cond) printExpr(os, *s.cond);
            os << ") ";
            printStmt(os, *s.body[0], depth);
            return;
        case Stmt::FOR_IN:
            os << pad << "for (" << typeToString(s.type) << " " << s.name << " in ";
            if (s.expr) printExpr(os, *s.expr);
            os << ") ";
            printStmt(os, *s.body[0], depth);
            return;
        case Stmt::FOR:
            os << pad << "for (";
            if (s.init) {
                if (s.init->kind == Stmt::VAR_DECL) {
                    os << typeToString(s.init->type) << " " << s.init->name;
                    if (s.init->initExpr) { os << " = "; printExpr(os, *s.init->initExpr); }
                } else if (s.init->expr) {
                    printExpr(os, *s.init->expr);
                }
                os << "; ";
            } else {
                os << "; ";
            }
            if (s.cond) { printExpr(os, *s.cond); os << "; "; } else os << "; ";
            if (s.incr && s.incr->expr) printExpr(os, *s.incr->expr);
            os << ") ";
            printStmt(os, *s.body[0], depth);
            return;
        case Stmt::RETURN:
            os << pad << "return";
            if (s.expr) { os << " "; printExpr(os, *s.expr); }
            os << ";\n"; return;
        case Stmt::BREAK: os << pad << "break;\n"; return;
        case Stmt::CONTINUE: os << pad << "continue;\n"; return;
        case Stmt::EMPTY: os << pad << ";\n"; return;
        case Stmt::DO:
            os << pad << "do ";
            printStmt(os, *s.body[0], depth);
            os << pad << "while (";
            if (s.cond) printExpr(os, *s.cond);
            os << ");\n";
            return;
        case Stmt::SWITCH:
            os << pad << "switch (";
            if (s.cond) printExpr(os, *s.cond);
            os << ") ";
            if (!s.body.empty()) printStmt(os, *s.body[0], depth);
            else os << "{ }\n";
            return;
        case Stmt::GOTO:
            os << pad << "goto " << s.label << ";\n"; return;
        case Stmt::LABEL:
            os << pad << s.label << ":\n";
            for (const auto &st : s.body) printStmt(os, *st, depth + 1);
            return;
        case Stmt::RAW:
            os << pad << s.raw << "\n"; return;
        case Stmt::RAISE:
            os << pad << "raise";
            if (s.expr) { os << " "; printExpr(os, *s.expr); }
            os << ";\n";
            return;
        case Stmt::NATIVE_CODE:
            os << pad << "<" << s.nativeLang << "Code> " << s.nativeCode << "\n";
            return;
    }
}

void printParams(std::ostream &os, const Decl &d) {
    os << "(";
    for (size_t i = 0; i < d.params.size(); ++i) {
        if (i) os << ", ";
        os << d.params[i].first.toString() << " " << d.params[i].second;
    }
    os << ")";
}

void printMods(std::ostream &os, const Decl &d) {
    for (const auto &m : d.modifiers) if (!m.empty()) os << m << " ";
}

void printDecl(std::ostream &os, const Decl &d, int depth) {
    const std::string pad(static_cast<size_t>(depth) * 2, ' ');
    switch (d.kind) {
        case Decl::FUNCTION: {
            os << pad << "func ";
            printMods(os, d);
            if (d.isOverride) os << "override ";
            if (!d.ret.empty()) { os << d.ret.toString() << " "; }
            if (d.isCtor) { os << d.name << "(ctor)"; }
            else if (d.isDtor) { os << d.name << "(dtor)"; }
            else if (d.isOperator) { os << "operator" << d.operatorString; }
            else os << d.name;
            printParams(os, d);
            os << "\n";
            if (d.body) printStmt(os, *d.body, depth + 1);
            else os << pad << "  ; (declaration only)\n";
            return;
        }
        case Decl::VARIABLE: {
            os << pad;
            for (const auto &m : d.modifiers) if (m != "var" && m != "synthesized") os << m << " ";
            os << d.ret.toString() << " " << d.name;
            if (d.initExpr) {
                const Expr &init = *d.initExpr;
                const bool isCallInit = (init.kind == Expr::CALL && init.callee
                    && init.callee->kind == Expr::IDENT && init.callee->text == d.name);
                if (isCallInit) os << "(" << joinArgs(init.args) << ")";
                else { os << " = "; printExpr(os, init); }
            }
            os << "\n";
            return;
        }
        case Decl::OPERATOR:
            os << pad;
            for (const auto &m : d.modifiers) if (!m.empty()) os << m << " ";
            os << d.ret.toString() << " fieldop " << d.operatorString;
            printParams(os, d);
            os << "\n";
            if (d.body) printStmt(os, *d.body, depth + 1);
            else os << pad << "  ; (declaration only)\n";
            return;
        case Decl::CLASS:
        case Decl::STRUCT:
            os << pad;
            for (const auto &m : d.modifiers) if (!m.empty()) os << m << " ";
            os << (d.isStruct ? "struct " : "class ") << d.name;
            if (!d.templateParams.empty()) {
                os << "<";
                for (size_t i = 0; i < d.templateParams.size(); ++i) {
                    if (i) os << ", ";
                    os << d.templateParams[i];
                }
                os << ">";
            }
            if (!d.bases.empty()) {
                os << " : ";
                for (size_t i = 0; i < d.bases.size(); ++i) {
                    if (i) os << ", ";
                    os << d.bases[i];
                }
            } else if (!d.baseName.empty()) {
                os << " : " << d.baseName;
            }
            os << " {\n";
            for (const auto &m : d.members) printDecl(os, *m, depth + 1);
            os << pad << "}\n";
            return;
        case Decl::NAMESPACE:
            os << pad << "namespace " << d.name << " {\n";
            for (const auto &m : d.nested) printDecl(os, *m, depth + 1);
            os << pad << "}\n";
            return;
        case Decl::USING:
            os << pad << "using " << d.modulePath << ";\n"; return;
        case Decl::TYPEDEF:
            os << pad << "typedef " << d.aliasType.toString() << " " << d.name << ";\n"; return;
        case Decl::ENUM:
            os << pad << "enum " << d.name << ";\n"; return;
        case Decl::TEMPLATE:
            os << pad << "template <";
            for (size_t i = 0; i < d.templateParams.size(); ++i) {
                if (i) os << ", ";
                os << d.templateParams[i];
            }
            os << ">\n";
            for (const auto &m : d.nested) printDecl(os, *m, depth + 1);
            return;
        case Decl::EXTERN_BLOCK:
            os << pad << "extern \"C\" {\n";
            for (const auto &m : d.nested) printDecl(os, *m, depth + 1);
            os << pad << "}\n";
            return;
        case Decl::ALIAS:
            os << pad << "using " << d.name << " = " << d.aliasType.toString() << ";\n"; return;
        case Decl::NATIVE_BLOCK:
            os << pad << "<" << d.nativeLang << "Code> " << d.nativeCode << "\n"; return;
    }
}

} // namespace

void printProgram(const Program &prog, std::ostream &os) {
    os << "Program '" << prog.fileName << "'\n";
    for (const auto &d : prog.decls) printDecl(os, *d, 1);
}

} // namespace Elica::Parsing