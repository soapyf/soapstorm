/**
 * @file llscripteditor.h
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

#ifndef LL_SCRIPTEDITOR_H
#define LL_SCRIPTEDITOR_H

#include "lltexteditor.h"
#include "sstlsllivecheck.h" // <SS:LiveCheck/>
#include <cstddef>

class LLScriptEditor : public LLTextEditor
{
public:

    struct Params : public LLInitParam::Block<Params, LLTextEditor::Params>
    {
        Optional<bool>      show_line_numbers;
        Optional<bool> default_font_size;
        Params();
    };

    ~LLScriptEditor() override;

    // LLView override
    void    draw() override;
    bool    postBuild() override;
    bool    handleMouseDown(S32 x, S32 y, MASK mask) override;
    bool    handleDoubleClick(S32 x, S32 y, MASK mask) override;
    bool    handleMouseUp(S32 x, S32 y, MASK mask) override;
    bool    handleMiddleMouseDown(S32 x, S32 y, MASK mask) override;
    bool    handleMiddleMouseUp(S32 x, S32 y, MASK mask) override;
    bool    handleHover(S32 x, S32 y, MASK mask) override;
    bool    handleScrollWheel(S32 x, S32 y, S32 clicks) override;
    bool    handleUnicodeCharHere(llwchar uni_char) override;

    void    cut() override;
    bool    canCut() const override;
    void    copy() override;
    bool    canCopy() const override;
    void    paste() override;
    void    deselect() override;
    void    selectAll() override;

    // <FS> Improved Home-key behavior
    // LLTextBase override
    void    startOfLine() override;

    void    initKeywords(bool luau_language = false);
    void    loadKeywords();
    void    clearSegments();
    LLKeywords::keyword_iterator_t keywordsBegin();
    LLKeywords::keyword_iterator_t keywordsEnd();
    LLKeywords& getKeywords();
    bool    getIsLuauLanguage() { return mLuauLanguage; }
    void    setLuauLanguage(bool luau_language) { mLuauLanguage = luau_language; }
    U32     getKeywordsGeneration() const { return mKeywordsGeneration; }
    struct CompileError
    {
        S32         line;
        S32         col;
        std::string message;
    };

    void    setCompileErrors(const std::vector<CompileError>& errors);
    void    clearCompileErrors();
    // <SS:LiveCheck> the live check's findings and the text it checked
    // (drawn and hovered in sstscriptlivecheck.cpp)
    void    setLiveCheckFindings(const LLWString& checked_text, std::vector<SSTLiveCheck::Finding> findings);
    // </SS:LiveCheck>
    void    refreshThemeColors();
    void    applySyntaxSegments(const LLWString& text, const LLKeywords::segment_ops_t& ops);

    // <FS:Ansariel> FIRE-20818: User-selectable font and size for script editor
    //static std::string getScriptFontSize();
    //LLFontGL* getScriptFont();
    //void onFontSizeChange();
    // <FS:Ansariel>

    // <FS:Ansariel> Re-add legacy format support
    void    loadKeywords(const std::string& filename,
                         const std::vector<std::string>& funcs,
                         const std::vector<std::string>& tooltips,
                         const LLColor3& func_color);
    // </FS:Ansariel>

protected:
    friend class LLUICtrlFactory;
    friend class LLScriptEditorSyntaxWorker;
    LLScriptEditor(const Params& p);

private:
    enum class SyntaxApplyState
    {
        Idle,
        Building,
        Inserting
    };
    struct FoldRegion
    {
        S32  start_line;
        S32  end_line;
        bool collapsed;
    };
    struct BracePair
    {
        S32 open_pos;
        S32 close_pos;
    };

    struct AutocompleteItem
    {
        LLWString   label;
        LLWString   tooltip;
        LLColor4    color;
        LLKeywordToken::ETokenType type;
        bool        exact_prefix;
        bool        context_boost;
    };

    enum class ListRuleFamily
    {
        None,
        PrimSet,
        PrimGet,
        Particles,
        Camera,
        Http,
        GltfOverride,
        ObjectDetails,
        ParcelDetails
    };

    struct ListRuleContext
    {
        ListRuleFamily family = ListRuleFamily::None;
        std::string fn_name;
        std::string rule_name;
        std::vector<const char*> params;
        S32 arg_idx = 0;
        std::string first_rule_arg;
    };

    struct UserSymbol
    {
        LLWString name;
        LLWString type_name;
        LLWString tooltip;
        S32       decl_pos = 0;
        S32       scope_start = 0;
        S32       scope_end = S32_MAX;
        bool      is_function = false;
    };

    void    drawLineNumbers();
    void    drawCurrentLineHighlight();
    void    drawBracketAndOccurrenceHighlights();
    void    drawCompileErrors();
    void    drawIndentGuides();
    void    drawFoldPlaceholders();
    void    drawParameterHint();
    void    drawAutocompletePopup();
    void    drawMinimap();
    void    updateAutocomplete();
    void    dismissAutocomplete();
    bool    acceptAutocomplete();
    bool    resolveListRuleContext(S32 cursor,
                                   S32 active_bracket_pos,
                                   const std::string& fn_utf8,
                                   ListRuleContext& out_ctx) const;
    void    updateFoldRegions();
    void    updateUserSymbols();
    void    rebuildHiddenLines();
    bool    toggleFoldAtLine(S32 doc_line_num);
    bool    unfoldContainingPos(S32 doc_pos);
    S32     getFoldRegionIndex(S32 start_line) const;
    S32     getFoldLineAtPos(S32 x, S32 y) const;
    S32     getLogicalLineFromDocIndex(S32 doc_pos) const;
    LLRect  getFoldPillRect(S32 visible_line_idx) const;
    bool    isDocLineHidden(S32 doc_line_num) const override;
    S32     getExtraBottomPadding() const override;
    void    applyBracketColorization(segment_vec_t& seg_list,
                                     const LLWString& text,
                                     const LLKeywords::segment_ops_t& ops,
                                     LLStyleConstSP base_style);
    void    applyUserSymbolColorization(segment_vec_t& seg_list,
                                        const LLWString& text,
                                        const LLKeywords::segment_ops_t& ops,
                                        LLStyleConstSP base_style);
    LLRect  getMinimapRect() const;
    void    scrollMinimapToY(S32 y);
    bool    getLineAndColFromLocalPos(S32 x, S32 y, S32& out_line, S32& out_col) const;
    S32     getLineLength(S32 line_idx) const;
    F32     getXForLineCol(S32 line_idx, S32 col) const;
    void    clearBoxSelection();
    void    replaceBoxSelection(const LLWString& insert_str, bool is_backspace, bool is_delete);
    void  drawCursor() override;
    void  updateSegments() override;
    void  drawSelectionBackground() override;
    void    ensureSyntaxWorker();
    void    queueSyntaxParse();
    void    queueSyntaxApply(LLWString text,
                             LLKeywords::segment_ops_t ops,
                             S32 text_generation,
                             U32 keywords_generation,
                             bool disable_highlight,
                             LLKeywords* keywords);
    void    processPendingSyntaxApply();
    void    resetPendingSyntaxApply();

    // <FS:Ansariel> Show keyword help on F1
    bool handleKeyHere(KEY key, MASK mask) override;

    // <SS:LiveCheck>
    void    drawLiveCheck();
    void    updateLiveCheckTooltip(S32 x, S32 y);
    bool    getLiveFindingSpan(const SSTLiveCheck::Finding& finding, S32& start, S32& end);
    std::vector<SSTLiveCheck::Finding> mLiveFindings;
    LLWString   mLiveCheckText;
    SSTLiveCheck::Delta mLiveCheckDelta;
    S32         mLiveCheckDeltaGeneration = -1;
    bool        mHasLiveCheckTooltip = false;
    // </SS:LiveCheck>

    LLKeywords  mKeywordsLua;
    LLKeywords  mKeywordsLSL;
    bool        mLuauLanguage;

    bool        mShowLineNumbers;
    bool        mShowMinimap;
    bool        mDraggingMinimap;
    bool        mBoxSelecting;
    bool        mHasBoxSelection;
    S32         mBoxStartLine;
    S32         mBoxStartCol;
    S32         mBoxEndLine;
    S32         mBoxEndCol;
    std::vector<S32> mBoxPerLineCols;
    std::vector<FoldRegion> mFoldRegions;
    std::vector<BracePair> mBracePairs;
    std::vector<bool> mHiddenDocLines;
    S32         mFoldTextGeneration;
    S32         mActiveGuideCursorPos;
    S32         mActiveGuideTextGen;
    S32         mActiveOpenLine;
    S32         mActiveCloseLine;
    S32         mActiveGuideCol;
    S32         mBracketCachePos;
    S32         mBracketCacheTextGen;
    S32         mBracketMatchPos;
    std::vector<UserSymbol> mUserSymbols;
    std::map<LLWString, bool> mUserSymbolIsFunc;
    S32         mUserSymbolsTextGeneration;
    bool        mUserSymbolsLuau;
    S32         mHoveredFoldLine;
    S32         mAutoClosePos;
    std::vector<CompileError> mCompileErrors;
    bool        mHasErrorTooltip;
    bool        mAutocompleteOpen;
    S32         mAutocompleteStartPos;
    S32         mAutocompleteSelectedIdx;
    S32         mAutocompleteScrollOffset;
    LLRect      mAutocompleteRect;
    std::vector<AutocompleteItem> mAutocompleteItems;
    bool mUseDefaultFontSize;
    U32         mKeywordsGeneration;
    S32         mLastQueuedTextGeneration;
    U32         mLastQueuedKeywordsGeneration;
    bool        mLastQueuedDisableHighlight;
    LLKeywords* mLastQueuedKeywords;
    class LLScriptEditorSyntaxWorker* mSyntaxWorker;
    SyntaxApplyState mSyntaxApplyState;
    LLWString   mPendingApplyText;
    LLKeywords::segment_ops_t mPendingApplyOps;
    segment_vec_t mPendingApplySegments;
    segment_set_t mPendingApplySegmentSet;
    size_t      mPendingApplyOpIndex;
    size_t      mPendingApplySegmentIndex;
    LLStyleConstSP mPendingApplyStyle;
    S32         mPendingApplyTextGeneration;
    U32         mPendingApplyKeywordsGeneration;
    bool        mPendingApplyDisableHighlight;
    LLKeywords* mPendingApplyKeywords;
};

class SSTScriptThemeMgr
{
public:
    static SSTScriptThemeMgr& instance();

    void ensureLoaded();
    std::vector<std::string> getThemeNames();
    std::string getActiveThemeName() const;
    bool isBuiltInTheme(const std::string& name) const;
    bool applyTheme(const std::string& name);
    bool saveCustomTheme(const std::string& name);
    bool deleteCustomTheme(const std::string& name);

private:
    SSTScriptThemeMgr() = default;
    using ColorMap = std::map<std::string, LLColor4>;

    void registerBuiltInThemes();
    void loadCustomThemes();
    std::string getThemesDir() const;
    static std::string sanitizeFileName(const std::string& name);

    bool mLoaded = false;
    std::map<std::string, ColorMap> mThemes;
    std::set<std::string> mBuiltInNames;
};

#endif // LL_SCRIPTEDITOR_H
