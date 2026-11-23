// SPDX-License-Identifier: MIT
#include "features/native_index.h"

#include <fstream>
#include <sstream>
#include <vector>

#include "lexer/lexer.h"

namespace Elica::Features {

namespace Lex = ::Elica::Lexer;
using namespace std;

namespace {

struct Toks {
    const vector<Lex::Token> &v;
    size_t i = 0;
    bool atEnd() const { return i >= v.size(); }
    const Lex::Token &peek(size_t k = 0) const { return v[min(i + k, v.size() - 1)]; }
    const Lex::Token &take() { return v[i++]; }
    bool isKw(const char *kw) const {
        return !atEnd() && !holds_alternative<Lex::ElyToken>(peek().type)
            && !holds_alternative<Lex::CToken>(peek().type)
            && !holds_alternative<Lex::CppToken>(peek().type)
            && peek().lexeme == kw;
    }
    bool isCppKw(Lex::CppToken t) const {
        return !atEnd() && holds_alternative<Lex::CppToken>(peek().type)
            && get<Lex::CppToken>(peek().type) == t;
    }
    bool isIdent() const {
        return !atEnd() && holds_alternative<Lex::CommonToken>(peek().type)
            && get<Lex::CommonToken>(peek().type) == Lex::CommonToken::IDENTIFIER;
    }
    bool isPunct(const char *p) const {
        return !atEnd() && peek().lexeme == p;
    }
};

string join(const vector<string> &parts, const char *sep) {
    string s;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) s += sep;
        s += parts[i];
    }
    return s;
}

// skip ';' at depth 0 (не считаем ';' внутри () [] {}).
void skipToSemicolon(Toks &t) {
    int paren = 0, brack = 0, brace = 0;
    while (!t.atEnd()) {
        const string &l = t.peek().lexeme;
        if (l == "(") paren++;
        else if (l == ")") paren--;
        else if (l == "[") brack++;
        else if (l == "]") brack--;
        else if (l == "{") brace++;
        else if (l == "}") {
            if (brace == 0) return;          // закрытие внешнего блока
            brace--;
        }
        else if (l == ";" && paren == 0 && brack == 0 && brace == 0) {
            t.take();
            return;
        }
        t.take();
    }
}

// пропускает {...} с балансом
void skipBalancedBraces(Toks &t) {
    if (!t.isPunct("{")) return;
    int depth = 0;
    while (!t.atEnd()) {
        const string &l = t.peek().lexeme;
        if (l == "{") depth++;
        else if (l == "}") {
            depth--;
            if (depth == 0) { t.take(); return; }
        }
        t.take();
    }
}

// прочитать идентификатор (если есть)
string takeIdent(Toks &t) {
    if (!t.isIdent()) return {};
    return t.take().lexeme;
}

// рекурсивный обход списка объявлений внутри одного namespace-уровня
void scanDeclLevel(Toks &t, vector<string> &nsStack,
                   unordered_map<string, SymbolKind> &out);

// Регистрирует T name; / T name(...); / T name = init; / extern T name;
// Возвращает true если что-то зарегистрировал.
bool handleGeneralDecl(Toks &t, std::vector<std::string> &nsStack,
                       std::unordered_map<std::string, SymbolKind> &out) {
    // 1. skip storage/qualifier modifiers
    static const std::unordered_set<std::string> mods = {
        "static", "const", "volatile", "inline", "extern", "constexpr",
        "consteval", "constinit", "virtual", "explicit", "friend",
        "register", "mutable", "typename", "auto", "thread_local",
        "__inline", "__inline__", "__restrict", "__restrict__",
    };
    auto isMod = [&](const std::string &s) { return mods.count(s) > 0; };

    // 2. read type: идентификаторы + :: + . + <...> + * + &
    // Простая эвристика: прочитать всё до первого идентификатора,
    // за которым идёт ( ; = { [ — это и есть имя.
    // А до этого — тип.
    
    std::vector<std::string> typeTokens;
    std::string lastIdent;
    size_t beforeParenBackup = 0;
    bool sawTemplate = false;
    
    while (!t.atEnd()) {
        const std::string &l = t.peek().lexeme;
        
        // skip modifiers
        if (t.isIdent() && isMod(l)) { t.take(); continue; }
        
        // template<...> — пропустить args
        if (l == "<") {
            int d = 0;
            while (!t.atEnd()) {
                if (t.isPunct("<")) d++;
                else if (t.isPunct(">") || t.isPunct(">>")) { d--; if (d <= 0) { t.take(); break; } }
                t.take();
            }
            sawTemplate = true;
            continue;
        }
        
        // * и & — часть типа (указатели/ссылки) — но только ПОСЛЕ имени
        // здесь до имени — часть типа
        if (l == "*" || l == "&" || l == "&&") { t.take(); continue; }
        
        if (l == ";") { t.take(); return false; }        // пустое `T;`
        if (l == "{") { skipBalancedBraces(t); return false; }  // блок без имени? пропускаем
        if (l == "}") return false;                       // конец уровня
        
        // Ключевое: идентификатор ПОСЛЕ типа — это имя
        if (t.isIdent()) {
            // Смотрим вперёд: если через 1 токен идёт ( ; = { [ : → это имя
            const std::string &peek1 = t.peek(1).lexeme;
            const bool isName =
                peek1 == "(" || peek1 == ";" || peek1 == "="
                || peek1 == "{" || peek1 == "[" || peek1 == ":"
                || peek1 == ",";   // int a, b, c — WIP: только первое
            
            if (isName && !lastIdent.empty()) {
                // lastIdent — имя (последний идентификатор перед ( ; = { [)
                // Всё что мы прочитали до этого — тип
                break;
            }
            lastIdent = l;
            t.take();
            continue;
        }
        
        // :: — квалификатор
        if (l == "::") { t.take(); continue; }
        
        // Всё остальное — часть типа (числа в array-size и т.п.) — пропускаем
        t.take();
    }
    
    if (lastIdent.empty()) return false;
    
    // 3. Проверяем, что после имени — ( ; = { [
    const std::string &after = t.peek().lexeme;
    SymbolKind kind;
    if (after == "(") {
        kind = SymbolKind::Function;
        // skip параметры + тело
        int paren = 0;
        while (!t.atEnd()) {
            if (t.isPunct("(")) paren++;
            else if (t.isPunct(")")) { paren--; if (paren == 0) { t.take(); break; } }
            t.take();
        }
        // после ) может быть: ; | { ... } | const ... { ... } | = default;
        if (t.isPunct("{")) skipBalancedBraces(t);
        else skipToSemicolon(t);
    } else if (after == ";" || after == "=" || after == "[" || after == "{") {
        kind = SymbolKind::Variable;
        // skip до ; (с балансировкой {} для инициализаторов)
        skipToSemicolon(t);
    } else {
        return false;   // не смогли — пропускаем
    }
    
    // 4. Регистрируем
    std::vector<std::string> parts = nsStack;
    parts.push_back(lastIdent);
    out[join(parts, "::")] = kind;
    return true;
}

// обработка `namespace` (уже съеден keyword)
void handleNamespace(Toks &t, vector<string> &nsStack,
                     unordered_map<string, SymbolKind> &out) {
    string name = takeIdent(t);
    // namespace A = B; — alias, пропускаем
    if (t.isPunct("=")) { skipToSemicolon(t); return; }
    // namespace { ... } — anonymous
    if (t.isPunct("{")) {
        nsStack.push_back(name);       // пустая строка для анонимного
        t.take();                     // '{'
        scanDeclLevel(t, nsStack, out);
        if (t.isPunct("}")) t.take();
        nsStack.pop_back();
        return;
    }
    // вложенные namespace (C++17): namespace A::B { ... }
    vector<string> chain;
    chain.push_back(name);
    while (t.isPunct("::")) {
        t.take();
        chain.push_back(takeIdent(t));
    }
    if (t.isPunct("{")) {
        for (const auto &c : chain) nsStack.push_back(c);
        t.take();
        scanDeclLevel(t, nsStack, out);
        if (t.isPunct("}")) t.take();
        for (size_t k = 0; k < chain.size(); ++k) nsStack.pop_back();
    }
}

// обработка class/struct/union/enum
void handleClassLike(Toks &t, vector<string> &nsStack, SymbolKind kind,
                     unordered_map<string, SymbolKind> &out) {
    // может быть: `class __attribute__((...)) X` — пока пропускаем
    while (t.isCppKw(Lex::CppToken::KW_ALIGNAS) || t.isPunct("__attribute__"))
        skipToSemicolon(t); // crude, но лучше, чем ничего
    string name = takeIdent(t);
    if (name.empty()) { skipToSemicolon(t); return; }

    // полное имя
    vector<string> parts = nsStack;
    parts.push_back(name);
    out[join(parts, "::")] = kind;

    // base-clause: `: public Base, ...` — пропускаем до `{` или `;`
    while (!t.atEnd() && !t.isPunct("{") && !t.isPunct(";")) t.take();

    if (t.isPunct("{")) {
        vector<string> inner = nsStack;
        inner.push_back(name);
        t.take();
        scanDeclLevel(t, inner, out);       // nested types
        if (t.isPunct("}")) t.take();
        // после '}' может быть `;` или `x;` (variable) — пропускаем
        skipToSemicolon(t);
    } else if (t.isPunct(";")) {
        t.take();
    }
}

// `using X = Y;` / `using namespace N;` / `using N::x;`
void handleUsing(Toks &t, vector<string> &nsStack,
                 unordered_map<string, SymbolKind> &out) {
    if (t.isKw("namespace")) {
        t.take();
        skipToSemicolon(t);
        return;
    }
    string name = takeIdent(t);
    if (name.empty()) { skipToSemicolon(t); return; }
    if (t.isPunct("=")) {
        vector<string> parts = nsStack;
        parts.push_back(name);
        out[join(parts, "::")] = SymbolKind::Type;   // alias — считаем типом
    }
    skipToSemicolon(t);
}

// `typedef T Name;` — Name = последний идентификатор до ';'
void handleTypedef(Toks &t, vector<string> &nsStack,
                   unordered_map<string, SymbolKind> &out) {
    string lastName;
    int paren = 0;
    while (!t.atEnd()) {
        const string &l = t.peek().lexeme;
        if (l == "(") paren++;
        else if (l == ")") paren--;
        else if (l == ";" && paren == 0) { t.take(); break; }
        if (t.isIdent()) lastName = t.peek().lexeme;
        t.take();
    }
    if (!lastName.empty()) {
        vector<string> parts = nsStack;
        parts.push_back(lastName);
        out[join(parts, "::")] = SymbolKind::Type;
    }
}

void scanDeclLevel(Toks &t, std::vector<std::string> &nsStack,
                   std::unordered_map<std::string, SymbolKind> &out) {
    while (!t.atEnd()) {
        const std::string &l = t.peek().lexeme;
        if (l == "}" || l == ";") return;

        if (l == "namespace") { t.take(); handleNamespace(t, nsStack, out); continue; }
        if (l == "class" || l == "struct" || l == "union" || l == "enum") {
            t.take();
            if (l == "enum" && (t.isKw("class") || t.isKw("struct"))) t.take();
            handleClassLike(t, nsStack, SymbolKind::Type, out);
            continue;
        }
        if (l == "using")   { t.take(); handleUsing(t, nsStack, out); continue; }
        if (l == "typedef") { t.take(); handleTypedef(t, nsStack, out); continue; }
        if (l == "template") {
            // template <...> T foo(...); — skip <...>, потом handleGeneralDecl
            t.take();
            if (t.isPunct("<")) {
                int d = 0;
                while (!t.atEnd()) {
                    if (t.isPunct("<")) d++;
                    else if (t.isPunct(">") || t.isPunct(">>")) { d--; if (d <= 0) { t.take(); break; } }
                    t.take();
                }
            }
            // после <> — обычный decl
            handleGeneralDecl(t, nsStack, out);
            continue;
        }
        if (l == "extern") {
            t.take();
            if (t.isPunct("\"")) {
                // extern "C" { ... }
                t.take();
                if (t.isPunct("{")) {
                    t.take();
                    scanDeclLevel(t, nsStack, out);
                    if (t.isPunct("}")) t.take();
                }
                continue;
            }
            // extern T name; — обычный decl
            handleGeneralDecl(t, nsStack, out);
            continue;
        }
        if (l == "{") { skipBalancedBraces(t); continue; }

        // обычный decl
        if (!handleGeneralDecl(t, nsStack, out)) {
            // не смогли — пропускаем как раньше
            int paren = 0;
            while (!t.atEnd() && !(t.isPunct(";") && paren == 0) && !(t.isPunct("{") && paren == 0)) {
                if (t.isPunct("(")) paren++;
                else if (t.isPunct(")")) paren--;
                t.take();
            }
            if (t.isPunct("{")) skipBalancedBraces(t);
            else if (t.isPunct(";")) t.take();
        }
    }
}

} // namespace

void NativeSymbolIndex::indexHeader(const fs::path &header) {
    if (headerMtimes_.count(header)) return;
    
    std::error_code ec;
    auto mt = fs::last_write_time(header, ec);
    if (ec) return;
    auto sz = fs::file_size(header, ec);
    if (ec) return;
    
    std::ifstream f(header, std::ios::binary);
    if (!f.is_open()) return;
    std::ostringstream ss;
    ss << f.rdbuf();
    indexSource(ss.str(), header);
    
    headerMtimes_[header] = mt;
    headerSizes_[header] = sz;
}

void NativeSymbolIndex::indexSource(const std::string &source, const fs::path &origin) {
    Lex::Lexer lx(source, Lex::LexerLanguage::CPP);
    auto toks = lx.tokenize();

    std::vector<Lex::Token> stripped;
    stripped.reserve(toks.size());
    for (size_t i = 0; i < toks.size(); ++i) {
        const bool isHash = std::holds_alternative<Lex::CommonToken>(toks[i].type)
            && std::get<Lex::CommonToken>(toks[i].type) == Lex::CommonToken::HASH
            && toks[i].position.column == 1;
        if (!isHash) { stripped.push_back(toks[i]); continue; }
        const size_t startLine = toks[i].position.line;
        while (i < toks.size() && toks[i].position.line == startLine) ++i;
        --i;   // компенсируем ++ в for
    }
    
    Toks t{stripped};
    vector<string> nsStack;
    unordered_map<string, SymbolKind> found;
    scanDeclLevel(t, nsStack, found);
    for (auto &[k, v] : found) record(k, v);
}

SymbolKind NativeSymbolIndex::lookup(const string &qualified) const {
    auto it = symbols_.find(qualified);
    return (it == symbols_.end()) ? SymbolKind::Unknown : it->second;
}

SymbolKind NativeSymbolIndex::lookupChain(const vector<string> &parts) const {
    if (parts.empty()) return SymbolKind::Unknown;
    string q = parts[0];
    SymbolKind k = lookup(q);
    for (size_t i = 1; i < parts.size(); ++i) {
        q += "::" + parts[i];
        auto it = symbols_.find(q);
        if (it == symbols_.end()) return k;   // последнее, что знаем
        k = it->second;
    }
    return k;
}

bool NativeSymbolIndex::loadCache(const fs::path &cacheFile) {
    std::ifstream f(cacheFile);
    if (!f.is_open()) return false;
    
    nlohmann::json j;
    try { f >> j; } catch (...) { return false; }
    
    if (j.value("version", 0) != 1) return false;
    
    // 1. Проверить все header-ы: mtime/size совпадают?
    for (const auto &[pathStr, info] : j["headers"].items()) {
        fs::path p(pathStr);
        if (!fs::exists(p)) return false;
        std::error_code ec;
        auto mt = fs::last_write_time(p, ec);
        if (ec) return false;
        if (mt.time_since_epoch().count() != info["mtime"].get<int64_t>()) return false;
        if (fs::file_size(p, ec) != info["size"].get<uintmax_t>()) return false;
    }
    
    // 2. Загрузить символы
    symbols_.clear();
    headerMtimes_.clear();
    headerSizes_.clear();
    for (const auto &[k, v] : j["symbols"].items()) {
        symbols_[k] = static_cast<SymbolKind>(v.get<int>());
    }
    for (const auto &[pathStr, info] : j["headers"].items()) {
        fs::path p(pathStr);
        headerMtimes_[p] = fs::last_write_time(p);
        headerSizes_[p] = fs::file_size(p);
    }
    return true;
}

void NativeSymbolIndex::saveCache(const fs::path &cacheFile) const {
    fs::create_directories(cacheFile.parent_path());
    
    nlohmann::json j;
    j["version"] = 1;
    
    nlohmann::json headers = nlohmann::json::object();
    for (const auto &[p, mt] : headerMtimes_) {
        std::error_code ec;
        auto size = headerSizes_.count(p) ? headerSizes_.at(p) : fs::file_size(p, ec);
        headers[p.string()] = {
            {"mtime", mt.time_since_epoch().count()},
            {"size", size},
        };
    }
    j["headers"] = headers;
    
    nlohmann::json syms = nlohmann::json::object();
    for (const auto &[k, v] : symbols_) syms[k] = static_cast<int>(v);
    j["symbols"] = syms;
    
    std::ofstream f(cacheFile);
    f << j.dump(2);
}

} // namespace Elica::Features