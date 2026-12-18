// SPDX-License-Identifier: MIT
#include "semantic/uaf_check.h"

#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>

namespace Elica::Semantic {

namespace {

using Elica::Parsing::Decl;
using Elica::Parsing::Expr;
using Elica::Parsing::ExprPtr;
using Elica::Parsing::Program;
using Elica::Parsing::Stmt;
using Elica::Parsing::StmtPtr;

using Tokens = std::set<int>;

struct State {
    std::map<std::string, Tokens> env;      // lvalue key -> heap tokens it may hold
    std::map<std::string, std::string> storage; // lvalue key -> stack/heap/static/temp/any
    std::set<int> freed;                    // tokens freed on any path
};

struct Summary {
    std::set<int> freedParams;   // parameter indices freed by the function
    bool returnsNew = false;     // returns a fresh GC allocation
    std::set<int> returnsParams; // returns alias of parameter i
};

class UafChecker {
public:
    UafChecker(std::vector<::Elica::Core::Diagnostic> &diags, size_t &added)
        : diagnostics_(diags), added_(added) {}

    void run(const std::vector<std::shared_ptr<Program>> &programs) {
        for (const auto &p : programs) {
            if (p) collectFunctions(p->decls, p->fileName);
        }
        // Fixed point of function summaries.
        for (int iter = 0; iter < 10; ++iter) {
            bool changed = false;
            for (const auto &fn : functions_) {
                Summary s;
                analyzeFunction(fn, s, /*emit=*/false);
                Summary &dst = summaries_[fn->name];
                for (int p : s.freedParams)
                    if (dst.freedParams.insert(p).second) changed = true;
                if (s.returnsNew && !dst.returnsNew) {
                    dst.returnsNew = true;
                    changed = true;
                }
                for (int p : s.returnsParams)
                    if (dst.returnsParams.insert(p).second) changed = true;
            }
            if (!changed) break;
        }
        // Final reporting pass.
        for (const auto &fn : functions_) {
            Summary unused;
            analyzeFunction(fn, unused, /*emit=*/true);
        }
    }

private:
    std::vector<::Elica::Core::Diagnostic> &diagnostics_;
    size_t &added_;
    std::vector<std::shared_ptr<Decl>> functions_;
    std::map<const Decl*, std::string> fnFile_;
    std::map<std::string, Summary> summaries_;
    std::set<std::string> seenReports_;
    int nextToken_ = 1;
    int nextNegative_ = -1;
    bool emit_ = false;
    std::set<int> runNewTokens_;
    Summary *collectSummary_ = nullptr;
    std::string currentFile_;

    void collectFunctions(const std::vector<std::shared_ptr<Decl>> &decls,
                          const std::string &file) {
        for (const auto &d : decls) {
            if (!d) continue;
            if (d->kind == Decl::FUNCTION && d->body && !d->name.empty()) {
                functions_.push_back(d);
                fnFile_[d.get()] = file;
            }
            collectFunctions(d->members, file);
            collectFunctions(d->nested, file);
        }
    }

    void report(const ::Elica::Core::Position &pos, const std::string &msg) {
        if (!emit_) return;
        const std::string key = currentFile_ + ":" + std::to_string(pos.line) +
                                ":" + msg;
        if (!seenReports_.insert(key).second) return;
        diagnostics_.emplace_back(::Elica::Core::Diagnostic::ERROR, currentFile_,
                                  pos.line, msg, pos.column ? pos.column : 1);
        ++added_;
    }

    Tokens freshToken() {
        const int t = nextToken_++;
        runNewTokens_.insert(t);
        return {t};
    }

    static void mergeInto(State &dst, const State &src) {
        dst.freed.insert(src.freed.begin(), src.freed.end());
        for (const auto &kv : src.env) {
            auto &s = dst.env[kv.first];
            s.insert(kv.second.begin(), kv.second.end());
        }
        for (const auto &kv : src.storage) {
            if (!dst.storage.count(kv.first)) dst.storage[kv.first] = kv.second;
        }
    }

    static std::string lvalueKey(const ExprPtr &e) {
        if (!e) return {};
        if (e->kind == Expr::IDENT) return e->text;
        if (e->kind == Expr::THIS) return "this";
        if (e->kind == Expr::MEMBER && !e->members.empty()) {
            const std::string base = lvalueKey(e->base);
            if (base.empty()) return {};
            return base + "." + e->members.front();
        }
        return {};
    }

    void checkTokens(const Tokens &tokens, const std::string &name,
                     const ::Elica::Core::Position &pos) {
        for (int t : tokens) {
            if (t > 0) {
                // The freed set is per current flow state; caller checks.
                (void)t;
            }
        }
    }

    void checkRead(const State &st, const Tokens &tokens, const std::string &name,
                   const ::Elica::Core::Position &pos) {
        if (!emit_) return;
        for (int t : tokens) {
            if (t != 0 && st.freed.count(t)) {
                report(pos, "use after free: '" + name +
                            "' refers to a freed heap allocation");
                return;
            }
        }
    }

    void checkBase(const ExprPtr &base, State &st) {
        if (!base) return;
        if (base->kind == Expr::THIS) return;
        if (base->kind == Expr::IDENT) {
            auto it = st.env.find(base->text);
            if (it != st.env.end())
                checkRead(st, it->second, base->text, base->pos);
        } else {
            (void)evalExpr(base, st);
        }
    }

    void freeTarget(const ExprPtr &e, State &st) {
        if (!e) return;
        if (e->kind == Expr::MEMBER) checkBase(e->base, st);
        const std::string key = lvalueKey(e);
        Tokens tokens;
        std::string name = key;
        if (!key.empty()) {
            auto it = st.env.find(key);
            if (it != st.env.end()) tokens = it->second;
        } else {
            tokens = evalExpr(e, st);
            name = "expression";
        }
        if (tokens.empty()) {
            if (!key.empty()) {
                auto sit = st.storage.find(key);
                if (sit != st.storage.end() &&
                    sit->second != "heap" && sit->second != "any" && !sit->second.empty()) {
                    report(e->pos, "cannot free non-heap value '" + name + "'");
                }
            }
            return;
        }
        for (int t : tokens) {
            if (t == 0) continue;
            if (st.freed.count(t)) {
                report(e->pos, "double free / use after free: '" + name +
                               "' heap allocation is already freed");
            } else {
                st.freed.insert(t);
                if (collectSummary_ && t < 0)
                    collectSummary_->freedParams.insert(-t - 1);
            }
        }
    }

    Tokens evalExpr(const ExprPtr &e, State &st) {
        if (!e) return {};
        switch (e->kind) {
            case Expr::INT_LIT: case Expr::FLT_LIT: case Expr::STR_LIT:
            case Expr::CHAR_LIT: case Expr::BOOL_LIT: case Expr::THIS:
            case Expr::NULLPTR: case Expr::NATIVE: case Expr::RAW:
                return {};
            case Expr::IDENT: {
                auto it = st.env.find(e->text);
                if (it == st.env.end()) return {};
                checkRead(st, it->second, e->text, e->pos);
                return it->second;
            }
            case Expr::MEMBER: {
                checkBase(e->base, st);
                const std::string key = lvalueKey(e);
                if (!key.empty()) {
                    auto it = st.env.find(key);
                    if (it != st.env.end()) {
                        checkRead(st, it->second, key, e->pos);
                        return it->second;
                    }
                }
                return {};
            }
            case Expr::NEW_EXPR:
                return freshToken();
            case Expr::INTERP_STR:
                for (const auto &p : e->parts) (void)evalExpr(p, st);
                return {};
            case Expr::DICT_LIT:
                for (const auto &kv : e->dictItems) {
                    (void)evalExpr(kv.first, st);
                    (void)evalExpr(kv.second, st);
                }
                return {};
            case Expr::ARRAY_LIT:
                for (const auto &v : e->arrayItems) (void)evalExpr(v, st);
                return {};
            case Expr::BINARY:
                (void)evalExpr(e->lhs, st);
                (void)evalExpr(e->rhs, st);
                return {};
            case Expr::UNARY: {
                const std::string op = e->op.empty() ? e->text : e->op;
                if (op == "delete") {
                    freeTarget(e->lhs, st);
                    return {};
                }
                if (op == "&") {
                    // Taking the address of a variable does not dereference
                    // the heap object it may point to.
                    return {};
                }
                (void)evalExpr(e->lhs, st);
                return {};
            }
            case Expr::ASSIGN: {
                Tokens rhs = evalExpr(e->value, st);
                const std::string key = lvalueKey(e->target);
                if (!key.empty()) {
                    if (e->target && e->target->kind == Expr::MEMBER)
                        checkBase(e->target->base, st);
                    auto sit = st.storage.find(key);
                    if (rhs.empty() && sit != st.storage.end() && sit->second == "heap")
                        rhs = freshToken();   // heap = stack implicit move creates heap storage
                    st.env[key] = rhs;
                } else {
                    (void)evalExpr(e->target, st);
                }
                return {};
            }
            case Expr::TERNARY: {
                (void)evalExpr(e->cond, st);
                State a = st, b = st;
                Tokens ta = evalExpr(e->thenBranch, a);
                Tokens tb = evalExpr(e->elseBranch, b);
                mergeInto(a, b);
                st = a;
                ta.insert(tb.begin(), tb.end());
                return ta;
            }
            case Expr::CALL: {
                if (e->callee && e->callee->kind == Expr::IDENT) {
                    const std::string &name = e->callee->text;
                    if (name == "free") {
                        if (!e->args.empty()) freeTarget(e->args[0], st);
                        for (size_t i = 1; i < e->args.size(); ++i)
                            (void)evalExpr(e->args[i], st);
                        return {};
                    }
                    if (name == "delete") {
                        if (!e->args.empty()) freeTarget(e->args[0], st);
                        return {};
                    }
                    std::vector<Tokens> args;
                    for (const auto &a : e->args) args.push_back(evalExpr(a, st));
                    if (name == "freeze" || name == "cook") return {};
                    auto sit = summaries_.find(name);
                    if (sit != summaries_.end()) {
                        const Summary &s = sit->second;
                        for (int pi : s.freedParams) {
                            if (pi < 0 || static_cast<size_t>(pi) >= args.size()) continue;
                            for (int t : args[static_cast<size_t>(pi)]) {
                                if (t == 0) continue;
                                if (st.freed.count(t))
                                    report(e->pos, "double free: call to '" + name +
                                                   "' frees an already freed value");
                                else {
                                    st.freed.insert(t);
                                    if (collectSummary_ && t < 0)
                                        collectSummary_->freedParams.insert(-t - 1);
                                }
                            }
                        }
                        Tokens ret;
                        if (s.returnsNew) {
                            Tokens nt = freshToken();
                            ret.insert(nt.begin(), nt.end());
                        }
                        for (int pi : s.returnsParams) {
                            if (pi >= 0 && static_cast<size_t>(pi) < args.size())
                                ret.insert(args[static_cast<size_t>(pi)].begin(),
                                           args[static_cast<size_t>(pi)].end());
                        }
                        return ret;
                    }
                    return {};
                }
                if (e->callee) (void)evalExpr(e->callee, st);
                for (const auto &a : e->args) (void)evalExpr(a, st);
                return {};
            }
            case Expr::INDEX:
                (void)evalExpr(e->base, st);
                (void)evalExpr(e->index, st);
                return {};
            case Expr::INC_DEC:
                (void)evalExpr(e->lhs, st);
                return {};
            case Expr::SIZEOF:
                return {};
        }
        return {};
    }

    void handleReturnValue(const Tokens &tokens) {
        if (!collectSummary_) return;
        for (int t : tokens) {
            if (t < 0) collectSummary_->returnsParams.insert(-t - 1);
            else if (t > 0 && runNewTokens_.count(t)) collectSummary_->returnsNew = true;
        }
    }

    void analyzeStmt(const StmtPtr &s, State &st) {
        if (!s) return;
        switch (s->kind) {
            case Stmt::BLOCK:
                for (const auto &sub : s->body) analyzeStmt(sub, st);
                return;
            case Stmt::EXPR_STMT:
                (void)evalExpr(s->expr, st);
                return;
            case Stmt::VAR_DECL: {
                Tokens init;
                if (s->initExpr) init = evalExpr(s->initExpr, st);
                const std::string storage = s->storage.empty() ? "stack" : s->storage;
                if (storage == "heap" && init.empty() && s->initExpr &&
                    s->initExpr->kind != Expr::NEW_EXPR) {
                    // e.g. heap int h = 5; value moved into heap storage
                    auto sit = st.storage.find(s->name);
                    (void)sit;
                }
                st.env[s->name] = init;
                st.storage[s->name] = storage;
                return;
            }
            case Stmt::IF: {
                (void)evalExpr(s->cond, st);
                State thenState = st;
                if (s->thenBranch) analyzeStmt(s->thenBranch, thenState);
                State elseState = st;
                if (s->elseBranch) analyzeStmt(s->elseBranch, elseState);
                mergeInto(thenState, elseState);
                st = thenState;
                return;
            }
            case Stmt::WHILE: {
                (void)evalExpr(s->cond, st);
                for (int iter = 0; iter < 2; ++iter) {
                    State body = st;
                    if (!s->body.empty()) analyzeStmt(s->body[0], body);
                    mergeInto(st, body);
                }
                return;
            }
            case Stmt::DO: {
                for (int iter = 0; iter < 2; ++iter) {
                    State body = st;
                    if (!s->body.empty()) analyzeStmt(s->body[0], body);
                    (void)evalExpr(s->cond, body);
                    mergeInto(st, body);
                }
                return;
            }
            case Stmt::FOR: {
                if (s->init) analyzeStmt(s->init, st);
                (void)evalExpr(s->cond, st);
                for (int iter = 0; iter < 2; ++iter) {
                    State body = st;
                    if (!s->body.empty()) analyzeStmt(s->body[0], body);
                    if (s->incr) analyzeStmt(s->incr, body);
                    mergeInto(st, body);
                }
                return;
            }
            case Stmt::FOR_IN: {
                (void)evalExpr(s->expr, st);
                for (int iter = 0; iter < 2; ++iter) {
                    State body = st;
                    for (const auto &sub : s->body) analyzeStmt(sub, body);
                    mergeInto(st, body);
                }
                return;
            }
            case Stmt::SWITCH: {
                (void)evalExpr(s->cond, st);
                State body = st;
                for (const auto &sub : s->body) analyzeStmt(sub, body);
                mergeInto(st, body);
                return;
            }
            case Stmt::RETURN: {
                Tokens t = evalExpr(s->expr, st);
                handleReturnValue(t);
                return;
            }
            case Stmt::RAISE:
                (void)evalExpr(s->expr, st);
                return;
            case Stmt::LABEL:
                for (const auto &sub : s->body) analyzeStmt(sub, st);
                return;
            case Stmt::EMPTY:
            case Stmt::BREAK:
            case Stmt::CONTINUE:
            case Stmt::GOTO:
            case Stmt::NATIVE_CODE:
            case Stmt::RAW:
                return;
        }
    }

    void analyzeFunction(const std::shared_ptr<Decl> &fn, Summary &outSummary,
                         bool emit) {
        auto fit = fnFile_.find(fn.get());
        if (fit != fnFile_.end()) currentFile_ = fit->second;
        emit_ = emit;
        collectSummary_ = emit ? nullptr : &outSummary;
        nextToken_ = 1;
        runNewTokens_.clear();
        State st;
        for (size_t i = 0; i < fn->params.size(); ++i) {
            const std::string &name = fn->params[i].second;
            if (name.empty()) continue;
            st.env[name] = {static_cast<int>(-static_cast<int>(i) - 1)};
            st.storage[name] = "any";
        }
        analyzeStmt(fn->body, st);
    }
};

} // namespace

size_t checkUseAfterFree(
    const std::vector<std::shared_ptr<::Elica::Parsing::Program>> &programs,
    std::vector<::Elica::Core::Diagnostic> &diagnostics) {
    size_t added = 0;
    UafChecker checker(diagnostics, added);
    checker.run(programs);
    return added;
}

} // namespace Elica::Semantic