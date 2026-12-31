/**
 * @file sstlsllivecheck.cpp
 * @brief The script editor's live check: the LSL errors and warnings a
 *        tolerant parse and a type check find while the script is typed.
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * SoapStorm Viewer Source Code
 * Copyright (C) 2026, squeedledorf
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 * $/LicenseInfo$
 */

// Ported from Borealis (squeedledorf), ui/scripts/symbols.rs and lint.rs at
// 3f4f630: see sstlsllivecheck.h. Standard library only, no viewer header.
//
// The rules, as LSL's compiler rejects them (lslint's verdicts):
//  errors   - syntax errors the parse can pin down (an unexpected token, a
//             missing one, a bracket, string or comment never closed, a closer
//             with no opener, a for without its condition, a global or
//             function after the states, a state before default, no state at
//             all); an undeclared name, function, state or label; a wrong
//             argument count or type; operators on types the compiler refuses;
//             an assignment of the wrong type, or to what is not a variable; a
//             return of the wrong type, a value returned from an event, a typed
//             function missing a return on some path; a global initialised
//             with what is not a constant; a list in a list; an unknown event,
//             one with the wrong parameters, one declared twice in a state; a
//             name declared twice in one scope; a # line with the
//             preprocessor off.
//  warnings - unused locals, function parameters, globals, functions and
//             labels; a local or parameter hiding another; code after return,
//             state or jump; if (a = b); an if whose body is only ;.
// With the preprocessor on, a script with #define or #include lines gets no
// unknown-name and no duplicate errors (a macro or an included file may
// declare the name, each copy may sit in its own #if branch), no unused-global
// or unused-function warnings and no "no state" error.
//
// The missing-return rule follows lslint and the compiler: a function whose
// only return is inside a loop does not return on every path.

#include "sstlsllivecheck.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string_view>
#include <tuple>

namespace SSTLiveCheck
{
namespace
{
    // Deeper than this many nested statements and expressions (a bracket
    // counts two), the check stops: no script needs it, and the parse
    // recurses, on a worker thread's stack.
    constexpr int MAX_DEPTH = 400;

    using sv = std::string_view;

    // ---- characters ----

    // The code point at byte i and its length; a broken byte reads as one
    // character of its own.
    uint32_t decode(const std::string& s, size_t i, size_t& len)
    {
        const unsigned char c = (unsigned char)s[i];
        int extra = c < 0x80 ? 0 : (c >> 5) == 0x6 ? 1 : (c >> 4) == 0xE ? 2 : (c >> 3) == 0x1E ? 3 : -1;
        if (extra < 0 || i + extra >= s.size() + (extra == 0 ? 1 : 0))
        {
            len = 1;
            return c < 0x80 ? c : 0xFFFD;
        }
        uint32_t cp = extra == 0 ? c : extra == 1 ? (c & 0x1F) : extra == 2 ? (c & 0x0F) : (c & 0x07);
        for (int k = 1; k <= extra; ++k)
        {
            const unsigned char n = (unsigned char)s[i + k];
            if ((n & 0xC0) != 0x80)
            {
                len = 1;
                return 0xFFFD;
            }
            cp = (cp << 6) | (n & 0x3F);
        }
        len = extra + 1;
        return cp;
    }

    bool isSpace(uint32_t c)
    {
        return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680
            || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F
            || c == 0x3000;
    }

    // Punctuation and symbols outside ASCII: each is a token of its own (a
    // pasted curly quote), not part of a name. Every other non-ASCII
    // character counts as a letter, close enough for names LSL refuses anyway.
    bool isSymbol(uint32_t c)
    {
        if (c >= 0xA1 && c <= 0xBF)
        {
            return c != 0xAA && c != 0xB2 && c != 0xB3 && c != 0xB5 && c != 0xB9 && c != 0xBA
                && c != 0xBC && c != 0xBD && c != 0xBE;
        }
        return c == 0xD7 || c == 0xF7 || (c >= 0x200B && c <= 0x2027) || (c >= 0x2030 && c <= 0x206F) || c == 0xFEFF
            || (c >= 0x2190 && c <= 0x23FF) || (c >= 0x2500 && c <= 0x2BFF) || (c >= 0x3001 && c <= 0x3004)
            || (c >= 0x3008 && c <= 0x3020) || c == 0x3030 || (c >= 0x303D && c <= 0x303F)
            || (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xFF01 && c <= 0xFF0F) || (c >= 0x1F000 && c <= 0x1FAFF);
    }

    bool isLetter(uint32_t c)
    {
        if (c < 0x80)
        {
            return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        }
        return c != 0xFFFD && !isSpace(c) && !isSymbol(c);
    }

    bool isNameChar(uint32_t c)
    {
        return isLetter(c) || (c >= '0' && c <= '9');
    }

    bool isDigit(char c)
    {
        return c >= '0' && c <= '9';
    }

    bool isHexDigit(char c)
    {
        return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }

    // ---- types ----

    bool isType(sv word)
    {
        return word == "integer" || word == "float" || word == "string" || word == "key" || word == "vector"
            || word == "rotation" || word == "quaternion" || word == "list";
    }

    Type typeOf(sv word)
    {
        Type t = Type::Any;
        typeFromWord(std::string(word), t);
        return t;
    }

    bool numeric(Type t)
    {
        return t == Type::Integer || t == Type::Float;
    }

    bool stringy(Type t)
    {
        return t == Type::String || t == Type::Key;
    }

    // A value of type `value` may be stored where `slot` is expected
    // (assignment, initializer, argument, return).
    bool assignable(Type slot, Type value)
    {
        if (slot == Type::Any || value == Type::Any)
        {
            return true;
        }
        switch (slot)
        {
        case Type::Integer: return value == Type::Integer;
        case Type::Float: return numeric(value);
        case Type::String:
        case Type::Key: return stringy(value);
        case Type::Vector: return value == Type::Vector;
        case Type::Rotation: return value == Type::Rotation;
        case Type::List: return value == Type::List;
        default: return false;
        }
    }

    // The result of `l op r`; false when LSL rejects the pair.
    bool binary(sv op, Type l, Type r, Type& out)
    {
        using T = Type;
        if (l == T::Any || r == T::Any)
        {
            out = T::Any;
            return true;
        }
        auto give = [&out](T t) { out = t; return true; };
        const bool nn = numeric(l) && numeric(r);
        if (op == "+")
        {
            if (l == T::Integer && r == T::Integer) return give(T::Integer);
            if (nn) return give(T::Float);
            if (l == T::String && r == T::String) return give(T::String);
            if (l == T::Vector && r == T::Vector) return give(T::Vector);
            if (l == T::Rotation && r == T::Rotation) return give(T::Rotation);
            if ((l == T::List && r == T::Void) || (l == T::Void && r == T::List)) return false;
            if (l == T::List || r == T::List) return give(T::List);
            return false;
        }
        if (op == "-")
        {
            if (l == T::Integer && r == T::Integer) return give(T::Integer);
            if (nn) return give(T::Float);
            if (l == T::Vector && r == T::Vector) return give(T::Vector);
            if (l == T::Rotation && r == T::Rotation) return give(T::Rotation);
            return false;
        }
        if (op == "*")
        {
            if (l == T::Integer && r == T::Integer) return give(T::Integer);
            if (nn) return give(T::Float);
            if (numeric(l) && r == T::Vector) return give(T::Vector);
            if (l == T::Vector && numeric(r)) return give(T::Vector);
            if (l == T::Vector && r == T::Vector) return give(T::Float);
            if (l == T::Vector && r == T::Rotation) return give(T::Vector);
            if (l == T::Rotation && r == T::Rotation) return give(T::Rotation);
            return false;
        }
        if (op == "/")
        {
            if (l == T::Integer && r == T::Integer) return give(T::Integer);
            if (nn) return give(T::Float);
            if (l == T::Vector && numeric(r)) return give(T::Vector);
            if (l == T::Vector && r == T::Rotation) return give(T::Vector);
            if (l == T::Rotation && r == T::Rotation) return give(T::Rotation);
            return false;
        }
        if (op == "%")
        {
            if (l == T::Integer && r == T::Integer) return give(T::Integer);
            if (l == T::Vector && r == T::Vector) return give(T::Vector);
            return false;
        }
        if (op == "==" || op == "!=")
        {
            if (nn || (stringy(l) && stringy(r)) || (l == T::Vector && r == T::Vector)
                || (l == T::Rotation && r == T::Rotation) || (l == T::List && r == T::List))
            {
                return give(T::Integer);
            }
            return false;
        }
        if (op == "<" || op == ">" || op == "<=" || op == ">=")
        {
            return nn ? give(T::Integer) : false;
        }
        if (op == "&&" || op == "||" || op == "&" || op == "|" || op == "^" || op == "<<" || op == ">>")
        {
            return (l == T::Integer && r == T::Integer) ? give(T::Integer) : false;
        }
        return false;
    }

    // `l op= r`: the compound assignments LSL accepts, by the type stored.
    bool compound(sv op, Type l, Type r)
    {
        using T = Type;
        if (l == T::Any || r == T::Any)
        {
            return true;
        }
        const bool base = (l == T::Integer && r == T::Integer) || (l == T::Float && numeric(r));
        if (op == "+=")
        {
            return base || (l == T::String && r == T::String) || (l == T::Vector && r == T::Vector)
                || (l == T::Rotation && r == T::Rotation) || (l == T::List && r != T::Void);
        }
        if (op == "-=")
        {
            return base || (l == T::Vector && r == T::Vector) || (l == T::Rotation && r == T::Rotation);
        }
        if (op == "*=" || op == "/=")
        {
            return base || (l == T::Vector && (numeric(r) || r == T::Rotation)) || (l == T::Rotation && r == T::Rotation);
        }
        if (op == "%=")
        {
            return (l == T::Integer && r == T::Integer) || (l == T::Vector && r == T::Vector);
        }
        return false;
    }

    // ---- problems ----

    enum class Code
    {
        Syntax,          // a: the unexpected token, empty at the end of the text
        Expected,        // a: what was expected before the token at the range
        Unclosed,        // a: the opener never closed
        Unmatched,       // a: the closer with no opener
        Undeclared,      // a: name
        UnknownFunction, // a: name
        UnknownState,    // a: name
        UnknownLabel,    // a: name
        ArgCount,        // a: function, n1: expected, n2: given
        ArgType,         // a: function, n1: index, l: given, b: param, r: its type
        Operator,        // a: op, l, r (unary when !has_r)
        Assign,          // a: name, l: its type, r: given
        NotAssignable,
        Return,          // l: the function's type, r: given
        MissingReturn,   // a: function
        EventReturn,
        NotConstant,
        ListInList,
        UnknownEvent,    // a: name
        EventParamCount, // a: event, n1: expected
        EventParamType,  // a: event, n1: index, l: given, b: "type name" expected
        Directive,
        AssignCondition,
        EmptyIf,
        Unreachable
    };

    struct Problem
    {
        size_t start = 0;
        size_t end = 0;
        Severity severity = Severity::Error;
        Code code = Code::Syntax;
        std::string a;
        std::string b;
        Type l = Type::Any;
        Type r = Type::Any;
        bool has_r = false;
        size_t n1 = 0;
        size_t n2 = 0;

        bool operator==(const Problem& o) const
        {
            return start == o.start && end == o.end && severity == o.severity && code == o.code && a == o.a
                && b == o.b && l == o.l && r == o.r && has_r == o.has_r && n1 == o.n1 && n2 == o.n2;
        }
    };

    Problem problem(Severity severity, size_t start, size_t end, Code code, std::string a = std::string())
    {
        Problem p;
        p.start = start;
        p.end = end;
        p.severity = severity;
        p.code = code;
        p.a = std::move(a);
        return p;
    }

    Problem error(size_t start, size_t end, Code code, std::string a = std::string())
    {
        return problem(Severity::Error, start, end, code, std::move(a));
    }

    Problem warning(size_t start, size_t end, Code code)
    {
        return problem(Severity::Warning, start, end, code);
    }

    // ---- tokens ----

    enum class K
    {
        Ident,
        Int,
        Float,
        Str,
        Op,
        Eof
    };

    struct Tok
    {
        size_t start = 0;
        size_t end = 0;
        K k = K::Eof;
        sv s;
    };

    const sv OPERATORS[] = { "==", "!=", "<=", ">=", "&&", "||", "<<", ">>", "++", "--", "+=", "-=", "*=", "/=", "%=" };
    const sv KEYWORDS[] = { "if", "else", "for", "do", "while", "jump", "return", "state", "default" };

    bool isKeyword(sv word)
    {
        return std::find(std::begin(KEYWORDS), std::end(KEYWORDS), word) != std::end(KEYWORDS);
    }

    bool isOperator(sv text)
    {
        return std::find(std::begin(OPERATORS), std::end(OPERATORS), text) != std::end(OPERATORS);
    }

    // The end of the number starting at byte `at`: hexadecimal, or digits
    // with a fraction and an exponent, a float perhaps ending in f as in C.
    size_t numberEnd(const std::string& s, size_t at)
    {
        size_t end = at;
        if (s[end] == '0' && end + 1 < s.size() && (s[end + 1] == 'x' || s[end + 1] == 'X'))
        {
            end += 2;
            while (end < s.size() && isHexDigit(s[end])) ++end;
            return end;
        }
        while (end < s.size() && isDigit(s[end])) ++end;
        bool is_float = false;
        if (end < s.size() && s[end] == '.')
        {
            is_float = true;
            ++end;
            while (end < s.size() && isDigit(s[end])) ++end;
        }
        if (end < s.size() && (s[end] == 'e' || s[end] == 'E'))
        {
            size_t exponent = end + 1;
            if (exponent < s.size() && (s[exponent] == '+' || s[exponent] == '-')) ++exponent;
            const size_t digits = exponent;
            while (exponent < s.size() && isDigit(s[exponent])) ++exponent;
            if (exponent != digits)
            {
                end = exponent;
                is_float = true;
            }
        }
        if (is_float && end < s.size() && (s[end] == 'f' || s[end] == 'F')) ++end;
        return end;
    }

    // Only blanks between the start of the line and byte `at`.
    bool lineBlankBefore(const std::string& s, size_t at)
    {
        size_t i = at;
        while (i > 0 && s[i - 1] != '\n') --i;
        while (i < at)
        {
            size_t len = 1;
            if (!isSpace(decode(s, i, len))) return false;
            i += len;
        }
        return true;
    }

    // The code tokens of `s`, operators joined, an Eof token last; the
    // problems of the lexing itself.
    std::vector<Tok> tokenize(const std::string& s, bool preprocessor, std::vector<Problem>& problems, bool& directives)
    {
        std::vector<Tok> out;
        out.reserve(s.size() / 3 + 1);
        size_t i = 0;
        while (i < s.size())
        {
            const size_t start = i;
            size_t len = 1;
            const uint32_t c = decode(s, i, len);
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '/')
            {
                const size_t nl = s.find('\n', i);
                i = nl == std::string::npos ? s.size() : nl;
                continue;
            }
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '*')
            {
                const size_t close = s.find("*/", i + 2);
                if (close == std::string::npos)
                {
                    problems.push_back(error(start, start + 2, Code::Unclosed, "/*"));
                    i = s.size();
                }
                else
                {
                    i = close + 2;
                }
                continue;
            }
            if (c == '#' && lineBlankBefore(s, i))
            {
                size_t nl = s.find('\n', i);
                while (nl != std::string::npos && nl > 0 && (s[nl - 1] == '\\' || (s[nl - 1] == '\r' && nl > 1 && s[nl - 2] == '\\')))
                    nl = s.find('\n', nl + 1);
                i = nl == std::string::npos ? s.size() : nl;
                sv line(s.data() + start, i - start);
                size_t k = 0;
                while (k < line.size() && line[k] == '#') ++k;
                while (k < line.size())
                {
                    size_t l = 1;
                    if (!isSpace(decode(s, start + k, l))) break;
                    k += l;
                }
                const sv directive = line.substr(k);
                if (directive.substr(0, 6) == "define" || directive.substr(0, 7) == "include" || directive.substr(0, 2) == "if" || directive.substr(0, 4) == "elif" || directive.substr(0, 4) == "else")
                {
                    directives = true;
                }
                if (!preprocessor)
                {
                    problems.push_back(error(start, start + 1, Code::Directive));
                }
                continue;
            }
            Tok t;
            t.start = start;
            if (c == '"')
            {
                bool closed = false;
                i += 1;
                while (i < s.size())
                {
                    const char ch = s[i++];
                    if (ch == '"')
                    {
                        closed = true;
                        break;
                    }
                    if (ch == '\\' && i < s.size())
                    {
                        size_t l = 1;
                        decode(s, i, l);
                        i += l;
                    }
                }
                if (!closed)
                {
                    problems.push_back(error(start, start + 1, Code::Unclosed, "\""));
                }
                t.k = K::Str;
            }
            else if (c < 0x80 && (isDigit((char)c) || (c == '.' && i + 1 < s.size() && isDigit(s[i + 1]))))
            {
                i = numberEnd(s, i);
                const sv text(s.data() + start, i - start);
                const bool hex = text.size() > 1 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
                t.k = (!hex && text.find_first_of(".eE") != sv::npos) ? K::Float : K::Int;
            }
            else if (isLetter(c))
            {
                i += len;
                while (i < s.size())
                {
                    size_t l = 1;
                    if (!isNameChar(decode(s, i, l))) break;
                    i += l;
                }
                t.k = K::Ident;
            }
            else if (isSpace(c))
            {
                i += len;
                while (i < s.size())
                {
                    size_t l = 1;
                    if (!isSpace(decode(s, i, l))) break;
                    i += l;
                }
                continue;
            }
            else
            {
                i += len;
                t.k = K::Op;
            }
            t.end = i;
            t.s = sv(s.data() + t.start, t.end - t.start);
            if (t.k == K::Op && !out.empty())
            {
                Tok& last = out.back();
                if (last.k == K::Op && last.end == t.start && last.s.size() == 1
                    && isOperator(sv(s.data() + last.start, t.end - last.start)))
                {
                    last.end = t.end;
                    last.s = sv(s.data() + last.start, last.end - last.start);
                    continue;
                }
            }
            out.push_back(t);
        }
        Tok eof;
        eof.start = eof.end = s.size();
        eof.k = K::Eof;
        eof.s = sv();
        out.push_back(eof);
        return out;
    }

    // Unbalanced (, [ and {: the plainest syntax errors.
    void brackets(const std::vector<Tok>& tokens, std::vector<Problem>& problems)
    {
        std::vector<const Tok*> stack;
        for (const Tok& t : tokens)
        {
            if (t.k != K::Op) continue;
            if (t.s == "(" || t.s == "[" || t.s == "{")
            {
                stack.push_back(&t);
            }
            else if (t.s == ")" || t.s == "]" || t.s == "}")
            {
                const sv open = t.s == ")" ? "(" : t.s == "]" ? "[" : "{";
                if (!stack.empty() && stack.back()->s == open)
                {
                    stack.pop_back();
                    continue;
                }
                size_t at = stack.size();
                while (at > 0 && stack[at - 1]->s != open) --at;
                if (at > 0)
                {
                    // the openers above it were never closed
                    for (size_t k = at; k < stack.size(); ++k)
                    {
                        problems.push_back(error(stack[k]->start, stack[k]->end, Code::Unclosed, std::string(stack[k]->s)));
                    }
                    stack.resize(at - 1);
                }
                else
                {
                    problems.push_back(error(t.start, t.end, Code::Unmatched, std::string(t.s)));
                }
            }
        }
        for (const Tok* o : stack)
        {
            problems.push_back(error(o->start, o->end, Code::Unclosed, std::string(o->s)));
        }
    }

    // ---- the index ----

    enum class SymKind
    {
        Global,
        Function,
        Param,
        Local,
        State,
        Event,
        Label
    };

    enum class ScopeKind
    {
        Global,
        State,
        Function,
        Event,
        Block
    };

    struct Symbol
    {
        sv name;
        SymKind kind = SymKind::Global;
        Type ty = Type::Any; // a variable's type, a function's return type
        size_t name_start = 0;
        size_t name_end = 0;
        size_t scope = 0;
        std::vector<std::pair<Type, std::string>> params;
    };

    struct Scope
    {
        size_t parent = 0; // the global scope is its own parent
        ScopeKind kind = ScopeKind::Global;
    };

    // An expression's type and what it is.
    struct E
    {
        Type ty = Type::Any;
        long target = -1; // the variable it names, when it can be assigned to
        bool assign = false; // an assignment not wrapped in parentheses
        size_t start = 0;
        size_t end = 0;
    };

    // What a statement does to the code after it.
    struct Flow
    {
        bool returns = false; // every path through it returns (or changes state)
        bool exits = false; // no path falls through to the next statement
        bool label = false;
    };

    struct Function
    {
        Type ret = Type::Void;
        bool event = false;
        std::vector<std::pair<sv, size_t>> labels;
        std::vector<std::pair<sv, std::pair<size_t, size_t>>> jumps;
    };

    // Token `i` starts, at column 0, a state or a typed function: a body above
    // it that never closed ends there (half-typed code).
    bool topDeclaration(const std::string& source, const std::vector<Tok>& t, size_t i)
    {
        if (i >= t.size() || t[i].k != K::Ident) return false;
        auto get = [&](size_t n) { return i + n < t.size() ? t[i + n].s : sv(); };
        auto ident = [&](size_t n) { return i + n < t.size() && t[i + n].k == K::Ident; };
        const Tok& first = t[i];
        const bool line_start = first.start == 0 || source[first.start - 1] == '\n';
        return line_start
            && ((first.s == "default" && get(1) == "{") || (first.s == "state" && ident(1) && get(2) == "{")
                || (isType(first.s) && ident(1) && get(2) == "("));
    }

    class Parser
    {
    public:
        Parser(const std::string& source, std::vector<Tok> tokens, const Catalogue& catalogue, bool preprocessor, bool directives)
        :   mSource(source),
            mT(std::move(tokens)),
            mCatalogue(catalogue),
            mPreprocessor(preprocessor),
            mDirectives(directives)
        {
            mScopes.push_back(Scope());
            mOpen.emplace_back(0, std::vector<std::pair<sv, size_t>>());
        }

        void run()
        {
            prepass();
            script();
        }

        std::vector<Problem> mProblems;
        std::vector<Symbol> mSymbols;
        std::vector<Scope> mScopes;
        std::vector<size_t> mRefs; // the symbol of each use
        bool mAbandoned = false;
        size_t mAbandonedAt = 0;

    private:
        struct Depth
        {
            Parser& p;
            explicit Depth(Parser& parser) : p(parser)
            {
                if (++p.mDepth > MAX_DEPTH && !p.mAbandoned)
                {
                    p.mAbandoned = true;
                    p.mAbandonedAt = p.mT[std::min(p.mI, p.mT.size() - 1)].start;
                }
            }
            ~Depth() { --p.mDepth; }
        };

        const Tok& peek() const
        {
            return mAbandoned ? mT.back() : mT[std::min(mI, mT.size() - 1)];
        }

        const Tok& ahead(size_t n) const
        {
            return mAbandoned ? mT.back() : mT[std::min(mI + n, mT.size() - 1)];
        }

        bool eof() const { return peek().k == K::Eof; }

        bool is(sv s) const
        {
            const Tok& t = peek();
            return t.k != K::Eof && t.k != K::Str && t.s == s;
        }

        Tok bump()
        {
            Tok t = peek();
            if (t.k != K::Eof) ++mI;
            return t;
        }

        bool eat(sv s)
        {
            if (is(s))
            {
                ++mI;
                return true;
            }
            return false;
        }

        size_t previousEnd() const
        {
            return mI == 0 ? 0 : mT[std::min(mI, mT.size()) - 1].end;
        }

        bool expect(sv s)
        {
            if (eat(s)) return true;
            if (!mPanic)
            {
                // at the end of the line it belongs to, not at the next token
                mPanic = true;
                const size_t at = previousEnd();
                mProblems.push_back(error(at, at, Code::Expected, std::string(s)));
            }
            return false;
        }

        void syntax()
        {
            if (mPanic) return;
            mPanic = true;
            const Tok& t = peek();
            if (t.k == K::Eof)
            {
                mProblems.push_back(error(t.start, t.start, Code::Syntax));
            }
            else
            {
                mProblems.push_back(error(t.start, t.end, Code::Syntax, std::string(t.s)));
            }
        }

        size_t scope() const { return mOpen.empty() ? 0 : mOpen.back().first; }

        size_t pushScope(ScopeKind kind)
        {
            const size_t id = mScopes.size();
            Scope s;
            s.parent = scope();
            s.kind = kind;
            mScopes.push_back(s);
            mOpen.emplace_back(id, std::vector<std::pair<sv, size_t>>());
            return id;
        }

        void popScope()
        {
            if (!mOpen.empty()) mOpen.pop_back();
        }

        size_t symbol(const Tok& name, SymKind kind, Type ty)
        {
            Symbol s;
            s.name = name.s;
            s.kind = kind;
            s.ty = ty;
            s.name_start = name.start;
            s.name_end = name.end;
            s.scope = scope();
            mSymbols.push_back(std::move(s));
            return mSymbols.size() - 1;
        }

        bool newer(sv name, const std::unordered_set<std::string>& set) const
        {
            return !set.empty() && set.count(std::string(name)) != 0;
        }

        const Signature* catalogueFunction(sv name) const
        {
            auto it = mCatalogue.functions.find(std::string(name));
            return it == mCatalogue.functions.end() ? nullptr : &it->second;
        }

        const Signature* catalogueEvent(sv name) const
        {
            auto it = mCatalogue.events.find(std::string(name));
            return it == mCatalogue.events.end() ? nullptr : &it->second;
        }

        // Declarations at the top level, so that a function may call one
        // written after it and use a global declared after it.
        void prepass()
        {
            size_t depth = 0;
            bool boundary = true;
            size_t i = 0;
            while (i < mT.size())
            {
                const Tok t = mT[i];
                if (t.k == K::Op)
                {
                    if (t.s == "{" || t.s == "(" || t.s == "[") ++depth;
                    else if ((t.s == "}" || t.s == ")" || t.s == "]") && depth > 0) --depth;
                    boundary = depth == 0 && (t.s == ";" || t.s == "}");
                    ++i;
                    continue;
                }
                if (depth > 0 && topDeclaration(mSource, mT, i))
                {
                    depth = 0;
                    boundary = true;
                }
                if (depth == 0 && boundary && t.k == K::Ident)
                {
                    const Tok* next = i + 1 < mT.size() ? &mT[i + 1] : nullptr;
                    const Tok* after = i + 2 < mT.size() ? &mT[i + 2] : nullptr;
                    if (t.s == "default")
                    {
                        const size_t id = symbol(t, SymKind::State, Type::Void);
                        mStates.emplace(t.s, id);
                        mDeclared[t.start] = id;
                    }
                    else if (t.s == "state" && next && next->k == K::Ident)
                    {
                        const size_t id = symbol(*next, SymKind::State, Type::Void);
                        mStates.emplace(next->s, id);
                        mDeclared[next->start] = id;
                        ++i;
                    }
                    else if (isType(t.s) && next && next->k == K::Ident)
                    {
                        const Type ty = typeOf(t.s);
                        if (after && after->s == "(")
                        {
                            const size_t id = symbol(*next, SymKind::Function, ty);
                            mSymbols[id].params = headerParams(i + 3);
                            mFunctions.emplace(next->s, id);
                            mDeclared[next->start] = id;
                        }
                        else
                        {
                            const size_t id = symbol(*next, SymKind::Global, ty);
                            mGlobals.emplace(next->s, id);
                            mDeclared[next->start] = id;
                        }
                        ++i;
                    }
                    else if (!isKeyword(t.s) && next && next->s == "(" && next->k == K::Op)
                    {
                        const size_t id = symbol(t, SymKind::Function, Type::Void);
                        mSymbols[id].params = headerParams(i + 2);
                        mFunctions.emplace(t.s, id);
                        mDeclared[t.start] = id;
                    }
                }
                boundary = false;
                ++i;
            }
        }

        // `type name, type name` from token `i` to the closing parenthesis.
        std::vector<std::pair<Type, std::string>> headerParams(size_t i) const
        {
            std::vector<std::pair<Type, std::string>> params;
            while (i + 1 < mT.size())
            {
                const Tok& ty = mT[i];
                const Tok& name = mT[i + 1];
                if (ty.s == ")" || !isType(ty.s) || name.k != K::Ident) break;
                params.emplace_back(typeOf(ty.s), std::string(name.s));
                i += 2;
                if (i >= mT.size() || mT[i].s != ",") break;
                ++i;
            }
            return params;
        }

        void script()
        {
            // LSL's grammar: globals and functions, then default, then the
            // other states (lslint: "unexpected STATE", "expecting $end")
            bool seen_default = false;
            bool seen_state = false;
            while (!eof())
            {
                const size_t start = mI;
                mPanic = false;
                const Tok t = peek();
                if ((isType(t.s) && seen_state) || (t.s == "state" && !seen_default && ahead(1).k == K::Ident))
                {
                    mProblems.push_back(error(t.start, t.end, Code::Syntax, std::string(t.s)));
                }
                if (t.k == K::Ident && t.s == "default")
                {
                    seen_default = seen_state = true;
                    stateDecl(nullptr);
                }
                else if (t.k == K::Ident && t.s == "state")
                {
                    const Tok name = ahead(1);
                    if (name.k == K::Ident)
                    {
                        seen_state = true;
                        stateDecl(&name);
                    }
                    else
                    {
                        bump();
                        syntax();
                    }
                }
                else if (t.k == K::Ident && isType(t.s) && ahead(1).k == K::Ident && ahead(2).s == "(")
                {
                    functionDecl(true);
                }
                else if (t.k == K::Ident && isType(t.s))
                {
                    globalDecl();
                }
                else if (t.k == K::Ident && !isKeyword(t.s) && ahead(1).s == "(")
                {
                    functionDecl(false);
                }
                else
                {
                    syntax();
                    recoverTop();
                }
                if (mI == start && !mAbandoned) ++mI;
            }
            if (!seen_state && !mDirectives)
            {
                mPanic = false;
                syntax();
            }
        }

        void recoverTop()
        {
            size_t depth = 0;
            while (!eof())
            {
                const Tok t = bump();
                if (t.s == "{") ++depth;
                else if (t.s == "}" && depth <= 1) return;
                else if (t.s == "}") --depth;
                else if (t.s == ";" && depth == 0) return;
            }
        }

        size_t declaredOrNew(const Tok& name, SymKind kind, Type ty)
        {
            auto it = mDeclared.find(name.start);
            return it != mDeclared.end() ? it->second : symbol(name, kind, ty);
        }

        void globalDecl()
        {
            const Tok ty_t = bump();
            const Type ty = typeOf(ty_t.s);
            const Tok name = peek();
            if (name.k != K::Ident)
            {
                syntax();
                recoverTop();
                return;
            }
            bump();
            declaredOrNew(name, SymKind::Global, ty);
            if (eat("="))
            {
                mGlobalInit = true;
                const E value = expr(0, false);
                mGlobalInit = false;
                checkAssign(name.s, ty, value);
            }
            if (!expect(";"))
            {
                skipStatement();
            }
        }

        void functionDecl(bool typed)
        {
            const Type ret = typed ? typeOf(bump().s) : Type::Void;
            const Tok name = bump();
            const size_t id = declaredOrNew(name, SymKind::Function, ret);
            bump(); // (
            pushScope(ScopeKind::Function);
            mSymbols[id].params = params(SymKind::Param);
            expect(")");
            mFunction = Function();
            mFunction->ret = ret;
            Flow flow;
            bool closed = false;
            if (is("{"))
            {
                closed = body(flow);
            }
            else
            {
                syntax();
            }
            if (ret != Type::Void && ret != Type::Any && !flow.returns && closed)
            {
                mProblems.push_back(error(name.start, name.end, Code::MissingReturn, std::string(name.s)));
            }
            endFunction();
            popScope();
        }

        // Parameters up to the closing parenthesis, declared in the scope open.
        std::vector<std::pair<Type, std::string>> params(SymKind kind)
        {
            std::vector<std::pair<Type, std::string>> out;
            while (!is(")") && !eof() && !is("{"))
            {
                const Tok ty_t = peek();
                if (!isType(ty_t.s) || ahead(1).k != K::Ident)
                {
                    syntax();
                    while (!is(")") && !is("{") && !eof()) bump();
                    break;
                }
                bump();
                const Tok name = bump();
                const Type ty = typeOf(ty_t.s);
                declareVariable(name, kind, ty);
                out.emplace_back(ty, std::string(name.s));
                if (!eat(",")) break;
            }
            return out;
        }

        void endFunction()
        {
            if (!mFunction) return;
            Function f = std::move(*mFunction);
            mFunction.reset();
            for (const auto& jump : f.jumps)
            {
                auto label = std::find_if(f.labels.begin(), f.labels.end(),
                                          [&](const std::pair<sv, size_t>& l) { return l.first == jump.first; });
                if (label != f.labels.end())
                {
                    mRefs.push_back(label->second);
                }
                else
                {
                    mProblems.push_back(error(jump.second.first, jump.second.second, Code::UnknownLabel, std::string(jump.first)));
                }
            }
        }

        void stateDecl(const Tok* named)
        {
            bump(); // default / state
            Tok name;
            if (named)
            {
                bump();
                name = *named;
            }
            else
            {
                name = mT[std::min(mI, mT.size()) - 1];
            }
            const size_t id = declaredOrNew(name, SymKind::State, Type::Void);
            (void)id;
            if (!is("{"))
            {
                syntax();
                recoverTop();
                return;
            }
            bump();
            pushScope(ScopeKind::State);
            while (!is("}") && !eof() && !atTopDeclaration())
            {
                const size_t before = mI;
                mPanic = false;
                const Tok t = peek();
                if (t.k == K::Ident && ahead(1).s == "(")
                {
                    eventDecl();
                }
                else
                {
                    // a state holds only event handlers
                    syntax();
                    bump();
                }
                if (mI == before) bump();
            }
            eat("}");
            popScope();
        }

        void eventDecl()
        {
            const Tok name = bump();
            symbol(name, SymKind::Event, Type::Void);
            const Signature* sig = catalogueEvent(name.s);
            if (!sig && !newer(name.s, mCatalogue.newer_events))
            {
                mProblems.push_back(error(name.start, name.end, Code::UnknownEvent, std::string(name.s)));
            }
            bump(); // (
            pushScope(ScopeKind::Event);
            const std::vector<std::pair<Type, std::string>> given = params(SymKind::Param);
            expect(")");
            if (sig)
            {
                if (given.size() != sig->params.size())
                {
                    Problem p = error(name.start, name.end, Code::EventParamCount, std::string(name.s));
                    p.n1 = sig->params.size();
                    mProblems.push_back(std::move(p));
                }
                else
                {
                    for (size_t k = 0; k < given.size(); ++k)
                    {
                        if (given[k].first != sig->params[k].first)
                        {
                            Problem p = error(name.start, name.end, Code::EventParamType, std::string(name.s));
                            p.n1 = k + 1;
                            p.l = given[k].first;
                            p.b = std::string(typeName(sig->params[k].first)) + " " + sig->params[k].second;
                            mProblems.push_back(std::move(p));
                        }
                    }
                }
            }
            mFunction = Function();
            mFunction->ret = Type::Void;
            mFunction->event = true;
            if (is("{"))
            {
                Flow flow;
                body(flow);
            }
            else
            {
                syntax();
            }
            endFunction();
            popScope();
        }

        // A function's or an event's braces, in the scope of its parameters;
        // whether its closing brace is there.
        bool body(Flow& flow)
        {
            // its own scope: a local may hide a parameter (lslint warns)
            bump(); // {
            pushScope(ScopeKind::Block);
            flow = statements();
            const bool closed = eat("}");
            popScope();
            return closed;
        }

        // Statements up to the closing brace of the block open.
        Flow statements()
        {
            Flow flow;
            bool reported = false;
            while (!is("}") && !eof())
            {
                const size_t before = mI;
                const size_t start = peek().start;
                mPanic = false;
                if (atTopDeclaration())
                {
                    // a block never closed, then the next function or state
                    break;
                }
                const Flow f = statement();
                if (f.label)
                {
                    flow = Flow();
                    reported = false;
                }
                else if (flow.exits)
                {
                    if (!reported)
                    {
                        reported = true;
                        mProblems.push_back(warning(start, std::max(previousEnd(), start), Code::Unreachable));
                    }
                    flow.returns |= f.returns;
                }
                else
                {
                    flow.returns |= f.returns;
                    flow.exits |= f.exits;
                }
                if (mI == before) bump();
            }
            return flow;
        }

        // default, state name { or a typed function header at the start of a
        // line that is not indented, inside a body never closed.
        bool atTopDeclaration() const
        {
            return !mAbandoned && topDeclaration(mSource, mT, mI);
        }

        void skipStatement()
        {
            size_t depth = 0;
            while (!eof())
            {
                const sv s = peek().s;
                if (s == "(" || s == "[" || s == "{") ++depth;
                else if ((s == ")" || s == "]") && depth > 0) --depth;
                else if (s == "}" && depth == 0) return;
                else if (s == "}") --depth;
                else if (s == ";" && depth == 0)
                {
                    bump();
                    return;
                }
                bump();
            }
        }

        void endStatement()
        {
            if (!expect(";") && !is("}"))
            {
                // a missing ; at the end of a line: carry on with the next one
                const size_t from = previousEnd();
                const size_t to = peek().start;
                const bool line_break = to > from && mSource.find('\n', from) < to;
                if (!line_break) skipStatement();
            }
        }

        Flow statement()
        {
            Depth depth(*this);
            if (mAbandoned) return Flow();
            const Tok t = peek();
            Flow none;
            if (t.k == K::Op)
            {
                if (t.s == ";")
                {
                    bump();
                    return none;
                }
                if (t.s == "{")
                {
                    bump();
                    pushScope(ScopeKind::Block);
                    const Flow flow = statements();
                    eat("}");
                    popScope();
                    return flow;
                }
                if (t.s == "@")
                {
                    bump();
                    const Tok name = peek();
                    if (name.k == K::Ident)
                    {
                        bump();
                        const size_t id = symbol(name, SymKind::Label, Type::Void);
                        if (mFunction) mFunction->labels.emplace_back(name.s, id);
                    }
                    else
                    {
                        syntax();
                    }
                    endStatement();
                    Flow label;
                    label.label = true;
                    return label;
                }
            }
            if (t.k == K::Ident)
            {
                const sv s = t.s;
                if (isType(s) && ahead(1).k == K::Ident)
                {
                    localDecl();
                    return none;
                }
                if (s == "if") return ifStatement();
                if (s == "while")
                {
                    bump();
                    condition();
                    statement();
                    return none;
                }
                if (s == "do")
                {
                    // like every loop, never counted as returning (lslint)
                    bump();
                    statement();
                    if (eat("while")) condition();
                    else expect("while");
                    endStatement();
                    return none;
                }
                if (s == "for")
                {
                    bump();
                    expect("(");
                    expressionList(";");
                    expect(";");
                    // the condition is not optional in LSL (lslint)
                    if (is(";")) syntax();
                    else expr(0, false);
                    expect(";");
                    expressionList(")");
                    expect(")");
                    statement();
                    return none;
                }
                if (s == "jump")
                {
                    bump();
                    const Tok name = peek();
                    if (name.k == K::Ident)
                    {
                        bump();
                        if (mFunction) mFunction->jumps.emplace_back(name.s, std::make_pair(name.start, name.end));
                    }
                    else
                    {
                        syntax();
                    }
                    endStatement();
                    Flow f;
                    f.exits = true;
                    return f;
                }
                if (s == "return")
                {
                    bump();
                    std::optional<E> value;
                    if (!is(";") && !is("}")) value = expr(0, false);
                    checkReturn(t.start, value);
                    endStatement();
                    Flow f;
                    f.returns = f.exits = true;
                    return f;
                }
                if (s == "state")
                {
                    bump();
                    const Tok name = peek();
                    if (name.k == K::Ident)
                    {
                        bump();
                        auto it = mStates.find(name.s);
                        if (it != mStates.end()) mRefs.push_back(it->second);
                        else if (!mDirectives)
                        {
                            mProblems.push_back(error(name.start, name.end, Code::UnknownState, std::string(name.s)));
                        }
                    }
                    else
                    {
                        syntax();
                    }
                    endStatement();
                    Flow f;
                    f.returns = f.exits = true;
                    return f;
                }
                if (mPreprocessor && s == "switch")
                {
                    bump();
                    condition();
                    if (is("{")) statement();
                    return none;
                }
                if (mPreprocessor && s == "case")
                {
                    bump();
                    expr(0, false);
                    expect(":");
                    Flow f;
                    f.label = true;
                    return f;
                }
                if (mPreprocessor && s == "default" && ahead(1).s == ":")
                {
                    bump();
                    bump();
                    Flow f;
                    f.label = true;
                    return f;
                }
                if (mPreprocessor && s == "break")
                {
                    bump();
                    endStatement();
                    Flow f;
                    f.exits = true;
                    return f;
                }
                if (s == "else")
                {
                    syntax();
                    bump();
                    return none;
                }
            }
            expr(0, false);
            endStatement();
            return none;
        }

        Flow ifStatement()
        {
            bump(); // if
            condition();
            const Tok empty = peek();
            Flow then;
            if (empty.s == ";" && empty.k == K::Op)
            {
                bump();
                mProblems.push_back(warning(empty.start, empty.end, Code::EmptyIf));
            }
            else
            {
                then = statement();
            }
            if (eat("else"))
            {
                const Flow other = statement();
                Flow f;
                f.returns = then.returns && other.returns;
                f.exits = then.exits && other.exits;
                return f;
            }
            return Flow();
        }

        // ( expression ) of an if, a while or a switch.
        void condition()
        {
            if (!expect("(")) return;
            if (is(")"))
            {
                syntax();
            }
            else
            {
                const E e = expr(0, false);
                if (e.assign) mProblems.push_back(warning(e.start, e.end, Code::AssignCondition));
            }
            expect(")");
        }

        void expressionList(sv end)
        {
            if (is(end)) return;
            do
            {
                expr(0, false);
            } while (eat(","));
        }

        void localDecl()
        {
            const Tok ty_t = bump();
            const Type ty = typeOf(ty_t.s);
            const Tok name = bump();
            if (eat("="))
            {
                const E value = expr(0, false);
                checkAssign(name.s, ty, value);
            }
            declareVariable(name, SymKind::Local, ty);
            endStatement();
        }

        size_t declareVariable(const Tok& name, SymKind kind, Type ty)
        {
            const size_t id = symbol(name, kind, ty);
            if (!mOpen.empty()) mOpen.back().second.emplace_back(name.s, id);
            return id;
        }

        void checkAssign(sv name, Type ty, const E& value)
        {
            if (!assignable(ty, value.ty))
            {
                Problem p = error(value.start, value.end, Code::Assign, std::string(name));
                p.l = ty;
                p.r = value.ty;
                mProblems.push_back(std::move(p));
            }
        }

        void checkReturn(size_t at, const std::optional<E>& value)
        {
            if (!mFunction) return;
            const Type ret = mFunction->ret;
            const size_t start = value ? value->start : at;
            const size_t end = value ? value->end : at + 6;
            if (mFunction->event)
            {
                if (value) mProblems.push_back(error(start, end, Code::EventReturn));
                return;
            }
            const Type given = value ? value->ty : Type::Void;
            const bool fine = ret == Type::Void ? given == Type::Void : (given != Type::Void && assignable(ret, given));
            if (!fine && ret != Type::Any && given != Type::Any)
            {
                Problem p = error(start, end, Code::Return);
                p.l = ret;
                p.r = given;
                mProblems.push_back(std::move(p));
            }
        }

        long resolveVariable(sv name) const
        {
            for (auto scope = mOpen.rbegin(); scope != mOpen.rend(); ++scope)
            {
                for (auto it = scope->second.rbegin(); it != scope->second.rend(); ++it)
                {
                    if (it->first == name) return (long)it->second;
                }
            }
            auto global = mGlobals.find(name);
            return global == mGlobals.end() ? -1 : (long)global->second;
        }

        static int binaryPrecedence(sv op)
        {
            if (op == "=" || op == "+=" || op == "-=" || op == "*=" || op == "/=" || op == "%=") return 1;
            if (op == "&&" || op == "||") return 2;
            if (op == "|") return 3;
            if (op == "^") return 4;
            if (op == "&") return 5;
            if (op == "==" || op == "!=") return 6;
            if (op == "<" || op == "<=" || op == ">" || op == ">=") return 7;
            if (op == "<<" || op == ">>") return 8;
            if (op == "+" || op == "-") return 9;
            if (op == "*" || op == "/" || op == "%") return 10;
            return 0;
        }

        Problem operatorProblem(const Tok& t, Type l, const Type* r)
        {
            Problem p = error(t.start, t.end, Code::Operator, std::string(t.s));
            p.l = l;
            if (r)
            {
                p.r = *r;
                p.has_r = true;
            }
            return p;
        }

        // An expression whose operators bind at least as tightly as `lowest`.
        // `no_gt`: inside a vector literal, > closes it.
        E expr(int lowest, bool no_gt)
        {
            Depth depth(*this);
            if (mAbandoned) return plain(Type::Any, peek().start, peek().start);
            E lhs = unary();
            for (;;)
            {
                const Tok t = peek();
                if (t.k != K::Op) break;
                if (no_gt && (t.s == ">" || t.s == ">>" || t.s == ">=")) break;
                const int prec = binaryPrecedence(t.s);
                if (prec == 0 || prec < lowest) break;
                bump();
                if (prec == 1)
                {
                    const E rhs = expr(1, no_gt);
                    if (mGlobalInit) notConstant(t);
                    if (lhs.target < 0 && lhs.ty != Type::Any)
                    {
                        mProblems.push_back(error(lhs.start, lhs.end, Code::NotAssignable));
                    }
                    else if (t.s == "=")
                    {
                        const sv name = lhs.end > lhs.start ? sv(mSource).substr(lhs.start, lhs.end - lhs.start) : sv();
                        checkAssign(name, lhs.ty, rhs);
                    }
                    else if (!compound(t.s, lhs.ty, rhs.ty))
                    {
                        mProblems.push_back(operatorProblem(t, lhs.ty, &rhs.ty));
                    }
                    E next;
                    next.ty = lhs.ty;
                    next.assign = t.s == "=";
                    next.start = lhs.start;
                    next.end = rhs.end;
                    lhs = next;
                    continue;
                }
                const E rhs = expr(prec + 1, no_gt);
                if (mGlobalInit) notConstant(t);
                Type ty = Type::Any;
                if (!binary(t.s, lhs.ty, rhs.ty, ty))
                {
                    mProblems.push_back(operatorProblem(t, lhs.ty, &rhs.ty));
                    ty = Type::Any;
                }
                E next;
                next.ty = ty;
                next.start = lhs.start;
                next.end = rhs.end;
                lhs = next;
            }
            return lhs;
        }

        void notConstant(const Tok& t)
        {
            if (!mPanic)
            {
                mPanic = true;
                mProblems.push_back(error(t.start, t.end, Code::NotConstant));
            }
        }

        static E plain(Type ty, size_t start, size_t end)
        {
            E e;
            e.ty = ty;
            e.start = start;
            e.end = end;
            return e;
        }

        // Firestorm's preprocessor defines names of its own (__AGENTID__,
        // __SHORTFILE__, __LINE__...): with it on, such a name is no error.
        static bool predefinedMacro(sv word)
        {
            return word.size() > 4 && word.substr(0, 2) == "__" && word.substr(word.size() - 2) == "__";
        }

        E unary()
        {
            Depth depth(*this);
            const Tok t = peek();
            const size_t start = t.start;
            if (mAbandoned) return plain(Type::Any, start, start);
            if (t.k == K::Op && (t.s == "-" || t.s == "!" || t.s == "~"))
            {
                bump();
                const E operand = unary();
                const Type o = operand.ty;
                const bool fine = t.s == "-"
                    ? (o == Type::Integer || o == Type::Float || o == Type::Vector || o == Type::Rotation || o == Type::Any)
                    : (o == Type::Integer || o == Type::Any);
                if (!fine) mProblems.push_back(operatorProblem(t, o, nullptr));
                const Type ty = t.s == "-" ? o : Type::Integer;
                return plain(fine ? ty : Type::Any, start, operand.end);
            }
            if (t.k == K::Op && (t.s == "++" || t.s == "--"))
            {
                bump();
                const E operand = unary();
                increment(t, operand);
                return plain(operand.ty, start, operand.end);
            }
            if (t.k == K::Op && t.s == "(")
            {
                const Tok cast = ahead(1);
                if (cast.k == K::Ident && isType(cast.s) && ahead(2).s == ")")
                {
                    bump();
                    bump();
                    bump();
                    const E operand = unary();
                    return plain(typeOf(cast.s), start, operand.end);
                }
                bump();
                const E inner = expr(0, false);
                expect(")");
                E e = plain(inner.ty, start, previousEnd());
                e.target = inner.target;
                return postfix(e);
            }
            if (t.k == K::Op && t.s == "[")
            {
                bump();
                while (!is("]") && !eof() && !is(";") && !is("}"))
                {
                    const E item = expr(0, false);
                    if (item.ty == Type::List) mProblems.push_back(error(item.start, item.end, Code::ListInList));
                    if (!eat(",")) break;
                }
                expect("]");
                return plain(Type::List, start, previousEnd());
            }
            if (t.k == K::Op && t.s == "<")
            {
                bump();
                int count = 1;
                expr(0, true);
                while (eat(","))
                {
                    ++count;
                    expr(0, true);
                }
                expect(">");
                Type ty = Type::Any;
                if (count == 3) ty = Type::Vector;
                else if (count == 4) ty = Type::Rotation;
                else syntax();
                return plain(ty, start, previousEnd());
            }
            if (t.k == K::Int || t.k == K::Float || t.k == K::Str)
            {
                bump();
                return plain(t.k == K::Int ? Type::Integer : t.k == K::Float ? Type::Float : Type::String, start, t.end);
            }
            if (t.k == K::Ident && !isKeyword(t.s) && !isType(t.s))
            {
                bump();
                if (is("(")) return call(t);
                const long id = resolveVariable(t.s);
                E e;
                if (id >= 0)
                {
                    mRefs.push_back((size_t)id);
                    e = plain(mSymbols[(size_t)id].ty, t.start, t.end);
                    e.target = id;
                }
                else
                {
                    Type ty = Type::Any;
                    auto constant = mCatalogue.constants.find(std::string(t.s));
                    if (constant != mCatalogue.constants.end())
                    {
                        ty = constant->second;
                    }
                    else if (!mDirectives
                             && !(mPreprocessor && (t.s == "switch" || t.s == "case" || t.s == "break" || predefinedMacro(t.s)))
                             && !newer(t.s, mCatalogue.newer_constants))
                    {
                        mProblems.push_back(error(t.start, t.end, Code::Undeclared, std::string(t.s)));
                    }
                    e = plain(ty, t.start, t.end);
                }
                return postfix(e);
            }
            if (mPreprocessor && t.k == K::Ident && isType(t.s) && ahead(1).s == "(")
            {
                // the preprocessor's integer(x), string(x)...: a cast
                bump();
                bump();
                expr(0, false);
                expect(")");
                return postfix(plain(typeOf(t.s), start, previousEnd()));
            }
            syntax();
            const sv s = t.s;
            if (!(s == ";" || s == ")" || s == "}" || s == "]" || s == "," || s == ">") && t.k != K::Eof && !atTopDeclaration())
            {
                bump();
            }
            return plain(Type::Any, start, start);
        }

        // .x, ++, -- and the preprocessor's list[i] after a value.
        E postfix(E e)
        {
            for (;;)
            {
                if (is(".") && ahead(1).k == K::Ident)
                {
                    bump();
                    const Tok member = bump();
                    const bool spatial = e.ty == Type::Vector || e.ty == Type::Rotation || e.ty == Type::Any;
                    const bool known = member.s == "x" || member.s == "y" || member.s == "z" || member.s == "s";
                    if (!spatial || !known) syntax();
                    E next = plain(e.ty == Type::Any ? Type::Any : Type::Float, e.start, member.end);
                    next.target = e.target;
                    e = next;
                }
                else if (is("++") || is("--"))
                {
                    const Tok t = bump();
                    increment(t, e);
                    e = plain(e.ty, e.start, t.end);
                }
                else if (mPreprocessor && is("[") && (e.ty == Type::List || e.ty == Type::Any))
                {
                    bump();
                    expr(0, false);
                    expect("]");
                    e = plain(Type::Any, e.start, previousEnd());
                }
                else
                {
                    return e;
                }
            }
        }

        void increment(const Tok& t, const E& operand)
        {
            if (operand.target < 0 && operand.ty != Type::Any)
            {
                mProblems.push_back(error(operand.start, operand.end, Code::NotAssignable));
            }
            else if (!(operand.ty == Type::Integer || operand.ty == Type::Float || operand.ty == Type::Any))
            {
                mProblems.push_back(operatorProblem(t, operand.ty, nullptr));
            }
        }

        E call(const Tok& name)
        {
            bump(); // (
            std::vector<E> args;
            if (!is(")"))
            {
                for (;;)
                {
                    if (is(")") || is(";") || is("}") || eof()) break;
                    args.push_back(expr(0, false));
                    if (!eat(",")) break;
                }
            }
            expect(")");
            const size_t end = previousEnd();
            if (mGlobalInit) notConstant(name);
            Type ret = Type::Any;
            const std::vector<std::pair<Type, std::string>>* params = nullptr;
            if (name.s == "print")
            {
                // LSL's print(value): a statement word that takes any one value
                ret = Type::Void;
            }
            else if (auto user = mFunctions.find(name.s); user != mFunctions.end())
            {
                mRefs.push_back(user->second);
                ret = mSymbols[user->second].ty;
                params = &mSymbols[user->second].params;
            }
            else if (const Signature* sig = catalogueFunction(name.s))
            {
                ret = sig->ret;
                params = &sig->params;
            }
            else if (!mDirectives && !newer(name.s, mCatalogue.newer_functions))
            {
                mProblems.push_back(error(name.start, name.end, Code::UnknownFunction, std::string(name.s)));
            }
            if (params)
            {
                if (params->size() != args.size())
                {
                    Problem p = error(name.start, name.end, Code::ArgCount, std::string(name.s));
                    p.n1 = params->size();
                    p.n2 = args.size();
                    mProblems.push_back(std::move(p));
                }
                else
                {
                    for (size_t k = 0; k < args.size(); ++k)
                    {
                        const auto& param = (*params)[k];
                        if (!assignable(param.first, args[k].ty))
                        {
                            Problem p = error(args[k].start, args[k].end, Code::ArgType, std::string(name.s));
                            p.n1 = k + 1;
                            p.l = args[k].ty;
                            p.b = param.second;
                            p.r = param.first;
                            mProblems.push_back(std::move(p));
                        }
                    }
                }
            }
            return plain(ret, name.start, end);
        }

        const std::string& mSource;
        std::vector<Tok> mT;
        size_t mI = 0;
        const Catalogue& mCatalogue;
        bool mPreprocessor;
        bool mDirectives;
        // The scopes open now, innermost last, with the variables declared in
        // each so far.
        std::vector<std::pair<size_t, std::vector<std::pair<sv, size_t>>>> mOpen;
        std::unordered_map<sv, size_t> mGlobals;
        std::unordered_map<sv, size_t> mFunctions;
        std::unordered_map<sv, size_t> mStates;
        // Prepass symbols by the start of their name.
        std::unordered_map<size_t, size_t> mDeclared;
        std::optional<Function> mFunction;
        bool mGlobalInit = false;
        // One syntax error per statement: the rest is its echo.
        bool mPanic = false;
        int mDepth = 0;
    };

    // ---- wording ----

    std::string quoted(const std::string& name)
    {
        return "`" + name + "`";
    }

    std::string message(const Problem& p)
    {
        const std::string n1 = std::to_string(p.n1);
        switch (p.code)
        {
        case Code::Syntax: return p.a.empty() ? "Syntax error: the script ends too soon" : "Syntax error near " + p.a;
        case Code::Expected: return "Expected " + p.a + " here";
        case Code::Unclosed: return p.a + " is never closed";
        case Code::Unmatched: return p.a + " closes nothing";
        case Code::Undeclared: return quoted(p.a) + " is not declared";
        case Code::UnknownFunction: return "No function is named " + quoted(p.a);
        case Code::UnknownState: return "No state is named " + quoted(p.a);
        case Code::UnknownLabel: return "No label is named " + quoted(p.a);
        case Code::ArgCount: return quoted(p.a) + " takes " + n1 + " arguments, " + std::to_string(p.n2) + " given";
        case Code::ArgType:
            return "Argument " + n1 + " of " + quoted(p.a) + " is " + typeName(p.l) + "; " + p.b + " is " + typeName(p.r);
        case Code::Operator:
            return p.has_r ? "Invalid operator: " + std::string(typeName(p.l)) + " " + p.a + " " + typeName(p.r)
                           : "Invalid operator: " + p.a + " " + typeName(p.l);
        case Code::Assign:
            return quoted(p.a) + " is " + typeName(p.l) + "; it cannot take " + typeName(p.r) + " without a cast";
        case Code::NotAssignable: return "Only a variable can be assigned to";
        case Code::Return: return "Returning " + std::string(typeName(p.r)) + " from a function of type " + typeName(p.l);
        case Code::MissingReturn: return "Not all code paths of " + quoted(p.a) + " return a value";
        case Code::EventReturn: return "An event handler returns no value";
        case Code::NotConstant: return "A global can only start as a constant value";
        case Code::ListInList: return "A list cannot hold another list";
        case Code::UnknownEvent: return quoted(p.a) + " is not an event";
        case Code::EventParamCount: return quoted(p.a) + " takes " + n1 + " parameters";
        case Code::EventParamType:
            return "Parameter " + n1 + " of " + quoted(p.a) + " is " + typeName(p.l) + "; it should be " + p.b;
        case Code::Directive: return "A # line needs the LSL preprocessor (Script Editor Preferences)";
        case Code::AssignCondition: return "Assignment used as a condition: did you mean ==?";
        case Code::EmptyIf: return "This if does nothing: its body is only a ;";
        case Code::Unreachable: return "This code is never reached";
        }
        return std::string();
    }

    const char* codeName(const Problem& p)
    {
        switch (p.code)
        {
        case Code::Syntax: return p.a.empty() ? "syntax-end" : "syntax";
        case Code::Expected: return "expected";
        case Code::Unclosed: return "unclosed";
        case Code::Unmatched: return "unmatched";
        case Code::Undeclared: return "undeclared";
        case Code::UnknownFunction: return "unknown-function";
        case Code::UnknownState: return "unknown-state";
        case Code::UnknownLabel: return "unknown-label";
        case Code::ArgCount: return "arg-count";
        case Code::ArgType: return "arg-type";
        case Code::Operator: return p.has_r ? "operator" : "operator-unary";
        case Code::Assign: return "assign";
        case Code::NotAssignable: return "not-assignable";
        case Code::Return: return "return";
        case Code::MissingReturn: return "missing-return";
        case Code::EventReturn: return "event-return";
        case Code::NotConstant: return "not-constant";
        case Code::ListInList: return "list-in-list";
        case Code::UnknownEvent: return "unknown-event";
        case Code::EventParamCount: return "event-param-count";
        case Code::EventParamType: return "event-param-type";
        case Code::Directive: return "directive";
        case Code::AssignCondition: return "assign-condition";
        case Code::EmptyIf: return "empty-if";
        case Code::Unreachable: return "unreachable";
        }
        return "";
    }

    struct Diagnostic
    {
        size_t start = 0;
        size_t end = 0;
        Severity severity = Severity::Error;
        std::string code;
        std::string message;

        bool operator==(const Diagnostic& o) const
        {
            return start == o.start && end == o.end && severity == o.severity && message == o.message;
        }
    };

    // The line of byte `at`, from 0 as the editor's gutter numbers LSL lines.
    size_t lineOf(const std::string& source, size_t at)
    {
        at = std::min(at, source.size());
        return (size_t)std::count(source.begin(), source.begin() + (std::ptrdiff_t)at, '\n');
    }

    // Duplicates, handlers declared twice, unused and hidden names.
    void declarations(const std::string& source, const Parser& p, bool directives, std::vector<Diagnostic>& out)
    {
        auto add = [&out](Severity severity, const Symbol& s, const char* code, std::string message)
        {
            Diagnostic d;
            d.start = s.name_start;
            d.end = s.name_end;
            d.severity = severity;
            d.code = code;
            d.message = std::move(message);
            out.push_back(std::move(d));
        };
        // the function or event body a label belongs to
        auto owner = [&p](size_t scope)
        {
            for (size_t guard = 0; guard <= p.mScopes.size(); ++guard)
            {
                if (scope >= p.mScopes.size()) return (size_t)0;
                const Scope& s = p.mScopes[scope];
                if (s.kind == ScopeKind::Function || s.kind == ScopeKind::Event || s.kind == ScopeKind::Global) return scope;
                scope = s.parent;
            }
            return (size_t)0;
        };
        std::vector<size_t> uses(p.mSymbols.size(), 0);
        for (size_t r : p.mRefs)
        {
            if (r < uses.size()) ++uses[r];
        }
        // the symbols of each scope by name, in order, for the hidden names
        std::map<std::pair<size_t, sv>, std::vector<size_t>> by_scope;
        for (size_t i = 0; i < p.mSymbols.size(); ++i)
        {
            by_scope[{ p.mSymbols[i].scope, p.mSymbols[i].name }].push_back(i);
        }
        // what one name can be only once: variables and functions share the
        // global names (lslint), states and labels have their own
        std::map<std::tuple<size_t, int, sv>, size_t> seen;
        for (size_t i = 0; i < p.mSymbols.size(); ++i)
        {
            const Symbol& s = p.mSymbols[i];
            std::tuple<size_t, int, sv> key;
            switch (s.kind)
            {
            case SymKind::State: key = { s.scope, 1, s.name }; break;
            case SymKind::Label: key = { owner(s.scope), 2, s.name }; break;
            case SymKind::Event: key = { s.scope, 3, s.name }; break;
            default: key = { s.scope, 0, s.name }; break;
            }
            auto first = seen.find(key);
            if (first != seen.end())
            {
                // with # lines each may sit in its own #if branch
                if (directives) continue;
                const Symbol& previous = p.mSymbols[first->second];
                if (s.kind == SymKind::Event)
                {
                    add(Severity::Error, s, "multiple-handlers", "This state already has a " + quoted(std::string(s.name)) + " handler");
                }
                else
                {
                    add(Severity::Error, s, "duplicate", quoted(std::string(s.name)) + " is already declared on line "
                                                             + std::to_string(lineOf(source, previous.name_start)));
                }
                continue;
            }
            seen.emplace(key, i);
            bool unused = false;
            if (uses[i] == 0)
            {
                switch (s.kind)
                {
                case SymKind::Local:
                case SymKind::Label: unused = true; break;
                case SymKind::Param: unused = s.scope < p.mScopes.size() && p.mScopes[s.scope].kind == ScopeKind::Function; break;
                case SymKind::Global:
                case SymKind::Function: unused = !directives; break;
                default: break;
                }
            }
            if (unused)
            {
                const std::string name = quoted(std::string(s.name));
                if (s.kind == SymKind::Function) add(Severity::Warning, s, "unused-function", "Function " + name + " is never called");
                else if (s.kind == SymKind::Label) add(Severity::Warning, s, "unused-label", "Label " + name + " is never jumped to");
                else add(Severity::Warning, s, "unused-variable", name + " is declared but never used");
            }
            if (s.kind == SymKind::Local || s.kind == SymKind::Param)
            {
                // the variable of an outer scope it hides: a global, a
                // parameter, or a local declared before it
                size_t outer = s.scope < p.mScopes.size() ? p.mScopes[s.scope].parent : 0;
                const bool has_outer = s.scope != 0;
                long hidden = -1;
                for (size_t guard = 0; has_outer && guard <= p.mScopes.size() && hidden < 0; ++guard)
                {
                    auto found = by_scope.find({ outer, s.name });
                    if (found != by_scope.end())
                    {
                        for (size_t o : found->second)
                        {
                            const Symbol& other = p.mSymbols[o];
                            if (other.kind == SymKind::Global || other.kind == SymKind::Param
                                || (other.kind == SymKind::Local && other.name_start < s.name_start))
                            {
                                hidden = (long)o;
                                break;
                            }
                        }
                    }
                    if (outer == 0) break;
                    outer = p.mScopes[outer].parent;
                }
                if (hidden >= 0)
                {
                    add(Severity::Warning, s, "shadow", quoted(std::string(s.name)) + " hides the one declared on line "
                                                         + std::to_string(lineOf(source, p.mSymbols[(size_t)hidden].name_start)));
                }
            }
        }
    }
}

bool isNameCharacter(char32_t c)
{
    return isNameChar((uint32_t)c);
}

bool typeFromWord(const std::string& word, Type& out)
{
    if (word == "integer") out = Type::Integer;
    else if (word == "float") out = Type::Float;
    else if (word == "string") out = Type::String;
    else if (word == "key") out = Type::Key;
    else if (word == "vector") out = Type::Vector;
    else if (word == "rotation" || word == "quaternion") out = Type::Rotation;
    else if (word == "list") out = Type::List;
    else if (word == "void") out = Type::Void;
    else return false;
    return true;
}

const char* typeName(Type type)
{
    switch (type)
    {
    case Type::Integer: return "integer";
    case Type::Float: return "float";
    case Type::String: return "string";
    case Type::Key: return "key";
    case Type::Vector: return "vector";
    case Type::Rotation: return "rotation";
    case Type::List: return "list";
    case Type::Void: return "none";
    case Type::Any: return "?";
    }
    return "?";
}

std::vector<Finding> check(const std::string& source, const Catalogue& catalogue, const Options& options)
{
    std::vector<Diagnostic> diagnostics;
    try
    {
        std::vector<Problem> lexed;
        bool directives = false;
        std::vector<Tok> tokens = tokenize(source, options.preprocessor, lexed, directives);
        std::vector<Problem> structural;
        brackets(tokens, structural);
        Parser p(source, std::move(tokens), catalogue, options.preprocessor, directives);
        p.run();
        if (p.mAbandoned)
        {
            if (options.warnings)
            {
                Finding f;
                f.severity = Severity::Warning;
                f.code = "nesting";
                f.message = "The live check stops here: brackets or blocks are nested too deeply";
                diagnostics.push_back({ p.mAbandonedAt, p.mAbandonedAt, Severity::Warning, f.code, f.message });
            }
        }
        else
        {
            std::vector<Problem> problems = std::move(p.mProblems);
            if (!structural.empty())
            {
                // a missing bracket throws the parse off: its own report is clearer
                problems.erase(std::remove_if(problems.begin(), problems.end(),
                                              [](const Problem& q) { return q.code == Code::Syntax || q.code == Code::Expected; }),
                               problems.end());
            }
            problems.insert(problems.end(), structural.begin(), structural.end());
            problems.insert(problems.end(), lexed.begin(), lexed.end());
            std::stable_sort(problems.begin(), problems.end(), [](const Problem& a, const Problem& b)
                             { return std::make_pair(a.start, a.end) < std::make_pair(b.start, b.end); });
            problems.erase(std::unique(problems.begin(), problems.end()), problems.end());
            for (const Problem& q : problems)
            {
                diagnostics.push_back({ q.start, q.end, q.severity, codeName(q), message(q) });
            }
            declarations(source, p, directives, diagnostics);
        }
    }
    catch (...)
    {
        // out of memory, at worst: no finding rather than a crash
        return std::vector<Finding>();
    }
    if (!options.warnings)
    {
        diagnostics.erase(std::remove_if(diagnostics.begin(), diagnostics.end(),
                                         [](const Diagnostic& d) { return d.severity != Severity::Error; }),
                          diagnostics.end());
    }
    std::stable_sort(diagnostics.begin(), diagnostics.end(), [](const Diagnostic& a, const Diagnostic& b)
                     { return std::make_pair(a.start, a.end) < std::make_pair(b.start, b.end); });
    diagnostics.erase(std::unique(diagnostics.begin(), diagnostics.end()), diagnostics.end());

    // one pass for the places, in characters: the list is sorted by start
    std::vector<Finding> out;
    out.reserve(diagnostics.size());
    size_t at = 0, chars = 0, line = 0, line_chars = 0;
    auto advance = [&](size_t to)
    {
        to = std::min(to, source.size());
        while (at < to)
        {
            size_t len = 1;
            const uint32_t c = decode(source, at, len);
            at += len;
            ++chars;
            if (c == '\n')
            {
                ++line;
                line_chars = chars;
            }
        }
    };
    for (Diagnostic& d : diagnostics)
    {
        Finding f;
        f.severity = d.severity;
        f.code = std::move(d.code);
        f.message = std::move(d.message);
        advance(d.start);
        f.start = chars;
        f.line = (int)line;
        f.column = (int)(chars - line_chars);
        // the end, without moving the cursor shared by the next starts
        size_t e_at = at, e_chars = chars, e_line = line, e_line_chars = line_chars;
        const size_t to = std::min(std::max(d.end, d.start), source.size());
        while (e_at < to)
        {
            size_t len = 1;
            const uint32_t c = decode(source, e_at, len);
            e_at += len;
            ++e_chars;
            if (c == '\n')
            {
                ++e_line;
                e_line_chars = e_chars;
            }
        }
        f.end = e_chars;
        f.end_line = (int)e_line;
        f.end_column = (int)(e_chars - e_line_chars);
        out.push_back(std::move(f));
    }
    return out;
}
}
