/**
 * @file sstlsllivecheck.h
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

// Ported from Borealis (squeedledorf), its script editor's live check
// (ui/scripts/symbols.rs and lint.rs at 3f4f630), given to SoapStorm under
// the LGPL 2.1. What counts as an error follows LSL's compiler as the lslint
// program reports it; none of lslint's code is used.
//
// This file and sstlsllivecheck.cpp use the standard library only: the
// viewer side (sstscriptlivecheck.cpp) fills the catalogue from the keyword
// files and runs the check off the main thread, and a standalone test driver
// (tests/sstlsllivecheck_corpus.cpp) runs it over a corpus of scripts.

#ifndef SST_LSL_LIVE_CHECK_H
#define SST_LSL_LIVE_CHECK_H

#include <algorithm>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace SSTLiveCheck
{
    // An LSL value type. Any is what an unknown name or a broken expression
    // gives: no further type error is reported about it.
    enum class Type : unsigned char
    {
        Integer,
        Float,
        String,
        Key,
        Vector,
        Rotation,
        List,
        Void,
        Any
    };

    // "integer", "float", "string", "key", "vector", "rotation" or
    // "quaternion", "list", "void"; false for any other word.
    bool typeFromWord(const std::string& word, Type& out);

    // The name LSL's compiler messages use ("none" for Void).
    const char* typeName(Type type);

    struct Signature
    {
        Type ret = Type::Void;
        std::vector<std::pair<Type, std::string>> params; // type, name
    };

    // The library the script is checked against: the keyword file in use
    // (the bundled one or the region's).
    struct Catalogue
    {
        std::unordered_map<std::string, Signature> functions;
        std::unordered_map<std::string, Signature> events;
        std::unordered_map<std::string, Type> constants;

        // Names the bundled LSL list lacks but a newer list has (SLua's, as
        // LSL spells them: llDerezObject for ll.DerezObject; constants and
        // events by the same name). The bundled list is older than the
        // grid's, so such a name is not called unknown. Left empty when the
        // catalogue is the region's own: that one is the grid's word.
        std::unordered_set<std::string> newer_functions;
        std::unordered_set<std::string> newer_events;
        std::unordered_set<std::string> newer_constants;
    };

    struct Options
    {
        // Firestorm's LSL preprocessor is on: # lines, switch, lazy list
        // indexing and its predefined macros are allowed.
        bool preprocessor = false;
        // Report the warnings too, not only the errors.
        bool warnings = true;
    };

    enum class Severity
    {
        Error,
        Warning
    };

    struct Finding
    {
        Severity severity = Severity::Error;
        std::string code;    // stable: "undeclared", "arg-count"... (see the .cpp)
        std::string message; // English
        // Characters (code points) of the source: [start, end).
        size_t start = 0;
        size_t end = 0;
        // Where it starts and ends, from 0, columns in characters.
        int line = 0;
        int column = 0;
        int end_line = 0;
        int end_column = 0;
    };

    // The findings of a UTF-8 LSL source, sorted by position. Never throws
    // on any input, and stops (with one warning) on brackets or blocks
    // nested deeper than any script needs.
    std::vector<Finding> check(const std::string& source, const Catalogue& catalogue, const Options& options);

    // A character that can be part of a name, as the check lexes them.
    bool isNameCharacter(char32_t c);

    // The one edit between the text a check ran on and the text now (the
    // same before `prefix` and from `old_suffix` / `new_suffix` on), so the
    // findings follow the typing until the next check is done. Positions are
    // characters; T is any string of code points (std::u32string, the
    // viewer's LLWString).
    struct Delta
    {
        size_t prefix = 0;
        size_t old_suffix = 0;
        size_t new_suffix = 0;
        // The new text has a name character just after `prefix`, or just
        // before `new_suffix`: a name ending (starting) there grew.
        bool glue_end = false;
        bool glue_start = false;

        template <class T>
        static Delta between(const T& before, const T& now)
        {
            Delta d;
            const size_t a = before.size(), b = now.size();
            while (d.prefix < a && d.prefix < b && before[d.prefix] == now[d.prefix]) ++d.prefix;
            size_t suffix = 0;
            const size_t room = std::min(a, b) - d.prefix;
            while (suffix < room && before[a - 1 - suffix] == now[b - 1 - suffix]) ++suffix;
            d.old_suffix = a - suffix;
            d.new_suffix = b - suffix;
            d.glue_end = d.prefix < b && isNameCharacter((char32_t)now[d.prefix]);
            d.glue_start = d.new_suffix > 0 && isNameCharacter((char32_t)now[d.new_suffix - 1]);
            return d;
        }

        // An old range [start, end) in the new text; false when the edit
        // touched it, or met it with a name character: a letter typed
        // against a name makes another name.
        bool forward(size_t& start, size_t& end) const
        {
            if (end < prefix || (end == prefix && !glue_end))
            {
                return true;
            }
            if (start > old_suffix || (start == old_suffix && !glue_start))
            {
                start = start - old_suffix + new_suffix;
                end = end - old_suffix + new_suffix;
                return true;
            }
            return false;
        }
    };
}

#endif // SST_LSL_LIVE_CHECK_H
