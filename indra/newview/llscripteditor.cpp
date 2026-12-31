/**
 * @file llscripteditor.cpp
 * @author Cinder Roxley
 * @brief Text editor widget used for viewing and editing scripts
 *
 * $LicenseInfo:firstyear=2001&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2012, Linden Research, Inc.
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
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#include "llviewerprecompiledheaders.h"
#include "llscripteditor.h"

#include "llsyntaxid.h"
#include "lllocalcliprect.h"
#include "llviewercontrol.h"
#include "llworkerthread.h"
#include <algorithm>
#include <utility>
#include "llpreviewscript.h"
#include "llclipboard.h"
#include "llscrollcontainer.h"
#include "llscrollbar.h"
#include "llwindow.h"
#include "lldir.h"
#include "lldiriterator.h"
#include "llfloaterreg.h"
#include "llfloaterscriptedprefs.h"
#include "llsdserialize.h"
#include "llfile.h"

namespace
{
    constexpr S32 SCRIPT_MINIMAP_WIDTH = 72;
    constexpr S32 SCRIPT_SCROLL_MULTIPLIER = 3;
}

static LLWorkerThread& getSyntaxWorkerThread()
{
    static LLWorkerThread* sThread = new LLWorkerThread("SyntaxParse", true);
    return *sThread;
}

class LLScriptEditorSyntaxWorker final : public LLWorkerClass
{
public:
    struct Request
    {
        LLWString       text;
        S32             text_generation = 0;
        U32             keywords_generation = 0;
        bool            disable_highlight = false;
        LLKeywords*     keywords = nullptr;
    };

    struct Result
    {
        LLWString                   text;
        LLKeywords::segment_ops_t   ops;
        S32                         text_generation = 0;
        U32                         keywords_generation = 0;
        bool                        disable_highlight = false;
        LLKeywords*                 keywords = nullptr;
    };

    LLScriptEditorSyntaxWorker(LLWorkerThread* thread, LLScriptEditor* editor)
    :   LLWorkerClass(thread, "ScriptEditorSyntax"),
        mEditor(editor),
        mHasPending(false),
        mDropResults(false)
    {
    }

    void queueRequest(const Request& request)
    {
        bool should_add = false;
        {
            LLMutexLock lock(&mRequestMutex);
            mPendingRequest = request;
            mHasPending = true;
            should_add = (!haveWork() && !isWorking());
        }
        if (should_add)
        {
            addWork(0);
        }
    }

    void pump()
    {
        checkWork();
        bool should_add = false;
        {
            LLMutexLock lock(&mRequestMutex);
            should_add = (!haveWork() && !isWorking() && mHasPending);
        }
        if (should_add)
        {
            addWork(0);
        }
    }

    void waitForIdle(bool drop_results)
    {
        mDropResults = drop_results;
        {
            LLMutexLock lock(&mRequestMutex);
            mHasPending = false;
        }
        if (mRequestHandle != LLWorkerThread::nullHandle())
        {
            mWorkerThread->waitForResult(mRequestHandle, false);
            checkWork();
        }
        mDropResults = false;
    }

    void shutdown()
    {
        mEditor = nullptr;
        waitForIdle(true);
        scheduleDelete();
    }

private:
    void startWork(S32 param) override
    {
        LLMutexLock lock(&mRequestMutex);
        if (!mHasPending)
        {
            return;
        }
        mActiveRequest = mPendingRequest;
        mHasPending = false;
    }

    bool doWork(S32 param) override
    {
        Request request;
        {
            LLMutexLock lock(&mRequestMutex);
            request = mActiveRequest;
        }

        Result result;
        result.text = request.text;
        result.text_generation = request.text_generation;
        result.keywords_generation = request.keywords_generation;
        result.disable_highlight = request.disable_highlight;
        result.keywords = request.keywords;

        if (request.keywords)
        {
            request.keywords->collectSegmentOps(result.ops, request.text, request.disable_highlight);
        }

        {
            LLMutexLock lock(&mResultMutex);
            mResult = std::move(result);
        }
        return true;
    }

    void endWork(S32 param, bool aborted) override
    {
        if (aborted || mDropResults || !mEditor)
        {
            return;
        }

        Result result;
        {
            LLMutexLock lock(&mResultMutex);
            result = std::move(mResult);
        }

        if (mEditor->getTextGeneration() != result.text_generation)
        {
            return;
        }
        if (mEditor->getKeywordsGeneration() != result.keywords_generation)
        {
            return;
        }
        if (&mEditor->getKeywords() != result.keywords)
        {
            return;
        }

        mEditor->queueSyntaxApply(std::move(result.text),
                                  std::move(result.ops),
                                  result.text_generation,
                                  result.keywords_generation,
                                  result.disable_highlight,
                                  result.keywords);
    }

    LLScriptEditor* mEditor;
    LLMutex mRequestMutex;
    LLMutex mResultMutex;
    Request mPendingRequest;
    Request mActiveRequest;
    Result mResult;
    bool mHasPending;
    bool mDropResults;
};

// <FS:Ansariel> FIRE-23047: Increase width of line number column
//const S32 UI_TEXTEDITOR_LINE_NUMBER_MARGIN = 32;
const S32   UI_TEXTEDITOR_LINE_NUMBER_MARGIN = 52;
const S32   FOLD_GUTTER_WIDTH = 14;

static LLDefaultChildRegistry::Register<LLScriptEditor> r("script_editor");

LLScriptEditor::Params::Params()
:   show_line_numbers("show_line_numbers", true),
    default_font_size("default_font_size", false)
{}


LLScriptEditor::LLScriptEditor(const Params& p)
:   LLTextEditor(p)
,   mShowLineNumbers(p.show_line_numbers),
    mShowMinimap(p.show_line_numbers),
    mDraggingMinimap(false),
    mBoxSelecting(false),
    mHasBoxSelection(false),
    mBoxStartLine(0),
    mBoxStartCol(0),
    mBoxEndLine(0),
    mBoxEndCol(0),
    mFoldTextGeneration(-1),
    mActiveGuideCursorPos(-1),
    mActiveGuideTextGen(-1),
    mActiveOpenLine(-1),
    mActiveCloseLine(-1),
    mActiveGuideCol(-1),
    mBracketCachePos(-1),
    mBracketCacheTextGen(-1),
    mBracketMatchPos(-1),
    mUserSymbolsTextGeneration(-1),
    mUserSymbolsLuau(false),
    mHoveredFoldLine(-1),
    mAutoClosePos(-1),
    mHasErrorTooltip(false),
    mAutocompleteOpen(false),
    mAutocompleteStartPos(0),
    mAutocompleteSelectedIdx(0),
    mAutocompleteScrollOffset(0),
    mUseDefaultFontSize(p.default_font_size),
    mLuauLanguage(false),
    mKeywordsGeneration(0),
    mLastQueuedTextGeneration(-1),
    mLastQueuedKeywordsGeneration(0),
    mLastQueuedDisableHighlight(false),
    mLastQueuedKeywords(nullptr),
    mSyntaxWorker(nullptr),
    mSyntaxApplyState(SyntaxApplyState::Idle),
    mPendingApplyOpIndex(0),
    mPendingApplySegmentIndex(0),
    mPendingApplyTextGeneration(-1),
    mPendingApplyKeywordsGeneration(0),
    mPendingApplyDisableHighlight(false),
    mPendingApplyKeywords(nullptr)
{
    if (mShowLineNumbers)
    {
        mHPad += UI_TEXTEDITOR_LINE_NUMBER_MARGIN;
    }
    if (mShowMinimap && mScroller)
    {
        LLRect scroller_rect = mScroller->getRect();
        scroller_rect.mRight -= SCRIPT_MINIMAP_WIDTH;
        mScroller->setRect(scroller_rect);
    }
    if (mShowLineNumbers || mShowMinimap)
    {
        updateRects();
    }

    SSTScriptThemeMgr::instance().ensureLoaded();
    refreshThemeColors();
}

LLScriptEditor::~LLScriptEditor()
{
    if (mSyntaxWorker)
    {
        mSyntaxWorker->shutdown();
        getSyntaxWorkerThread().update(0.f);
        mSyntaxWorker = nullptr;
    }
}

bool LLScriptEditor::postBuild()
{
    // <FS:Ansariel> FIRE-20818: User-selectable font and size for script editor
    //gSavedSettings.getControl("LSLFontSizeName")->getCommitSignal()->connect(boost::bind(&LLScriptEditor::onFontSizeChange, this));
    bool result = LLTextEditor::postBuild();
    // <FS:Ansariel> FIRE-20818: User-selectable font and size for script editor
    //setFont(getScriptFont());
    setFont(getFont());
    // </FS:Ansariel>
    return result;
}

void LLScriptEditor::draw()
{
    unfoldContainingPos(mCursorPos);

    {
        // pad clipping rectangle so that cursor can draw at full width
        // when at left edge of mVisibleTextRect
        LLRect clip_rect(mVisibleTextRect);
        clip_rect.stretch(1);
        LLLocalClipRect clip(clip_rect);
    }

    LLTextBase::draw();
    drawCurrentLineHighlight();
    drawIndentGuides();
    drawBracketAndOccurrenceHighlights();
    drawCompileErrors();
    drawFoldPlaceholders();
    drawLineNumbers();
    if (mShowMinimap)
    {
        drawMinimap();
    }
    drawLiveCheck(); // <SS:LiveCheck/>
    drawParameterHint();
    drawAutocompletePopup();

    drawPreeditMarker();

    //RN: the decision was made to always show the orange border for keyboard focus but do not put an insertion caret
    // when in readonly mode
    mBorder->setKeyboardFocusHighlight( hasFocus() );// && !mReadOnly);
}

void LLScriptEditor::drawLineNumbers()
{
    LLGLSUIDefault gls_ui;
    LLRect scrolled_view_rect = getVisibleDocumentRect();
    LLRect content_rect = getVisibleTextRect();
    LLLocalClipRect clip(content_rect);
    S32 first_line = getFirstVisibleLine();
    S32 num_lines = getLineCount();
    if (first_line >= num_lines)
    {
        return;
    }

    S32 cursor_line = mLineInfoList[getLineNumFromDocIndex(mCursorPos)].mLineNum;

    if (mShowLineNumbers)
    {
        //S32 left = 0; // <FS:Ansariel> FIRE-6955: Line numbers not using correct transparency
        S32 top = getRect().getHeight();
        S32 bottom = 0;

        // <FS:Ansariel> FIRE-6955: Line numbers not using correct transparency
        //gl_rect_2d(left, top, UI_TEXTEDITOR_LINE_NUMBER_MARGIN, bottom, mReadOnlyBgColor.get() ); // line number area always read-only
        //gl_rect_2d(UI_TEXTEDITOR_LINE_NUMBER_MARGIN, top, UI_TEXTEDITOR_LINE_NUMBER_MARGIN-1, bottom, LLColor4::grey3); // separator
        gl_rect_2d(UI_TEXTEDITOR_LINE_NUMBER_MARGIN, top, UI_TEXTEDITOR_LINE_NUMBER_MARGIN-1, bottom, LLColor4::grey3 % getCurrentTransparency()); // separator
        // </FS:Ansariel>

        S32 last_line_num = -1;

        for (S32 cur_line = first_line; cur_line < num_lines; cur_line++)
        {
            line_info& line = mLineInfoList[cur_line];

            if ((line.mRect.mTop - scrolled_view_rect.mBottom) < mVisibleTextRect.mBottom)
            {
                break;
            }

            S32 line_bottom = line.mRect.mBottom - scrolled_view_rect.mBottom + mVisibleTextRect.mBottom;
            // draw the line numbers
            if(line.mLineNum != last_line_num && line.mRect.mTop <= scrolled_view_rect.mTop)
            {
                const LLWString ltext = utf8str_to_wstring(llformat("%d", mLuauLanguage ? line.mLineNum + 1 : line.mLineNum));
                bool is_cur_line = cursor_line == line.mLineNum;
                const U8 style = is_cur_line ? LLFontGL::BOLD : LLFontGL::NORMAL;
                const LLColor4& fg_color = is_cur_line ? mCursorColor : mReadOnlyFgColor;
                getFont()->render(
                                 ltext, // string to draw
                                 0, // begin offset
                                 UI_TEXTEDITOR_LINE_NUMBER_MARGIN - FOLD_GUTTER_WIDTH - 2, // x
                                 (F32)line_bottom, // y
                                 fg_color,
                                 LLFontGL::RIGHT, // horizontal alignment
                                 LLFontGL::BOTTOM, // vertical alignment
                                 style,
                                 LLFontGL::NO_SHADOW,
                                 S32_MAX, // max chars
                                 UI_TEXTEDITOR_LINE_NUMBER_MARGIN - FOLD_GUTTER_WIDTH - 2); // max pixels

                const S32 fold_idx = getFoldRegionIndex(line.mLineNum);
                if (fold_idx >= 0)
                {
                    const bool is_collapsed = mFoldRegions[fold_idx].collapsed;
                    const bool is_hovered = (mHoveredFoldLine == line.mLineNum);
                    const S32 line_top = line.mRect.mTop - scrolled_view_rect.mBottom + mVisibleTextRect.mBottom;
                    const S32 cy = (line_top + line_bottom) / 2;
                    const S32 cx = UI_TEXTEDITOR_LINE_NUMBER_MARGIN - (FOLD_GUTTER_WIDTH / 2) - 1;
                    LLColor4 chev_color = (is_collapsed || is_hovered) ? mCursorColor.get() : mReadOnlyFgColor.get();
                    chev_color.mV[VALPHA] *= ((is_collapsed || is_hovered) ? 0.95f : 0.65f) * getCurrentTransparency();
                    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
                    if (is_collapsed)
                    {
                        // Right-pointing triangle (>)
                        gl_triangle_2d(cx - 2, cy + 4,
                                       cx - 2, cy - 4,
                                       cx + 3, cy,
                                       chev_color, true);
                    }
                    else
                    {
                        // Downward-pointing triangle (v)
                        gl_triangle_2d(cx - 4, cy + 2,
                                       cx + 4, cy + 2,
                                       cx, cy - 3,
                                       chev_color, true);
                    }
                }
                last_line_num = line.mLineNum;
            }
        }
    }
}

void LLScriptEditor::initKeywords(bool luau_language)
{
    mKeywordsLua.initialize(LLSyntaxDefCache::getInstance()->getLuaKeywords(), true);
    mKeywordsLSL.initialize(LLSyntaxDefCache::getInstance()->getLSLKeywords(), false);

    mLuauLanguage = luau_language;
    mFoldTextGeneration = -1;
    mActiveGuideTextGen = -1;
    mBracketCacheTextGen = -1;

}

void LLScriptEditor::loadKeywords()
{
    LL_PROFILE_ZONE_SCOPED;
    ensureSyntaxWorker();
    mSyntaxWorker->waitForIdle(true);
    resetPendingSyntaxApply();
    getKeywords().processTokens();
    ++mKeywordsGeneration;

    LLKeywords::segment_ops_t ops;
    const LLWString& text = getWText();
    const llwchar* base = text.c_str();
    for (const llwchar* cur = base; *cur; ++cur)
    {
        if (*cur == '\n')
        {
            ops.push_back({LLKeywords::SegmentOp::OP_LINE_BREAK, (S32)(cur - base), 0, nullptr});
        }
    }
    applySyntaxSegments(text, ops);
    queueSyntaxParse();
}

// <FS:Ansariel> Re-add legacy format support
void LLScriptEditor::loadKeywords(const std::string& filename,
                                const std::vector<std::string>& funcs,
                                const std::vector<std::string>& tooltips,
                                const LLColor3& color)
{
    LL_PROFILE_ZONE_SCOPED;
    if (mKeywordsLSL.loadFromLegacyFile(filename))
    {
        auto count = llmin(funcs.size(), tooltips.size());
        for (size_t i = 0; i < count; i++)
        {
            std::string name = utf8str_trim(funcs[i]);
            mKeywordsLSL.addToken(LLKeywordToken::TT_WORD, name, LLUIColor(color), tooltips[i] );
        }
        segment_vec_t segment_list;
        LLStyleConstSP style = new LLStyle(LLStyle::Params().font(getFont()).color(mDefaultColor.get()));
        mKeywordsLSL.findSegments(&segment_list, getWText(), *this, style);

        mSegments.clear();
        segment_set_t::iterator insert_it = mSegments.begin();
        for (segment_vec_t::iterator list_it = segment_list.begin(); list_it != segment_list.end(); ++list_it)
        {
            insert_it = mSegments.insert(insert_it, *list_it);
        }
    }
}
// </FS:Ansariel>

void LLScriptEditor::updateSegments()
{
    updateFoldRegions();

    if (getKeywords().isLoaded() && mParseOnTheFly)
    {
        LL_PROFILE_ZONE_SCOPED;
        ensureSyntaxWorker();
        mSyntaxWorker->pump();
        if (mReflowIndex < S32_MAX)
        {
            queueSyntaxParse();
        }
        processPendingSyntaxApply();
    }

    LLTextBase::updateSegments();
}

void LLScriptEditor::ensureSyntaxWorker()
{
    if (!mSyntaxWorker)
    {
        mSyntaxWorker = new LLScriptEditorSyntaxWorker(&getSyntaxWorkerThread(), this);
    }
}

void LLScriptEditor::queueSyntaxParse()
{
    static LLCachedControl<bool> sDisableSyntaxHighlighting(gSavedSettings, "ScriptEditorDisableSyntaxHighlight", false);
    const bool disable_syntax_highlighting = sDisableSyntaxHighlighting;

    LLKeywords* keywords = &getKeywords();
    const S32 text_generation = getTextGeneration();

    if (mLastQueuedTextGeneration == text_generation
        && mLastQueuedKeywordsGeneration == mKeywordsGeneration
        && mLastQueuedDisableHighlight == disable_syntax_highlighting
        && mLastQueuedKeywords == keywords)
    {
        return;
    }

    mLastQueuedTextGeneration = text_generation;
    mLastQueuedKeywordsGeneration = mKeywordsGeneration;
    mLastQueuedDisableHighlight = disable_syntax_highlighting;
    mLastQueuedKeywords = keywords;

    LLScriptEditorSyntaxWorker::Request request;
    request.text = getWText();
    request.text_generation = text_generation;
    request.keywords_generation = mKeywordsGeneration;
    request.disable_highlight = disable_syntax_highlighting;
    request.keywords = keywords;
    mSyntaxWorker->queueRequest(request);
}

void LLScriptEditor::queueSyntaxApply(LLWString text,
                                      LLKeywords::segment_ops_t ops,
                                      S32 text_generation,
                                      U32 keywords_generation,
                                      bool disable_highlight,
                                      LLKeywords* keywords)
{
    if (text_generation != getTextGeneration()
        || keywords_generation != mKeywordsGeneration
        || keywords != &getKeywords())
    {
        return;
    }

    resetPendingSyntaxApply();

    // Small updates can apply synchronously; larger ones use background slices.
    constexpr size_t kImmediateOpsThreshold = 500;
    if (ops.size() <= kImmediateOpsThreshold)
    {
        applySyntaxSegments(text, ops);
        return;
    }

    mPendingApplyText = std::move(text);
    mPendingApplyOps = std::move(ops);
    mPendingApplyTextGeneration = text_generation;
    mPendingApplyKeywordsGeneration = keywords_generation;
    mPendingApplyDisableHighlight = disable_highlight;
    mPendingApplyKeywords = keywords;
    mPendingApplyOpIndex = 0;
    mPendingApplySegmentIndex = 0;
    mPendingApplySegments.clear();
    mPendingApplySegmentSet.clear();
    // <FS:Ansariel> FIRE-20818: User-selectable font and size for script editor
    //mPendingApplyStyle = new LLStyle(LLStyle::Params().font(getScriptFont()).color(mDefaultColor.get()));
    mPendingApplyStyle = new LLStyle(LLStyle::Params().font(getFont()).color(mDefaultColor.get()));
    // </FS:Ansariel>
    mSyntaxApplyState = SyntaxApplyState::Building;
}

void LLScriptEditor::processPendingSyntaxApply()
{
    if (mSyntaxApplyState == SyntaxApplyState::Idle)
    {
        return;
    }

    static LLCachedControl<bool> sDisableSyntaxHighlighting(gSavedSettings, "ScriptEditorDisableSyntaxHighlight", false);
    if (mPendingApplyTextGeneration != getTextGeneration()
        || mPendingApplyKeywordsGeneration != mKeywordsGeneration
        || mPendingApplyKeywords != &getKeywords()
        || mPendingApplyDisableHighlight != sDisableSyntaxHighlighting)
    {
        resetPendingSyntaxApply();
        return;
    }

    // Slice sizes control UI budget while applying large highlight updates.
    constexpr size_t kOpsPerSlice = 250;
    constexpr size_t kSegmentsPerSlice = 250;

    if (mSyntaxApplyState == SyntaxApplyState::Building)
    {
        if (mPendingApplyStyle.isNull())
        {
            // <FS:Ansariel> FIRE-20818: User-selectable font and size for script editor
            //mPendingApplyStyle = new LLStyle(LLStyle::Params().font(getScriptFont()).color(mDefaultColor.get()));
            mPendingApplyStyle = new LLStyle(LLStyle::Params().font(getFont()).color(mDefaultColor.get()));
            // </FS:Ansariel>
        }
        bool done = getKeywords().applySegmentOpsRange(&mPendingApplySegments,
                                                      mPendingApplyText,
                                                      mPendingApplyOps,
                                                      mPendingApplyOpIndex,
                                                      kOpsPerSlice,
                                                      *this,
                                                      mPendingApplyStyle);
        if (done)
        {
            applyBracketColorization(mPendingApplySegments, mPendingApplyText, mPendingApplyOps, mPendingApplyStyle);
            applyUserSymbolColorization(mPendingApplySegments, mPendingApplyText, mPendingApplyOps, mPendingApplyStyle);
            mSyntaxApplyState = SyntaxApplyState::Inserting;
        }
        return;
    }

    size_t end_index = std::min(mPendingApplySegmentIndex + kSegmentsPerSlice, mPendingApplySegments.size());
    for (; mPendingApplySegmentIndex < end_index; ++mPendingApplySegmentIndex)
    {
        LLTextSegmentPtr segment = mPendingApplySegments[mPendingApplySegmentIndex];
        segment->linkToDocument(this);
        mPendingApplySegmentSet.insert(segment);
    }

    if (mPendingApplySegmentIndex >= mPendingApplySegments.size())
    {
        S32 saved_scroll_index = mScrollIndex;
        segment_set_t old_segments;
        old_segments.swap(mSegments);
        mSegments.swap(mPendingApplySegmentSet);
        mScrollIndex = saved_scroll_index;
        needsReflow(0);
        resetPendingSyntaxApply();
    }
}

void LLScriptEditor::resetPendingSyntaxApply()
{
    mSyntaxApplyState = SyntaxApplyState::Idle;
    mPendingApplyText.clear();
    mPendingApplyOps.clear();
    mPendingApplySegments.clear();
    mPendingApplySegmentSet.clear();
    mPendingApplyOpIndex = 0;
    mPendingApplySegmentIndex = 0;
    mPendingApplyStyle = LLStyleConstSP();
    mPendingApplyTextGeneration = -1;
    mPendingApplyKeywordsGeneration = 0;
    mPendingApplyDisableHighlight = false;
    mPendingApplyKeywords = nullptr;
}

void LLScriptEditor::applyBracketColorization(segment_vec_t& seg_list,
                                              const LLWString& text,
                                              const LLKeywords::segment_ops_t& ops,
                                              LLStyleConstSP base_style)
{
    if (text.empty() || seg_list.empty())
    {
        return;
    }

    auto is_protected_token = [](LLKeywordToken::ETokenType t) -> bool
    {
        return t == LLKeywordToken::TT_LINE ||
               t == LLKeywordToken::TT_TWO_SIDED_DELIMITER ||
               t == LLKeywordToken::TT_ONE_SIDED_DELIMITER ||
               t == LLKeywordToken::TT_DOUBLE_QUOTATION_MARKS ||
               t == LLKeywordToken::TT_LONG_BRACKET;
    };

    struct OpenBracket
    {
        llwchar ch;
        size_t result_idx;
        S32 depth;
    };

    struct BracketColorEntry
    {
        S32 pos;
        S32 palette_idx; // 0..2 for depth, -1 for unmatched
    };

    std::vector<OpenBracket> stack;
    std::vector<BracketColorEntry> brackets;
    size_t op_idx = 0;
    const size_t op_count = ops.size();
    const S32 text_len = (S32)text.size();

    for (S32 i = 0; i < text_len; ++i)
    {
        while (op_idx < op_count && (ops[op_idx].type != LLKeywords::SegmentOp::OP_TOKEN || ops[op_idx].end <= i))
        {
            ++op_idx;
        }
        if (op_idx < op_count &&
            ops[op_idx].type == LLKeywords::SegmentOp::OP_TOKEN &&
            ops[op_idx].token &&
            is_protected_token(ops[op_idx].token->getType()) &&
            i >= ops[op_idx].start && i < ops[op_idx].end)
        {
            i = llmin(text_len, ops[op_idx].end) - 1;
            continue;
        }

        const llwchar ch = text[i];
        if (ch == L'(' || ch == L'{' || ch == L'[')
        {
            const S32 depth = (S32)stack.size() % 3;
            stack.push_back({ch, brackets.size(), depth});
            brackets.push_back({i, depth});
        }
        else if (ch == L')' || ch == L'}' || ch == L']')
        {
            const llwchar expected = (ch == L')') ? L'(' : ((ch == L'}') ? L'{' : L'[');
            if (!stack.empty() && stack.back().ch == expected)
            {
                const S32 depth = stack.back().depth;
                stack.pop_back();
                brackets.push_back({i, depth});
            }
            else
            {
                brackets.push_back({i, -1});
            }
        }
    }

    for (const OpenBracket& unclosed : stack)
    {
        brackets[unclosed.result_idx].palette_idx = -1;
    }

    if (brackets.empty())
    {
        return;
    }

    static const LLColor4 sBracketPalette[3] = {
        LLColor4(1.0f, 0.843f, 0.0f, 1.0f),   // Gold #FFD700
        LLColor4(0.855f, 0.439f, 0.839f, 1.0f), // Orchid #DA70D6
        LLColor4(0.090f, 0.624f, 1.0f, 1.0f)  // Sky Blue #179FFF
    };
    static const LLColor4 sUnmatchedBracketColor(1.0f, 0.298f, 0.298f, 1.0f); // Red #FF4C4C

    const LLFontGL* font = base_style.notNull() ? base_style->getFont() : getFont();
    LLStyleConstSP bracket_styles[3];
    for (S32 c = 0; c < 3; ++c)
    {
        bracket_styles[c] = new LLStyle(LLStyle::Params().font(font).color(sBracketPalette[c]));
    }
    LLStyleConstSP unmatched_style = new LLStyle(LLStyle::Params().font(font).color(sUnmatchedBracketColor));

    segment_vec_t new_segments;
    new_segments.reserve(seg_list.size() + brackets.size() * 2);

    size_t b_idx = 0;
    const size_t b_count = brackets.size();
    for (const LLTextSegmentPtr& seg : seg_list)
    {
        const S32 seg_start = seg->getStart();
        const S32 seg_end = seg->getEnd();
        while (b_idx < b_count && brackets[b_idx].pos < seg_start)
        {
            ++b_idx;
        }
        if (b_idx >= b_count || brackets[b_idx].pos >= seg_end)
        {
            new_segments.push_back(seg);
            continue;
        }

        LLStyleConstSP seg_style = seg->getStyle();
        if (seg_style.isNull())
        {
            seg_style = base_style;
        }

        S32 cur = seg_start;
        while (b_idx < b_count && brackets[b_idx].pos < seg_end)
        {
            const S32 b_pos = brackets[b_idx].pos;
            const S32 pal = brackets[b_idx].palette_idx;
            if (b_pos > cur)
            {
                new_segments.push_back(new LLNormalTextSegment(seg_style, cur, b_pos, *this));
            }
            LLStyleConstSP b_style = (pal >= 0 && pal < 3) ? bracket_styles[pal] : unmatched_style;
            new_segments.push_back(new LLNormalTextSegment(b_style, b_pos, b_pos + 1, *this));
            cur = b_pos + 1;
            ++b_idx;
        }
        if (cur < seg_end)
        {
            new_segments.push_back(new LLNormalTextSegment(seg_style, cur, seg_end, *this));
        }
    }

    seg_list.swap(new_segments);
}

void LLScriptEditor::updateUserSymbols()
{
    const S32 text_gen = getTextGeneration();
    if (text_gen == mUserSymbolsTextGeneration && mLuauLanguage == mUserSymbolsLuau)
    {
        return;
    }
    mUserSymbolsTextGeneration = text_gen;
    mUserSymbolsLuau = mLuauLanguage;

    updateFoldRegions();

    mUserSymbols.clear();
    mUserSymbolIsFunc.clear();

    const LLWString& text = getWText();
    const S32 len = (S32)text.size();
    if (len == 0)
    {
        return;
    }

    auto is_ident_start = [](llwchar ch) -> bool
    {
        return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || ch == L'_';
    };
    auto is_ident_char = [](llwchar ch) -> bool
    {
        return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
               (ch >= L'0' && ch <= L'9') || ch == L'_';
    };
    auto is_lsl_type = [](const LLWString& w) -> bool
    {
        static const LLWString sInt = utf8str_to_wstring("integer");
        static const LLWString sFlt = utf8str_to_wstring("float");
        static const LLWString sStr = utf8str_to_wstring("string");
        static const LLWString sKey = utf8str_to_wstring("key");
        static const LLWString sVec = utf8str_to_wstring("vector");
        static const LLWString sRot = utf8str_to_wstring("rotation");
        static const LLWString sLst = utf8str_to_wstring("list");
        return w == sInt || w == sFlt || w == sStr ||
               w == sKey || w == sVec || w == sRot || w == sLst;
    };
    static const LLWString sSpace = utf8str_to_wstring(" ");
    static const LLWString sParamSuffix = utf8str_to_wstring(" (parameter)");
    static const LLWString sParens = utf8str_to_wstring("()");
    static const LLWString sVoidPrefix = utf8str_to_wstring("void ");
    static const LLWString sVoidType = utf8str_to_wstring("void");
    static const LLWString sKwIf = utf8str_to_wstring("if");
    static const LLWString sKwWhile = utf8str_to_wstring("while");
    static const LLWString sKwFor = utf8str_to_wstring("for");
    static const LLWString sKwFunction = utf8str_to_wstring("function");
    static const LLWString sKwLocal = utf8str_to_wstring("local");
    static const LLWString sFnPrefix = utf8str_to_wstring("function ");
    static const LLWString sLocalPrefix = utf8str_to_wstring("local ");
    auto find_close_brace = [&](S32 open_pos) -> S32
    {
        auto it = std::lower_bound(mBracePairs.begin(), mBracePairs.end(), open_pos, [](const BracePair& p, S32 pos) {
            return p.open_pos < pos;
        });
        if (it != mBracePairs.end() && it->open_pos == open_pos)
        {
            return it->close_pos;
        }
        return S32_MAX;
    };

    auto skip_ws_and_comments = [&](S32 p) -> S32
    {
        while (p < len)
        {
            const llwchar ch = text[p];
            if (ch == L' ' || ch == L'\t' || ch == L'\n' || ch == L'\r')
            {
                ++p;
                continue;
            }
            if (!mLuauLanguage && ch == L'/' && p + 1 < len)
            {
                if (text[p + 1] == L'/')
                {
                    p += 2;
                    while (p < len && text[p] != L'\n') ++p;
                    continue;
                }
                if (text[p + 1] == L'*')
                {
                    p += 2;
                    while (p + 1 < len && !(text[p] == L'*' && text[p + 1] == L'/')) ++p;
                    p = llmin(len, p + 2);
                    continue;
                }
            }
            break;
        }
        return p;
    };

    struct ScopeFrame
    {
        S32 open_pos;
        S32 close_pos;
    };
    std::vector<ScopeFrame> scopes;

    // Pending parameters parsed from a function/event header `(...)` before its `{`
    struct PendingParam
    {
        LLWString name;
        LLWString type_name;
        S32 decl_pos;
    };
    std::vector<PendingParam> pending_params;
    S32 pending_params_paren_end = -1;

    bool in_line_comment = false;
    bool in_block_comment = false;
    bool in_string = false;
    llwchar string_delim = L'"';

    LLWString prev_word;
    S32 prev_word_pos = -1;
    bool prev_was_type = false;

    for (S32 i = 0; i < len; ++i)
    {
        const llwchar ch = text[i];
        if (ch == L'\n')
        {
            in_line_comment = false;
            continue;
        }
        if (in_line_comment) continue;
        if (in_block_comment)
        {
            if (ch == L'*' && i + 1 < len && text[i + 1] == L'/')
            {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (in_string)
        {
            if (ch == L'\\') ++i;
            else if (ch == string_delim) in_string = false;
            continue;
        }

        if (ch == L'"' || (mLuauLanguage && ch == L'\''))
        {
            in_string = true;
            string_delim = ch;
            prev_was_type = false;
            continue;
        }
        if (!mLuauLanguage && ch == L'/' && i + 1 < len)
        {
            if (text[i + 1] == L'/') { in_line_comment = true; ++i; continue; }
            if (text[i + 1] == L'*') { in_block_comment = true; ++i; continue; }
        }
        if (mLuauLanguage && ch == L'-' && i + 1 < len && text[i + 1] == L'-')
        {
            in_line_comment = true;
            ++i;
            continue;
        }

        if (ch == L'{')
        {
            const S32 close_pos = find_close_brace(i);
            scopes.push_back({i, close_pos});
            if (!pending_params.empty() && pending_params_paren_end >= 0)
            {
                for (const PendingParam& pp : pending_params)
                {
                    UserSymbol sym;
                    sym.name = pp.name;
                    sym.type_name = pp.type_name;
                    sym.tooltip = pp.type_name + sSpace + pp.name + sParamSuffix;
                    sym.decl_pos = pp.decl_pos;
                    sym.scope_start = i;
                    sym.scope_end = close_pos;
                    sym.is_function = false;
                    mUserSymbols.push_back(std::move(sym));
                    mUserSymbolIsFunc.emplace(pp.name, false);
                }
            }
            pending_params.clear();
            pending_params_paren_end = -1;
            prev_was_type = false;
            continue;
        }
        if (ch == L'}')
        {
            if (!scopes.empty()) scopes.pop_back();
            prev_was_type = false;
            continue;
        }

        if (!is_ident_start(ch))
        {
            if (ch != L' ' && ch != L'\t' && ch != L'\r')
            {
                prev_was_type = false;
                if (ch != L'{' && pending_params_paren_end >= 0 && i > pending_params_paren_end)
                {
                    pending_params.clear();
                    pending_params_paren_end = -1;
                }
            }
            continue;
        }

        const S32 word_start = i;
        while (i + 1 < len && is_ident_char(text[i + 1])) ++i;
        const LLWString word = text.substr(word_start, i - word_start + 1);

        if (!mLuauLanguage)
        {
            if (prev_was_type)
            {
                const S32 after = skip_ws_and_comments(i + 1);
                if (after < len && text[after] == L'(' && scopes.empty())
                {
                    // User-defined LSL function with return type: `type funcName(...)`
                    S32 p = after + 1;
                    S32 depth = 1;
                    while (p < len && depth > 0)
                    {
                        if (text[p] == L'(') ++depth;
                        else if (text[p] == L')') --depth;
                        ++p;
                    }
                    const S32 paren_end = p - 1;
                    const S32 sig_len = llmin(80, paren_end - after + 1);
                    LLWString sig_args = (sig_len > 0) ? text.substr(after, sig_len) : sParens;
                    UserSymbol sym;
                    sym.name = word;
                    sym.type_name = prev_word;
                    sym.tooltip = prev_word + sSpace + word + sig_args;
                    sym.decl_pos = word_start;
                    sym.scope_start = 0;
                    sym.scope_end = S32_MAX;
                    sym.is_function = true;
                    mUserSymbols.push_back(std::move(sym));
                    mUserSymbolIsFunc[word] = true;
                }
                else
                {
                    // Variable declaration: `type varName [= ...];`
                    LLWString tip = prev_word + sSpace + word;
                    if (after < len && text[after] == L'=')
                    {
                        S32 init_end = after + 1;
                        while (init_end < len && text[init_end] != L';' && text[init_end] != L'\n' && (init_end - after) < 48)
                        {
                            ++init_end;
                        }
                        LLWString init_str = text.substr(after, init_end - after);
                        LLWStringUtil::trim(init_str);
                        if (!init_str.empty())
                        {
                            tip += sSpace + init_str;
                        }
                    }
                    UserSymbol sym;
                    sym.name = word;
                    sym.type_name = prev_word;
                    sym.tooltip = std::move(tip);
                    sym.decl_pos = word_start;
                    sym.scope_start = scopes.empty() ? 0 : scopes.back().open_pos;
                    sym.scope_end = scopes.empty() ? S32_MAX : scopes.back().close_pos;
                    sym.is_function = false;
                    mUserSymbols.push_back(std::move(sym));
                    mUserSymbolIsFunc.emplace(word, false);
                }
                prev_was_type = false;
            }
            else
            {
                const S32 after = skip_ws_and_comments(i + 1);
                if (after < len && text[after] == L'(' && scopes.size() <= 1 &&
                    word != sKwIf && word != sKwWhile && word != sKwFor)
                {
                    // Possible void user function (at scope 0) or event handler (at scope 0/1):
                    // parse parameters in `(...)` if `{` follows `)`.
                    pending_params.clear();
                    pending_params_paren_end = -1;
                    S32 p = after + 1;
                    S32 pd = 1;
                    LLWString ptype;
                    bool have_ptype = false;
                    while (p < len && pd > 0)
                    {
                        const llwchar pch = text[p];
                        if (pch == L'(') { ++pd; ++p; continue; }
                        if (pch == L')') { --pd; if (pd == 0) break; ++p; continue; }
                        if (pd == 1 && is_ident_start(pch))
                        {
                            const S32 ps = p;
                            while (p + 1 < len && is_ident_char(text[p + 1])) ++p;
                            const LLWString pw = text.substr(ps, p - ps + 1);
                            if (is_lsl_type(pw))
                            {
                                ptype = pw;
                                have_ptype = true;
                            }
                            else if (have_ptype)
                            {
                                pending_params.push_back({pw, ptype, ps});
                                have_ptype = false;
                            }
                        }
                        else if (pch == L',')
                        {
                            have_ptype = false;
                        }
                        ++p;
                    }
                    if (pd == 0)
                    {
                        const S32 after_paren = skip_ws_and_comments(p + 1);
                        if (after_paren < len && text[after_paren] == L'{')
                        {
                            pending_params_paren_end = p;
                            if (scopes.empty())
                            {
                                const S32 sig_len = llmin(80, p - after + 1);
                                LLWString sig_args = (sig_len > 0) ? text.substr(after, sig_len) : sParens;
                                UserSymbol sym;
                                sym.name = word;
                                sym.type_name = sVoidType;
                                sym.tooltip = sVoidPrefix + word + sig_args;
                                sym.decl_pos = word_start;
                                sym.scope_start = 0;
                                sym.scope_end = S32_MAX;
                                sym.is_function = true;
                                mUserSymbols.push_back(std::move(sym));
                                mUserSymbolIsFunc[word] = true;
                            }
                        }
                        else
                        {
                            pending_params.clear();
                        }
                    }
                }
                prev_was_type = is_lsl_type(word);
                if (prev_was_type)
                {
                    prev_word = word;
                    prev_word_pos = word_start;
                }
            }
        }
        else
        {
            // SLua: `local <ident>` / `local function <ident>` / `function <ident>`
            if (prev_word == sKwFunction)
            {
                LLWString sig_args = sParens;
                const S32 after = skip_ws_and_comments(i + 1);
                if (after < len && text[after] == L'(')
                {
                    S32 p = after + 1;
                    S32 depth = 1;
                    while (p < len && depth > 0)
                    {
                        if (text[p] == L'(') ++depth;
                        else if (text[p] == L')') --depth;
                        ++p;
                    }
                    const S32 sig_len = llmin(80, p - after);
                    if (sig_len > 0)
                    {
                        sig_args = text.substr(after, sig_len);
                    }
                }
                UserSymbol sym;
                sym.name = word;
                sym.type_name = sKwFunction;
                sym.tooltip = sFnPrefix + word + sig_args;
                sym.decl_pos = word_start;
                sym.scope_start = scopes.empty() ? 0 : scopes.back().open_pos;
                sym.scope_end = scopes.empty() ? S32_MAX : scopes.back().close_pos;
                sym.is_function = true;
                mUserSymbols.push_back(std::move(sym));
                mUserSymbolIsFunc[word] = true;
                prev_word.clear();
            }
            else if (prev_word == sKwLocal && word != sKwFunction)
            {
                UserSymbol sym;
                sym.name = word;
                sym.type_name = sKwLocal;
                sym.tooltip = sLocalPrefix + word;
                sym.decl_pos = word_start;
                sym.scope_start = scopes.empty() ? 0 : scopes.back().open_pos;
                sym.scope_end = scopes.empty() ? S32_MAX : scopes.back().close_pos;
                sym.is_function = false;
                mUserSymbols.push_back(std::move(sym));
                mUserSymbolIsFunc.emplace(word, false);
                prev_word.clear();
            }
            else
            {
                prev_word = word;
                prev_word_pos = word_start;
            }
        }
    }
    (void)prev_word_pos;
}

void LLScriptEditor::applyUserSymbolColorization(segment_vec_t& seg_list,
                                                 const LLWString& text,
                                                 const LLKeywords::segment_ops_t& ops,
                                                 LLStyleConstSP base_style)
{
    if (text.empty() || seg_list.empty())
    {
        return;
    }

    updateUserSymbols();
    if (mUserSymbolIsFunc.empty())
    {
        return;
    }

    struct SymColorEntry
    {
        S32 start;
        S32 end;
        bool is_func;
    };

    auto is_ident_start = [](llwchar ch) -> bool
    {
        return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') || ch == L'_';
    };
    auto is_ident_char = [](llwchar ch) -> bool
    {
        return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
               (ch >= L'0' && ch <= L'9') || ch == L'_';
    };

    std::vector<SymColorEntry> entries;
    size_t op_idx = 0;
    const size_t op_count = ops.size();
    const S32 text_len = (S32)text.size();

    for (S32 i = 0; i < text_len; ++i)
    {
        while (op_idx < op_count && (ops[op_idx].type != LLKeywords::SegmentOp::OP_TOKEN || ops[op_idx].end <= i))
        {
            ++op_idx;
        }
        if (op_idx < op_count &&
            ops[op_idx].type == LLKeywords::SegmentOp::OP_TOKEN &&
            ops[op_idx].token &&
            i >= ops[op_idx].start && i < ops[op_idx].end)
        {
            i = llmin(text_len, ops[op_idx].end) - 1;
            continue;
        }

        if (!is_ident_start(text[i]))
        {
            continue;
        }

        const S32 start = i;
        while (i + 1 < text_len && is_ident_char(text[i + 1]))
        {
            ++i;
        }
        const S32 end = i + 1;
        const LLWString ident = text.substr(start, end - start);
        auto it = mUserSymbolIsFunc.find(ident);
        if (it != mUserSymbolIsFunc.end())
        {
            entries.push_back({start, end, it->second});
        }
    }

    if (entries.empty())
    {
        return;
    }

    const LLColor4& fg = mFgColor.get();
    const F32 fg_luma = 0.299f * fg.mV[VRED] + 0.587f * fg.mV[VGREEN] + 0.114f * fg.mV[VBLUE];
    const bool dark_theme = (fg_luma >= 0.5f);
    const LLColor4 var_color = dark_theme ? LLColor4(0.612f, 0.863f, 0.996f, 1.0f)   // #9CDCFE
                                          : LLColor4(0.000f, 0.063f, 0.502f, 1.0f);  // #001080
    const LLColor4 fn_color  = dark_theme ? LLColor4(0.863f, 0.863f, 0.667f, 1.0f)   // #DCDCAA
                                          : LLColor4(0.475f, 0.369f, 0.149f, 1.0f);  // #795E26

    const LLFontGL* font = base_style.notNull() ? base_style->getFont() : getFont();
    LLStyleConstSP var_style = new LLStyle(LLStyle::Params().font(font).color(var_color));
    LLStyleConstSP fn_style  = new LLStyle(LLStyle::Params().font(font).color(fn_color));

    segment_vec_t new_segments;
    new_segments.reserve(seg_list.size() + entries.size() * 2);

    size_t e_idx = 0;
    const size_t e_count = entries.size();
    for (const LLTextSegmentPtr& seg : seg_list)
    {
        const S32 seg_start = seg->getStart();
        const S32 seg_end = seg->getEnd();
        while (e_idx < e_count && entries[e_idx].end <= seg_start)
        {
            ++e_idx;
        }
        if (e_idx >= e_count || entries[e_idx].start >= seg_end)
        {
            new_segments.push_back(seg);
            continue;
        }

        LLStyleConstSP seg_style = seg->getStyle();
        if (seg_style.isNull())
        {
            seg_style = base_style;
        }

        S32 cur = seg_start;
        while (e_idx < e_count && entries[e_idx].start < seg_end)
        {
            const S32 es = llmax(cur, entries[e_idx].start);
            const S32 ee = llmin(seg_end, entries[e_idx].end);
            if (es > cur)
            {
                new_segments.push_back(new LLNormalTextSegment(seg_style, cur, es, *this));
            }
            if (ee > es)
            {
                new_segments.push_back(new LLNormalTextSegment(entries[e_idx].is_func ? fn_style : var_style, es, ee, *this));
            }
            cur = ee;
            if (entries[e_idx].end <= seg_end)
            {
                ++e_idx;
            }
            else
            {
                break;
            }
        }
        if (cur < seg_end)
        {
            new_segments.push_back(new LLNormalTextSegment(seg_style, cur, seg_end, *this));
        }
    }

    seg_list.swap(new_segments);
}

void LLScriptEditor::updateFoldRegions()
{
    const S32 text_gen = getTextGeneration();
    if (text_gen == mFoldTextGeneration)
    {
        return;
    }
    mFoldTextGeneration = text_gen;

    std::vector<S32> prev_collapsed_lines;
    for (const FoldRegion& r : mFoldRegions)
    {
        if (r.collapsed)
        {
            prev_collapsed_lines.push_back(r.start_line);
        }
    }
    std::sort(prev_collapsed_lines.begin(), prev_collapsed_lines.end());

    mFoldRegions.clear();
    mBracePairs.clear();
    const LLWString& text = getWText();
    const S32 len = (S32)text.size();

    struct OpenBrace
    {
        S32 line;
        S32 pos;
    };
    std::vector<OpenBrace> stack;
    S32 cur_line = 0;
    bool in_line_comment = false;
    bool in_block_comment = false;
    bool in_string = false;

    for (S32 i = 0; i < len; ++i)
    {
        const llwchar ch = text[i];
        if (ch == L'\n')
        {
            ++cur_line;
            in_line_comment = false;
            continue;
        }
        if (in_line_comment)
        {
            continue;
        }
        if (in_block_comment)
        {
            if (ch == L'*' && i + 1 < len && text[i + 1] == L'/')
            {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (in_string)
        {
            if (ch == L'\\')
            {
                ++i;
            }
            else if (ch == L'"')
            {
                in_string = false;
            }
            continue;
        }

        if (ch == L'"')
        {
            in_string = true;
        }
        else if (!mLuauLanguage && ch == L'/' && i + 1 < len)
        {
            if (text[i + 1] == L'/')
            {
                in_line_comment = true;
                ++i;
            }
            else if (text[i + 1] == L'*')
            {
                in_block_comment = true;
                ++i;
            }
        }
        else if (ch == L'{')
        {
            stack.push_back({cur_line, i});
        }
        else if (ch == L'}')
        {
            if (!stack.empty())
            {
                const S32 start_line = stack.back().line;
                const S32 start_pos = stack.back().pos;
                stack.pop_back();
                mBracePairs.push_back({start_pos, i});
                if (cur_line > start_line)
                {
                    const bool was_collapsed = std::binary_search(prev_collapsed_lines.begin(), prev_collapsed_lines.end(), start_line);
                    // Keep outermost fold if multiple braces open on the same line
                    bool duplicate_start = false;
                    for (FoldRegion& existing : mFoldRegions)
                    {
                        if (existing.start_line == start_line)
                        {
                            existing.end_line = llmax(existing.end_line, cur_line);
                            duplicate_start = true;
                            break;
                        }
                    }
                    if (!duplicate_start)
                    {
                        mFoldRegions.push_back({start_line, cur_line, was_collapsed});
                    }
                }
            }
        }
    }

    std::sort(mFoldRegions.begin(), mFoldRegions.end(), [](const FoldRegion& a, const FoldRegion& b) {
        return a.start_line < b.start_line;
    });
    std::sort(mBracePairs.begin(), mBracePairs.end(), [](const BracePair& a, const BracePair& b) {
        return a.open_pos < b.open_pos;
    });

    rebuildHiddenLines();
}

void LLScriptEditor::rebuildHiddenLines()
{
    mHiddenDocLines.clear();
    S32 max_end_line = -1;
    for (const FoldRegion& r : mFoldRegions)
    {
        if (r.collapsed && r.end_line > max_end_line)
        {
            max_end_line = r.end_line;
        }
    }
    if (max_end_line < 0)
    {
        return;
    }
    mHiddenDocLines.assign(max_end_line + 1, false);
    for (const FoldRegion& r : mFoldRegions)
    {
        if (r.collapsed)
        {
            for (S32 line = r.start_line + 1; line <= r.end_line; ++line)
            {
                mHiddenDocLines[line] = true;
            }
        }
    }
}

bool LLScriptEditor::isDocLineHidden(S32 doc_line_num) const
{
    if (doc_line_num < 0 || doc_line_num >= (S32)mHiddenDocLines.size())
    {
        return false;
    }
    return mHiddenDocLines[doc_line_num];
}

S32 LLScriptEditor::getFoldRegionIndex(S32 start_line) const
{
    auto it = std::lower_bound(mFoldRegions.begin(), mFoldRegions.end(), start_line, [](const FoldRegion& r, S32 line) {
        return r.start_line < line;
    });
    if (it != mFoldRegions.end() && it->start_line == start_line)
    {
        return (S32)(it - mFoldRegions.begin());
    }
    return -1;
}

S32 LLScriptEditor::getFoldLineAtPos(S32 x, S32 y) const
{
    if (mLineInfoList.empty() || y < mVisibleTextRect.mBottom || y > mVisibleTextRect.mTop)
    {
        return -1;
    }

    const LLRect scrolled_view_rect = getVisibleDocumentRect();
    const S32 ty = mVisibleTextRect.mBottom - scrolled_view_rect.mBottom;

    if (mShowLineNumbers &&
        x >= (UI_TEXTEDITOR_LINE_NUMBER_MARGIN - FOLD_GUTTER_WIDTH - 4) &&
        x <= (UI_TEXTEDITOR_LINE_NUMBER_MARGIN + 2))
    {
        S32 best_line = -1;
        S32 best_dist = S32_MAX;
        for (S32 i = 0; i < (S32)mLineInfoList.size(); ++i)
        {
            const line_info& line = mLineInfoList[i];
            const S32 rect_top = line.mRect.mTop + ty;
            const S32 rect_bottom = line.mRect.mBottom + ty;
            if (rect_bottom > mVisibleTextRect.mTop)
            {
                continue;
            }
            if (rect_top < mVisibleTextRect.mBottom)
            {
                break;
            }
            if (y <= (rect_top + 2) && y >= (rect_bottom - 2))
            {
                const S32 dist = llabs(y - ((rect_top + rect_bottom) / 2));
                if (dist < best_dist)
                {
                    best_dist = dist;
                    best_line = line.mLineNum;
                }
            }
        }
        if (best_line >= 0 && getFoldRegionIndex(best_line) >= 0)
        {
            return best_line;
        }
    }

    if (!mHiddenDocLines.empty())
    {
        for (S32 i = 0; i < (S32)mLineInfoList.size(); ++i)
        {
            const LLRect pill = getFoldPillRect(i);
            if (!pill.isEmpty() && pill.pointInRect(x, y))
            {
                return mLineInfoList[i].mLineNum;
            }
        }
    }

    return -1;
}

bool LLScriptEditor::toggleFoldAtLine(S32 doc_line_num)
{
    const S32 idx = getFoldRegionIndex(doc_line_num);
    if (idx < 0)
    {
        return false;
    }

    LLScrollbar* vbar = mScroller ? mScroller->getScrollbar(LLScrollContainer::VERTICAL) : nullptr;
    const S32 saved_doc_pos = vbar ? vbar->getDocPos() : 0;

    mFoldRegions[idx].collapsed = !mFoldRegions[idx].collapsed;
    rebuildHiddenLines();
    needsReflow(0);
    reflow();

    if (vbar)
    {
        vbar->setDocPos(llclamp(saved_doc_pos, 0, vbar->getDocPosMax()));
        const S32 first_line = getFirstVisibleLine();
        if (first_line >= 0 && first_line < (S32)mLineInfoList.size())
        {
            mScrollIndex = mLineInfoList[first_line].mDocIndexStart;
        }
    }
    return true;
}

S32 LLScriptEditor::getExtraBottomPadding() const
{
    if (mHiddenDocLines.empty() || !getFont())
    {
        return 0;
    }
    S32 hidden_count = 0;
    for (bool hidden : mHiddenDocLines)
    {
        if (hidden)
        {
            ++hidden_count;
        }
    }
    if (hidden_count <= 0)
    {
        return 0;
    }
    static LLUICachedControl<S32> font_line_spacing_adjustment("FSFontLineSpacingAdjustment", 0);
    const S32 line_h = ll_round((F32)getFont()->getLineHeight() * mLineSpacingMult) + mLineSpacingPixels + font_line_spacing_adjustment;
    return hidden_count * llmax(1, line_h);
}

S32 LLScriptEditor::getLogicalLineFromDocIndex(S32 doc_pos) const
{
    const LLWString& text = getWText();
    const S32 limit = llclamp(doc_pos, 0, (S32)text.size());
    S32 line = 0;
    for (S32 i = 0; i < limit; ++i)
    {
        if (text[i] == L'\n')
        {
            ++line;
        }
    }
    return line;
}

bool LLScriptEditor::unfoldContainingPos(S32 doc_pos)
{
    if (mHiddenDocLines.empty())
    {
        return false;
    }
    const S32 doc_line = getLogicalLineFromDocIndex(doc_pos);
    if (!isDocLineHidden(doc_line))
    {
        return false;
    }
    bool changed = false;
    for (FoldRegion& r : mFoldRegions)
    {
        if (r.collapsed && doc_line > r.start_line && doc_line <= r.end_line)
        {
            r.collapsed = false;
            changed = true;
        }
    }
    if (changed)
    {
        rebuildHiddenLines();
        needsReflow(0);
    }
    return changed;
}

LLRect LLScriptEditor::getFoldPillRect(S32 visible_line_idx) const
{
    if (visible_line_idx < 0 || visible_line_idx >= (S32)mLineInfoList.size() || !getFont())
    {
        return LLRect::null;
    }
    const line_info& line = mLineInfoList[visible_line_idx];
    const S32 fold_idx = getFoldRegionIndex(line.mLineNum);
    if (fold_idx < 0 || !mFoldRegions[fold_idx].collapsed)
    {
        return LLRect::null;
    }

    const LLRect content_display_rect = getVisibleDocumentRect();
    const S32 tx = mVisibleTextRect.mLeft - content_display_rect.mLeft;
    const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;
    const S32 x_start = static_cast<S32>(llround(getXForLineCol(visible_line_idx, getLineLength(visible_line_idx)))) + tx + 5;
    const S32 pill_w = 24;
    const S32 rect_top = line.mRect.mTop + ty - 1;
    const S32 rect_bottom = line.mRect.mBottom + ty + 1;
    if (rect_top <= rect_bottom)
    {
        return LLRect::null;
    }
    return LLRect(x_start, rect_top, x_start + pill_w, rect_bottom);
}

void LLScriptEditor::drawFoldPlaceholders()
{
    if (mHiddenDocLines.empty() || mLineInfoList.empty() || !getFont())
    {
        return;
    }

    const F32 alpha = getCurrentTransparency();
    LLRect clip_rect = mVisibleTextRect;
    if (mShowMinimap)
    {
        clip_rect.mRight = llmin(clip_rect.mRight, getMinimapRect().mLeft);
    }
    if (clip_rect.getWidth() <= 0 || clip_rect.getHeight() <= 0)
    {
        return;
    }

    LLGLSUIDefault gls_ui;
    LLLocalClipRect clip(clip_rect);
    const LLColor4 bg_color(0.28f, 0.28f, 0.30f, 0.75f * alpha);
    const LLColor4 border_color(0.55f, 0.55f, 0.58f, 0.85f * alpha);
    const LLColor4 text_color = mFgColor.get() % alpha;
    static const LLWString sEllipsis = utf8str_to_wstring("...");

    for (S32 i = 0; i < (S32)mLineInfoList.size(); ++i)
    {
        const LLRect pill = getFoldPillRect(i);
        if (pill.isEmpty() || pill.mBottom > clip_rect.mTop || pill.mTop < clip_rect.mBottom)
        {
            continue;
        }

        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        gl_rect_2d(pill, bg_color, true);
        gl_rect_2d(pill, border_color, false);

        getFont()->render(sEllipsis,
                          0,
                          (F32)pill.getCenterX(),
                          (F32)pill.mBottom,
                          text_color,
                          LLFontGL::HCENTER,
                          LLFontGL::BOTTOM,
                          LLFontGL::NORMAL,
                          LLFontGL::NO_SHADOW,
                          S32_MAX,
                          pill.getWidth());
    }
}

void LLScriptEditor::setCompileErrors(const std::vector<CompileError>& errors)
{
    mCompileErrors = errors;
}

void LLScriptEditor::clearCompileErrors()
{
    mCompileErrors.clear();
    if (mHasErrorTooltip)
    {
        setToolTip(LLStringUtil::null);
        mHasErrorTooltip = false;
    }
}

void LLScriptEditor::updateAutocomplete()
{
    if (mReadOnly || mHasBoxSelection || hasSelection() || !hasFocus())
    {
        dismissAutocomplete();
        return;
    }

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const S32 cursor = llclamp(mCursorPos, 0, text_len);
    S32 word_start = cursor;
    while (word_start > 0 && LLWStringUtil::isPartOfWord(text[word_start - 1]))
    {
        --word_start;
    }

    const S32 prefix_len = cursor - word_start;
    if (prefix_len < 2)
    {
        dismissAutocomplete();
        return;
    }

    const LLWString prefix = text.substr(word_start, prefix_len);
    LLWString prefix_lower = prefix;
    LLWStringUtil::toLower(prefix_lower);

    // Check if cursor is inside [...] of a rule-list LSL function so valid constants for
    // the active rule/parameter slot can be boosted to the top of the autocomplete list,
    // and also determine the expected parameter type for any enclosing function call.
    ListRuleContext rule_ctx;
    LLWString expected_param_type;
    {
        S32 pd = 0, bd = 0;
        S32 open_paren = -1;
        S32 active_bracket = -1;
        S32 param_idx = 0;
        bool ins = false;
        const S32 min_scan = llmax(0, word_start - 512);
        for (S32 p = word_start - 1; p >= min_scan; --p)
        {
            const llwchar ch = text[p];
            if (ch == L'"' && (p == 0 || text[p - 1] != L'\\'))
            {
                ins = !ins;
                continue;
            }
            if (ins) continue;
            if (ch == L'{' || ch == L'}' || ch == L';') break;
            if (ch == L']') ++bd;
            else if (ch == L'[')
            {
                if (bd == 0 && pd == 0 && active_bracket < 0)
                {
                    active_bracket = p;
                }
                if (bd > 0) --bd;
            }
            else if (ch == L')') ++pd;
            else if (ch == L'(')
            {
                if (pd == 0)
                {
                    open_paren = p;
                    break;
                }
                --pd;
            }
            else if (ch == L',' && pd == 0 && bd == 0)
            {
                ++param_idx;
            }
        }
        if (open_paren > 0)
        {
            S32 ne = open_paren;
            while (ne > 0 && (text[ne - 1] == L' ' || text[ne - 1] == L'\t')) --ne;
            S32 ns = ne;
            while (ns > 0 && LLWStringUtil::isPartOfWord(text[ns - 1])) --ns;
            if (ne > ns)
            {
                const LLWString fn_w = text.substr(ns, ne - ns);
                if (active_bracket > open_paren)
                {
                    resolveListRuleContext(word_start, active_bracket, wstring_to_utf8str(fn_w), rule_ctx);
                }
                if (rule_ctx.family == ListRuleFamily::None)
                {
                    LLWString fn_sig;
                    for (LLKeywords::keyword_iterator_t it = keywordsBegin(); it != keywordsEnd(); ++it)
                    {
                        const LLKeywordToken* tok = it->second;
                        if (tok &&
                            (tok->getType() == LLKeywordToken::TT_FUNCTION || tok->getType() == LLKeywordToken::TT_EVENT) &&
                            tok->getToken() == fn_w)
                        {
                            fn_sig = tok->getToolTip();
                            break;
                        }
                    }
                    if (fn_sig.empty())
                    {
                        updateUserSymbols();
                        for (const UserSymbol& sym : mUserSymbols)
                        {
                            if (sym.is_function && sym.name == fn_w)
                            {
                                fn_sig = sym.tooltip;
                                break;
                            }
                        }
                    }
                    if (!fn_sig.empty())
                    {
                        const size_t lp = fn_sig.find(L'(');
                        const size_t rp = (lp != LLWString::npos) ? fn_sig.find(L')', lp + 1) : LLWString::npos;
                        if (lp != LLWString::npos && rp != LLWString::npos && rp > lp + 1)
                        {
                            LLWString params_str = fn_sig.substr(lp + 1, rp - lp - 1);
                            S32 cur_idx = 0;
                            size_t pos = 0;
                            while (cur_idx < param_idx && pos < params_str.size())
                            {
                                const size_t comma = params_str.find(L',', pos);
                                if (comma == LLWString::npos) { pos = params_str.size(); break; }
                                pos = comma + 1;
                                ++cur_idx;
                            }
                            if (cur_idx == param_idx && pos < params_str.size())
                            {
                                const size_t comma = params_str.find(L',', pos);
                                LLWString pslice = params_str.substr(pos, (comma == LLWString::npos) ? LLWString::npos : (comma - pos));
                                LLWStringUtil::trim(pslice);
                                const size_t sp = pslice.find(L' ');
                                expected_param_type = (sp != LLWString::npos) ? pslice.substr(0, sp) : pslice;
                            }
                        }
                    }
                }
            }
        }
    }

    auto is_list_context_suggested = [&](const std::string& token) -> bool
    {
        if (rule_ctx.family == ListRuleFamily::None) return false;

        if (rule_ctx.family == ListRuleFamily::ObjectDetails)
        {
            return token.rfind("OBJECT_", 0) == 0;
        }
        if (rule_ctx.family == ListRuleFamily::ParcelDetails)
        {
            return token.rfind("PARCEL_DETAILS_", 0) == 0;
        }

        if (rule_ctx.rule_name.empty())
        {
            // Rule-start slot: boost the rule constants for this function family
            switch (rule_ctx.family)
            {
                case ListRuleFamily::PrimSet:
                case ListRuleFamily::PrimGet:
                {
                    static const char* const sPrimRuleNames[] = {
                        "PRIM_COLOR", "PRIM_TEXTURE", "PRIM_SIZE", "PRIM_POSITION", "PRIM_POS_LOCAL",
                        "PRIM_ROTATION", "PRIM_ROT_LOCAL", "PRIM_LINK_TARGET", "PRIM_FULLBRIGHT", "PRIM_GLOW",
                        "PRIM_BUMP_SHINY", "PRIM_ALPHA_MODE", "PRIM_NORMAL", "PRIM_SPECULAR", "PRIM_RENDER_MATERIAL",
                        "PRIM_GLTF_BASE_COLOR", "PRIM_GLTF_NORMAL", "PRIM_GLTF_METALLIC_ROUGHNESS", "PRIM_GLTF_EMISSIVE",
                        "PRIM_MATERIAL", "PRIM_PHYSICS", "PRIM_TEMP_ON_REZ", "PRIM_PHANTOM", "PRIM_FLEXIBLE",
                        "PRIM_TEXGEN", "PRIM_POINT_LIGHT", "PRIM_OMEGA", "PRIM_SLICE", "PRIM_PHYSICS_SHAPE_TYPE",
                        "PRIM_NAME", "PRIM_DESC", "PRIM_TEXT", "PRIM_ALLOW_UNSIT", "PRIM_SCRIPTED_SIT_ONLY",
                        "PRIM_SIT_TARGET", "PRIM_PROJECTOR", "PRIM_REFLECTION_PROBE", "PRIM_CLICK_ACTION",
                        "PRIM_COLLISION_SOUND", "PRIM_SIT_FLAGS", "PRIM_HEALTH", "PRIM_DAMAGE", "PRIM_TYPE"
                    };
                    for (const char* name : sPrimRuleNames)
                    {
                        if (token == name) return true;
                    }
                    return false;
                }
                case ListRuleFamily::Particles:
                    return (token.rfind("PSYS_PART_", 0) == 0 || token.rfind("PSYS_SRC_", 0) == 0) &&
                           token.find("_MASK") == std::string::npos &&
                           token.rfind("PSYS_PART_BF_", 0) != 0 &&
                           token.rfind("PSYS_SRC_PATTERN_", 0) != 0;
                case ListRuleFamily::Camera:
                    return token.rfind("CAMERA_", 0) == 0;
                case ListRuleFamily::Http:
                    return token.rfind("HTTP_", 0) == 0 && token != "HTTP_BODY_TRUNCATED";
                case ListRuleFamily::GltfOverride:
                    return token.rfind("OVERRIDE_GLTF_", 0) == 0;
                default:
                    return false;
            }
        }

        if (rule_ctx.arg_idx < 0 || rule_ctx.arg_idx >= (S32)rule_ctx.params.size()) return false;

        const std::string param_desc = rule_ctx.params[rule_ctx.arg_idx];
        if (param_desc == "integer face") return token == "ALL_SIDES";
        if (param_desc == "integer boolean" || param_desc == "integer enabled" || param_desc == "integer active")
        {
            return token == "TRUE" || token == "FALSE";
        }

        if (rule_ctx.family == ListRuleFamily::PrimSet || rule_ctx.family == ListRuleFamily::PrimGet)
        {
            if (rule_ctx.rule_name == "PRIM_TYPE")
            {
                if (rule_ctx.arg_idx == 0)
                {
                    return token == "PRIM_TYPE_BOX" || token == "PRIM_TYPE_CYLINDER" ||
                           token == "PRIM_TYPE_PRISM" || token == "PRIM_TYPE_SPHERE" ||
                           token == "PRIM_TYPE_TORUS" || token == "PRIM_TYPE_TUBE" ||
                           token == "PRIM_TYPE_RING" || token == "PRIM_TYPE_SCULPT";
                }
                if (rule_ctx.arg_idx == 1 && rule_ctx.first_rule_arg != "PRIM_TYPE_SCULPT")
                {
                    return token.rfind("PRIM_HOLE_", 0) == 0;
                }
                if (rule_ctx.arg_idx == 2 && rule_ctx.first_rule_arg == "PRIM_TYPE_SCULPT")
                {
                    return token.rfind("PRIM_SCULPT_TYPE_", 0) == 0 || token.rfind("PRIM_SCULPT_FLAG_", 0) == 0;
                }
            }
            else if (rule_ctx.rule_name == "PRIM_ALPHA_MODE" && rule_ctx.arg_idx == 1)
            {
                return token.rfind("PRIM_ALPHA_MODE_", 0) == 0;
            }
            else if (rule_ctx.rule_name == "PRIM_BUMP_SHINY")
            {
                if (rule_ctx.arg_idx == 1) return token.rfind("PRIM_SHINY_", 0) == 0;
                if (rule_ctx.arg_idx == 2) return token.rfind("PRIM_BUMP_", 0) == 0;
            }
            else if (rule_ctx.rule_name == "PRIM_TEXGEN" && rule_ctx.arg_idx == 1)
            {
                return token.rfind("PRIM_TEXGEN_", 0) == 0;
            }
            else if (rule_ctx.rule_name == "PRIM_PHYSICS_SHAPE_TYPE" && rule_ctx.arg_idx == 0)
            {
                return token.rfind("PRIM_PHYSICS_SHAPE_", 0) == 0;
            }
            else if (rule_ctx.rule_name == "PRIM_MATERIAL" && rule_ctx.arg_idx == 0)
            {
                return token.rfind("PRIM_MATERIAL_", 0) == 0;
            }
            else if (rule_ctx.rule_name == "PRIM_CLICK_ACTION" && rule_ctx.arg_idx == 0)
            {
                return token.rfind("CLICK_ACTION_", 0) == 0;
            }
            else if (rule_ctx.rule_name == "PRIM_SIT_FLAGS" && rule_ctx.arg_idx == 0)
            {
                return token.rfind("SIT_FLAG_", 0) == 0;
            }
            else if (rule_ctx.rule_name == "PRIM_DAMAGE" && rule_ctx.arg_idx == 1)
            {
                return token.rfind("DAMAGE_TYPE_", 0) == 0;
            }
            else if (rule_ctx.rule_name == "PRIM_LINK_TARGET" && rule_ctx.arg_idx == 0)
            {
                return token == "LINK_SET" || token == "LINK_ALL_OTHERS" ||
                       token == "LINK_ALL_CHILDREN" || token == "LINK_THIS" || token == "LINK_ROOT";
            }
            else if (rule_ctx.rule_name == "PRIM_GLTF_BASE_COLOR" && rule_ctx.arg_idx == 7)
            {
                return token.rfind("PRIM_GLTF_ALPHA_MODE_", 0) == 0;
            }
        }
        else if (rule_ctx.family == ListRuleFamily::Particles)
        {
            if (rule_ctx.rule_name == "PSYS_PART_FLAGS" && rule_ctx.arg_idx == 0)
            {
                return token.rfind("PSYS_PART_", 0) == 0 && token.find("_MASK") != std::string::npos;
            }
            if ((rule_ctx.rule_name == "PSYS_PART_BLEND_FUNC_SOURCE" || rule_ctx.rule_name == "PSYS_PART_BLEND_FUNC_DEST") &&
                rule_ctx.arg_idx == 0)
            {
                return token.rfind("PSYS_PART_BF_", 0) == 0;
            }
            if (rule_ctx.rule_name == "PSYS_SRC_PATTERN" && rule_ctx.arg_idx == 0)
            {
                return token.rfind("PSYS_SRC_PATTERN_", 0) == 0;
            }
        }
        else if (rule_ctx.family == ListRuleFamily::GltfOverride)
        {
            if (rule_ctx.rule_name == "OVERRIDE_GLTF_BASE_ALPHA_MODE" && rule_ctx.arg_idx == 0)
            {
                return token.rfind("PRIM_GLTF_ALPHA_MODE_", 0) == 0;
            }
        }
        return false;
    };

    mAutocompleteItems.clear();
    for (LLKeywords::keyword_iterator_t it = keywordsBegin(); it != keywordsEnd(); ++it)
    {
        const LLKeywordToken* tok = it->second;
        if (!tok)
        {
            continue;
        }
        const LLKeywordToken::ETokenType t = tok->getType();
        if (t == LLKeywordToken::TT_LINE ||
            t == LLKeywordToken::TT_TWO_SIDED_DELIMITER ||
            t == LLKeywordToken::TT_ONE_SIDED_DELIMITER ||
            t == LLKeywordToken::TT_DOUBLE_QUOTATION_MARKS ||
            t == LLKeywordToken::TT_LONG_BRACKET)
        {
            continue;
        }

        const LLWString& label = tok->getToken();
        if ((S32)label.size() < prefix_len)
        {
            continue;
        }

        LLWString label_prefix_lower = label.substr(0, prefix_len);
        LLWStringUtil::toLower(label_prefix_lower);
        if (label_prefix_lower != prefix_lower)
        {
            continue;
        }

        const bool exact_prefix = (label.compare(0, prefix_len, prefix) == 0);
        const bool context_boost = (t == LLKeywordToken::TT_CONSTANT) && is_list_context_suggested(wstring_to_utf8str(label));
        LLWString first_line = tok->getToolTip();
        const size_t nl = first_line.find(L'\n');
        if (nl != LLWString::npos)
        {
            first_line = first_line.substr(0, nl);
        }
        mAutocompleteItems.push_back({ label, first_line, tok->getColor().get(), t, exact_prefix, context_boost });
    }

    // Include user-defined variables & functions visible at word_start
    updateUserSymbols();
    if (!mUserSymbols.empty())
    {
        const LLColor4& fg = mFgColor.get();
        const F32 fg_luma = 0.299f * fg.mV[VRED] + 0.587f * fg.mV[VGREEN] + 0.114f * fg.mV[VBLUE];
        const bool dark_theme = (fg_luma >= 0.5f);
        const LLColor4 var_color = dark_theme ? LLColor4(0.612f, 0.863f, 0.996f, 1.0f)
                                              : LLColor4(0.000f, 0.063f, 0.502f, 1.0f);
        const LLColor4 fn_color  = dark_theme ? LLColor4(0.863f, 0.863f, 0.667f, 1.0f)
                                              : LLColor4(0.475f, 0.369f, 0.149f, 1.0f);

        auto type_matches_expected = [&](const LLWString& sym_type) -> bool
        {
            static const LLWString sFlt = utf8str_to_wstring("float");
            static const LLWString sInt = utf8str_to_wstring("integer");
            static const LLWString sKey = utf8str_to_wstring("key");
            static const LLWString sStr = utf8str_to_wstring("string");
            if (expected_param_type.empty() || sym_type.empty()) return false;
            if (sym_type == expected_param_type) return true;
            if (expected_param_type == sFlt && sym_type == sInt) return true;
            if ((expected_param_type == sKey && sym_type == sStr) ||
                (expected_param_type == sStr && sym_type == sKey)) return true;
            return false;
        };

        std::set<LLWString> seen_user_names;
        for (const UserSymbol& sym : mUserSymbols)
        {
            if (sym.decl_pos == word_start) continue;
            if (word_start < sym.scope_start || word_start > sym.scope_end) continue;
            if ((S32)sym.name.size() < prefix_len) continue;

            LLWString name_prefix_lower = sym.name.substr(0, prefix_len);
            LLWStringUtil::toLower(name_prefix_lower);
            if (name_prefix_lower != prefix_lower) continue;

            if (!seen_user_names.insert(sym.name).second) continue;

            const bool exact_prefix = (sym.name.compare(0, prefix_len, prefix) == 0);
            const bool boost = type_matches_expected(sym.type_name) ||
                               (!expected_param_type.empty() && !sym.is_function && mLuauLanguage);
            mAutocompleteItems.push_back({
                sym.name,
                sym.tooltip,
                sym.is_function ? fn_color : var_color,
                sym.is_function ? LLKeywordToken::TT_FUNCTION : LLKeywordToken::TT_WORD,
                exact_prefix,
                boost
            });
        }
    }

    if (mAutocompleteItems.empty() ||
        (mAutocompleteItems.size() == 1 && mAutocompleteItems[0].label == prefix))
    {
        dismissAutocomplete();
        return;
    }

    std::sort(mAutocompleteItems.begin(), mAutocompleteItems.end(), [](const AutocompleteItem& a, const AutocompleteItem& b) {
        if (a.context_boost != b.context_boost)
        {
            return a.context_boost > b.context_boost;
        }
        if (a.exact_prefix != b.exact_prefix)
        {
            return a.exact_prefix > b.exact_prefix;
        }
        if (a.label.size() != b.label.size())
        {
            return a.label.size() < b.label.size();
        }
        return a.label < b.label;
    });

    if (mAutocompleteItems.size() > 64)
    {
        mAutocompleteItems.resize(64);
    }

    mAutocompleteOpen = true;
    mAutocompleteStartPos = word_start;
    mAutocompleteSelectedIdx = 0;
    mAutocompleteScrollOffset = 0;
}

void LLScriptEditor::dismissAutocomplete()
{
    mAutocompleteOpen = false;
    mAutocompleteItems.clear();
    mAutocompleteRect = LLRect::null;
    mAutocompleteSelectedIdx = 0;
    mAutocompleteScrollOffset = 0;
}

bool LLScriptEditor::acceptAutocomplete()
{
    if (!mAutocompleteOpen || mAutocompleteSelectedIdx < 0 || mAutocompleteSelectedIdx >= (S32)mAutocompleteItems.size())
    {
        dismissAutocomplete();
        return false;
    }

    LLWString completion = mAutocompleteItems[mAutocompleteSelectedIdx].label;
    const S32 text_len = getLength();
    const S32 start_pos = llclamp(mAutocompleteStartPos, 0, text_len);
    const S32 end_pos = llclamp(mCursorPos, start_pos, text_len);
    dismissAutocomplete();

    mSelectionStart = start_pos;
    mSelectionEnd = end_pos;
    LLTextEditor::insertText(completion);
    mAutoClosePos = -1;
    return true;
}

bool LLScriptEditor::resolveListRuleContext(S32 cursor,
                                            S32 active_bracket_pos,
                                            const std::string& fn_utf8,
                                            ListRuleContext& out_ctx) const
{
    ListRuleFamily family = ListRuleFamily::None;
    if (fn_utf8 == "llSetPrimitiveParams" ||
        fn_utf8 == "llSetLinkPrimitiveParams" ||
        fn_utf8 == "llSetLinkPrimitiveParamsFast")
    {
        family = ListRuleFamily::PrimSet;
    }
    else if (fn_utf8 == "llGetPrimitiveParams" ||
             fn_utf8 == "llGetLinkPrimitiveParams")
    {
        family = ListRuleFamily::PrimGet;
    }
    else if (fn_utf8 == "llParticleSystem" ||
             fn_utf8 == "llLinkParticleSystem")
    {
        family = ListRuleFamily::Particles;
    }
    else if (fn_utf8 == "llSetCameraParams")
    {
        family = ListRuleFamily::Camera;
    }
    else if (fn_utf8 == "llHTTPRequest")
    {
        family = ListRuleFamily::Http;
    }
    else if (fn_utf8 == "llSetLinkGLTFOverrides")
    {
        family = ListRuleFamily::GltfOverride;
    }
    else if (fn_utf8 == "llGetObjectDetails")
    {
        family = ListRuleFamily::ObjectDetails;
    }
    else if (fn_utf8 == "llGetParcelDetails")
    {
        family = ListRuleFamily::ParcelDetails;
    }

    if (family == ListRuleFamily::None)
    {
        return false;
    }

    out_ctx = ListRuleContext();
    out_ctx.family = family;
    out_ctx.fn_name = fn_utf8;

    if (family == ListRuleFamily::ObjectDetails || family == ListRuleFamily::ParcelDetails)
    {
        return true;
    }

    struct ListRuleDef
    {
        const char* name;
        std::vector<const char*> set_params;
        std::vector<const char*> get_params;
    };
    static const std::vector<ListRuleDef> sPrimRules = {
        {"PRIM_COLOR",                  {"integer face", "vector color", "float alpha"}, {"integer face"}},
        {"PRIM_TEXTURE",                {"integer face", "string texture", "vector repeats", "vector offsets", "float rotation"}, {"integer face"}},
        {"PRIM_SIZE",                   {"vector size"}, {}},
        {"PRIM_POSITION",               {"vector pos"}, {}},
        {"PRIM_POS_LOCAL",              {"vector pos"}, {}},
        {"PRIM_ROTATION",               {"rotation rot"}, {}},
        {"PRIM_ROT_LOCAL",              {"rotation rot"}, {}},
        {"PRIM_LINK_TARGET",            {"integer link"}, {"integer link"}},
        {"PRIM_FULLBRIGHT",             {"integer face", "integer boolean"}, {"integer face"}},
        {"PRIM_GLOW",                   {"integer face", "float intensity"}, {"integer face"}},
        {"PRIM_BUMP_SHINY",             {"integer face", "integer shiny", "integer bump"}, {"integer face"}},
        {"PRIM_ALPHA_MODE",             {"integer face", "integer mode", "integer cutoff"}, {"integer face"}},
        {"PRIM_NORMAL",                 {"integer face", "string texture", "vector repeats", "vector offsets", "float rotation"}, {"integer face"}},
        {"PRIM_SPECULAR",               {"integer face", "string texture", "vector repeats", "vector offsets", "float rotation", "vector color", "integer glossiness", "integer environment"}, {"integer face"}},
        {"PRIM_RENDER_MATERIAL",        {"integer face", "string material"}, {"integer face"}},
        {"PRIM_GLTF_BASE_COLOR",        {"integer face", "string texture", "vector repeats", "vector offsets", "float rotation", "vector color", "float alpha", "integer alpha_mode", "float alpha_cutoff", "integer double_sided"}, {"integer face"}},
        {"PRIM_GLTF_NORMAL",            {"integer face", "string texture", "vector repeats", "vector offsets", "float rotation"}, {"integer face"}},
        {"PRIM_GLTF_METALLIC_ROUGHNESS",{"integer face", "string texture", "vector repeats", "vector offsets", "float rotation", "float metallic", "float roughness"}, {"integer face"}},
        {"PRIM_GLTF_EMISSIVE",          {"integer face", "string texture", "vector repeats", "vector offsets", "float rotation", "vector color"}, {"integer face"}},
        {"PRIM_MATERIAL",               {"integer material"}, {}},
        {"PRIM_PHYSICS",                {"integer boolean"}, {}},
        {"PRIM_TEMP_ON_REZ",            {"integer boolean"}, {}},
        {"PRIM_PHANTOM",                {"integer boolean"}, {}},
        {"PRIM_FLEXIBLE",               {"integer boolean", "integer softness", "float gravity", "float friction", "float wind", "float tension", "vector force"}, {}},
        {"PRIM_TEXGEN",                 {"integer face", "integer mode"}, {"integer face"}},
        {"PRIM_POINT_LIGHT",            {"integer boolean", "vector color", "float intensity", "float radius", "float falloff"}, {}},
        {"PRIM_OMEGA",                  {"vector axis", "float spinrate", "float gain"}, {}},
        {"PRIM_SLICE",                  {"vector slice"}, {}},
        {"PRIM_PHYSICS_SHAPE_TYPE",     {"integer type"}, {}},
        {"PRIM_NAME",                   {"string name"}, {}},
        {"PRIM_DESC",                   {"string desc"}, {}},
        {"PRIM_TEXT",                   {"string text", "vector color", "float alpha"}, {}},
        {"PRIM_ALLOW_UNSIT",            {"integer boolean"}, {}},
        {"PRIM_SCRIPTED_SIT_ONLY",      {"integer boolean"}, {}},
        {"PRIM_SIT_TARGET",             {"integer active", "vector offset", "rotation rot"}, {}},
        {"PRIM_PROJECTOR",              {"string texture", "float fov", "float focus", "float ambiance"}, {}},
        {"PRIM_REFLECTION_PROBE",       {"integer enabled", "float ambiance", "float clip_distance", "integer flags"}, {}},
        {"PRIM_CLICK_ACTION",           {"integer click_action"}, {}},
        {"PRIM_COLLISION_SOUND",        {"string sound", "float volume"}, {}},
        {"PRIM_SIT_FLAGS",              {"integer flags"}, {}},
        {"PRIM_HEALTH",                 {"float health"}, {}},
        {"PRIM_DAMAGE",                 {"float damage", "integer type"}, {}},
        {"PRIM_TYPE",                   {"integer type"}, {}}
    };

    static const std::vector<ListRuleDef> sParticleRules = {
        {"PSYS_PART_FLAGS",             {"integer flags"}, {}},
        {"PSYS_PART_START_COLOR",       {"vector color"}, {}},
        {"PSYS_PART_END_COLOR",         {"vector color"}, {}},
        {"PSYS_PART_START_ALPHA",       {"float alpha"}, {}},
        {"PSYS_PART_END_ALPHA",         {"float alpha"}, {}},
        {"PSYS_PART_START_GLOW",        {"float glow"}, {}},
        {"PSYS_PART_END_GLOW",          {"float glow"}, {}},
        {"PSYS_PART_START_SCALE",       {"vector scale"}, {}},
        {"PSYS_PART_END_SCALE",         {"vector scale"}, {}},
        {"PSYS_PART_MAX_AGE",           {"float age"}, {}},
        {"PSYS_PART_BLEND_FUNC_SOURCE", {"integer func"}, {}},
        {"PSYS_PART_BLEND_FUNC_DEST",   {"integer func"}, {}},
        {"PSYS_SRC_ACCEL",              {"vector accel"}, {}},
        {"PSYS_SRC_ANGLE_BEGIN",        {"float angle"}, {}},
        {"PSYS_SRC_ANGLE_END",          {"float angle"}, {}},
        {"PSYS_SRC_BURST_PART_COUNT",   {"integer count"}, {}},
        {"PSYS_SRC_BURST_RADIUS",       {"float radius"}, {}},
        {"PSYS_SRC_BURST_RATE",         {"float rate"}, {}},
        {"PSYS_SRC_BURST_SPEED_MAX",    {"float speed"}, {}},
        {"PSYS_SRC_BURST_SPEED_MIN",    {"float speed"}, {}},
        {"PSYS_SRC_INNERANGLE",         {"float angle"}, {}},
        {"PSYS_SRC_OUTERANGLE",         {"float angle"}, {}},
        {"PSYS_SRC_MAX_AGE",            {"float age"}, {}},
        {"PSYS_SRC_OMEGA",              {"vector omega"}, {}},
        {"PSYS_SRC_PATTERN",            {"integer pattern"}, {}},
        {"PSYS_SRC_TARGET_KEY",         {"key target"}, {}},
        {"PSYS_SRC_TEXTURE",            {"string texture"}, {}}
    };

    static const std::vector<ListRuleDef> sCameraRules = {
        {"CAMERA_ACTIVE",               {"integer boolean"}, {}},
        {"CAMERA_BEHINDNESS_ANGLE",     {"float degrees"}, {}},
        {"CAMERA_BEHINDNESS_LAG",       {"float seconds"}, {}},
        {"CAMERA_DISTANCE",             {"float meters"}, {}},
        {"CAMERA_FOCUS",                {"vector pos"}, {}},
        {"CAMERA_FOCUS_LAG",            {"float seconds"}, {}},
        {"CAMERA_FOCUS_LOCKED",         {"integer boolean"}, {}},
        {"CAMERA_FOCUS_OFFSET",         {"vector offset"}, {}},
        {"CAMERA_FOCUS_THRESHOLD",      {"float meters"}, {}},
        {"CAMERA_PITCH",                {"float degrees"}, {}},
        {"CAMERA_POSITION",             {"vector pos"}, {}},
        {"CAMERA_POSITION_LAG",         {"float seconds"}, {}},
        {"CAMERA_POSITION_LOCKED",      {"integer boolean"}, {}},
        {"CAMERA_POSITION_THRESHOLD",   {"float meters"}, {}}
    };

    static const std::vector<ListRuleDef> sHttpRules = {
        {"HTTP_METHOD",                 {"string method"}, {}},
        {"HTTP_MIMETYPE",               {"string mimetype"}, {}},
        {"HTTP_BODY_MAXLENGTH",         {"integer bytes"}, {}},
        {"HTTP_VERIFY_CERT",            {"integer boolean"}, {}},
        {"HTTP_VERBOSE_THROTTLE",       {"integer boolean"}, {}},
        {"HTTP_CUSTOM_HEADER",          {"string name", "string value"}, {}},
        {"HTTP_PRAGMA_NO_CACHE",        {"integer boolean"}, {}},
        {"HTTP_USER_AGENT",             {"string user_agent"}, {}},
        {"HTTP_ACCEPT",                 {"string accept"}, {}},
        {"HTTP_EXTENDED_ERROR",         {"integer boolean"}, {}}
    };

    static const std::vector<ListRuleDef> sGltfOverrideRules = {
        {"OVERRIDE_GLTF_BASE_ALPHA",        {"float alpha"}, {}},
        {"OVERRIDE_GLTF_BASE_ALPHA_MASK",   {"float mask"}, {}},
        {"OVERRIDE_GLTF_BASE_ALPHA_MODE",   {"integer mode"}, {}},
        {"OVERRIDE_GLTF_BASE_COLOR_FACTOR", {"vector color"}, {}},
        {"OVERRIDE_GLTF_BASE_DOUBLE_SIDED", {"integer boolean"}, {}},
        {"OVERRIDE_GLTF_EMISSIVE_FACTOR",   {"vector color"}, {}},
        {"OVERRIDE_GLTF_METALLIC_FACTOR",   {"float factor"}, {}},
        {"OVERRIDE_GLTF_ROUGHNESS_FACTOR",  {"float factor"}, {}}
    };

    const std::vector<ListRuleDef>* rule_table = nullptr;
    switch (family)
    {
        case ListRuleFamily::PrimSet:
        case ListRuleFamily::PrimGet:      rule_table = &sPrimRules; break;
        case ListRuleFamily::Particles:    rule_table = &sParticleRules; break;
        case ListRuleFamily::Camera:       rule_table = &sCameraRules; break;
        case ListRuleFamily::Http:         rule_table = &sHttpRules; break;
        case ListRuleFamily::GltfOverride: rule_table = &sGltfOverrideRules; break;
        default:                           return false;
    }

    // PRIM_TYPE's value is a shape, followed by that shape's own parameters
    static const std::vector<const char*> sBoxParams = {"integer hole_shape", "vector cut", "float hollow", "vector twist", "vector top_size", "vector top_shear"};
    static const std::vector<const char*> sTorusParams = {"integer hole_shape", "vector cut", "float hollow", "vector twist", "vector hole_size", "vector top_shear", "vector advanced_cut", "vector taper", "float revolutions", "float radius_offset", "float skew"};
    static const std::vector<std::pair<const char*, std::vector<const char*>>> sPrimTypeShapes = {
        {"PRIM_TYPE_BOX",      sBoxParams},
        {"PRIM_TYPE_CYLINDER", sBoxParams},
        {"PRIM_TYPE_PRISM",    sBoxParams},
        {"PRIM_TYPE_SPHERE",   {"integer hole_shape", "vector cut", "float hollow", "vector twist", "vector dimple"}},
        {"PRIM_TYPE_TORUS",    sTorusParams},
        {"PRIM_TYPE_TUBE",     sTorusParams},
        {"PRIM_TYPE_RING",     sTorusParams},
        {"PRIM_TYPE_SCULPT",   {"string map", "integer type"}}
    };

    auto find_rule = [&](const std::string& token) -> const ListRuleDef*
    {
        for (const ListRuleDef& r : *rule_table)
        {
            if (token == r.name) return &r;
        }
        return nullptr;
    };

    const LLWString& text = getWText();
    auto skip_comment = [&](S32& p, S32 limit) -> bool
    {
        if (mLuauLanguage || text[p] != L'/' || p + 1 >= limit) return false;
        if (text[p + 1] == L'/')
        {
            while (p + 1 < limit && text[p + 1] != L'\n') ++p;
            return true;
        }
        if (text[p + 1] == L'*')
        {
            p += 2;
            while (p + 1 < limit && !(text[p] == L'*' && text[p + 1] == L'/')) ++p;
            ++p;
            return true;
        }
        return false;
    };

    // Extract top-level comma-separated elements inside [...] up to cursor
    std::vector<std::string> elems;
    std::string cur_elem;
    S32 pd = 0, bd = 0, ad = 0;
    bool ins = false;
    llwchar prev_c = L'[';
    for (S32 p = active_bracket_pos + 1; p < cursor; ++p)
    {
        const llwchar ch = text[p];
        if (ins)
        {
            cur_elem.push_back((char)ch);
            if (ch == L'\\') { if (p + 1 < cursor) cur_elem.push_back((char)text[++p]); }
            else if (ch == L'"') { ins = false; prev_c = L'"'; }
            continue;
        }
        if (ch == L'"') { ins = true; cur_elem.push_back('"'); continue; }
        if (skip_comment(p, cursor)) continue;
        if (ch == L'(') ++pd;
        else if (ch == L')' && pd > 0) --pd;
        else if (ch == L'[') ++bd;
        else if (ch == L']' && bd > 0) --bd;
        else if (ch == L'<')
        {
            if (prev_c == L'[' || prev_c == L',' || prev_c == L'=' || prev_c == L'(') ++ad;
        }
        else if (ch == L'>' && ad > 0) --ad;
        else if (ch == L',' && pd == 0 && bd == 0 && ad == 0)
        {
            LLStringUtil::trim(cur_elem);
            elems.push_back(cur_elem);
            cur_elem.clear();
            prev_c = L',';
            continue;
        }
        if (ch <= 0x7F) cur_elem.push_back((char)ch);
        if (ch != L' ' && ch != L'\t' && ch != L'\n' && ch != L'\r') prev_c = ch;
    }
    LLStringUtil::trim(cur_elem);
    elems.push_back(cur_elem);

    const ListRuleDef* active_rule = nullptr;
    std::vector<const char*> active_params;
    std::string first_arg;
    S32 rule_arg_idx = 0;
    S32 remaining = 0;
    const bool is_get_prim = (family == ListRuleFamily::PrimGet);
    for (size_t e = 0; e + 1 < elems.size(); ++e)
    {
        if (remaining == 0)
        {
            active_rule = find_rule(elems[e]);
            if (active_rule)
            {
                active_params = is_get_prim ? active_rule->get_params : active_rule->set_params;
                first_arg = (e + 1 < elems.size()) ? elems[e + 1] : std::string();
                if (family == ListRuleFamily::PrimSet && e + 1 < elems.size() && std::string(active_rule->name) == "PRIM_TYPE")
                {
                    for (const auto& shape : sPrimTypeShapes)
                    {
                        if (elems[e + 1] == shape.first)
                        {
                            active_params.insert(active_params.end(), shape.second.begin(), shape.second.end());
                            break;
                        }
                    }
                }
                remaining = (S32)active_params.size();
                rule_arg_idx = 0;
                if (remaining == 0)
                {
                    active_rule = nullptr;
                }
            }
        }
        else
        {
            --remaining;
            ++rule_arg_idx;
            if (remaining == 0)
            {
                active_rule = nullptr;
            }
        }
    }

    if (active_rule)
    {
        out_ctx.rule_name = active_rule->name;
        out_ctx.params = std::move(active_params);
        out_ctx.arg_idx = rule_arg_idx;
        out_ctx.first_rule_arg = std::move(first_arg);
    }
    return true;
}

void LLScriptEditor::drawParameterHint()
{
    if (mAutocompleteOpen || !hasFocus() || mHasBoxSelection || mReadOnly || mLineInfoList.empty() || !getFont())
    {
        return;
    }

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const S32 cursor = llclamp(mCursorPos, 0, text_len);
    if (cursor <= 0)
    {
        return;
    }

    // Scan backward to find enclosing '(' and count commas at depth 0
    S32 paren_depth = 0;
    S32 active_param = 0;
    S32 open_paren_pos = -1;
    bool in_string = false;
    const S32 min_scan = llmax(0, cursor - 512);
    for (S32 p = cursor - 1; p >= min_scan; --p)
    {
        const llwchar ch = text[p];
        if (ch == L'"' && (p == 0 || text[p - 1] != L'\\'))
        {
            in_string = !in_string;
            continue;
        }
        if (in_string)
        {
            continue;
        }
        if (ch == L'{' || ch == L'}' || ch == L';')
        {
            break;
        }
        if (ch == L')')
        {
            ++paren_depth;
        }
        else if (ch == L'(')
        {
            if (paren_depth == 0)
            {
                open_paren_pos = p;
                break;
            }
            --paren_depth;
        }
        else if (ch == L',' && paren_depth == 0)
        {
            ++active_param;
        }
    }

    if (open_paren_pos <= 0)
    {
        return;
    }

    // Steps p over an LSL comment that starts at p, staying before limit; false if none starts there
    auto skip_comment = [&](S32& p, S32 limit) -> bool
    {
        if (mLuauLanguage || text[p] != L'/' || p + 1 >= limit)
        {
            return false;
        }
        if (text[p + 1] == L'/')
        {
            while (p + 1 < limit && text[p + 1] != L'\n')
            {
                ++p;
            }
            return true;
        }
        if (text[p + 1] == L'*')
        {
            p += 2;
            while (p + 1 < limit && !(text[p] == L'*' && text[p + 1] == L'/'))
            {
                ++p;
            }
            ++p;
            return true;
        }
        return false;
    };

    // Scan forward from '(' to cursor to accurately count top-level commas,
    // ignoring commas inside strings, comments, (...), [...], and vector/rotation <...> literals.
    active_param = 0;
    paren_depth = 0;
    S32 bracket_depth = 0;
    S32 angle_depth = 0;
    S32 active_bracket_pos = -1;
    in_string = false;
    llwchar prev_non_ws = L'(';
    for (S32 p = open_paren_pos + 1; p < cursor; ++p)
    {
        const llwchar ch = text[p];
        if (in_string)
        {
            if (ch == L'\\')
            {
                ++p;
            }
            else if (ch == L'"')
            {
                in_string = false;
                prev_non_ws = L'"';
            }
            continue;
        }
        if (ch == L'"')
        {
            in_string = true;
            continue;
        }
        if (skip_comment(p, cursor))
        {
            continue;
        }
        if (ch == L'(')
        {
            ++paren_depth;
        }
        else if (ch == L')')
        {
            if (paren_depth > 0) --paren_depth;
        }
        else if (ch == L'[')
        {
            if (paren_depth == 0 && bracket_depth == 0)
            {
                active_bracket_pos = p;
            }
            ++bracket_depth;
        }
        else if (ch == L']')
        {
            if (bracket_depth > 0) --bracket_depth;
            if (paren_depth == 0 && bracket_depth == 0)
            {
                active_bracket_pos = -1;
            }
        }
        else if (ch == L'<')
        {
            const bool starts_vector = (prev_non_ws == L'(' || prev_non_ws == L',' || prev_non_ws == L'=' ||
                                        prev_non_ws == L'[' || prev_non_ws == L'+' || prev_non_ws == L'-' ||
                                        prev_non_ws == L'*' || prev_non_ws == L'/' || prev_non_ws == L'!' ||
                                        prev_non_ws == L'<' || prev_non_ws == L':' || prev_non_ws == L'?');
            // The second '<' of a "<<" shift is not a vector, but "< <1, 2, 3>" is
            const bool is_shift = (text[p - 1] == L'<');
            if (starts_vector && !is_shift)
            {
                ++angle_depth;
            }
        }
        else if (ch == L'>')
        {
            if (angle_depth > 0)
            {
                --angle_depth;
            }
        }
        else if (ch == L',' && paren_depth == 0 && bracket_depth == 0 && angle_depth == 0)
        {
            ++active_param;
        }

        if (ch != L' ' && ch != L'\t' && ch != L'\n' && ch != L'\r')
        {
            prev_non_ws = ch;
        }
    }

    S32 name_end = open_paren_pos;
    while (name_end > 0 && (text[name_end - 1] == L' ' || text[name_end - 1] == L'\t'))
    {
        --name_end;
    }
    S32 name_start = name_end;
    while (name_start > 0 && LLWStringUtil::isPartOfWord(text[name_start - 1]))
    {
        --name_start;
    }
    if (name_end <= name_start)
    {
        return;
    }

    const LLWString func_name = text.substr(name_start, name_end - name_start);
    LLWString sig;
    for (LLKeywords::keyword_iterator_t it = keywordsBegin(); it != keywordsEnd(); ++it)
    {
        const LLKeywordToken* tok = it->second;
        if (tok &&
            (tok->getType() == LLKeywordToken::TT_FUNCTION || tok->getType() == LLKeywordToken::TT_EVENT) &&
            tok->getToken() == func_name)
        {
            sig = tok->getToolTip();
            const size_t nl = sig.find(L'\n');
            if (nl != LLWString::npos)
            {
                sig = sig.substr(0, nl);
            }
            break;
        }
    }
    if (sig.empty())
    {
        updateUserSymbols();
        for (const UserSymbol& sym : mUserSymbols)
        {
            if (sym.is_function && sym.name == func_name)
            {
                sig = sym.tooltip;
                break;
            }
        }
    }

    // Rule-aware parameter hints inside [...] for rule-list LSL functions
    if (active_bracket_pos >= 0 && bracket_depth > 0)
    {
        const std::string fn_utf8 = wstring_to_utf8str(func_name);
        ListRuleContext ctx;
        if (resolveListRuleContext(cursor, active_bracket_pos, fn_utf8, ctx))
        {
            if (!ctx.rule_name.empty() && ctx.arg_idx < (S32)ctx.params.size())
            {
                std::string rule_sig = ctx.rule_name + "(";
                for (size_t i = 0; i < ctx.params.size(); ++i)
                {
                    if (i > 0) rule_sig += ", ";
                    rule_sig += ctx.params[i];
                }
                rule_sig += ")";
                sig = utf8str_to_wstring(rule_sig);
                active_param = ctx.arg_idx;
            }
            else
            {
                const char* rule_label = "PRIM_* rule";
                switch (ctx.family)
                {
                    case ListRuleFamily::Particles:     rule_label = "PSYS_* rule"; break;
                    case ListRuleFamily::Camera:        rule_label = "CAMERA_* rule"; break;
                    case ListRuleFamily::Http:          rule_label = "HTTP_* rule"; break;
                    case ListRuleFamily::GltfOverride:  rule_label = "OVERRIDE_GLTF_* rule"; break;
                    case ListRuleFamily::ObjectDetails: rule_label = "OBJECT_* param"; break;
                    case ListRuleFamily::ParcelDetails: rule_label = "PARCEL_DETAILS_* param"; break;
                    default: break;
                }
                sig = utf8str_to_wstring(fn_utf8 + "(" + rule_label + ", ...)");
                active_param = 0;
            }
        }
    }

    if (sig.empty())
    {
        return;
    }

    const S32 line_idx = getLineNumFromDocIndex(cursor, true);
    if (line_idx < 0 || line_idx >= (S32)mLineInfoList.size())
    {
        return;
    }

    const LLFontGL* font = getFont();
    const LLRect content_display_rect = getVisibleDocumentRect();
    const S32 tx = mVisibleTextRect.mLeft - content_display_rect.mLeft;
    const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;
    const line_info& line = mLineInfoList[line_idx];
    const S32 col = llmax(0, open_paren_pos - line.mDocIndexStart);
    const S32 anchor_x = static_cast<S32>(llround(getXForLineCol(line_idx, col))) + tx;
    const S32 line_top = line.mRect.mTop + ty;
    const S32 line_bottom = line.mRect.mBottom + ty;

    const S32 sig_w = font->getWidth(sig.c_str(), 0, (S32)sig.size()) + 14;
    const S32 sig_h = llmax(18, font->getLineHeight() + 6);
    const LLRect& local_rect = getLocalRect();
    const S32 max_right = mShowMinimap ? getMinimapRect().mLeft : local_rect.mRight;
    const S32 left = llclamp(anchor_x - 4, mVisibleTextRect.mLeft, llmax(mVisibleTextRect.mLeft, max_right - sig_w - 4));

    S32 bottom = line_top + 3;
    S32 top = bottom + sig_h;
    if (top > local_rect.mTop - 4)
    {
        top = line_bottom - 3;
        bottom = top - sig_h;
    }
    const LLRect box(left, top, left + sig_w, bottom);

    const F32 alpha = getCurrentTransparency();
    LLGLSUIDefault gls_ui;
    LLLocalClipRect clip(local_rect);
    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);

    gl_rect_2d(box, LLColor4(0.145f, 0.145f, 0.150f, 0.96f * alpha), true);
    gl_rect_2d(box, LLColor4(0.32f, 0.32f, 0.34f, 0.95f * alpha), false);

    // Split signature around active parameter to highlight it
    const size_t lp = sig.find(L'(');
    const size_t rp = sig.rfind(L')');
    const LLColor4 dim_col = LLColor4(0.75f, 0.78f, 0.82f, 0.95f * alpha);
    const LLColor4 active_col = LLColor4(0.45f, 0.82f, 1.0f, 1.0f * alpha);

    F32 cur_x = (F32)(box.mLeft + 7);
    const F32 text_y = (F32)(box.mBottom + 3);

    if (lp == LLWString::npos || rp == LLWString::npos || rp <= lp + 1)
    {
        font->render(sig, 0, cur_x, text_y, dim_col, LLFontGL::LEFT, LLFontGL::BOTTOM, LLFontGL::NORMAL, LLFontGL::NO_SHADOW);
        return;
    }

    // Find byte offsets of active_param inside ( ... )
    S32 param_idx = 0;
    size_t p_start = lp + 1;
    size_t p_end = rp;
    bool found_param = (active_param == 0);
    for (size_t i = lp + 1; i < rp; ++i)
    {
        if (sig[i] == L',')
        {
            if (param_idx == active_param)
            {
                p_end = i;
                break;
            }
            ++param_idx;
            if (param_idx == active_param)
            {
                p_start = i + 1;
                found_param = true;
            }
        }
    }
    while (found_param && p_start < p_end && sig[p_start] == L' ')
    {
        ++p_start;
    }

    if (!found_param || p_start >= p_end)
    {
        font->render(sig, 0, cur_x, text_y, dim_col, LLFontGL::LEFT, LLFontGL::BOTTOM, LLFontGL::NORMAL, LLFontGL::NO_SHADOW);
        return;
    }

    const LLWString prefix_str = sig.substr(0, p_start);
    const LLWString active_str = sig.substr(p_start, p_end - p_start);
    const LLWString suffix_str = sig.substr(p_end);

    if (!prefix_str.empty())
    {
        font->render(prefix_str, 0, cur_x, text_y, dim_col, LLFontGL::LEFT, LLFontGL::BOTTOM, LLFontGL::NORMAL, LLFontGL::NO_SHADOW);
        cur_x += font->getWidthF32(prefix_str.c_str(), 0, (S32)prefix_str.size());
    }
    font->render(active_str, 0, cur_x, text_y, active_col, LLFontGL::LEFT, LLFontGL::BOTTOM, LLFontGL::BOLD, LLFontGL::NO_SHADOW);
    cur_x += font->getWidthF32(active_str.c_str(), 0, (S32)active_str.size());
    if (!suffix_str.empty())
    {
        font->render(suffix_str, 0, cur_x, text_y, dim_col, LLFontGL::LEFT, LLFontGL::BOTTOM, LLFontGL::NORMAL, LLFontGL::NO_SHADOW);
    }
}

void LLScriptEditor::drawAutocompletePopup()
{
    if (!mAutocompleteOpen || mAutocompleteItems.empty() || !getFont() || !hasFocus())
    {
        mAutocompleteRect = LLRect::null;
        return;
    }

    const LLFontGL* font = getFont();
    const S32 line_idx = getLineNumFromDocIndex(mCursorPos, true);
    if (line_idx < 0 || line_idx >= (S32)mLineInfoList.size())
    {
        mAutocompleteRect = LLRect::null;
        return;
    }

    const LLRect content_display_rect = getVisibleDocumentRect();
    const S32 tx = mVisibleTextRect.mLeft - content_display_rect.mLeft;
    const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;
    const line_info& line = mLineInfoList[line_idx];
    const S32 col = llmax(0, mAutocompleteStartPos - line.mDocIndexStart);
    const S32 anchor_x = static_cast<S32>(llround(getXForLineCol(line_idx, col))) + tx;
    const S32 line_top = line.mRect.mTop + ty;
    const S32 line_bottom = line.mRect.mBottom + ty;

    constexpr S32 MAX_VISIBLE = 8;
    const S32 visible_rows = llmin(MAX_VISIBLE, (S32)mAutocompleteItems.size());
    const S32 row_h = llmax(16, font->getLineHeight() + 4);
    const bool has_tooltip = (mAutocompleteSelectedIdx >= 0 &&
                              mAutocompleteSelectedIdx < (S32)mAutocompleteItems.size() &&
                              !mAutocompleteItems[mAutocompleteSelectedIdx].tooltip.empty());
    const S32 footer_h = has_tooltip ? (row_h + 2) : 0;
    const S32 popup_h = (visible_rows * row_h) + footer_h + 4;
    const S32 popup_w = 300;

    const LLRect& local_rect = getLocalRect();
    const S32 max_right = mShowMinimap ? getMinimapRect().mLeft : local_rect.mRight;
    S32 left = llclamp(anchor_x - 2, mVisibleTextRect.mLeft, llmax(mVisibleTextRect.mLeft, max_right - popup_w - 4));
    S32 top = line_bottom - 2;
    S32 bottom = top - popup_h;
    if (bottom < local_rect.mBottom + 4)
    {
        bottom = line_top + 2;
        top = bottom + popup_h;
    }
    mAutocompleteRect = LLRect(left, top, left + popup_w, bottom);

    const F32 alpha = getCurrentTransparency();
    LLGLSUIDefault gls_ui;
    LLLocalClipRect clip(local_rect);
    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);

    gl_rect_2d(mAutocompleteRect, LLColor4(0.145f, 0.145f, 0.150f, 0.97f * alpha), true);
    gl_rect_2d(mAutocompleteRect, LLColor4(0.32f, 0.32f, 0.34f, 0.95f * alpha), false);

    S32 cur_y = mAutocompleteRect.mTop - 2;
    for (S32 r = 0; r < visible_rows; ++r)
    {
        const S32 idx = mAutocompleteScrollOffset + r;
        if (idx >= (S32)mAutocompleteItems.size())
        {
            break;
        }
        const AutocompleteItem& item = mAutocompleteItems[idx];
        const S32 row_top = cur_y;
        const S32 row_bot = cur_y - row_h;

        if (idx == mAutocompleteSelectedIdx)
        {
            gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
            gl_rect_2d(mAutocompleteRect.mLeft + 1, row_top, mAutocompleteRect.mRight - 1, row_bot,
                       LLColor4(0.035f, 0.278f, 0.443f, 0.95f * alpha), true);
        }

        const std::string badge_str = (item.type == LLKeywordToken::TT_FUNCTION) ? "fn" :
                                      (item.type == LLKeywordToken::TT_EVENT) ? "ev" :
                                      (item.type == LLKeywordToken::TT_CONSTANT) ? "K" :
                                      (item.type == LLKeywordToken::TT_TYPE) ? "ty" : "kw";
        const LLColor4 badge_col = item.color % alpha;
        font->render(utf8str_to_wstring(badge_str),
                     0,
                     (F32)(mAutocompleteRect.mLeft + 6),
                     (F32)(row_bot + 2),
                     badge_col,
                     LLFontGL::LEFT,
                     LLFontGL::BOTTOM,
                     LLFontGL::BOLD,
                     LLFontGL::NO_SHADOW,
                     S32_MAX,
                     22);

        const LLColor4 text_col = (idx == mAutocompleteSelectedIdx) ? (LLColor4::white % alpha) : (mFgColor.get() % alpha);
        font->render(item.label,
                     0,
                     (F32)(mAutocompleteRect.mLeft + 30),
                     (F32)(row_bot + 2),
                     text_col,
                     LLFontGL::LEFT,
                     LLFontGL::BOTTOM,
                     LLFontGL::NORMAL,
                     LLFontGL::NO_SHADOW,
                     S32_MAX,
                     popup_w - 36);

        cur_y -= row_h;
    }

    if (has_tooltip)
    {
        const S32 footer_top = cur_y;
        const S32 footer_bot = mAutocompleteRect.mBottom + 2;
        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        gl_rect_2d(mAutocompleteRect.mLeft + 1, footer_top, mAutocompleteRect.mRight - 1, footer_top - 1,
                   LLColor4(0.30f, 0.30f, 0.32f, 0.90f * alpha), true);
        font->render(mAutocompleteItems[mAutocompleteSelectedIdx].tooltip,
                     0,
                     (F32)(mAutocompleteRect.mLeft + 6),
                     (F32)(footer_bot + 1),
                     LLColor4(0.75f, 0.78f, 0.82f, 0.95f * alpha),
                     LLFontGL::LEFT,
                     LLFontGL::BOTTOM,
                     LLFontGL::NORMAL,
                     LLFontGL::NO_SHADOW,
                     S32_MAX,
                     popup_w - 12);
    }
}

void LLScriptEditor::drawCompileErrors()
{
    if (mCompileErrors.empty() || mLineInfoList.empty() || !getFont())
    {
        return;
    }

    LLRect clip_rect = mVisibleTextRect;
    if (mShowMinimap)
    {
        clip_rect.mRight = llmin(clip_rect.mRight, getMinimapRect().mLeft);
    }
    if (clip_rect.getWidth() <= 0 || clip_rect.getHeight() <= 0)
    {
        return;
    }

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const LLRect content_display_rect = getVisibleDocumentRect();
    const S32 tx = mVisibleTextRect.mLeft - content_display_rect.mLeft;
    const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;
    const F32 space_w = llmax(1.f, getFont()->getWidthF32(" "));
    const F32 alpha = getCurrentTransparency();
    const LLColor4 squiggle_color(1.0f, 0.28f, 0.28f, 0.95f * alpha);

    LLGLSUIDefault gls_ui;
    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
    LLLocalClipRect clip(clip_rect);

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

        for (const CompileError& err : mCompileErrors)
        {
            if (err.line != line.mLineNum)
            {
                continue;
            }

            const S32 line_start = llclamp(line.mDocIndexStart, 0, text_len);
            const S32 line_len = getLineLength(i);
            const S32 start_col = llclamp(err.col, 0, line_len);
            S32 end_col = start_col;
            if (start_col < line_len && LLWStringUtil::isPartOfWord(text[line_start + start_col]))
            {
                while (end_col < line_len && LLWStringUtil::isPartOfWord(text[line_start + end_col]))
                {
                    ++end_col;
                }
            }
            else if (start_col < line_len)
            {
                end_col = start_col + 1;
            }

            const S32 x_left = static_cast<S32>(llround(getXForLineCol(i, start_col))) + tx;
            S32 x_right = static_cast<S32>(llround(getXForLineCol(i, end_col))) + tx;
            if (x_right - x_left < static_cast<S32>(space_w * 2.f))
            {
                x_right = x_left + static_cast<S32>(llround(space_w * 2.f));
            }

            const S32 y_low = rect_bottom + 1;
            const S32 y_high = rect_bottom + 3;
            bool up = true;
            for (S32 x = x_left; x < x_right; x += 3)
            {
                const S32 x_next = llmin(x + 3, x_right);
                gl_line_2d(x, up ? y_low : y_high, x_next, up ? y_high : y_low, squiggle_color);
                up = !up;
            }
        }
    }
}

void LLScriptEditor::drawCurrentLineHighlight()
{
    if (!hasFocus() || hasSelection() || mHasBoxSelection || mLineInfoList.empty())
    {
        return;
    }

    const S32 line_idx = getLineNumFromDocIndex(mCursorPos, true);
    if (line_idx < 0 || line_idx >= (S32)mLineInfoList.size())
    {
        return;
    }

    LLRect clip_rect = mVisibleTextRect;
    if (mShowMinimap)
    {
        clip_rect.mRight = llmin(clip_rect.mRight, getMinimapRect().mLeft);
    }
    if (clip_rect.getWidth() <= 0 || clip_rect.getHeight() <= 0)
    {
        return;
    }

    const LLRect content_display_rect = getVisibleDocumentRect();
    const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;
    const line_info& line = mLineInfoList[line_idx];
    const S32 rect_top = line.mRect.mTop + ty;
    const S32 rect_bottom = line.mRect.mBottom + ty;
    if (rect_bottom > clip_rect.mTop || rect_top < clip_rect.mBottom)
    {
        return;
    }

    const F32 alpha = getCurrentTransparency();
    LLGLSUIDefault gls_ui;
    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
    LLLocalClipRect clip(clip_rect);
    gl_rect_2d(clip_rect.mLeft, rect_top, clip_rect.mRight, rect_bottom, LLColor4(1.f, 1.f, 1.f, 0.045f * alpha));
}

void LLScriptEditor::drawBracketAndOccurrenceHighlights()
{
    if (mLineInfoList.empty() || !getFont())
    {
        return;
    }

    LLRect clip_rect = mVisibleTextRect;
    if (mShowMinimap)
    {
        clip_rect.mRight = llmin(clip_rect.mRight, getMinimapRect().mLeft);
    }
    if (clip_rect.getWidth() <= 0 || clip_rect.getHeight() <= 0)
    {
        return;
    }

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const LLRect content_display_rect = getVisibleDocumentRect();
    const S32 tx = mVisibleTextRect.mLeft - content_display_rect.mLeft;
    const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;
    const F32 alpha = getCurrentTransparency();
    const LLFontGL* font = getFont();
    const F32 space_w = llmax(1.f, font->getWidthF32(" "));

    // 1. Matching bracket highlight when cursor touches (, ), {, }, [, or ]
    if (hasFocus() && !hasSelection() && !mHasBoxSelection)
    {
        auto is_bracket = [](llwchar ch) -> bool
        {
            return ch == L'(' || ch == L')' || ch == L'{' || ch == L'}' || ch == L'[' || ch == L']';
        };
        S32 b_pos = -1;
        if (mCursorPos < text_len && is_bracket(text[mCursorPos]))
        {
            b_pos = mCursorPos;
        }
        else if (mCursorPos > 0 && mCursorPos <= text_len && is_bracket(text[mCursorPos - 1]))
        {
            b_pos = mCursorPos - 1;
        }

        if (b_pos >= 0)
        {
            const S32 text_gen = getTextGeneration();
            S32 match_pos = -1;
            if (b_pos == mBracketCachePos && text_gen == mBracketCacheTextGen)
            {
                match_pos = mBracketMatchPos;
            }
            else
            {
                const llwchar open_or_close = text[b_pos];
                if (open_or_close == L'{')
                {
                    updateFoldRegions();
                    auto it = std::lower_bound(mBracePairs.begin(), mBracePairs.end(), b_pos, [](const BracePair& pair, S32 pos) {
                        return pair.open_pos < pos;
                    });
                    if (it != mBracePairs.end() && it->open_pos == b_pos)
                    {
                        match_pos = it->close_pos;
                    }
                }
                else if (open_or_close == L'}')
                {
                    updateFoldRegions();
                    for (const BracePair& pair : mBracePairs)
                    {
                        if (pair.close_pos == b_pos)
                        {
                            match_pos = pair.open_pos;
                            break;
                        }
                    }
                }
                else
                {
                    const bool search_forward = (open_or_close == L'(' || open_or_close == L'[');
                    const llwchar target = (open_or_close == L'(') ? L')' :
                                           (open_or_close == L')') ? L'(' :
                                           (open_or_close == L'[') ? L']' : L'[';
                    S32 depth = 0;
                    // Skip brackets inside strings or comments using a lightweight forward mask up to max needed range
                    auto is_in_protected = [&](S32 idx) -> bool
                    {
                        bool ins = false, inlc = false, inbc = false;
                        for (S32 k = 0; k < idx; ++k)
                        {
                            const llwchar ch = text[k];
                            if (ch == L'\n') { inlc = false; continue; }
                            if (inlc) continue;
                            if (inbc) { if (ch == L'*' && k + 1 < idx && text[k + 1] == L'/') { inbc = false; ++k; } continue; }
                            if (ins) { if (ch == L'\\') { ++k; } else if (ch == L'"') { ins = false; } continue; }
                            if (ch == L'"') ins = true;
                            else if (!mLuauLanguage && ch == L'/' && k + 1 < text_len && text[k + 1] == L'/') { inlc = true; ++k; }
                            else if (!mLuauLanguage && ch == L'/' && k + 1 < text_len && text[k + 1] == L'*') { inbc = true; ++k; }
                        }
                        return ins || inlc || inbc;
                    };

                    if (!is_in_protected(b_pos))
                    {
                        if (search_forward)
                        {
                            bool ins = false, inlc = false, inbc = false;
                            for (S32 p = b_pos + 1; p < text_len; ++p)
                            {
                                const llwchar ch = text[p];
                                if (ch == L'\n') { inlc = false; continue; }
                                if (inlc) continue;
                                if (inbc) { if (ch == L'*' && p + 1 < text_len && text[p + 1] == L'/') { inbc = false; ++p; } continue; }
                                if (ins) { if (ch == L'\\') { ++p; } else if (ch == L'"') { ins = false; } continue; }
                                if (ch == L'"') { ins = true; continue; }
                                if (!mLuauLanguage && ch == L'/' && p + 1 < text_len && text[p + 1] == L'/') { inlc = true; ++p; continue; }
                                if (!mLuauLanguage && ch == L'/' && p + 1 < text_len && text[p + 1] == L'*') { inbc = true; ++p; continue; }

                                if (ch == open_or_close) ++depth;
                                else if (ch == target)
                                {
                                    if (depth == 0) { match_pos = p; break; }
                                    --depth;
                                }
                            }
                        }
                        else
                        {
                            // Scan forward from start to b_pos with a small stack so comments/strings and escapes are exact
                            std::vector<S32> bstack;
                            bool ins = false, inlc = false, inbc = false;
                            for (S32 p = 0; p <= b_pos; ++p)
                            {
                                const llwchar ch = text[p];
                                if (ch == L'\n') { inlc = false; continue; }
                                if (inlc) continue;
                                if (inbc) { if (ch == L'*' && p + 1 < text_len && text[p + 1] == L'/') { inbc = false; ++p; } continue; }
                                if (ins) { if (ch == L'\\') { ++p; } else if (ch == L'"') { ins = false; } continue; }
                                if (ch == L'"') { ins = true; continue; }
                                if (!mLuauLanguage && ch == L'/' && p + 1 < text_len && text[p + 1] == L'/') { inlc = true; ++p; continue; }
                                if (!mLuauLanguage && ch == L'/' && p + 1 < text_len && text[p + 1] == L'*') { inbc = true; ++p; continue; }

                                if (ch == target)
                                {
                                    bstack.push_back(p);
                                }
                                else if (ch == open_or_close && !bstack.empty())
                                {
                                    if (p == b_pos)
                                    {
                                        match_pos = bstack.back();
                                        break;
                                    }
                                    bstack.pop_back();
                                }
                            }
                        }
                    }
                }

                mBracketCachePos = b_pos;
                mBracketCacheTextGen = text_gen;
                mBracketMatchPos = match_pos;
            }

            if (match_pos >= 0)
            {
                LLGLSUIDefault gls_ui;
                gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
                LLLocalClipRect clip(clip_rect);
                const LLColor4 fill_col(0.65f, 0.85f, 1.0f, 0.14f * alpha);
                const LLColor4 border_col(0.75f, 0.90f, 1.0f, 0.55f * alpha);

                S32 positions[2] = { b_pos, match_pos };
                for (S32 pos : positions)
                {
                    const S32 line_idx = getLineNumFromDocIndex(pos, true);
                    if (line_idx < 0 || line_idx >= (S32)mLineInfoList.size())
                    {
                        continue;
                    }
                    const line_info& line = mLineInfoList[line_idx];
                    if (pos < line.mDocIndexStart || pos >= line.mDocIndexEnd)
                    {
                        continue;
                    }
                    const S32 rect_top = line.mRect.mTop + ty;
                    const S32 rect_bottom = line.mRect.mBottom + ty;
                    if (rect_bottom > clip_rect.mTop || rect_top < clip_rect.mBottom)
                    {
                        continue;
                    }
                    const S32 col = pos - line.mDocIndexStart;
                    const S32 x_left = static_cast<S32>(llround(getXForLineCol(line_idx, col))) + tx;
                    const S32 ch_w = llmax(4, static_cast<S32>(llround(font->getWidthF32(text.c_str(), pos, 1))));
                    LLRect r(x_left, rect_top, x_left + ch_w, rect_bottom);
                    gl_rect_2d(r, fill_col, true);
                    gl_rect_2d(r, border_col, false);
                }
            }
        }
    }

    // 2. Highlight other visible occurrences of the selected word
    if (hasSelection() && !mHasBoxSelection)
    {
        const S32 sel_start = llclamp(llmin(mSelectionStart, mSelectionEnd), 0, text_len);
        const S32 sel_end = llclamp(llmax(mSelectionStart, mSelectionEnd), 0, text_len);
        const S32 sel_len = sel_end - sel_start;
        if (sel_len >= 2 && sel_len <= 128)
        {
            bool valid_word = true;
            for (S32 p = sel_start; p < sel_end; ++p)
            {
                if (!LLWStringUtil::isPartOfWord(text[p]))
                {
                    valid_word = false;
                    break;
                }
            }
            const bool whole_word_left = (sel_start == 0) || !LLWStringUtil::isPartOfWord(text[sel_start - 1]);
            const bool whole_word_right = (sel_end >= text_len) || !LLWStringUtil::isPartOfWord(text[sel_end]);

            if (valid_word && whole_word_left && whole_word_right)
            {
                const LLWString word = text.substr(sel_start, sel_len);
                LLGLSUIDefault gls_ui;
                gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
                LLLocalClipRect clip(clip_rect);
                const LLColor4 occ_fill(0.85f, 0.85f, 0.85f, 0.16f * alpha);
                const LLColor4 occ_border(0.85f, 0.85f, 0.85f, 0.40f * alpha);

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
                    for (S32 p = line_start; p + sel_len <= line_end; ++p)
                    {
                        if (p == sel_start)
                        {
                            continue;
                        }
                        if (text.compare(p, sel_len, word) == 0)
                        {
                            const bool left_ok = (p == 0) || !LLWStringUtil::isPartOfWord(text[p - 1]);
                            const bool right_ok = (p + sel_len >= text_len) || !LLWStringUtil::isPartOfWord(text[p + sel_len]);
                            if (left_ok && right_ok)
                            {
                                const S32 col_l = p - line_start;
                                const S32 col_r = col_l + sel_len;
                                const S32 x_left = static_cast<S32>(llround(getXForLineCol(i, col_l))) + tx;
                                const S32 x_right = static_cast<S32>(llround(getXForLineCol(i, col_r))) + tx;
                                if (x_right > x_left)
                                {
                                    LLRect r(x_left, rect_top, x_right, rect_bottom);
                                    gl_rect_2d(r, occ_fill, true);
                                    gl_rect_2d(r, occ_border, false);
                                }
                                p += sel_len - 1;
                            }
                        }
                    }
                }
            }
        }
    }
    (void)space_w;
}

void LLScriptEditor::drawIndentGuides()
{
    if (mLineInfoList.empty() || !getFont())
    {
        return;
    }

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const S32 num_lines = (S32)mLineInfoList.size();
    constexpr S32 INDENT_WIDTH = 4;

    auto compute_line_indent = [&](S32 line_idx, bool& is_blank) -> S32
    {
        const S32 start = llclamp(mLineInfoList[line_idx].mDocIndexStart, 0, text_len);
        S32 end = llclamp(mLineInfoList[line_idx].mDocIndexEnd, start, text_len);
        while (end > start && text[end - 1] == L'\n')
        {
            --end;
        }
        S32 cols = 0;
        is_blank = true;
        for (S32 p = start; p < end; ++p)
        {
            const llwchar ch = text[p];
            if (ch == L' ')
            {
                ++cols;
            }
            else if (ch == L'\t')
            {
                cols += INDENT_WIDTH - (cols % INDENT_WIDTH);
            }
            else
            {
                is_blank = false;
                break;
            }
        }
        return cols;
    };

    // Determine active { ... } scope around cursor for subtle highlight,
    // using the cached brace table from updateFoldRegions() and caching per (cursor_pos, text_gen).
    const S32 cursor_pos = llclamp(mCursorPos, 0, text_len);
    const S32 text_gen = getTextGeneration();
    if (cursor_pos != mActiveGuideCursorPos || text_gen != mActiveGuideTextGen)
    {
        updateFoldRegions();
        mActiveOpenLine = -1;
        mActiveCloseLine = -1;
        mActiveGuideCol = -1;

        auto it = std::lower_bound(mBracePairs.begin(), mBracePairs.end(), cursor_pos, [](const BracePair& pair, S32 pos) {
            return pair.open_pos < pos;
        });
        while (it != mBracePairs.begin())
        {
            --it;
            if (it->close_pos >= cursor_pos)
            {
                mActiveOpenLine = getLineNumFromDocIndex(it->open_pos);
                mActiveCloseLine = getLineNumFromDocIndex(it->close_pos);
                bool open_blank = false;
                mActiveGuideCol = (compute_line_indent(mActiveOpenLine, open_blank) / INDENT_WIDTH) * INDENT_WIDTH;
                break;
            }
        }

        mActiveGuideCursorPos = cursor_pos;
        mActiveGuideTextGen = text_gen;
    }
    const S32 active_open_line = mActiveOpenLine;
    const S32 active_close_line = mActiveCloseLine;
    const S32 active_guide_col = mActiveGuideCol;

    const LLRect content_display_rect = getVisibleDocumentRect();
    const S32 tx = mVisibleTextRect.mLeft - content_display_rect.mLeft;
    const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;
    const F32 space_w = llmax(1.f, getFont()->getWidthF32(" "));
    const F32 alpha = getCurrentTransparency();

    LLRect clip_rect = mVisibleTextRect;
    if (mShowMinimap)
    {
        clip_rect.mRight = llmin(clip_rect.mRight, getMinimapRect().mLeft);
    }
    if (clip_rect.getWidth() <= 0 || clip_rect.getHeight() <= 0)
    {
        return;
    }

    // Faint text colour, so the guides show on light themes as well as dark ones
    const LLColor4 base_guide_color = mFgColor.get() % (0.10f * alpha);
    const LLColor4 active_guide_color = mFgColor.get() % (0.26f * alpha);

    LLGLSUIDefault gls_ui;
    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
    LLLocalClipRect clip(clip_rect);

    // A blank line takes the lesser indent of the nearest non-blank lines around it, however far away;
    // both are kept while drawing so each run of blank lines is only searched once
    S32 prev_indent = -1;
    S32 next_line = -1;
    S32 next_indent = 0;
    for (S32 i = 0; i < num_lines; ++i)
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

        bool is_blank = false;
        S32 indent_cols = compute_line_indent(i, is_blank);
        if (is_blank)
        {
            if (prev_indent < 0)
            {
                prev_indent = 0;
                for (S32 p = i - 1; p >= 0; --p)
                {
                    bool b = false;
                    S32 ind = compute_line_indent(p, b);
                    if (!b)
                    {
                        prev_indent = ind;
                        break;
                    }
                }
            }
            if (next_line <= i)
            {
                next_line = num_lines;
                next_indent = 0;
                for (S32 n = i + 1; n < num_lines; ++n)
                {
                    bool b = false;
                    S32 ind = compute_line_indent(n, b);
                    if (!b)
                    {
                        next_line = n;
                        next_indent = ind;
                        break;
                    }
                }
            }
            indent_cols = llmin(prev_indent, next_indent);
        }
        else
        {
            prev_indent = indent_cols;
        }

        const bool in_active_scope = (active_open_line >= 0 && i > active_open_line && i < active_close_line);
        for (S32 col = 0; col < indent_cols; col += INDENT_WIDTH)
        {
            const S32 x = line.mRect.mLeft + tx + static_cast<S32>(llround((F32)col * space_w));
            if (x < clip_rect.mLeft || x >= clip_rect.mRight)
            {
                continue;
            }
            const LLColor4& color = (in_active_scope && col == active_guide_col)
                                        ? active_guide_color
                                        : base_guide_color;
            gl_rect_2d(x, rect_top, x + 1, rect_bottom, color);
        }
    }
}

void LLScriptEditor::applySyntaxSegments(const LLWString& text, const LLKeywords::segment_ops_t& ops)
{
    // <FS:Ansariel> FIRE-20818: User-selectable font and size for script editor
    //LLStyleConstSP style = new LLStyle(LLStyle::Params().font(getScriptFont()).color(mDefaultColor.get()));
    LLStyleConstSP style = new LLStyle(LLStyle::Params().font(getFont()).color(mDefaultColor.get()));

    segment_vec_t segment_list;
    getKeywords().applySegmentOps(&segment_list, text, ops, *this, style);
    applyBracketColorization(segment_list, text, ops, style);
    applyUserSymbolColorization(segment_list, text, ops, style);

    clearSegments();
    for (segment_vec_t::iterator list_it = segment_list.begin(); list_it != segment_list.end(); ++list_it)
    {
        insertSegment(*list_it);
    }
}

void LLScriptEditor::clearSegments()
{
    if (!mSegments.empty())
    {
        mSegments.clear();
    }
}

LLKeywords::keyword_iterator_t LLScriptEditor::keywordsBegin()
{
    return getKeywords().begin();
}

LLKeywords::keyword_iterator_t LLScriptEditor::keywordsEnd()
{
    return getKeywords().end();
}

LLKeywords& LLScriptEditor::getKeywords()
{
    return mLuauLanguage ? mKeywordsLua : mKeywordsLSL;
}

// Most of this is shamelessly copied from LLTextBase
void LLScriptEditor::drawSelectionBackground()
{
    if (mHasBoxSelection && !mLineInfoList.empty())
    {
        const S32 max_idx = (S32)mLineInfoList.size() - 1;
        const S32 min_line = llclamp(llmin(mBoxStartLine, mBoxEndLine), 0, max_idx);
        const S32 max_line = llclamp(llmax(mBoxStartLine, mBoxEndLine), 0, max_idx);
        const S32 min_col = llmax(0, llmin(mBoxStartCol, mBoxEndCol));
        const S32 max_col = llmax(0, llmax(mBoxStartCol, mBoxEndCol));

        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        const LLColor4& color = mReadOnly ? mReadOnlyFgColor : mFgColor;
        F32 alpha = hasFocus() ? 0.7f : 0.3f;
        alpha *= getDrawContext().mAlpha;
        LLColor4 selection_color((1.f + color.mV[VRED]) * 0.5f,
                                 (1.f + color.mV[VGREEN]) * 0.5f,
                                 (1.f + color.mV[VBLUE]) * 0.5f,
                                 alpha);
        const LLRect content_display_rect = getVisibleDocumentRect();
        const S32 tx = mVisibleTextRect.mLeft - content_display_rect.mLeft;
        const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;

        LLLocalClipRect clip(mVisibleTextRect);
        for (S32 i = min_line; i <= max_line; ++i)
        {
            const line_info& line = mLineInfoList[i];
            const S32 rect_top = line.mRect.mTop + ty;
            const S32 rect_bottom = line.mRect.mBottom + ty;
            if (rect_bottom > mVisibleTextRect.mTop || rect_top < mVisibleTextRect.mBottom)
            {
                continue;
            }

            const S32 line_len = getLineLength(i);
            const S32 eff_left = llmin(min_col, line_len);
            const S32 eff_right = llmin(max_col, line_len);
            if (eff_right > eff_left)
            {
                const S32 x_left = static_cast<S32>(llround(getXForLineCol(i, eff_left))) + tx;
                const S32 x_right = static_cast<S32>(llround(getXForLineCol(i, eff_right))) + tx;
                if (x_right > x_left)
                {
                    gl_rect_2d(x_left, rect_top, x_right, rect_bottom, selection_color);
                }
            }
        }
        return;
    }

    // Draw selection even if we don't have keyboard focus for search/replace
    if( hasSelection() && !mLineInfoList.empty())
    {
        std::vector<LLRect> selection_rects = getSelectionRects();

        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        const LLColor4& color = mReadOnly ? mReadOnlyFgColor : mFgColor;
        F32 alpha = hasFocus() ? 0.7f : 0.3f;
        alpha *= getDrawContext().mAlpha;
        // We want to shift the color to something readable but distinct
        LLColor4 selection_color((1.f + color.mV[VRED]) * 0.5f,
                                 (1.f + color.mV[VGREEN]) * 0.5f,
                                 (1.f + color.mV[VBLUE]) * 0.5f,
                                 alpha);
        LLRect content_display_rect = getVisibleDocumentRect();

        for (std::vector<LLRect>::iterator rect_it = selection_rects.begin();
             rect_it != selection_rects.end();
             ++rect_it)
        {
            LLRect selection_rect = *rect_it;
            selection_rect.translate(mVisibleTextRect.mLeft - content_display_rect.mLeft, mVisibleTextRect.mBottom - content_display_rect.mBottom);
            gl_rect_2d(selection_rect, selection_color);
        }
    }
}

// <FS:Ansariel> FIRE-20818: User-selectable font and size for script editor
//std::string LLScriptEditor::getScriptFontSize()
//{
//    static LLCachedControl<std::string> size_name(gSavedSettings, "LSLFontSizeName", "Monospace");
//    return size_name;
//}
//
//LLFontGL* LLScriptEditor::getScriptFont()
//{
//    std::string font_size_name = mUseDefaultFontSize ? "Monospace" : getScriptFontSize();
//    return LLFontGL::getFont(LLFontDescriptor("Monospace", font_size_name, 0));
//}
//
//void LLScriptEditor::onFontSizeChange()
//{
//    if (!mUseDefaultFontSize)
//    {
//        setFont(getScriptFont());
//        needsReflow();
//    }
//}
// </FS:Ansariel>

// <FS> Improved Home-key behavior
//virtual
void LLScriptEditor::startOfLine()
{
    const LLWString& text = getWText();
    const S32 line_start_pos = mCursorPos - getLineOffsetFromDocIndex(mCursorPos);

    S32 line_end_pos;
    S32 line = getLineNumFromDocIndex(mCursorPos);
    S32 num_lines = getLineCount();
    if (line + 1 >= num_lines)
    {
        line_end_pos = getLength();
    }
    else
    {
        line_end_pos = getLineStart(line + 1) - 1;
    }

    S32 trimmed_line_start_pos = line_start_pos;
    while (trimmed_line_start_pos < line_end_pos && LLStringOps::isSpace(text[trimmed_line_start_pos]))
    {
        ++trimmed_line_start_pos;
    }

    if (mCursorPos != trimmed_line_start_pos || mCursorPos == line_start_pos)
    {
        setCursorPos(trimmed_line_start_pos);
    }
    else if (mCursorPos == trimmed_line_start_pos)
    {
        setCursorPos(line_start_pos);
    }
}
// </FS>

// <FS:Ansariel> Show keyword help on F1
bool LLScriptEditor::handleKeyHere(KEY key, MASK mask)
{
    if (mAutocompleteOpen)
    {
        if (key == KEY_ESCAPE && mask == MASK_NONE)
        {
            dismissAutocomplete();
            return true;
        }
        if ((key == KEY_TAB || key == KEY_RETURN) && mask == MASK_NONE)
        {
            if (acceptAutocomplete())
            {
                return true;
            }
        }
        if (key == KEY_DOWN && mask == MASK_NONE && !mAutocompleteItems.empty())
        {
            mAutocompleteSelectedIdx = llmin((S32)mAutocompleteItems.size() - 1, mAutocompleteSelectedIdx + 1);
            constexpr S32 MAX_VISIBLE = 8;
            if (mAutocompleteSelectedIdx >= mAutocompleteScrollOffset + MAX_VISIBLE)
            {
                mAutocompleteScrollOffset = mAutocompleteSelectedIdx - MAX_VISIBLE + 1;
            }
            return true;
        }
        if (key == KEY_UP && mask == MASK_NONE && !mAutocompleteItems.empty())
        {
            mAutocompleteSelectedIdx = llmax(0, mAutocompleteSelectedIdx - 1);
            if (mAutocompleteSelectedIdx < mAutocompleteScrollOffset)
            {
                mAutocompleteScrollOffset = mAutocompleteSelectedIdx;
            }
            return true;
        }
        if (key == KEY_LEFT || key == KEY_RIGHT || key == KEY_HOME || key == KEY_END)
        {
            dismissAutocomplete();
        }
    }

    if (mHasBoxSelection)
    {
        if (key == KEY_ESCAPE && mask == MASK_NONE)
        {
            clearBoxSelection();
            return true;
        }
        if (key == KEY_BACKSPACE && mask == MASK_NONE && !mReadOnly)
        {
            replaceBoxSelection(LLWString(), true, false);
            return true;
        }
        if (key == KEY_DELETE && mask == MASK_NONE && !mReadOnly)
        {
            replaceBoxSelection(LLWString(), false, true);
            return true;
        }
        if (key == KEY_LEFT || key == KEY_RIGHT || key == KEY_UP || key == KEY_DOWN || key == KEY_HOME || key == KEY_END ||
            key == KEY_RETURN)
        {
            if (key == KEY_RETURN && !mLineInfoList.empty())
            {
                // The new line starts at the last caret shown, not at the hidden cursor
                const S32 last = llclamp(llmax(mBoxStartLine, mBoxEndLine), 0, (S32)mLineInfoList.size() - 1);
                const S32 offset = last - llmax(0, llmin(mBoxStartLine, mBoxEndLine));
                const S32 col = offset >= 0 && offset < (S32)mBoxPerLineCols.size() ? mBoxPerLineCols[offset]
                                                                                   : llmax(0, llmin(mBoxStartCol, mBoxEndCol));
                const S32 text_len = (S32)getWText().size();
                const S32 start = llclamp(mLineInfoList[last].mDocIndexStart, 0, text_len);
                S32 end = llclamp(mLineInfoList[last].mDocIndexEnd, start, text_len);
                if (end > start && getWText()[end - 1] == L'\n')
                {
                    --end;
                }
                setCursorPos(llmin(start + col, end));
            }
            clearBoxSelection();
        }
    }

    if (key == KEY_BACKSPACE && mask == MASK_NONE && !mReadOnly && !mHasBoxSelection && !hasSelection())
    {
        const LLWString& text = getWText();
        const S32 text_len = (S32)text.size();
        if (mCursorPos > 0 && mCursorPos < text_len)
        {
            const llwchar prev_ch = text[mCursorPos - 1];
            const llwchar next_ch = text[mCursorPos];
            const bool is_empty_pair = (prev_ch == L'(' && next_ch == L')') ||
                                       (prev_ch == L'{' && next_ch == L'}') ||
                                       (prev_ch == L'[' && next_ch == L']') ||
                                       (prev_ch == L'"' && next_ch == L'"');
            if (is_empty_pair)
            {
                mSelectionStart = mCursorPos - 1;
                mSelectionEnd = mCursorPos + 1;
                LLTextEditor::insertText(std::string());
                mAutoClosePos = -1;
                return true;
            }
        }
    }

    if (key == KEY_RETURN && mask == MASK_NONE && !mReadOnly && !mHasBoxSelection)
    {
        const LLWString& text = getWText();
        const S32 text_len = (S32)text.size();
        const S32 sel_start = hasSelection() ? llclamp(llmin(mSelectionStart, mSelectionEnd), 0, text_len) : llclamp(mCursorPos, 0, text_len);
        const S32 sel_end = hasSelection() ? llclamp(llmax(mSelectionStart, mSelectionEnd), 0, text_len) : sel_start;

        S32 line_start = sel_start;
        while (line_start > 0 && text[line_start - 1] != L'\n')
        {
            --line_start;
        }
        LLWString indent_ws;
        for (S32 p = line_start; p < sel_start && (text[p] == L' ' || text[p] == L'\t'); ++p)
        {
            indent_ws.push_back(text[p]);
        }

        S32 check_before = sel_start - 1;
        while (check_before >= line_start && (text[check_before] == L' ' || text[check_before] == L'\t'))
        {
            --check_before;
        }
        const bool has_open_brace = (check_before >= line_start && text[check_before] == L'{');

        S32 check_after = sel_end;
        while (check_after < text_len && (text[check_after] == L' ' || text[check_after] == L'\t'))
        {
            ++check_after;
        }
        const bool has_close_brace = (has_open_brace && check_after < text_len && text[check_after] == L'}');

        if (has_close_brace)
        {
            LLWString ins = LLWString(1, L'\n') + indent_ws + LLWString(4, L' ') + LLWString(1, L'\n') + indent_ws;
            LLTextEditor::insertText(ins);
            setCursorPos(sel_start + 1 + (S32)indent_ws.size() + 4);
            mAutoClosePos = -1;
            return true;
        }
        if (has_open_brace || !indent_ws.empty())
        {
            LLWString ins = LLWString(1, L'\n') + indent_ws;
            if (has_open_brace)
            {
                ins.append(4, L' ');
            }
            LLTextEditor::insertText(ins);
            mAutoClosePos = -1;
            return true;
        }
    }

    if (key == KEY_BACKSPACE && mask == MASK_NONE && !mReadOnly && !mHasBoxSelection && !hasSelection())
    {
        const bool handled = LLTextEditor::handleKeyHere(key, mask);
        updateAutocomplete();
        return handled;
    }

    if (key == KEY_F1 && mask == MASK_NONE)
    {
        if (LLScriptEdCore* parent = getParentByType<LLScriptEdCore>(); parent != nullptr)
        {
            parent->onBtnDynamicHelp();
            return true;
        }
    }

    return LLTextEditor::handleKeyHere(key, mask);
}
// </FS:Ansariel>

LLRect LLScriptEditor::getMinimapRect() const
{
    const LLRect& rect = getLocalRect();
    return LLRect(llmax(0, rect.mRight - SCRIPT_MINIMAP_WIDTH),
                  rect.mTop - 1,
                  rect.mRight - 1,
                  rect.mBottom + 1);
}

void LLScriptEditor::scrollMinimapToY(S32 y)
{
    if (!mScroller)
    {
        return;
    }
    LLScrollbar* vbar = mScroller->getScrollbar(LLScrollContainer::VERTICAL);
    if (!vbar || vbar->getDocPosMax() <= 0 || vbar->getDocSize() <= 0)
    {
        return;
    }

    const LLRect minimap_rect = getMinimapRect();
    const S32 minimap_height = minimap_rect.getHeight();
    if (minimap_height <= 0)
    {
        return;
    }

    const S32 num_lines = getLineCount();
    const F32 total_drawn_h = llmin((F32)minimap_height, (F32)llmax(1, num_lines) * 2.f);
    if (total_drawn_h <= 0.f)
    {
        return;
    }

    const F32 page_frac = llmin(1.f, (F32)vbar->getPageSize() / (F32)vbar->getDocSize());
    const F32 click_from_top = (F32)(minimap_rect.mTop - y);
    const F32 center_frac = llclamp(click_from_top / total_drawn_h, 0.f, 1.f);
    const F32 target_top_frac = llclamp(center_frac - (page_frac * 0.5f), 0.f, llmax(0.f, 1.f - page_frac));
    const S32 target_doc_pos = llclamp(static_cast<S32>(llround(target_top_frac * (F32)vbar->getDocSize())), 0, vbar->getDocPosMax());
    vbar->setDocPos(target_doc_pos);
}

void LLScriptEditor::drawMinimap()
{
    const LLRect minimap_rect = getMinimapRect();
    const S32 minimap_height = minimap_rect.getHeight();
    const S32 minimap_width = minimap_rect.getWidth();
    if (minimap_height <= 4 || minimap_width <= 8)
    {
        return;
    }

    LLGLSUIDefault gls_ui;
    LLLocalClipRect clip(minimap_rect);
    gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);

    const F32 alpha = getCurrentTransparency();
    LLColor4 bg_color = mReadOnlyBgColor.get();
    bg_color.mV[VALPHA] *= alpha;
    gl_rect_2d(minimap_rect, bg_color);
    gl_rect_2d(minimap_rect.mLeft, minimap_rect.mTop, minimap_rect.mLeft + 1, minimap_rect.mBottom, LLColor4::grey3 % alpha);

    const S32 num_lines = getLineCount();
    if (num_lines <= 0)
    {
        return;
    }

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const F32 line_height = (num_lines * 2 <= minimap_height) ? 2.f : ((F32)minimap_height / (F32)num_lines);
    const S32 line_step = llmax(1, num_lines / minimap_height);
    const S32 bar_left_base = minimap_rect.mLeft + 4;
    const S32 bar_max_right = minimap_rect.mRight - 2;
    const F32 char_scale = 0.65f;

    segment_set_t::const_iterator seg_it = mSegments.begin();
    const segment_set_t::const_iterator seg_end = mSegments.end();

    for (S32 i = 0; i < num_lines; i += line_step)
    {
        const line_info& line = mLineInfoList[i];
        const S32 line_start = llclamp(line.mDocIndexStart, 0, text_len);
        const S32 line_end = llclamp(line.mDocIndexEnd, line_start, text_len);

        const F32 y_top_f = (F32)minimap_rect.mTop - ((F32)i * line_height);
        const S32 y_top = static_cast<S32>(llround(y_top_f));
        const S32 y_bottom = llmax(minimap_rect.mBottom, y_top - llmax(1, static_cast<S32>(llround(line_height))));
        if (y_top <= minimap_rect.mBottom)
        {
            break;
        }

        while (seg_it != seg_end && (*seg_it)->getEnd() <= line_start)
        {
            ++seg_it;
        }

        S32 pos = line_start;
        segment_set_t::const_iterator cur_seg = seg_it;
        while (pos < line_end)
        {
            // Skip whitespace runs so indentation is visible on the minimap
            while (pos < line_end && LLStringOps::isSpace(text[pos]))
            {
                ++pos;
            }
            if (pos >= line_end)
            {
                break;
            }

            while (cur_seg != seg_end && (*cur_seg)->getEnd() <= pos)
            {
                ++cur_seg;
            }

            S32 run_end = pos;
            LLColor4 token_color = mFgColor.get();
            if (cur_seg != seg_end && (*cur_seg)->getStart() <= pos && pos < (*cur_seg)->getEnd())
            {
                token_color = (*cur_seg)->getColor().get();
                run_end = llmin(line_end, (*cur_seg)->getEnd());
                while (run_end > pos && LLStringOps::isSpace(text[run_end - 1]))
                {
                    --run_end;
                }
                if (run_end <= pos)
                {
                    run_end = pos + 1;
                }
            }
            else
            {
                S32 next_seg_start = (cur_seg != seg_end) ? (*cur_seg)->getStart() : line_end;
                run_end = llmin(line_end, next_seg_start);
                while (run_end > pos && LLStringOps::isSpace(text[run_end - 1]))
                {
                    --run_end;
                }
                if (run_end <= pos)
                {
                    run_end = pos + 1;
                }
            }

            const S32 col_start = pos - line_start;
            const S32 col_end = run_end - line_start;
            const S32 x_left = bar_left_base + static_cast<S32>(llround((F32)col_start * char_scale));
            const S32 x_right = llmin(bar_max_right, bar_left_base + llmax(x_left - bar_left_base + 1, static_cast<S32>(llround((F32)col_end * char_scale))));
            if (x_left < bar_max_right && x_right > x_left)
            {
                token_color.mV[VALPHA] *= (0.7f * alpha);
                gl_rect_2d(x_left, y_top, x_right, y_bottom, token_color);
            }
            pos = run_end;
        }
    }

    // Compile error markers on minimap (map logical err.line to visible mLineInfoList index)
    if (!mCompileErrors.empty())
    {
        for (const CompileError& err : mCompileErrors)
        {
            S32 vis_idx = -1;
            for (S32 i = 0; i < num_lines; ++i)
            {
                if (mLineInfoList[i].mLineNum == err.line)
                {
                    vis_idx = i;
                    break;
                }
            }
            if (vis_idx < 0)
            {
                continue;
            }
            const S32 y_top = minimap_rect.mTop - static_cast<S32>(llround((F32)vis_idx * line_height));
            const S32 y_bot = llmax(minimap_rect.mBottom, y_top - 2);
            if (y_top > minimap_rect.mBottom && y_top <= minimap_rect.mTop)
            {
                gl_rect_2d(minimap_rect.mLeft + 2, y_top, minimap_rect.mRight - 1, y_bot, LLColor4(1.0f, 0.28f, 0.28f, 0.90f * alpha));
            }
        }
    }

    // Viewport slider indicator
    if (LLScrollbar* vbar = mScroller ? mScroller->getScrollbar(LLScrollContainer::VERTICAL) : nullptr)
    {
        if (vbar->getDocSize() > 0)
        {
            const F32 total_drawn_h = llmin((F32)minimap_height, (F32)num_lines * 2.f);
            const F32 top_frac = (F32)vbar->getDocPos() / (F32)vbar->getDocSize();
            const F32 page_frac = llmin(1.f, (F32)vbar->getPageSize() / (F32)vbar->getDocSize());
            const S32 slider_top = minimap_rect.mTop - static_cast<S32>(llround(top_frac * total_drawn_h));
            const S32 slider_bottom = llmax(minimap_rect.mBottom, minimap_rect.mTop - static_cast<S32>(llround((top_frac + page_frac) * total_drawn_h)));
            const F32 slider_alpha = (mDraggingMinimap ? 0.24f : 0.12f) * alpha;
            gl_rect_2d(minimap_rect.mLeft + 1, slider_top, minimap_rect.mRight, slider_bottom, LLColor4(1.f, 1.f, 1.f, slider_alpha));
        }
    }
}

bool LLScriptEditor::handleMouseDown(S32 x, S32 y, MASK mask)
{
    clearBoxSelection();
    if (mAutocompleteOpen && !mAutocompleteRect.isEmpty() && mAutocompleteRect.pointInRect(x, y))
    {
        const S32 row_h = llmax(16, (getFont() ? getFont()->getLineHeight() : 14) + 4);
        const S32 rel_y = mAutocompleteRect.mTop - 2 - y;
        if (rel_y >= 0)
        {
            const S32 clicked_idx = mAutocompleteScrollOffset + (rel_y / row_h);
            if (clicked_idx >= 0 && clicked_idx < (S32)mAutocompleteItems.size())
            {
                mAutocompleteSelectedIdx = clicked_idx;
                acceptAutocomplete();
                return true;
            }
        }
    }
    dismissAutocomplete();
    const S32 fold_line = getFoldLineAtPos(x, y);
    if (fold_line >= 0 && toggleFoldAtLine(fold_line))
    {
        return true;
    }
    if (mShowMinimap && getMinimapRect().pointInRect(x, y))
    {
        if (hasTabStop())
        {
            setFocus(true);
        }
        gFocusMgr.setMouseCapture(this);
        mDraggingMinimap = true;
        scrollMinimapToY(y);
        return true;
    }
    return LLTextEditor::handleMouseDown(x, y, mask);
}

bool LLScriptEditor::handleDoubleClick(S32 x, S32 y, MASK mask)
{
    const S32 fold_line = getFoldLineAtPos(x, y);
    if (fold_line >= 0 && toggleFoldAtLine(fold_line))
    {
        return true;
    }
    return LLTextEditor::handleDoubleClick(x, y, mask);
}

bool LLScriptEditor::handleMouseUp(S32 x, S32 y, MASK mask)
{
    if (mDraggingMinimap)
    {
        mDraggingMinimap = false;
        if (hasMouseCapture())
        {
            gFocusMgr.setMouseCapture(nullptr);
        }
        return true;
    }
    return LLTextEditor::handleMouseUp(x, y, mask);
}

bool LLScriptEditor::handleMiddleMouseDown(S32 x, S32 y, MASK mask)
{
    if (mShowMinimap && getMinimapRect().pointInRect(x, y))
    {
        return true;
    }

    if (hasTabStop())
    {
        setFocus(true);
    }

    S32 line = 0;
    S32 col = 0;
    if (getLineAndColFromLocalPos(x, y, line, col))
    {
        LLTextEditor::deselect();
        setCursorAtLocalPos(x, y, false);
        mBoxSelecting = true;
        mHasBoxSelection = true;
        mBoxPerLineCols.clear();
        mBoxStartLine = line;
        mBoxStartCol = col;
        mBoxEndLine = line;
        mBoxEndCol = col;
        mCursorBlinkTimer.reset();
        gFocusMgr.setMouseCapture(this);
        return true;
    }

    return LLTextEditor::handleMiddleMouseDown(x, y, mask);
}

bool LLScriptEditor::handleMiddleMouseUp(S32 x, S32 y, MASK mask)
{
    if (mBoxSelecting)
    {
        mBoxSelecting = false;
        if (hasMouseCapture())
        {
            gFocusMgr.setMouseCapture(nullptr);
        }
        S32 line = 0;
        S32 col = 0;
        if (getLineAndColFromLocalPos(x, y, line, col))
        {
            mBoxEndLine = line;
            mBoxEndCol = col;
            mCursorBlinkTimer.reset();
        }
        if (mBoxStartLine == mBoxEndLine && mBoxStartCol == mBoxEndCol)
        {
            clearBoxSelection();
            setCursorAtLocalPos(x, y, false);
        }
        return true;
    }
    return LLTextEditor::handleMiddleMouseUp(x, y, mask);
}

bool LLScriptEditor::handleHover(S32 x, S32 y, MASK mask)
{
    if (mDraggingMinimap)
    {
        scrollMinimapToY(y);
        if (LLWindow* win = getWindow())
        {
            win->setCursor(UI_CURSOR_ARROW);
        }
        return true;
    }
    if (mBoxSelecting)
    {
        if (mScroller)
        {
            mScroller->autoScroll(x, y);
        }
        S32 line = 0;
        S32 col = 0;
        if (getLineAndColFromLocalPos(x, y, line, col))
        {
            mBoxEndLine = line;
            mBoxEndCol = col;
            mCursorBlinkTimer.reset();
        }
        if (LLWindow* win = getWindow())
        {
            win->setCursor(UI_CURSOR_IBEAM);
        }
        return true;
    }
    if (!mCompileErrors.empty() && !mLineInfoList.empty() && y >= mVisibleTextRect.mBottom && y <= mVisibleTextRect.mTop)
    {
        const LLRect scrolled_view_rect = getVisibleDocumentRect();
        const S32 ty = mVisibleTextRect.mBottom - scrolled_view_rect.mBottom;
        std::string hovered_err;
        for (S32 i = 0; i < (S32)mLineInfoList.size(); ++i)
        {
            const line_info& line = mLineInfoList[i];
            const S32 rect_top = line.mRect.mTop + ty;
            const S32 rect_bottom = line.mRect.mBottom + ty;
            if (rect_bottom > mVisibleTextRect.mTop) continue;
            if (rect_top < mVisibleTextRect.mBottom) break;
            if (y <= rect_top && y >= rect_bottom)
            {
                for (const CompileError& err : mCompileErrors)
                {
                    if (err.line == line.mLineNum)
                    {
                        hovered_err = err.message;
                        break;
                    }
                }
                break;
            }
        }
        if (!hovered_err.empty())
        {
            setToolTip(hovered_err);
            mHasErrorTooltip = true;
        }
        else if (mHasErrorTooltip)
        {
            setToolTip(LLStringUtil::null);
            mHasErrorTooltip = false;
        }
    }
    else if (mHasErrorTooltip)
    {
        setToolTip(LLStringUtil::null);
        mHasErrorTooltip = false;
    }
    updateLiveCheckTooltip(x, y); // <SS:LiveCheck/>

    mHoveredFoldLine = getFoldLineAtPos(x, y);
    if (mHoveredFoldLine >= 0)
    {
        if (LLWindow* win = getWindow())
        {
            win->setCursor(UI_CURSOR_HAND);
        }
        return true;
    }
    if (mShowMinimap && getMinimapRect().pointInRect(x, y))
    {
        if (LLWindow* win = getWindow())
        {
            win->setCursor(UI_CURSOR_ARROW);
        }
        return true;
    }
    return LLTextEditor::handleHover(x, y, mask);
}

bool LLScriptEditor::handleScrollWheel(S32 x, S32 y, S32 clicks)
{
    if (mAutocompleteOpen && !mAutocompleteRect.isEmpty() && mAutocompleteRect.pointInRect(x, y))
    {
        constexpr S32 MAX_VISIBLE = 8;
        const S32 max_scroll = llmax(0, (S32)mAutocompleteItems.size() - MAX_VISIBLE);
        mAutocompleteScrollOffset = llclamp(mAutocompleteScrollOffset + clicks, 0, max_scroll);
        return true;
    }
    return LLTextEditor::handleScrollWheel(x, y, clicks * SCRIPT_SCROLL_MULTIPLIER);
}

bool LLScriptEditor::handleUnicodeCharHere(llwchar uni_char)
{
    if (mHasBoxSelection && !mReadOnly && (uni_char >= 0x20 || uni_char == L'\t'))
    {
        replaceBoxSelection(LLWString(1, uni_char), false, false);
        return true;
    }

    if (!mReadOnly && !mHasBoxSelection)
    {
        const LLWString& text = getWText();
        const S32 text_len = (S32)text.size();

        auto get_closing = [](llwchar ch) -> llwchar
        {
            switch (ch)
            {
                case L'(': return L')';
                case L'{': return L'}';
                case L'[': return L']';
                case L'"': return L'"';
                default:   return 0;
            }
        };

        const llwchar close_ch = get_closing(uni_char);
        if (close_ch != 0)
        {
            if (hasSelection())
            {
                const S32 sel_start = llclamp(llmin(mSelectionStart, mSelectionEnd), 0, text_len);
                const S32 sel_end = llclamp(llmax(mSelectionStart, mSelectionEnd), 0, text_len);
                LLWString wrapped;
                wrapped.reserve((sel_end - sel_start) + 2);
                wrapped.push_back(uni_char);
                wrapped.append(text, sel_start, sel_end - sel_start);
                wrapped.push_back(close_ch);
                LLTextEditor::insertText(wrapped);
                mSelectionStart = sel_start + 1;
                mSelectionEnd = sel_end + 1;
                setCursorPos(mSelectionEnd);
                mAutoClosePos = -1;
                return true;
            }

            if (uni_char == L'"' && mCursorPos < text_len && text[mCursorPos] == L'"')
            {
                setCursorPos(mCursorPos + 1);
                mAutoClosePos = -1;
                return true;
            }

            const llwchar next_ch = (mCursorPos < text_len) ? text[mCursorPos] : L'\n';
            const bool next_ok = LLStringOps::isSpace(next_ch) || next_ch == L')' || next_ch == L'}' || next_ch == L']' || next_ch == L';' || next_ch == L',';
            bool quote_even = true;
            if (uni_char == L'"')
            {
                S32 quote_count = 0;
                S32 p = mCursorPos;
                while (p > 0 && text[p - 1] != L'\n')
                {
                    --p;
                    if (text[p] == L'"' && (p == 0 || text[p - 1] != L'\\'))
                    {
                        ++quote_count;
                    }
                }
                quote_even = ((quote_count % 2) == 0);
            }

            if (next_ok && quote_even)
            {
                const S32 insert_at = mCursorPos;
                LLWString pair_str;
                pair_str.push_back(uni_char);
                pair_str.push_back(close_ch);
                LLTextEditor::insertText(pair_str);
                setCursorPos(insert_at + 1);
                mAutoClosePos = insert_at + 1;
                return true;
            }
        }
        else if ((uni_char == L')' || uni_char == L'}' || uni_char == L']') &&
                 !hasSelection() &&
                 mAutoClosePos == mCursorPos &&
                 mCursorPos < text_len &&
                 text[mCursorPos] == uni_char)
        {
            setCursorPos(mCursorPos + 1);
            mAutoClosePos = -1;
            return true;
        }
        else if (mAutoClosePos >= 0)
        {
            if (mCursorPos <= mAutoClosePos)
            {
                ++mAutoClosePos;
            }
            else
            {
                mAutoClosePos = -1;
            }
        }
    }

    const bool handled = LLTextEditor::handleUnicodeCharHere(uni_char);
    if (handled)
    {
        if (LLWStringUtil::isPartOfWord(uni_char))
        {
            updateAutocomplete();
        }
        else
        {
            dismissAutocomplete();
        }
    }
    return handled;
}

bool LLScriptEditor::canCopy() const
{
    return mHasBoxSelection || LLTextEditor::canCopy();
}

bool LLScriptEditor::canCut() const
{
    return (!mReadOnly && mHasBoxSelection) || LLTextEditor::canCut();
}

void LLScriptEditor::copy()
{
    if (!mHasBoxSelection || mLineInfoList.empty())
    {
        LLTextEditor::copy();
        return;
    }

    const S32 max_idx = (S32)mLineInfoList.size() - 1;
    const S32 min_line = llclamp(llmin(mBoxStartLine, mBoxEndLine), 0, max_idx);
    const S32 max_line = llclamp(llmax(mBoxStartLine, mBoxEndLine), 0, max_idx);
    const S32 min_col = llmax(0, llmin(mBoxStartCol, mBoxEndCol));
    const S32 max_col = llmax(0, llmax(mBoxStartCol, mBoxEndCol));

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    LLWString copied;

    for (S32 i = min_line; i <= max_line; ++i)
    {
        if (i > min_line)
        {
            copied.push_back(L'\n');
        }
        const S32 line_start = llclamp(mLineInfoList[i].mDocIndexStart, 0, text_len);
        S32 line_end = llclamp(mLineInfoList[i].mDocIndexEnd, line_start, text_len);
        while (line_end > line_start && text[line_end - 1] == L'\n')
        {
            --line_end;
        }
        const S32 line_len = line_end - line_start;
        if (min_col < line_len && max_col > min_col)
        {
            const S32 count = llmin(max_col, line_len) - min_col;
            copied.append(text, line_start + min_col, count);
        }
    }

    LLClipboard::instance().copyToClipboard(copied, 0, (S32)copied.size());
}

void LLScriptEditor::cut()
{
    if (!mHasBoxSelection || mReadOnly)
    {
        LLTextEditor::cut();
        return;
    }
    copy();
    replaceBoxSelection(LLWString(), false, false);
}

void LLScriptEditor::paste()
{
    if (!mHasBoxSelection || mReadOnly || mLineInfoList.empty())
    {
        LLTextEditor::paste();
        return;
    }

    LLWString pasted;
    if (!LLClipboard::instance().pasteFromClipboard(pasted))
    {
        return;
    }

    pasted.erase(std::remove(pasted.begin(), pasted.end(), (llwchar)'\r'), pasted.end());

    std::vector<LLWString> paste_lines;
    size_t p_pos = 0;
    while (p_pos <= pasted.size())
    {
        size_t nl = pasted.find(L'\n', p_pos);
        if (nl == LLWString::npos)
        {
            paste_lines.push_back(pasted.substr(p_pos));
            break;
        }
        paste_lines.push_back(pasted.substr(p_pos, nl - p_pos));
        p_pos = nl + 1;
    }

    const S32 max_idx = (S32)mLineInfoList.size() - 1;
    const S32 min_line = llclamp(llmin(mBoxStartLine, mBoxEndLine), 0, max_idx);
    const S32 max_line = llclamp(llmax(mBoxStartLine, mBoxEndLine), 0, max_idx);
    const S32 min_col = llmax(0, llmin(mBoxStartCol, mBoxEndCol));
    const S32 max_col = llmax(0, llmax(mBoxStartCol, mBoxEndCol));
    const S32 caret_count = max_line - min_line + 1;

    // A newline at the very end ends the last line rather than adding one more line than there are carets
    if ((S32)paste_lines.size() > caret_count && paste_lines.back().empty())
    {
        paste_lines.pop_back();
    }

    if (paste_lines.size() <= 1)
    {
        replaceBoxSelection(paste_lines.empty() ? LLWString() : paste_lines[0], false, false);
        return;
    }

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const S32 block_start = llclamp(mLineInfoList[min_line].mDocIndexStart, 0, text_len);
    const S32 max_line_start = llclamp(mLineInfoList[max_line].mDocIndexStart, block_start, text_len);
    S32 block_end = llclamp(mLineInfoList[max_line].mDocIndexEnd, max_line_start, text_len);
    if (block_end > max_line_start && text[block_end - 1] == L'\n')
    {
        --block_end;
    }

    if ((S32)paste_lines.size() > caret_count)
    {
        // More lines than carets: paste the text once, at the last caret, instead of dropping lines
        const S32 last_len = block_end - max_line_start;
        S32 from = llmin(min_col, last_len);
        S32 to = llmin(max_col, last_len);
        if (!mBoxPerLineCols.empty())
        {
            const S32 last_offset = caret_count - 1;
            from = to = llmin(last_offset < (S32)mBoxPerLineCols.size() ? mBoxPerLineCols[last_offset] : min_col, last_len);
        }
        S32 at = max_line_start + from;
        if (to > from)
        {
            // A box with a width is emptied on every line first, as typing over it does. The last
            // caret moves back by what the lines above it lost (the line layout is not current
            // again before the paste, so this is counted from the text's length).
            replaceBoxSelection(LLWString(), false, false);
            const S32 lost = text_len - (S32)getWText().size();
            at -= llmax(0, lost - (to - from));
        }
        clearBoxSelection();
        setCursorPos(at);
        mSelectionStart = at;
        mSelectionEnd = at;
        LLTextEditor::paste();
        return;
    }

    const LLWString block = text.substr(block_start, block_end - block_start);
    LLWString new_block;
    new_block.reserve(block.size() + pasted.size());

    std::vector<S32> per_line_cols;
    per_line_cols.reserve(max_line - min_line + 1);
    size_t pos = 0;
    S32 line_offset = 0;
    while (pos <= block.size())
    {
        size_t nl = block.find(L'\n', pos);
        const bool has_nl = (nl != LLWString::npos);
        const size_t line_end_pos = has_nl ? nl : block.size();
        LLWString line_str = block.substr(pos, line_end_pos - pos);

        const S32 base_col = (!mBoxPerLineCols.empty() && line_offset < (S32)mBoxPerLineCols.size())
                                 ? mBoxPerLineCols[line_offset]
                                 : min_col;

        if (mBoxPerLineCols.empty() && max_col > min_col && (S32)line_str.size() > min_col)
        {
            const S32 del_count = llmin(max_col, (S32)line_str.size()) - min_col;
            line_str.erase(min_col, del_count);
        }

        const S32 ins_col = llmin(base_col, (S32)line_str.size());
        S32 end_col_for_line = ins_col;
        if (line_offset < (S32)paste_lines.size() && !paste_lines[line_offset].empty())
        {
            line_str.insert(ins_col, paste_lines[line_offset]);
            end_col_for_line = ins_col + (S32)paste_lines[line_offset].size();
        }
        per_line_cols.push_back(end_col_for_line);

        new_block.append(line_str);
        if (!has_nl)
        {
            break;
        }
        new_block.push_back(L'\n');
        pos = nl + 1;
        ++line_offset;
    }

    mSelectionStart = block_start;
    mSelectionEnd = block_end;
    if (block_start == block_end)
    {
        setCursorPos(block_start);
    }
    LLTextEditor::insertText(new_block);

    mBoxStartLine = min_line;
    mBoxEndLine = max_line;
    mBoxStartCol = min_col;
    mBoxEndCol = min_col;
    mBoxPerLineCols = std::move(per_line_cols);
    mHasBoxSelection = true;
    mCursorBlinkTimer.reset();
}

void LLScriptEditor::drawCursor()
{
    if (!mHasBoxSelection || mLineInfoList.empty())
    {
        LLTextBase::drawCursor();
        return;
    }

    if (!hasFocus() || !gFocusMgr.getAppHasFocus() || mReadOnly)
    {
        return;
    }

    const F32 elapsed = mCursorBlinkTimer.getElapsedTimeF32();
    constexpr F32 BOX_CURSOR_FLASH_DELAY = 1.0f;
    constexpr S32 BOX_CURSOR_THICKNESS = 2;
    if ((elapsed < BOX_CURSOR_FLASH_DELAY) || (S32(elapsed * 2) & 1))
    {
        const S32 max_idx = (S32)mLineInfoList.size() - 1;
        const S32 min_line = llclamp(llmin(mBoxStartLine, mBoxEndLine), 0, max_idx);
        const S32 max_line = llclamp(llmax(mBoxStartLine, mBoxEndLine), 0, max_idx);
        const LLRect content_display_rect = getVisibleDocumentRect();
        const S32 tx = mVisibleTextRect.mLeft - content_display_rect.mLeft;
        const S32 ty = mVisibleTextRect.mBottom - content_display_rect.mBottom;
        const LLColor4 cursor_color = mCursorColor.get() % getDrawContext().mAlpha;

        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
        LLLocalClipRect clip(mVisibleTextRect);
        for (S32 i = min_line; i <= max_line; ++i)
        {
            const line_info& line = mLineInfoList[i];
            const S32 rect_top = line.mRect.mTop + ty;
            const S32 rect_bottom = line.mRect.mBottom + ty;
            if (rect_bottom > mVisibleTextRect.mTop || rect_top < mVisibleTextRect.mBottom)
            {
                continue;
            }
            const S32 line_len = getLineLength(i);
            const S32 line_offset = i - min_line;
            const S32 raw_col = (!mBoxPerLineCols.empty() && line_offset < (S32)mBoxPerLineCols.size())
                                    ? mBoxPerLineCols[line_offset]
                                    : mBoxEndCol;
            const S32 caret_col = llmin(raw_col, line_len);
            const S32 caret_x = static_cast<S32>(llround(getXForLineCol(i, caret_col))) + tx - 1;
            gl_rect_2d(caret_x, rect_top, caret_x + BOX_CURSOR_THICKNESS, rect_bottom, cursor_color);
        }
    }
}

void LLScriptEditor::deselect()
{
    clearBoxSelection();
    LLTextEditor::deselect();
}

void LLScriptEditor::selectAll()
{
    clearBoxSelection();
    LLTextEditor::selectAll();
}

void LLScriptEditor::clearBoxSelection()
{
    mBoxSelecting = false;
    mHasBoxSelection = false;
    mBoxPerLineCols.clear();
}

bool LLScriptEditor::getLineAndColFromLocalPos(S32 x, S32 y, S32& out_line, S32& out_col) const
{
    if (mLineInfoList.empty() || !getFont())
    {
        return false;
    }

    const LLRect doc_rect = getVisibleDocumentRect();
    const S32 doc_x = x - mVisibleTextRect.mLeft + doc_rect.mLeft;
    const S32 doc_y = y - mVisibleTextRect.mBottom + doc_rect.mBottom;

    S32 line_idx = 0;
    const S32 num_lines = (S32)mLineInfoList.size();
    if (doc_y >= mLineInfoList[0].mRect.mTop)
    {
        line_idx = 0;
    }
    else if (doc_y <= mLineInfoList[num_lines - 1].mRect.mBottom)
    {
        line_idx = num_lines - 1;
    }
    else
    {
        for (S32 i = 0; i < num_lines; ++i)
        {
            if (doc_y <= mLineInfoList[i].mRect.mTop && doc_y >= mLineInfoList[i].mRect.mBottom)
            {
                line_idx = i;
                break;
            }
        }
    }

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const line_info& line = mLineInfoList[line_idx];
    const S32 line_start = llclamp(line.mDocIndexStart, 0, text_len);
    S32 line_end = llclamp(line.mDocIndexEnd, line_start, text_len);
    while (line_end > line_start && text[line_end - 1] == L'\n')
    {
        --line_end;
    }

    const F32 rel_x = (F32)(doc_x - line.mRect.mLeft);
    if (rel_x <= 0.f)
    {
        out_line = line_idx;
        out_col = 0;
        return true;
    }

    const LLFontGL* font = getFont();
    const F32 space_w = llmax(1.f, font->getWidthF32(" "));
    F32 cur_x = 0.f;
    S32 col = 0;
    for (S32 p = line_start; p < line_end; ++p)
    {
        const llwchar ch = text[p];
        const F32 ch_w = (ch == L'\t') ? (space_w * 4.f) : font->getWidthF32(text.c_str(), p, 1);
        if (rel_x < cur_x + ch_w * 0.5f)
        {
            break;
        }
        cur_x += ch_w;
        ++col;
    }

    if (rel_x > cur_x)
    {
        col += static_cast<S32>(llround((rel_x - cur_x) / space_w));
    }

    out_line = line_idx;
    out_col = llmax(0, col);
    return true;
}

S32 LLScriptEditor::getLineLength(S32 line_idx) const
{
    if (line_idx < 0 || line_idx >= (S32)mLineInfoList.size())
    {
        return 0;
    }
    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const line_info& line = mLineInfoList[line_idx];
    const S32 line_start = llclamp(line.mDocIndexStart, 0, text_len);
    S32 line_end = llclamp(line.mDocIndexEnd, line_start, text_len);
    while (line_end > line_start && text[line_end - 1] == L'\n')
    {
        --line_end;
    }
    return line_end - line_start;
}

F32 LLScriptEditor::getXForLineCol(S32 line_idx, S32 col) const
{
    if (line_idx < 0 || line_idx >= (S32)mLineInfoList.size() || !getFont())
    {
        return 0.f;
    }

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const line_info& line = mLineInfoList[line_idx];
    const S32 line_start = llclamp(line.mDocIndexStart, 0, text_len);
    S32 line_end = llclamp(line.mDocIndexEnd, line_start, text_len);
    while (line_end > line_start && text[line_end - 1] == L'\n')
    {
        --line_end;
    }

    const LLFontGL* font = getFont();
    const F32 space_w = llmax(1.f, font->getWidthF32(" "));
    F32 x = (F32)line.mRect.mLeft;
    const S32 line_len = line_end - line_start;
    const S32 real_cols = llmin(col, line_len);
    for (S32 i = 0; i < real_cols; ++i)
    {
        const llwchar ch = text[line_start + i];
        x += (ch == L'\t') ? (space_w * 4.f) : font->getWidthF32(text.c_str(), line_start + i, 1);
    }
    if (col > line_len)
    {
        x += (F32)(col - line_len) * space_w;
    }
    return x;
}

void LLScriptEditor::replaceBoxSelection(const LLWString& insert_str, bool is_backspace, bool is_delete)
{
    if (!mHasBoxSelection || mLineInfoList.empty() || mReadOnly)
    {
        return;
    }

    const S32 max_idx = (S32)mLineInfoList.size() - 1;
    const S32 min_line = llclamp(llmin(mBoxStartLine, mBoxEndLine), 0, max_idx);
    const S32 max_line = llclamp(llmax(mBoxStartLine, mBoxEndLine), 0, max_idx);
    const S32 min_col = llmax(0, llmin(mBoxStartCol, mBoxEndCol));
    const S32 max_col = llmax(0, llmax(mBoxStartCol, mBoxEndCol));

    const LLWString& text = getWText();
    const S32 text_len = (S32)text.size();
    const S32 block_start = llclamp(mLineInfoList[min_line].mDocIndexStart, 0, text_len);
    const S32 max_line_start = llclamp(mLineInfoList[max_line].mDocIndexStart, block_start, text_len);
    S32 block_end = llclamp(mLineInfoList[max_line].mDocIndexEnd, max_line_start, text_len);
    if (block_end > max_line_start && text[block_end - 1] == L'\n')
    {
        --block_end;
    }

    const LLWString block = text.substr(block_start, block_end - block_start);
    LLWString new_block;
    new_block.reserve(block.size() + (max_line - min_line + 1) * insert_str.size());

    const bool use_per_line_cols = !mBoxPerLineCols.empty();
    std::vector<S32> next_per_line_cols;
    if (use_per_line_cols)
    {
        next_per_line_cols.reserve(max_line - min_line + 1);
    }

    S32 new_col = min_col;
    if (max_col > min_col)
    {
        new_col = min_col + (S32)insert_str.size();
    }
    else if (is_backspace)
    {
        new_col = llmax(0, min_col - 1);
    }
    else if (is_delete)
    {
        new_col = min_col;
    }
    else
    {
        new_col = min_col + (S32)insert_str.size();
    }

    size_t pos = 0;
    S32 line_offset = 0;
    while (pos <= block.size())
    {
        size_t nl = block.find(L'\n', pos);
        const bool has_nl = (nl != LLWString::npos);
        const size_t line_end_pos = has_nl ? nl : block.size();
        LLWString line_str = block.substr(pos, line_end_pos - pos);

        if (use_per_line_cols)
        {
            const S32 line_col = (line_offset < (S32)mBoxPerLineCols.size()) ? mBoxPerLineCols[line_offset] : min_col;
            const S32 eff_col = llmin(line_col, (S32)line_str.size());
            S32 next_col = eff_col;
            if (is_backspace)
            {
                if (eff_col > 0)
                {
                    line_str.erase(eff_col - 1, 1);
                    next_col = eff_col - 1;
                }
            }
            else if (is_delete)
            {
                if (eff_col < (S32)line_str.size())
                {
                    line_str.erase(eff_col, 1);
                }
            }
            else if (!insert_str.empty())
            {
                line_str.insert(eff_col, insert_str);
                next_col = eff_col + (S32)insert_str.size();
            }
            next_per_line_cols.push_back(next_col);
        }
        else if (max_col > min_col)
        {
            if ((S32)line_str.size() > min_col)
            {
                const S32 del_count = llmin(max_col, (S32)line_str.size()) - min_col;
                line_str.erase(min_col, del_count);
            }
            if (!insert_str.empty())
            {
                const S32 ins_col = llmin(min_col, (S32)line_str.size());
                line_str.insert(ins_col, insert_str);
            }
        }
        else if (is_backspace)
        {
            const S32 eff_col = llmin(min_col, (S32)line_str.size());
            if (eff_col > 0)
            {
                line_str.erase(eff_col - 1, 1);
            }
        }
        else if (is_delete)
        {
            if ((S32)line_str.size() > min_col)
            {
                line_str.erase(min_col, 1);
            }
        }
        else if (!insert_str.empty())
        {
            const S32 ins_col = llmin(min_col, (S32)line_str.size());
            line_str.insert(ins_col, insert_str);
        }

        new_block.append(line_str);
        if (!has_nl)
        {
            break;
        }
        new_block.push_back(L'\n');
        pos = nl + 1;
        ++line_offset;
    }

    mSelectionStart = block_start;
    mSelectionEnd = block_end;
    if (block_start == block_end)
    {
        setCursorPos(block_start);
    }
    LLTextEditor::insertText(new_block);

    mBoxStartLine = min_line;
    mBoxEndLine = max_line;
    mBoxStartCol = new_col;
    mBoxEndCol = new_col;
    if (use_per_line_cols)
    {
        mBoxPerLineCols = std::move(next_per_line_cols);
    }
    else
    {
        mBoxPerLineCols.clear();
    }
    mHasBoxSelection = true;
    mCursorBlinkTimer.reset();
}

namespace
{
    const char* const SCRIPT_THEME_COLOR_KEYS[] = {
        "ScriptBackground",
        "ScriptText",
        "ScriptCursorColor",
        "ScriptSelectedColor",
        "SyntaxLslComment",
        "SyntaxLslStringLiteral",
        "SyntaxLslFunction",
        "SyntaxLslEvent",
        "SyntaxLslControlFlow",
        "SyntaxLslDataType",
        "SyntaxLslConstant",
        "SyntaxLslIntegerConstant",
        "SyntaxLslFloatConstant",
        "SyntaxLslStringConstant",
        "SyntaxLslCompoundConstant",
        "SyntaxLslSection",
        "SyntaxLslPreprocessor",
        "SyntaxLslDeprecated",
        "SyntaxLslGodMode"
    };

    LLColor4 hexToColor4(U32 rgb)
    {
        return LLColor4(((rgb >> 16) & 0xFF) / 255.f,
                        ((rgb >> 8) & 0xFF) / 255.f,
                        (rgb & 0xFF) / 255.f,
                        1.f);
    }
}

void LLScriptEditor::refreshThemeColors()
{
    mDefaultColor = LLUIColorTable::instance().getColor("ScriptText");
    mFgColor = mDefaultColor;
    mWriteableBgColor = LLUIColorTable::instance().getColor("ScriptBackground");
    mReadOnlyBgColor = mWriteableBgColor;
    mCursorColor = LLUIColorTable::instance().getColor("ScriptCursorColor");
}

SSTScriptThemeMgr& SSTScriptThemeMgr::instance()
{
    static SSTScriptThemeMgr sInstance;
    return sInstance;
}

std::string SSTScriptThemeMgr::getThemesDir() const
{
    return gDirUtilp->getExpandedFilename(LL_PATH_USER_SETTINGS, "script_themes");
}

std::string SSTScriptThemeMgr::sanitizeFileName(const std::string& name)
{
    std::string out;
    out.reserve(name.size());
    for (char c : name)
    {
        if (std::isalnum((unsigned char)c) || c == ' ' || c == '-' || c == '_')
        {
            out.push_back(c);
        }
        else
        {
            out.push_back('_');
        }
    }
    LLStringUtil::trim(out);
    if (out.empty())
    {
        out = "CustomTheme";
    }
    return out;
}

void SSTScriptThemeMgr::registerBuiltInThemes()
{
    // Capture current skin colors as "Default" before any override
    ColorMap default_map;
    for (const char* key : SCRIPT_THEME_COLOR_KEYS)
    {
        default_map[key] = LLUIColorTable::instance().getColor(key).get();
    }
    mThemes["Default"] = std::move(default_map);
    mBuiltInNames.insert("Default");

    ColorMap vscode_dark;
    vscode_dark["ScriptBackground"]          = hexToColor4(0x1E1E1E);
    vscode_dark["ScriptText"]                = hexToColor4(0xD4D4D4);
    vscode_dark["ScriptCursorColor"]         = hexToColor4(0xAEAFAD);
    vscode_dark["ScriptSelectedColor"]       = hexToColor4(0x264F78);
    vscode_dark["SyntaxLslComment"]          = hexToColor4(0x6A9955);
    vscode_dark["SyntaxLslStringLiteral"]    = hexToColor4(0xCE9178);
    vscode_dark["SyntaxLslFunction"]         = hexToColor4(0xDCDCAA);
    vscode_dark["SyntaxLslEvent"]            = hexToColor4(0xC586C0);
    vscode_dark["SyntaxLslControlFlow"]      = hexToColor4(0xC586C0);
    vscode_dark["SyntaxLslDataType"]         = hexToColor4(0x569CD6);
    vscode_dark["SyntaxLslConstant"]         = hexToColor4(0x4FC1FF);
    vscode_dark["SyntaxLslIntegerConstant"]  = hexToColor4(0xB5CEA8);
    vscode_dark["SyntaxLslFloatConstant"]    = hexToColor4(0xB5CEA8);
    vscode_dark["SyntaxLslStringConstant"]   = hexToColor4(0xCE9178);
    vscode_dark["SyntaxLslCompoundConstant"] = hexToColor4(0x4FC1FF);
    vscode_dark["SyntaxLslSection"]          = hexToColor4(0x569CD6);
    vscode_dark["SyntaxLslPreprocessor"]     = hexToColor4(0xC586C0);
    vscode_dark["SyntaxLslDeprecated"]       = hexToColor4(0xF44747);
    vscode_dark["SyntaxLslGodMode"]          = hexToColor4(0x4EC9B0);
    mThemes["VS Code Dark+"] = std::move(vscode_dark);
    mBuiltInNames.insert("VS Code Dark+");
}

void SSTScriptThemeMgr::loadCustomThemes()
{
    const std::string dir = getThemesDir();
    if (!gDirUtilp->fileExists(dir))
    {
        return;
    }

    LLDirIterator iter(dir, "*.xml");
    std::string filename;
    while (iter.next(filename))
    {
        const std::string full_path = gDirUtilp->add(dir, filename);
        llifstream file(full_path.c_str());
        if (!file.is_open())
        {
            continue;
        }
        LLSD data;
        LLSDSerialize::fromXML(data, file);
        file.close();
        if (!data.isMap() || !data.has("name") || !data["colors"].isMap())
        {
            continue;
        }
        const std::string theme_name = data["name"].asString();
        if (theme_name.empty() || isBuiltInTheme(theme_name))
        {
            continue;
        }

        ColorMap cmap = mThemes["Default"];
        const LLSD& colors_sd = data["colors"];
        for (const char* key : SCRIPT_THEME_COLOR_KEYS)
        {
            if (colors_sd.has(key) && colors_sd[key].isArray())
            {
                cmap[key] = LLColor4(colors_sd[key]);
            }
        }
        mThemes[theme_name] = std::move(cmap);
    }
}

void SSTScriptThemeMgr::ensureLoaded()
{
    if (mLoaded)
    {
        return;
    }
    mLoaded = true;
    registerBuiltInThemes();
    loadCustomThemes();

    const std::string saved_theme = gSavedSettings.getString("SSTScriptEditorTheme");
    if (!saved_theme.empty() && saved_theme != "Default" && mThemes.count(saved_theme))
    {
        const ColorMap& cmap = mThemes[saved_theme];
        for (const auto& kv : cmap)
        {
            LLUIColorTable::instance().setColor(kv.first, kv.second);
        }
    }
}

std::vector<std::string> SSTScriptThemeMgr::getThemeNames()
{
    ensureLoaded();
    std::vector<std::string> names;
    names.push_back("Default");
    names.push_back("VS Code Dark+");
    for (const auto& kv : mThemes)
    {
        if (!isBuiltInTheme(kv.first))
        {
            names.push_back(kv.first);
        }
    }
    return names;
}

std::string SSTScriptThemeMgr::getActiveThemeName() const
{
    const std::string active = gSavedSettings.getString("SSTScriptEditorTheme");
    return mThemes.count(active) ? active : "Default";
}

bool SSTScriptThemeMgr::isBuiltInTheme(const std::string& name) const
{
    return mBuiltInNames.count(name) > 0;
}

bool SSTScriptThemeMgr::applyTheme(const std::string& name)
{
    ensureLoaded();
    auto it = mThemes.find(name);
    if (it == mThemes.end())
    {
        return false;
    }

    for (const auto& kv : it->second)
    {
        LLUIColorTable::instance().setColor(kv.first, kv.second);
    }
    gSavedSettings.setString("SSTScriptEditorTheme", name);

    LLFloaterReg::const_instance_list_t floaters = LLFloaterReg::getFloaterList("preview_script");
    for (LLFloater* floater : floaters)
    {
        if (LLScriptEdContainer* cont = dynamic_cast<LLScriptEdContainer*>(floater))
        {
            cont->updateStyle();
        }
    }
    return true;
}

bool SSTScriptThemeMgr::saveCustomTheme(const std::string& name)
{
    ensureLoaded();
    std::string clean_name = name;
    LLStringUtil::trim(clean_name);
    if (clean_name.empty() || isBuiltInTheme(clean_name))
    {
        return false;
    }

    const std::string dir = getThemesDir();
    LLFile::mkdir(dir);

    ColorMap cmap;
    LLSD data = LLSD::emptyMap();
    data["name"] = clean_name;
    LLSD colors_sd = LLSD::emptyMap();
    for (const char* key : SCRIPT_THEME_COLOR_KEYS)
    {
        const LLColor4 col = LLUIColorTable::instance().getColor(key).get();
        cmap[key] = col;
        colors_sd[key] = col.getValue();
    }
    data["colors"] = colors_sd;

    const std::string path = gDirUtilp->add(dir, sanitizeFileName(clean_name) + ".xml");
    llofstream file(path.c_str());
    if (!file.is_open())
    {
        return false;
    }
    LLSDSerialize::toPrettyXML(data, file);
    file.close();

    mThemes[clean_name] = std::move(cmap);
    return applyTheme(clean_name);
}

bool SSTScriptThemeMgr::deleteCustomTheme(const std::string& name)
{
    ensureLoaded();
    if (isBuiltInTheme(name) || !mThemes.count(name))
    {
        return false;
    }

    const std::string path = gDirUtilp->add(getThemesDir(), sanitizeFileName(name) + ".xml");
    if (gDirUtilp->fileExists(path))
    {
        LLFile::remove(path);
    }
    mThemes.erase(name);

    const std::string active = getActiveThemeName();
    if (active == name)
    {
        applyTheme("Default");
    }
    else
    {
        applyTheme(active);
    }
    return true;
}
