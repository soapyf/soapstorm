/**
 * @file sstscriptlivecheck.h
 * @brief The script editor's live check in the viewer: runs the check of
 *        sstlsllivecheck.h off the main thread while a script is typed,
 *        underlines its findings and lists them under the simulator's
 *        compile errors.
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

#ifndef SST_SCRIPTLIVECHECK_H
#define SST_SCRIPTLIVECHECK_H

#include "sstlsllivecheck.h"

#include "llstring.h"

#include <boost/signals2.hpp>
#include <memory>
#include <string>

class LLScriptEditor;
class LLScrollListCtrl;
class LLTabContainer;

// One per script editor panel (LLScriptEdCore), which calls update() each
// frame. Checks the "Script" editor only, never the preprocessed text, and
// never a Lua script. The check runs on the "General" work queue once the
// typing pauses; a result that comes back for an older text is dropped.
// It never blocks save or compile: it only reads the editor's text.
class SSTScriptLiveCheck
{
public:
    // `list` may be null: a skin without the live check's list still gets
    // the underlines, the minimap marks and the tooltips. `tabs` is the
    // preprocessor's tab container, when the panel has one.
    SSTScriptLiveCheck(LLScriptEditor* editor, LLScrollListCtrl* list, LLTabContainer* tabs, bool preprocessor_panel);
    ~SSTScriptLiveCheck();

    void update(bool has_script);

private:
    // What the editor and the list show. (Not "Status" nor "None": X11's
    // headers, in the precompiled header on Linux, make macros of both.)
    enum class Shows
    {
        Nothing,  // nothing yet
        Off,      // the setting is off
        Lua,      // a Lua script
        OpenSim,  // not checked on OpenSim grids
        Findings  // a check's findings
    };

    // What a check was asked for: the editor's text, the options and the
    // keywords it ran with.
    struct Request
    {
        S32 text_generation = -1;
        U32 keywords_generation = 0;
        bool preprocessor = false;
        bool warnings = true;
        bool operator==(const Request& other) const
        {
            return text_generation == other.text_generation && keywords_generation == other.keywords_generation
                && preprocessor == other.preprocessor && warnings == other.warnings;
        }
    };

    struct Result
    {
        U64 ticket = 0;
        LLWString text;
        std::vector<SSTLiveCheck::Finding> findings;
    };

    // Where the work queue's reply lands; the reply holds it weakly, so a
    // panel closed meanwhile drops it.
    struct Inbox
    {
        bool ready = false;
        Result result;
    };

    void setShows(Shows shows);
    void start(const Request& request);
    void show(Result result);
    void fillList(const std::vector<SSTLiveCheck::Finding>& findings);
    void onListCommit();
    void rebuildCatalogue(U32 keywords_generation);

    LLScriptEditor* mEditor;
    LLScrollListCtrl* mList;
    LLTabContainer* mTabs;
    bool mPreprocessorPanel;
    boost::signals2::connection mListConnection;

    std::shared_ptr<const SSTLiveCheck::Catalogue> mCatalogue;
    U32 mCatalogueGeneration = 0;

    std::shared_ptr<Inbox> mInbox;
    U64 mTicket = 0;      // of the check asked last
    bool mRunning = false;
    Request mRequested;   // what the check running or shown was asked for
    S32 mSeenGeneration = -1;
    F64 mEditedAt = 0.0;
    Shows mShows = Shows::Nothing;
};

#endif // SST_SCRIPTLIVECHECK_H
