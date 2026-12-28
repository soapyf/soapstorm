/**
 * @file sstlsllivecheck_corpus.cpp
 * @brief Standalone test driver for the script editor's live check
 *        (sstlsllivecheck.cpp): rule checks, a corpus of scripts, the
 *        lslint differential and a fuzz run. Not part of the viewer build.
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

// Build and run, from indra/newview:
//
//   g++ -std=c++20 -O2 -Wall -Wextra -I. tests/sstlsllivecheck_corpus.cpp
//       sstlsllivecheck.cpp -o /tmp/sstlsllivecheck_corpus
//   /tmp/sstlsllivecheck_corpus --lsl <keywords_lsl_default.xml>
//       --lua <keywords_lua_default.xml> [--corpus <scripts folder>]
//       [--bridge <folder of bridge scripts>] [--dump <file>]
//
// (each command on one line).
//
// The keyword files are the ones the viewer ships in app_settings (the
// build copies them from the lsl_definitions package). The corpus is a
// folder with lsl/ (scripts that compile), lsl-preprocessor/ (scripts for
// Firestorm's preprocessor), and lsl-bad/ (broken scripts) with lslint.txt,
// lslint's verdicts as file:line:column:message; Borealis keeps one in
// crates/aurora-viewer/tests/scripts. Without --corpus only the rule checks
// and the fuzz run on built-in texts run. Exits 1 when a check fails.

#include "sstlsllivecheck.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace SSTLiveCheck;
namespace fs = std::filesystem;

namespace
{
    int gFailures = 0;

    void fail(const std::string& what)
    {
        ++gFailures;
        std::printf("FAIL: %s\n", what.c_str());
    }

    // ---- a minimal LLSD XML reader, enough for the keyword files ----

    struct LlsdEntry;

    struct Llsd
    {
        bool is_map = false;
        bool is_array = false;
        std::string text;
        std::vector<LlsdEntry> map; // in the file's order
        std::vector<Llsd> array;

        const Llsd* get(const std::string& key) const;
    };

    struct LlsdEntry
    {
        std::string first;
        Llsd second;
    };

    const Llsd* Llsd::get(const std::string& key) const
    {
        for (const auto& [k, v] : map)
        {
            if (k == key) return &v;
        }
        return nullptr;
    }

    std::string unescape(const std::string& s)
    {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i)
        {
            if (s[i] != '&')
            {
                out += s[i];
                continue;
            }
            const size_t semi = s.find(';', i);
            if (semi == std::string::npos)
            {
                out += s[i];
                continue;
            }
            const std::string entity = s.substr(i + 1, semi - i - 1);
            if (entity == "lt") out += '<';
            else if (entity == "gt") out += '>';
            else if (entity == "amp") out += '&';
            else if (entity == "quot") out += '"';
            else if (entity == "apos") out += '\'';
            else out += "?"; // numeric references: only in tooltips
            i = semi;
        }
        return out;
    }

    class XmlReader
    {
    public:
        explicit XmlReader(std::string text) : mText(std::move(text)) {}

        // The value under <llsd>.
        bool read(Llsd& out)
        {
            std::string tag;
            bool closing = false, empty = false;
            while (nextTag(tag, closing, empty))
            {
                if (tag == "llsd" && !closing)
                {
                    return value(out, 0);
                }
            }
            return false;
        }

    private:
        // The next element tag, skipping declarations and comments.
        bool nextTag(std::string& name, bool& closing, bool& empty)
        {
            for (;;)
            {
                const size_t open = mText.find('<', mAt);
                if (open == std::string::npos) return false;
                if (mText.compare(open, 4, "<!--") == 0)
                {
                    const size_t end = mText.find("-->", open);
                    if (end == std::string::npos) return false;
                    mAt = end + 3;
                    continue;
                }
                const size_t close = mText.find('>', open);
                if (close == std::string::npos) return false;
                mTextStart = open;
                mAt = close + 1;
                if (mText[open + 1] == '?' || mText[open + 1] == '!') continue;
                std::string inside = mText.substr(open + 1, close - open - 1);
                closing = !inside.empty() && inside[0] == '/';
                empty = !inside.empty() && inside.back() == '/';
                size_t from = closing ? 1 : 0;
                size_t to = inside.find_first_of(" \t\r\n/", from);
                name = inside.substr(from, to == std::string::npos ? std::string::npos : to - from);
                return true;
            }
        }

        bool value(Llsd& out, int depth)
        {
            if (depth > 64) return false;
            std::string tag;
            bool closing = false, empty = false;
            if (!nextTag(tag, closing, empty) || closing) return false;
            if (empty) return true;
            if (tag == "map")
            {
                out.is_map = true;
                for (;;)
                {
                    if (!nextTag(tag, closing, empty)) return false;
                    if (closing) return tag == "map";
                    if (tag != "key") return false;
                    std::string key;
                    if (!empty)
                    {
                        const size_t end = mText.find("</key>", mAt);
                        if (end == std::string::npos) return false;
                        key = unescape(mText.substr(mAt, end - mAt));
                        mAt = end + 6;
                    }
                    Llsd v;
                    if (!value(v, depth + 1)) return false;
                    out.map.push_back(LlsdEntry{ std::move(key), std::move(v) });
                }
            }
            if (tag == "array")
            {
                out.is_array = true;
                for (;;)
                {
                    const size_t save = mAt;
                    if (!nextTag(tag, closing, empty)) return false;
                    if (closing) return tag == "array";
                    mAt = save;
                    Llsd v;
                    if (!value(v, depth + 1)) return false;
                    out.array.push_back(std::move(v));
                }
            }
            // a scalar: its text up to the closing tag
            const std::string end_tag = "</" + tag + ">";
            const size_t end = mText.find(end_tag, mAt);
            if (end == std::string::npos) return false;
            out.text = unescape(mText.substr(mAt, end - mAt));
            mAt = end + end_tag.size();
            return true;
        }

        std::string mText;
        size_t mAt = 0;
        size_t mTextStart = 0;
    };

    bool readFile(const fs::path& path, std::string& out)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        std::ostringstream s;
        s << in.rdbuf();
        out = s.str();
        return true;
    }

    bool loadLlsd(const std::string& path, Llsd& out)
    {
        std::string text;
        if (!readFile(path, text)) return false;
        XmlReader reader(std::move(text));
        return reader.read(out) && out.is_map;
    }

    // The catalogue from a keyword file, as the viewer's glue builds it from
    // LLSyntaxIdLSL's LLSD (sstscriptlivecheck.cpp).
    Signature signatureOf(const Llsd& entry, bool function)
    {
        Signature sig;
        sig.ret = Type::Void;
        if (function)
        {
            if (const Llsd* ret = entry.get("return"))
            {
                Type t = Type::Any;
                sig.ret = typeFromWord(ret->text, t) ? t : Type::Any;
            }
        }
        if (const Llsd* args = entry.get("arguments"))
        {
            for (const Llsd& arg : args->array)
            {
                for (const auto& [name, info] : arg.map)
                {
                    Type t = Type::Any;
                    const Llsd* type = info.get("type");
                    if (!type || !typeFromWord(type->text, t)) t = Type::Any;
                    sig.params.emplace_back(t, name);
                }
            }
        }
        return sig;
    }

    void addLsl(const Llsd& root, Catalogue& c)
    {
        if (const Llsd* functions = root.get("functions"))
        {
            for (const auto& [name, entry] : functions->map) c.functions[name] = signatureOf(entry, true);
        }
        if (const Llsd* events = root.get("events"))
        {
            for (const auto& [name, entry] : events->map) c.events[name] = signatureOf(entry, false);
        }
        if (const Llsd* constants = root.get("constants"))
        {
            for (const auto& [name, entry] : constants->map)
            {
                const Llsd* type = entry.get("type");
                if (!type) continue; // "default": a keyword the file also lists
                Type t = Type::Any;
                c.constants[name] = typeFromWord(type->text, t) ? t : Type::Any;
            }
        }
    }

    void addNewer(const Llsd& lua, Catalogue& c)
    {
        if (const Llsd* functions = lua.get("functions"))
        {
            for (const auto& [name, entry] : functions->map)
            {
                if (name.rfind("ll.", 0) == 0) c.newer_functions.insert("ll" + name.substr(3));
            }
        }
        if (const Llsd* events = lua.get("events"))
        {
            for (const auto& [name, entry] : events->map) c.newer_events.insert(name);
        }
        if (const Llsd* constants = lua.get("constants"))
        {
            for (const auto& [name, entry] : constants->map) c.newer_constants.insert(name);
        }
    }

    // ---- helpers ----

    std::vector<Finding> run(const std::string& source, const Catalogue& c, bool preprocessor = false, bool warnings = true)
    {
        Options o;
        o.preprocessor = preprocessor;
        o.warnings = warnings;
        return check(source, c, o);
    }

    size_t errorCount(const std::vector<Finding>& f)
    {
        size_t n = 0;
        for (const Finding& x : f) n += x.severity == Severity::Error;
        return n;
    }

    std::string show(const std::vector<Finding>& f)
    {
        std::string out;
        for (const Finding& x : f)
        {
            out += "\n    " + std::to_string(x.line) + ":" + std::to_string(x.column) + " "
                + (x.severity == Severity::Error ? "error " : "warning ") + x.code + ": " + x.message;
        }
        return out;
    }

    // The text a finding covers, by characters.
    std::string covered(const std::string& source, const Finding& f)
    {
        size_t chars = 0, start = std::string::npos, end = source.size();
        for (size_t i = 0; i <= source.size(); ++i)
        {
            if (i < source.size() && (((unsigned char)source[i]) & 0xC0) == 0x80) continue;
            if (chars == f.start) start = i;
            if (chars == f.end)
            {
                end = i;
                break;
            }
            ++chars;
        }
        return start == std::string::npos ? std::string() : source.substr(start, end - start);
    }

    bool has(const std::vector<Finding>& f, Severity s, const std::string& message, const std::string* source = nullptr,
             const std::string& at = std::string())
    {
        for (const Finding& x : f)
        {
            if (x.severity == s && x.message == message && (!source || covered(*source, x) == at)) return true;
        }
        return false;
    }

    std::string wrap(const std::string& body)
    {
        return "default\n{\n    state_entry()\n    {\n        " + body + "\n    }\n}\n";
    }

    const Finding* find(const std::vector<Finding>& f, const std::string& message)
    {
        for (const Finding& x : f)
        {
            if (x.message == message) return &x;
        }
        return nullptr;
    }

    // ---- the rules, as the Rust original's own tests assert them ----

    void rules(const Catalogue& c)
    {
        auto expect = [&](const std::string& source, Severity s, const std::string& message, bool preprocessor = false)
        {
            const auto f = run(source, c, preprocessor);
            if (!has(f, s, message)) fail("expected \"" + message + "\" in:\n" + source + show(f));
        };
        auto clean = [&](const std::string& source, bool preprocessor = false)
        {
            const auto f = run(source, c, preprocessor);
            if (errorCount(f)) fail("expected no error in:\n" + source + show(f));
        };
        const Severity E = Severity::Error, W = Severity::Warning;

        const std::string script = "integer count = 0;\nlist names;\n\nfloat half(float v)\n{\n    return v / 2;\n}\n\ndefault\n{\n    state_entry()\n    {\n        integer i = 1;\n        llSay(0, (string)half(i));\n    }\n    touch_start(integer n)\n    {\n        string who = llDetectedName(0);\n        if (n > 1) { key k = llDetectedKey(0); state busy; }\n    }\n}\n\nstate busy\n{\n    timer() { state default; }\n}\n";
        clean(script);

        for (const char* source : {
                 "integer g;\nfoo(integer a)\n{\n    integer b = a + \n}\ndefault\n{\n    state_entry()\n    {\n        llSa\n",
                 "integer g;\nfoo(integer a)\n{\n    integer b = llAbs(\n\ndefault\n{\n    state_entry()\n    {\n    }\n}\n",
                 "integer g;\nfoo(integer a)\n{\n    if (a\n}\ndefault\n{\n    touch_start(integer n) { string s = \"open\n" })
        {
            if (!errorCount(run(source, c))) fail(std::string("expected an error in half-typed:\n") + source);
        }
        expect("foo()\n{\n    integer a = 1;\n\ndefault\n{\n    state_entry() { foo(); }\n}\n", E, "{ is never closed");
        for (const char* source : { "", "}", "{{{", "default {", "state", "integer", "x(", "\"", "/*", "<1,2", "[,,]", "a = = b;" })
        {
            run(source, c);
        }

        expect(wrap("key k; integer i; if (k && i) ;"), E, "Invalid operator: key && integer");
        expect(wrap("string s = [1];"), E, "`s` is string; it cannot take list without a cast");
        expect(wrap("vector v; string s; v = v * s;"), E, "Invalid operator: vector * string");
        expect(wrap("llSay(0);"), E, "`llSay` takes 2 arguments, 1 given");
        {
            // the parameter's name as the keyword file spells it (Channel, or channel)
            auto say = c.functions.find("llSay");
            const std::string channel = say != c.functions.end() && !say->second.params.empty() ? say->second.params[0].second : "Channel";
            expect(wrap("llSay(\"a\", \"b\");"), E, "Argument 1 of `llSay` is string; " + channel + " is integer");
        }
        expect(wrap("nothing = 1;"), E, "`nothing` is not declared");
        expect(wrap("llNope();"), E, "No function is named `llNope`");
        expect(wrap("state nowhere;"), E, "No state is named `nowhere`");
        expect(wrap("jump away;"), E, "No label is named `away`");
        expect(wrap("return 1;"), E, "An event handler returns no value");
        expect(wrap("list l = [[1]];"), E, "A list cannot hold another list");
        expect("integer f() { if (TRUE) return 1; }\ndefault { state_entry() {} }", E, "Not all code paths of `f` return a value");
        expect("f() { return 1; }\ndefault { state_entry() {} }", E, "Returning integer from a function of type none");
        expect("integer g = llAbs(1);\ndefault { state_entry() {} }", E, "A global can only start as a constant value");
        expect("default { not_an_event() {} }", E, "`not_an_event` is not an event");
        expect("default { state_entry() { for (;;) ; } }", E, "Syntax error near ;");
        expect("default { state_entry() {} }\ninteger late;", E, "Syntax error near integer");
        expect("state first { state_entry() {} }\ndefault { state_entry() {} }", E, "Syntax error near state");
        expect("integer g;", E, "Syntax error: the script ends too soon");
        clean("default { state_entry() { float f = 1.5f; } }");
        {
            const std::string source = "default { game_control(key id, integer b, list a) { llDerezObject(id, 0); llOwnerSay((string)COMBAT_CHANNEL); } }";
            for (const Finding& x : run(source, c))
            {
                if (x.code == "unknown-event" || x.code == "unknown-function" || x.code == "undeclared")
                {
                    fail("a newer name called unknown: " + x.message);
                }
            }
            Catalogue regional = c;
            regional.newer_functions.clear();
            regional.newer_events.clear();
            regional.newer_constants.clear();
            const std::string call = "default { state_entry() { llDerezObject(NULL_KEY, 0); } }";
            if (!c.functions.count("llDerezObject") && !errorCount(run(call, regional)))
                fail("a region's catalogue must not take newer names");
            if (errorCount(run(call, c))) fail("the bundled catalogue takes newer names");
        }
        expect("default { timer(integer x) {} }", E, "`timer` takes 0 parameters");
        expect(wrap("llSay(0, \"x\""), E, "( is never closed");
        expect(wrap("string s = \"open;"), E, "\" is never closed");
        expect("#define X 1\ndefault { state_entry() {} }", E, "A # line needs the LSL preprocessor (Script Editor Preferences)");

        expect(wrap("integer a; integer b; if (a = b) llOwnerSay(\"x\");"), W, "Assignment used as a condition: did you mean ==?");
        expect(wrap("integer a; if (a);"), W, "This if does nothing: its body is only a ;");
        expect(wrap("return; llOwnerSay(\"x\");"), W, "This code is never reached");
        if (has(run(wrap("jump on; @on; llOwnerSay(\"y\");"), c), W, "This code is never reached"))
            fail("a label after a jump is reachable");
        {
            const auto f = run(wrap("if ((integer)\"1\" == 1) { vector v = <1, 2, 3> * 2; v.x = 1; }"), c);
            if (!f.empty()) fail("expected nothing at all" + show(f));
            const auto g = run(wrap("integer a; if ((a = 1)) llOwnerSay(\"x\");"), c);
            for (const Finding& x : g)
            {
                if (x.code != "unused-variable") fail("expected no problem but unused: " + x.message);
            }
        }
        {
            const std::string source = "#include \"lib.lsl\"\ndefault\n{\n    state_entry()\n    {\n        integer x = FROM_MACRO;\n        switch (x) { case 1: break; default: break; }\n        helper(x);\n    }\n}\n";
            const auto f = run(source, c, true);
            if (!f.empty()) fail("the preprocessor's words" + show(f));
        }

        // the declarations (lint.rs's tests); line numbers from 0, as the
        // editor's gutter shows LSL lines
        {
            const std::string source = "integer foo;\nfoo() { }\ninteger unused;\ninteger f(integer a) { integer a = 1; return a; }\nhelper() { }\ndefault\n{\n    state_entry() { integer x; { integer x; } llOwnerSay((string)f(foo)); }\n    state_entry() { }\n    timer() { @here; }\n}\n";
            const auto f = run(source, c);
            auto at = [&](Severity s, const std::string& message, const std::string& text)
            {
                if (!has(f, s, message, &source, text)) fail("expected \"" + message + "\" at " + text + show(f));
            };
            at(E, "`foo` is already declared on line 0", "foo");
            at(E, "This state already has a `state_entry` handler", "state_entry");
            at(W, "`a` is declared but never used", "a");
            at(W, "`a` hides the one declared on line 3", "a");
            at(W, "`x` hides the one declared on line 7", "x");
            at(W, "`unused` is declared but never used", "unused");
            at(W, "Function `helper` is never called", "helper");
            at(W, "Label `here` is never jumped to", "here");
            const std::string touch = "default { touch_start(integer n) { } }";
            for (const Finding& x : run(touch, c))
            {
                if (covered(touch, x) == "n") fail("an event parameter reported: " + x.message);
            }
            const std::string op = "default { state_entry() { key k; integer i; if (k && i) llOwnerSay(\"\"); } }";
            if (!has(run(op, c), E, "Invalid operator: key && integer", &op, "&&")) fail("operator at &&");
            if (!run("integer g;\ndefault { state_entry() { } }", c, false, false).empty()) fail("warnings off");
        }
        {
            const std::string source = "integer f() { if (TRUE) return 1; }\ndefault\n{\n    state_entry()\n    {\n        list l; string s = l; vector v = <1, 2, 3> * \"x\";\n        integer a; integer b;\n        if (a = b) llOwnerSay(\"\");\n        if (a);\n        llSay(0);\n        state nowhere;\n        a = 2;\n    }\n    touch_start(string n) { }\n    bogus_event() { }\n}\n";
            const auto f = run(source, c);
            auto line = [&](const std::string& message, int expected)
            {
                const Finding* x = find(f, message);
                if (!x || x->line + 1 != expected) fail("\"" + message + "\" on line " + std::to_string(expected) + show(f));
            };
            line("Not all code paths of `f` return a value", 1);
            line("`s` is string; it cannot take list without a cast", 6);
            const Finding* op = find(f, "Invalid operator: vector * string");
            if (!op || covered(source, *op) != "*") fail("operator covers *");
            line("Assignment used as a condition: did you mean ==?", 8);
            line("This if does nothing: its body is only a ;", 9);
            line("`llSay` takes 2 arguments, 1 given", 10);
            const Finding* state = find(f, "No state is named `nowhere`");
            if (!state || covered(source, *state) != "nowhere" || state->column != 14) fail("unknown state at column 14");
            line("This code is never reached", 12);
            bool touch = false;
            for (const Finding& x : f) touch |= x.message.find("touch_start") != std::string::npos;
            if (!touch) fail("touch_start(string n) reported");
            line("`bogus_event` is not an event", 15);
            const std::string defines = "#define GREETING \"hi\"\ndefault { state_entry() { llOwnerSay(GREETING); undefined(); } }\n";
            if (errorCount(run(defines, c, true))) fail("#define hides undecidable names" + show(run(defines, c, true)));
        }

        // additions of this port: Firestorm's predefined macros, the
        // function-style casts it defines, and the nesting guard
        clean(wrap("llOwnerSay(__SHORTFILE__ + (string)__LINE__ + __AGENTNAME__);"), true);
        clean(wrap("integer i = integer(\"4\"); string s = string(i);"), true);
        // a return after a jump still counts for the function
        clean("integer n;\nstring f()\n{\n    @again;\n    n++;\n    if (n > 3) return \"done\";\n    jump again;\n    return \"\";\n}\ndefault { state_entry() { llOwnerSay(f()); } }");
        // a #define carried over lines with a backslash (also with CRLF)
        clean("#define SAY(x) \\\n    llOwnerSay(x); \\\n    llSay(0, x)\ndefault { state_entry() { SAY(\"hi\"); } }", true);
        clean("#define SAY(x) \\\r\n    llOwnerSay(x)\r\ndefault { state_entry() { SAY(\"hi\"); } }", true);
        // a second copy of a function inside #if
        clean("integer f() { return 1; }\n#if 0\ninteger f() { return 2; }\n#endif\ndefault { state_entry() { llOwnerSay((string)f()); } }", true);
        // lazy-list syntax on a list an included file declares
        clean("#include \"common.lsl\"\ndefault { state_entry() { integer x = gItems[0]; gItems[1] = x; } }", true);
        expect(wrap("llOwnerSay(__SHORTFILE__);"), E, "`__SHORTFILE__` is not declared");
        {
            std::string deep = wrap(std::string(100000, '(') + "1" + std::string(100000, ')') + ";");
            const auto f = run(deep, c);
            if (!has(f, W, "The live check stops here: brackets or blocks are nested too deeply")) fail("the nesting guard" + show(f));
            std::string chain = "integer a;\ndefault { state_entry() { ";
            for (int i = 0; i < 100000; ++i) chain += "a = ";
            chain += "1; } }";
            if (!has(run(chain, c), W, "The live check stops here: brackets or blocks are nested too deeply")) fail("the assignment chain guard");
            std::string blocks = wrap(std::string(100000, '{') + std::string(100000, '}'));
            run(blocks, c);
            std::string fine = wrap("integer x = " + std::string(60, '(') + "1" + std::string(60, ')') + ";");
            if (errorCount(run(fine, c))) fail("60 brackets deep is fine" + show(run(fine, c)));
        }
        {
            // columns and lines count characters, not bytes
            const std::string source = "default { state_entry() { string s = \"é あ\"; nowhere; } }";
            const std::vector<Finding> f = run(source, c);
            const Finding* x = find(f, "`nowhere` is not declared");
            if (!x || x->column != 44 || x->end_column != 51) fail("columns in characters");
        }
        {
            // the findings follow an edit made since the check ran
            const std::u32string before = U"integer a; nowhere; integer b;";
            size_t start = 11, end = 18; // nowhere
            auto moved = [&](const std::u32string& now, size_t& s, size_t& e)
            {
                s = start;
                e = end;
                return Delta::between(before, now).forward(s, e);
            };
            size_t s = 0, e = 0;
            if (!moved(U"integer abc; nowhere; integer b;", s, e) || s != 13 || e != 20) fail("an edit before a finding moves it");
            if (!moved(U"integer a; nowhere; integer bcd;", s, e) || s != 11 || e != 18) fail("an edit after a finding leaves it");
            if (moved(U"integer a; nowhereX; integer b;", s, e)) fail("a letter typed against a name hides its finding");
            if (moved(U"integer a; now here; integer b;", s, e)) fail("an edit inside a finding hides it");
            if (!moved(U"integer a; nowhere ; integer b;", s, e) || s != 11 || e != 18) fail("a blank typed after a name keeps it");
        }
    }

    // ---- the corpus ----

    struct Script
    {
        std::string path; // from the corpus folder, as lslint.txt names it
        std::string source;
        bool preprocessor = false;
    };

    void collect(const fs::path& dir, const fs::path& base, bool preprocessor, std::vector<Script>& out)
    {
        std::vector<fs::path> entries;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(dir, ec)) entries.push_back(e.path());
        std::sort(entries.begin(), entries.end());
        for (const fs::path& p : entries)
        {
            if (fs::is_directory(p))
            {
                collect(p, base, preprocessor, out);
                continue;
            }
            if (p.extension() != ".lsl") continue;
            Script s;
            s.path = fs::relative(p, base).generic_string();
            s.preprocessor = preprocessor;
            if (readFile(p, s.source)) out.push_back(std::move(s));
        }
    }

    std::string replaceAll(std::string s, const std::string& from, const std::string& to)
    {
        for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) s.replace(at, from.size(), to);
        return s;
    }

    std::vector<Script> withCrlf(std::vector<Script> scripts)
    {
        const size_t n = scripts.size();
        for (size_t i = 0; i < n; ++i)
        {
            if (scripts[i].source.find('\r') != std::string::npos) continue;
            Script s = scripts[i];
            s.path += " (CRLF)";
            s.source = replaceAll(s.source, "\n", "\r\n");
            scripts.push_back(std::move(s));
        }
        return scripts;
    }

    // Lines of the scripts that compile which the check calls an error, as
    // lslint does: only the grid can settle them (the Rust original's DOUBTS).
    bool doubted(const std::string& path, int line, const std::string& message)
    {
        return path.find("lsl/slipstream/types.lsl") != std::string::npos && line == 76
            && message.find("string += integer") != std::string::npos;
    }

    void valid(const std::vector<Script>& scripts, const Catalogue& c, std::vector<std::pair<std::string, std::string>>& dump)
    {
        size_t texts = 0, doubts = 0, findings = 0, warnings = 0;
        for (const Script& s : scripts)
        {
            const auto f = run(s.source, c, s.preprocessor);
            for (const Finding& x : f)
            {
                dump.emplace_back(s.path, std::to_string(x.line + 1) + ":" + std::to_string(x.column) + " " + x.code + " " + x.message);
                if (x.severity == Severity::Warning)
                {
                    ++warnings;
                    continue;
                }
                if (doubted(s.path, x.line + 1, x.message)) ++doubts;
                else fail(s.path + ": false error" + show({ x }));
            }
            findings += f.size();
            ++texts;
        }
        std::printf("valid LSL texts: %zu, no error but %zu doubted, %zu findings in all (%zu warnings)\n", texts, doubts,
                    findings, warnings);
        if (doubts != 2) fail("the doubted line is no longer met in both copies");
    }

    void broken(const std::vector<Script>& scripts, const std::string& verdicts, const Catalogue& c,
                std::vector<std::pair<std::string, std::string>>& dump)
    {
        std::map<std::string, std::vector<int>> lslint;
        std::istringstream in(verdicts);
        std::string row;
        while (std::getline(in, row))
        {
            if (row.empty() || row[0] == '#') continue;
            const size_t a = row.find(':');
            const size_t b = a == std::string::npos ? a : row.find(':', a + 1);
            if (b == std::string::npos) continue;
            lslint[row.substr(0, a)].push_back(std::atoi(row.substr(a + 1, b - a - 1).c_str()));
        }
        size_t same = 0;
        std::vector<std::string> elsewhere, missed;
        for (const Script& s : scripts)
        {
            auto theirs = lslint.find(s.path);
            if (theirs == lslint.end())
            {
                fail(s.path + ": no lslint verdict");
                continue;
            }
            const auto f = run(s.source, c, false);
            std::vector<int> ours;
            for (const Finding& x : f)
            {
                dump.emplace_back(s.path, std::to_string(x.line + 1) + ":" + std::to_string(x.column) + " " + x.code + " " + x.message);
                if (x.severity == Severity::Error) ours.push_back(x.line + 1);
            }
            if (ours.empty())
            {
                missed.push_back(s.path);
                continue;
            }
            bool on = false;
            for (int line : ours) on |= std::find(theirs->second.begin(), theirs->second.end(), line) != theirs->second.end();
            if (on)
            {
                ++same;
                continue;
            }
            std::string e = s.path + ": lslint";
            for (int l : theirs->second) e += " " + std::to_string(l);
            e += ", the check";
            for (const Finding& x : f)
            {
                if (x.severity == Severity::Error) e += " " + std::to_string(x.line + 1) + " (" + x.message + ")";
            }
            elsewhere.push_back(e);
        }
        std::printf("broken scripts: %zu, %zu on lslint's line, %zu on another line, %zu missed\n", scripts.size(), same,
                    elsewhere.size(), missed.size());
        for (const auto& e : elsewhere) std::printf("  elsewhere: %s\n", e.c_str());
        for (const auto& m : missed) std::printf("  missed: %s\n", m.c_str());
        // the Rust original's score, and its five on another line: a missing
        // ; marked at the end of its line, an unclosed { or comment at its
        // opener, where lslint marks the next token or the end of the file
        const std::set<std::string> expected_elsewhere = { "missing_semicolon.lsl", "half_typed.lsl", "two_mistakes.lsl",
                                                           "unclosed_brace.lsl", "unclosed_comment.lsl" };
        std::set<std::string> got;
        for (const auto& e : elsewhere) got.insert(fs::path(e.substr(0, e.find(':'))).filename().string());
        if (!missed.empty()) fail("broken scripts missed");
        if (scripts.size() == 52 && (same != 47 || got != expected_elsewhere)) fail("not the Rust original's 47 / 5 / 0");
    }

    // Every name of the catalogue used once: none is called unknown.
    void everyName(const Catalogue& c)
    {
        auto value = [](Type t) -> std::string
        {
            switch (t)
            {
            case Type::Float: return "0.0";
            case Type::String: return "\"\"";
            case Type::Key: return "NULL_KEY";
            case Type::Vector: return "ZERO_VECTOR";
            case Type::Rotation: return "ZERO_ROTATION";
            case Type::List:
            case Type::Void: return "[]";
            default: return "0";
            }
        };
        std::string body, handlers;
        size_t names = 0;
        for (const auto& [name, sig] : std::map<std::string, Signature>(c.functions.begin(), c.functions.end()))
        {
            std::string args;
            for (const auto& p : sig.params) args += (args.empty() ? "" : ", ") + value(p.first);
            body += "        " + name + "(" + args + ");\n";
            ++names;
        }
        for (const auto& [name, t] : std::map<std::string, Type>(c.constants.begin(), c.constants.end()))
        {
            body += "        llOwnerSay((string)" + name + ");\n";
            ++names;
        }
        for (const auto& [name, sig] : std::map<std::string, Signature>(c.events.begin(), c.events.end()))
        {
            ++names;
            if (name == "state_entry") continue;
            std::string params;
            for (size_t i = 0; i < sig.params.size(); ++i)
                params += (i ? ", " : "") + std::string(typeName(sig.params[i].first)) + " p" + std::to_string(i);
            handlers += "    " + name + "(" + params + ")\n    {\n    }\n";
        }
        const std::string source = "default\n{\n    state_entry()\n    {\n" + body + "    }\n" + handlers + "}\n";
        const auto f = run(source, c);
        if (errorCount(f)) fail("a catalogue name called unknown" + show(f));
        std::printf("catalogue: %zu functions, %zu constants, %zu events; %zu names used in one script, %zu errors\n",
                    c.functions.size(), c.constants.size(), c.events.size(), names, errorCount(f));
    }

    // ---- fuzz: broken and odd texts never crash or hang ----

    // splitmix64, so that a failure replays
    struct Random
    {
        uint64_t state;
        uint64_t next()
        {
            uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
            z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
            z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
            return z ^ (z >> 31);
        }
        size_t upTo(size_t n) { return n == 0 ? 0 : (size_t)(next() % n); }
    };

    // Bits of LSL (and of what is typed by mistake) to drop into a script.
    const char* const SCRAPS[] = {
        "{", "}", "(", ")", "[", "]", "<", ">", "\"", ";", ",", ".", "@", "#", "\\", "/*", "*/", "//", "\n", "\r", "\t",
        "if (", "else", "for (;;)", "do", "while (", "jump x;", "@x;", "state", "default", "state_entry()", "return;",
        "return 1;", "key k;", "rotation r = <0, 0, 0, 1>;", "float f = 1.;", "string s = ", "list l = [", "llOwnerSay(",
        "llListen(0, \"\", NULL_KEY, \"\");", "PI", "ZERO_VECTOR", "0x1F", "1.5e-3", "1e", "~", "!", "<<=", "*=", "--",
        "++", "==", "||", "(integer)", "(list)", "#define A 1\n", "#include \"lib.lsl\"\n", "#if A\n", "#else\n",
        "#endif\n", "switch (x) {", "case 2:", "break;", "default:", "\xC3\xBC", "\xE2\x82\xAC", "\xE4\xB8\xAD\xE6\x96\x87",
        "\xF0\x9F\x99\x82", "\xFF", "\xC3", "\xE2\x82" };

    size_t charStart(const std::string& s, size_t at)
    {
        at = std::min(at, s.size());
        while (at > 0 && at < s.size() && (((unsigned char)s[at]) & 0xC0) == 0x80) --at;
        return at;
    }

    // The lines of a text, each with its newline.
    std::vector<std::string> linesOf(const std::string& text)
    {
        std::vector<std::string> lines;
        size_t from = 0;
        while (from < text.size())
        {
            const size_t nl = text.find('\n', from);
            const size_t to = nl == std::string::npos ? text.size() : nl + 1;
            lines.push_back(text.substr(from, to - from));
            from = to;
        }
        return lines;
    }

    // A script broken by one to five edits: a run deleted, a scrap pasted
    // in, the end cut off, a line moved or doubled, a run of brackets.
    std::string breakScript(const std::string& source, Random& random)
    {
        std::string text = source;
        const size_t edits = 1 + random.upTo(5);
        for (size_t e = 0; e < edits; ++e)
        {
            const size_t at = charStart(text, random.upTo(text.size() + 1));
            switch (random.upTo(6))
            {
            case 0:
                text.erase(at, charStart(text, at + 1 + random.upTo(64)) - at);
                break;
            case 1:
                text.insert(at, SCRAPS[random.upTo(sizeof(SCRAPS) / sizeof(SCRAPS[0]))]);
                break;
            case 2:
                text.resize(at);
                break;
            case 3:
            case 4:
            {
                std::vector<std::string> lines = linesOf(text);
                if (lines.size() < 2) break;
                const size_t a = random.upTo(lines.size());
                const size_t b = random.upTo(lines.size());
                if (e % 2) std::swap(lines[a], lines[b]);
                else lines.insert(lines.begin() + b, lines[a]);
                text.clear();
                for (const std::string& line : lines) text += line;
                break;
            }
            default:
                text.insert(at, std::string(1 + random.upTo(30), "({[<"[random.upTo(4)]));
                break;
            }
        }
        return text;
    }

    // A long script that compiles: `lines` lines of globals, functions with
    // loops and lists, and a state with a few events.
    std::string longScript(size_t lines)
    {
        std::string out = "// a long script\nlist gQueue;\nvector gHome = <128.0, 128.0, 22.5>;\n";
        size_t count = 3;
        for (size_t n = 0; count + 16 < lines; ++n)
        {
            const std::string k = std::to_string(n);
            out += "float gScale" + k + " = " + k + ".5;\n"
                   "list part" + k + "(list items, integer from)\n"
                   "{\n"
                   "    list out;\n"
                   "    integer i;\n"
                   "    for (i = from; i < llGetListLength(items); ++i)\n"
                   "    {\n"
                   "        if (llList2Integer(items, i) % " + std::to_string(n % 7 + 2) + " == 0)\n"
                   "            out += [llList2Float(items, i) * gScale" + k + "];\n"
                   "        else\n"
                   "            out += llList2List(items, i, i);\n"
                   "    }\n"
                   "    return out;\n"
                   "}\n";
            count += 14;
        }
        out += "default\n{\n    state_entry()\n    {\n        gQueue = part0([1, 2, 3], 0);\n        llSetPos(gHome);\n    }\n\n"
               "    touch_start(integer total)\n    {\n        llOwnerSay(llList2CSV(gQueue) + \" \" + (string)total);\n    }\n}\n";
        return out;
    }

    double timed(const std::string& source, const Catalogue& c, bool preprocessor)
    {
        const auto started = std::chrono::steady_clock::now();
        const auto f = run(source, c, preprocessor);
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        for (const Finding& x : f)
        {
            if (x.end < x.start || x.line < 0 || x.column < 0 || x.message.empty() || x.code.empty())
                fail("a malformed finding" + show({ x }));
        }
        return seconds;
    }

    void fuzz(const std::vector<Script>& scripts, const Catalogue& c)
    {
        Random random{ 20261228 };
        std::vector<std::string> texts = { "",
                                           "\n",
                                           "default",
                                           "default {",
                                           "state",
                                           "integer",
                                           "/*",
                                           "\"",
                                           "\"\\",
                                           "@",
                                           "#",
                                           "((((",
                                           "}}",
                                           "\xC3",
                                           "\xEF\xBB\xBF",
                                           std::string("default { state_entry() { llOwnerSay(\"a\0b\"); } }", 46),
                                           "// \xE4\xB8\xAD\xE6\x96\x87 \xF0\x9F\x99\x82\n/* \xC3\xBC */ string s = \"\xE2\x82\xAC\";",
                                           "\r\r\r\t\t",
                                           "float f = 1e99999; integer i = 0xFFFFFFFFFFFF; default { state_entry() { } }",
                                           std::string(100000, ';'),
                                           "string s = \"" + std::string(100000, 'x') + "\";",
                                           longScript(3000) };
        for (const Script& s : scripts)
        {
            for (int i = 0; i < 6; ++i) texts.push_back(breakScript(s.source, random));
        }
        double slowest = 0;
        for (const std::string& text : texts)
        {
            for (bool preprocessor : { false, true })
            {
                const double seconds = timed(text, c, preprocessor);
                slowest = std::max(slowest, seconds);
                if (seconds > (text.size() > 50000 ? 20.0 : 4.0)) fail("slow: " + std::to_string(seconds) + " s");
            }
        }
        const std::string big = longScript(3000);
        const std::vector<Finding> found = run(big, c);
        if (errorCount(found)) fail("the long script has errors" + show(found));
        const double seconds = timed(big, c, false);
        std::printf("fuzz: %zu broken and odd texts, each with the preprocessor off and on: no crash; slowest %.3f s; "
                    "3,000 lines (%zu bytes) in %.3f s\n",
                    texts.size(), slowest, big.size(), seconds);
    }

    std::string arg(int argc, char** argv, const char* name)
    {
        for (int i = 1; i + 1 < argc; ++i)
        {
            if (std::string(argv[i]) == name) return argv[i + 1];
        }
        return std::string();
    }
}

int main(int argc, char** argv)
{
    const std::string lsl = arg(argc, argv, "--lsl"), lua = arg(argc, argv, "--lua");
    const std::string corpus = arg(argc, argv, "--corpus"), bridge = arg(argc, argv, "--bridge");
    const std::string dumpPath = arg(argc, argv, "--dump");
    if (lsl.empty())
    {
        std::printf("usage: %s --lsl keywords_lsl_default.xml [--lua keywords_lua_default.xml] [--corpus folder] "
                    "[--bridge folder] [--dump file]\n",
                    argv[0]);
        return 2;
    }
    Catalogue c;
    Llsd root;
    if (!loadLlsd(lsl, root))
    {
        std::printf("cannot read %s\n", lsl.c_str());
        return 2;
    }
    addLsl(root, c);
    if (!lua.empty())
    {
        Llsd luaRoot;
        if (!loadLlsd(lua, luaRoot))
        {
            std::printf("cannot read %s\n", lua.c_str());
            return 2;
        }
        addNewer(luaRoot, c);
    }

    rules(c);
    everyName(c);

    std::vector<Script> all;
    std::vector<std::pair<std::string, std::string>> dump;
    if (!corpus.empty())
    {
        const fs::path base(corpus);
        std::vector<Script> good, bad;
        collect(base / "lsl", base, false, good);
        if (!bridge.empty())
        {
            std::vector<Script> scripts;
            collect(bridge, fs::path(bridge).parent_path(), false, scripts);
            for (Script& s : scripts)
            {
                s.source = replaceAll(replaceAll(s.source, "[VERSION]", "1"), "[HELPER_NAME]", "Borealis Helper");
                good.push_back(std::move(s));
            }
        }
        collect(base / "lsl-preprocessor", base, true, good);
        const size_t files = good.size();
        good = withCrlf(std::move(good));
        std::printf("valid LSL scripts: %zu files\n", files);
        valid(good, c, dump);
        collect(base / "lsl-bad", base, false, bad);
        std::string verdicts;
        if (!readFile(base / "lsl-bad" / "lslint.txt", verdicts)) fail("no lsl-bad/lslint.txt");
        broken(bad, verdicts, c, dump);
        all = good;
        all.insert(all.end(), bad.begin(), bad.end());
        for (const Script& s : withCrlf(bad))
        {
            if (s.path.find("(CRLF)") != std::string::npos) all.push_back(s);
        }
    }
    fuzz(all, c);

    if (!dumpPath.empty())
    {
        std::ofstream out(dumpPath);
        for (const auto& [path, line] : dump) out << path << ":" << line << "\n";
    }
    std::printf(gFailures ? "%d check(s) failed\n" : "all checks passed\n", gFailures);
    return gFailures ? 1 : 0;
}
