/**
 * @file sstscriptlivecheck.cpp
 * @brief The script editor's live check in the viewer: when it runs, and
 *        how its findings show (underlines, minimap marks, tooltips and a
 *        list of their own).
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

// Ported from Borealis (squeedledorf): its script editor's background
// analysis (ui/scripts/analysis.rs) and the drawing of its findings
// (ui/scripts/lint.rs), fitted to this editor's own paths: the squiggle of
// the simulator's compile errors, their minimap marks and their tooltip.
//
// Why a work queue and not idle time: one check of a long script takes a
// few milliseconds (about 2 ms for 3,000 lines on a desktop, more on a slow
// machine and on the 256 KB the editor allows), too long to repeat on the
// main thread while typing. The viewer's "General" pool already runs this
// kind of job (gmdxregioncapture.cpp, llgltfmateriallist.cpp); the reply
// comes back on "mainloop", so the editor is only touched on the main
// thread.

#include "llviewerprecompiledheaders.h"

#include "sstscriptlivecheck.h"

#include "llframetimer.h"
#include "lllocalcliprect.h"
#include "llrender2dutils.h"
#include "llscripteditor.h"
#include "llscrolllistctrl.h"
#include "llscrolllistitem.h"
#include "llsdserialize.h"
#include "llsyntaxid.h"
#include "lltabcontainer.h"
#include "lltrans.h"
#include "llviewercontrol.h"
#include "workqueue.h"
#ifdef OPENSIM
#include "llviewernetwork.h"
#endif

#include <algorithm>
#include <sstream>

namespace
{
    // The typing pause before a check, as in Borealis.
    constexpr F64 IDLE_SECONDS = 0.3;
    // At most this many rows in the list, as in Borealis.
    constexpr size_t MAX_ROWS = 500;
    // At most this many findings underlined, the first in the text: the
    // editor walks them every frame, and garbage pasted in can make one a
    // character (the check itself stays linear).
    constexpr size_t MAX_MARKED = 2000;

    const LLColor4 LIVE_ERROR_COLOR(1.0f, 0.5f, 0.2f, 1.0f);
    const LLColor4 LIVE_WARNING_COLOR(0.95f, 0.8f, 0.25f, 1.0f);

    SSTLiveCheck::Type typeOf(const LLSD& word)
    {
        SSTLiveCheck::Type type = SSTLiveCheck::Type::Any;
        return SSTLiveCheck::typeFromWord(word.asString(), type) ? type : SSTLiveCheck::Type::Any;
    }

    // A function or an event of the keyword LLSD: "return" (functions) and
    // "arguments", an array of one-entry maps { name: { "type": ... } }.
    SSTLiveCheck::Signature signatureOf(const LLSD& entry, bool function)
    {
        SSTLiveCheck::Signature signature;
        signature.ret = function && entry.has("return") ? typeOf(entry["return"]) : SSTLiveCheck::Type::Void;
        const LLSD& arguments = entry["arguments"];
        if (arguments.isArray())
        {
            for (LLSD::array_const_iterator arg = arguments.beginArray(); arg != arguments.endArray(); ++arg)
            {
                if (!arg->isMap())
                {
                    continue;
                }
                for (LLSD::map_const_iterator it = arg->beginMap(); it != arg->endMap(); ++it)
                {
                    signature.params.emplace_back(typeOf(it->second["type"]), it->first);
                }
            }
        }
        return signature;
    }

    // The keyword map the cache holds. Definitions a region sent during
    // this session are kept as the file's bytes (fetchKeywordsDefsCoro
    // stores the response entry as it came); only a later login reads the
    // cached file back as a map.
    LLSD keywordMap(const LLSD& keywords)
    {
        if (!keywords.isBinary())
        {
            return keywords;
        }
        const LLSD::Binary& bytes = keywords.asBinary();
        std::istringstream file(std::string(bytes.begin(), bytes.end()));
        LLSD map;
        LLSDSerialize::fromXML(map, file);
        return map;
    }

    std::vector<SSTLiveCheck::Finding> runCheck(const LLWString& text,
                                                const SSTLiveCheck::Catalogue& catalogue,
                                                const SSTLiveCheck::Options& options)
    {
        try
        {
            return SSTLiveCheck::check(wstring_to_utf8str(text), catalogue, options);
        }
        catch (...)
        {
            return {};
        }
    }
}

SSTScriptLiveCheck::SSTScriptLiveCheck(LLScriptEditor* editor, LLScrollListCtrl* list, LLTabContainer* tabs, bool preprocessor_panel)
:   mEditor(editor),
    mList(list),
    mTabs(tabs),
    mPreprocessorPanel(preprocessor_panel),
    mInbox(std::make_shared<Inbox>())
{
    if (mList)
    {
        mListConnection = mList->setCommitCallback([this](LLUICtrl*, const LLSD&) { onListCommit(); });
    }
}

SSTScriptLiveCheck::~SSTScriptLiveCheck()
{
    mListConnection.disconnect();
}

void SSTScriptLiveCheck::update(bool has_script)
{
    static LLCachedControl<bool> enabled(gSavedSettings, "SSTScriptLiveCheck", true);
    static LLCachedControl<bool> warnings(gSavedSettings, "SSTScriptLiveCheckWarnings", true);
    static LLCachedControl<bool> preprocessor(gSavedSettings, "_NACL_LSLPreprocessor", false);

    if (!mEditor)
    {
        return;
    }

    // "Loading..." and the cannot-view messages are not a script. A check of
    // them still on its way is dropped when it comes back.
    if (!has_script)
    {
        ++mTicket;
        setShows(Shows::Nothing);
        return;
    }

    // A check that came back: shown unless something newer was asked since.
    if (mInbox->ready)
    {
        Result result = std::move(mInbox->result);
        mInbox->ready = false;
        mInbox->result = Result();
        mRunning = false;
        if (result.ticket == mTicket)
        {
            show(std::move(result));
        }
    }

    if (!enabled)
    {
        setShows(Shows::Off);
        return;
    }
    if (mEditor->getIsLuauLanguage())
    {
        setShows(Shows::Lua);
        return;
    }
#ifdef OPENSIM
    // OpenSim's own functions (OSSL) are not in the keyword LLSD: every one
    // of them would be called unknown.
    if (LLGridManager::getInstance()->isInOpenSim())
    {
        setShows(Shows::OpenSim);
        return;
    }
#endif

    const U32 keywords = mEditor->getKeywordsGeneration();
    if (!mCatalogue || keywords != mCatalogueGeneration)
    {
        rebuildCatalogue(keywords);
    }
    if (mCatalogue->functions.empty())
    {
        return; // the keywords are not loaded yet
    }

    Request request;
    request.text_generation = mEditor->getTextGeneration();
    request.keywords_generation = keywords;
    // The panel's layout, and the preprocessing at save, follow the setting
    // as it was when the editor opened (preproc_toggle_warning).
    request.preprocessor = mPreprocessorPanel && preprocessor;
    request.warnings = warnings;

    const F64 now = LLFrameTimer::getElapsedSeconds();
    if (request.text_generation != mSeenGeneration)
    {
        mSeenGeneration = request.text_generation;
        mEditedAt = now;
    }
    if (mRunning || (mShows == Shows::Findings && request == mRequested))
    {
        return; // one check at a time; the next starts once this one is back
    }
    if (mShows == Shows::Findings && now - mEditedAt < IDLE_SECONDS)
    {
        return; // typing: the findings shown follow the edits meanwhile
    }
    start(request);
}

void SSTScriptLiveCheck::setShows(Shows shows)
{
    if (mShows == shows)
    {
        return;
    }
    mShows = shows;
    ++mTicket; // a check still running is dropped when it comes back
    mRequested = Request();
    mEditor->setLiveCheckFindings(LLWString(), {});
    if (!mList)
    {
        return;
    }
    mList->deleteAllItems();
    switch (shows)
    {
    case Shows::Off:
        mList->setCommentText(LLTrans::getString("SSTLiveCheckOff"));
        break;
    case Shows::Lua:
        mList->setCommentText(LLTrans::getString("SSTLiveCheckLua"));
        break;
    case Shows::OpenSim:
        mList->setCommentText(LLTrans::getString("SSTLiveCheckOpenSim"));
        break;
    default:
        mList->setCommentText(std::string());
        break;
    }
}

void SSTScriptLiveCheck::start(const Request& request)
{
    ++mTicket;
    mRequested = request;

    SSTLiveCheck::Options options;
    options.preprocessor = request.preprocessor;
    options.warnings = request.warnings;

    LL::WorkQueue::ptr_t main_queue = LL::WorkQueue::getInstance("mainloop");
    LL::WorkQueue::ptr_t general = LL::WorkQueue::getInstance("General");
    std::weak_ptr<Inbox> inbox = mInbox;
    mRunning = main_queue && general && main_queue->postTo(general,
        [ticket = mTicket, text = mEditor->getWText(), catalogue = mCatalogue, options]() -> Result
        {
            Result result;
            result.ticket = ticket;
            result.findings = runCheck(text, *catalogue, options);
            result.text = text;
            return result;
        },
        [inbox](Result result)
        {
            if (std::shared_ptr<Inbox> box = inbox.lock())
            {
                box->result = std::move(result);
                box->ready = true;
            }
        });
    if (!mRunning)
    {
        // no work queue (shutting down): check here, once
        Result result;
        result.ticket = mTicket;
        result.text = mEditor->getWText();
        result.findings = runCheck(result.text, *mCatalogue, options);
        show(std::move(result));
    }
}

void SSTScriptLiveCheck::show(Result result)
{
    mShows = Shows::Findings;
    fillList(result.findings);
    if (result.findings.size() > MAX_MARKED)
    {
        result.findings.resize(MAX_MARKED);
    }
    mEditor->setLiveCheckFindings(result.text, std::move(result.findings));
}

void SSTScriptLiveCheck::fillList(const std::vector<SSTLiveCheck::Finding>& findings)
{
    if (!mList)
    {
        return;
    }
    mList->deleteAllItems();
    if (findings.empty())
    {
        mList->setCommentText(LLTrans::getString("SSTLiveCheckClean"));
        return;
    }
    mList->setCommentText(std::string());

    LLSD heading;
    heading["enabled"] = false;
    heading["columns"][0]["value"] = LLTrans::getString("SSTLiveCheckHeading");
    heading["columns"][0]["font"] = "SANSSERIF";
    mList->addElement(heading);

    const size_t shown = std::min(findings.size(), MAX_ROWS);
    for (size_t i = 0; i < shown; ++i)
    {
        const SSTLiveCheck::Finding& finding = findings[i];
        const bool warning = finding.severity == SSTLiveCheck::Severity::Warning;
        // Lines and columns from 0, as the simulator's errors of an LSL
        // script and the editor's gutter count them.
        LLSD row;
        row["value"] = (LLSD::Integer)finding.start;
        row["columns"][0]["value"] = llformat("(%d, %d) ", finding.line, finding.column) + finding.message;
        row["columns"][0]["font"] = "OCRA";
        row["columns"][0]["color"] = (warning ? LIVE_WARNING_COLOR : LIVE_ERROR_COLOR).getValue();
        mList->addElement(row);
    }
    if (findings.size() > shown)
    {
        LLStringUtil::format_map_t args;
        args["[COUNT]"] = llformat("%d", (S32)(findings.size() - shown));
        LLSD more;
        more["enabled"] = false;
        more["columns"][0]["value"] = LLTrans::getString("SSTLiveCheckMore", args);
        more["columns"][0]["font"] = "SANSSERIF";
        mList->addElement(more);
    }
}

void SSTScriptLiveCheck::onListCommit()
{
    LLScrollListItem* item = mList ? mList->getFirstSelected() : nullptr;
    if (!item || !item->getValue().isInteger())
    {
        return;
    }
    if (mTabs)
    {
        mTabs->selectTabByName("Script");
    }
    // the finding's start in the text it was found in: the list is
    // refilled after every check, so at most a pause of typing old
    mEditor->setCursorPos(item->getValue().asInteger());
    mEditor->setFocus(true);
}

void SSTScriptLiveCheck::rebuildCatalogue(U32 keywords_generation)
{
    auto catalogue = std::make_shared<SSTLiveCheck::Catalogue>();
    LLSyntaxDefCache* cache = LLSyntaxDefCache::getInstance();

    // The editor's own keywords: the region's LSL definitions, or the
    // viewer's bundled file until the region sends them.
    const LLSD lsl = keywordMap(cache->getLSLKeywords());
    const LLSD& functions = lsl["functions"];
    for (LLSD::map_const_iterator it = functions.beginMap(); it != functions.endMap(); ++it)
    {
        catalogue->functions[it->first] = signatureOf(it->second, true);
    }
    const LLSD& events = lsl["events"];
    for (LLSD::map_const_iterator it = events.beginMap(); it != events.endMap(); ++it)
    {
        catalogue->events[it->first] = signatureOf(it->second, false);
    }
    const LLSD& constants = lsl["constants"];
    for (LLSD::map_const_iterator it = constants.beginMap(); it != constants.endMap(); ++it)
    {
        if (it->second.has("type")) // "default" is listed there too, without a type
        {
            catalogue->constants[it->first] = typeOf(it->second["type"]);
        }
    }

    // The bundled LSL file is older than the grid: a name the bundled Lua
    // file has (ll.DerezObject for llDerezObject; events and constants by the
    // same name) is not called unknown. A region's own definitions are the
    // grid's word and get no such reprieve.
    if (cache->getSyntaxID().isNull())
    {
        const LLSD lua = keywordMap(cache->getLuaKeywords());
        const LLSD& lua_functions = lua["functions"];
        for (LLSD::map_const_iterator it = lua_functions.beginMap(); it != lua_functions.endMap(); ++it)
        {
            if (it->first.rfind("ll.", 0) == 0)
            {
                catalogue->newer_functions.insert("ll" + it->first.substr(3));
            }
        }
        const LLSD& lua_events = lua["events"];
        for (LLSD::map_const_iterator it = lua_events.beginMap(); it != lua_events.endMap(); ++it)
        {
            catalogue->newer_events.insert(it->first);
        }
        const LLSD& lua_constants = lua["constants"];
        for (LLSD::map_const_iterator it = lua_constants.beginMap(); it != lua_constants.endMap(); ++it)
        {
            catalogue->newer_constants.insert(it->first);
        }
    }

    // Definitions that cannot be read do not take the last good ones away.
    if (!mCatalogue || !catalogue->functions.empty())
    {
        mCatalogue = catalogue;
    }
    mCatalogueGeneration = keywords_generation;
}

// ---- LLScriptEditor: the findings in the editor ----

void LLScriptEditor::setLiveCheckFindings(const LLWString& checked_text, std::vector<SSTLiveCheck::Finding> findings)
{
    mLiveCheckText = checked_text;
    mLiveFindings = std::move(findings);
    mLiveCheckDeltaGeneration = -1;
    if (mLiveFindings.empty() && mHasLiveCheckTooltip)
    {
        setToolTip(LLStringUtil::null);
        mHasLiveCheckTooltip = false;
    }
}

// The characters of the text now that a finding covers: one at least, so
// that a brace left open at the very end still shows. False when an edit
// since the check touched it.
bool LLScriptEditor::getLiveFindingSpan(const SSTLiveCheck::Finding& finding, S32& start, S32& end)
{
    const LLWString& text = getWText();
    if (mLiveCheckDeltaGeneration != getTextGeneration())
    {
        mLiveCheckDelta = SSTLiveCheck::Delta::between(mLiveCheckText, text);
        mLiveCheckDeltaGeneration = getTextGeneration();
    }
    size_t from = finding.start;
    size_t to = finding.end;
    if (text.empty() || !mLiveCheckDelta.forward(from, to))
    {
        return false;
    }
    from = std::min(from, text.size() - 1);
    to = std::clamp(to, from + 1, text.size());
    start = (S32)from;
    end = (S32)to;
    return true;
}

void LLScriptEditor::drawLiveCheck()
{
    if (mLiveFindings.empty() || mLineInfoList.empty() || !getFont())
    {
        return;
    }

    struct Span
    {
        S32 start;
        S32 end;
        bool warning;
    };
    std::vector<Span> spans;
    spans.reserve(mLiveFindings.size());
    for (const SSTLiveCheck::Finding& finding : mLiveFindings)
    {
        S32 start = 0;
        S32 end = 0;
        if (getLiveFindingSpan(finding, start, end))
        {
            spans.push_back({ start, end, finding.severity == SSTLiveCheck::Severity::Warning });
        }
    }
    if (spans.empty())
    {
        return;
    }

    const F32 alpha = getCurrentTransparency();
    LLColor4 error_color = LIVE_ERROR_COLOR;
    error_color.mV[VALPHA] = 0.95f * alpha;
    LLColor4 warning_color = LIVE_WARNING_COLOR;
    warning_color.mV[VALPHA] = 0.95f * alpha;

    LLGLSUIDefault gls_ui;
    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);

    // The squiggle of drawCompileErrors(), in the live check's colours;
    // warnings first, so that an error over the same characters shows.
    LLRect clip_rect = mVisibleTextRect;
    if (mShowMinimap)
    {
        clip_rect.mRight = llmin(clip_rect.mRight, getMinimapRect().mLeft);
    }
    if (clip_rect.getWidth() > 0 && clip_rect.getHeight() > 0)
    {
        LLLocalClipRect clip(clip_rect);
        const LLWString& text = getWText();
        const S32 text_len = (S32)text.size();
        const LLRect content_display_rect = getVisibleDocumentRect();
        const S32 tx = mVisibleTextRect.mLeft - content_display_rect.mLeft;
        const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;
        const F32 space_w = llmax(1.f, getFont()->getWidthF32(" "));

        for (S32 i = 0; i < (S32)mLineInfoList.size(); ++i)
        {
            const line_info& line = mLineInfoList[i];
            const S32 rect_top = line.mRect.mTop + ty;
            const S32 rect_bottom = line.mRect.mBottom + ty;
            if (rect_bottom > clip_rect.mTop)
            {
                continue;
            }
            if (rect_top < clip_rect.mBottom)
            {
                break;
            }
            const S32 line_start = llclamp(line.mDocIndexStart, 0, text_len);
            const S32 line_end = llclamp(line.mDocIndexEnd, line_start, text_len);
            const S32 line_len = getLineLength(i);
            for (S32 pass = 0; pass < 2; ++pass)
            {
                const bool warnings = pass == 0;
                for (const Span& span : spans)
                {
                    if (span.warning != warnings || span.end <= line_start || span.start >= line_end)
                    {
                        continue;
                    }
                    const S32 start_col = llclamp(span.start - line_start, 0, line_len);
                    const S32 end_col = llclamp(span.end - line_start, start_col, line_len);
                    const S32 x_left = static_cast<S32>(llround(getXForLineCol(i, start_col))) + tx;
                    S32 x_right = static_cast<S32>(llround(getXForLineCol(i, end_col))) + tx;
                    if (x_right - x_left < static_cast<S32>(space_w * 2.f))
                    {
                        x_right = x_left + static_cast<S32>(llround(space_w * 2.f));
                    }
                    const LLColor4& color = span.warning ? warning_color : error_color;
                    const S32 y_low = rect_bottom + 1;
                    const S32 y_high = rect_bottom + 3;
                    bool up = true;
                    for (S32 x = x_left; x < x_right; x += 3)
                    {
                        const S32 x_next = llmin(x + 3, x_right);
                        gl_line_2d(x, up ? y_low : y_high, x_next, up ? y_high : y_low, color);
                        up = !up;
                    }
                }
            }
        }
    }

    // A mark on the minimap's right edge for the line each finding starts
    // on, beside the simulator's marks of drawMinimap() (rows as it lays
    // them out).
    if (mShowMinimap)
    {
        const LLRect minimap_rect = getMinimapRect();
        const S32 num_lines = getLineCount();
        if (minimap_rect.getHeight() > 4 && minimap_rect.getWidth() > 8 && num_lines > 0)
        {
            LLLocalClipRect clip(minimap_rect);
            const F32 line_height = (num_lines * 2 <= minimap_rect.getHeight())
                ? 2.f : ((F32)minimap_rect.getHeight() / (F32)num_lines);
            for (S32 pass = 0; pass < 2; ++pass)
            {
                const bool warnings = pass == 0;
                for (const Span& span : spans)
                {
                    if (span.warning != warnings)
                    {
                        continue;
                    }
                    auto after = std::upper_bound(mLineInfoList.begin(), mLineInfoList.end(), span.start,
                        [](S32 pos, const line_info& line) { return pos < line.mDocIndexStart; });
                    if (after == mLineInfoList.begin())
                    {
                        continue;
                    }
                    const S32 vis_idx = (S32)(after - mLineInfoList.begin()) - 1;
                    const S32 y_top = minimap_rect.mTop - static_cast<S32>(llround((F32)vis_idx * line_height));
                    const S32 y_bot = llmax(minimap_rect.mBottom, y_top - 2);
                    if (y_top > minimap_rect.mBottom && y_top <= minimap_rect.mTop)
                    {
                        gl_rect_2d(minimap_rect.mRight - 5, y_top, minimap_rect.mRight - 1, y_bot,
                                   span.warning ? warning_color : error_color);
                    }
                }
            }
        }
    }
}

// The messages of the findings under the mouse, as the editor's tooltip,
// unless the simulator's error of that line (handleHover, just before) has it.
void LLScriptEditor::updateLiveCheckTooltip(S32 x, S32 y)
{
    if (mHasErrorTooltip)
    {
        mHasLiveCheckTooltip = false;
        return;
    }

    std::string messages;
    const bool over_text = mVisibleTextRect.pointInRect(x, y) && !(mShowMinimap && x >= getMinimapRect().mLeft);
    S32 line_idx = 0;
    S32 col = 0;
    if (!mLiveFindings.empty() && over_text && getLineAndColFromLocalPos(x, y, line_idx, col))
    {
        // getLineAndColFromLocalPos rounds to the nearest character edge, and
        // the squiggle is two spaces wide at least: take that much slack
        const S32 line_len = getLineLength(line_idx);
        if (col <= line_len + 2)
        {
            const S32 pos = mLineInfoList[line_idx].mDocIndexStart + llmin(col, line_len);
            for (const SSTLiveCheck::Finding& finding : mLiveFindings)
            {
                S32 start = 0;
                S32 end = 0;
                if (getLiveFindingSpan(finding, start, end) && start <= pos && pos <= end)
                {
                    if (!messages.empty())
                    {
                        messages += "\n";
                    }
                    messages += finding.message;
                }
            }
        }
    }

    if (!messages.empty())
    {
        setToolTip(messages);
        mHasLiveCheckTooltip = true;
    }
    else if (mHasLiveCheckTooltip)
    {
        setToolTip(LLStringUtil::null);
        mHasLiveCheckTooltip = false;
    }
}
