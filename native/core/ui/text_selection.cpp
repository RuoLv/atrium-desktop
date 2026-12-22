// Pure UTF-16 single-line editing logic: surrogate-safe navigation, word boundaries and undo history.
#include "ui/text_selection.h"

#include <utility>

namespace atrium {

namespace {

enum class CharKind { Space, Word, Punct };

bool IsSurrogatePairAt(std::wstring_view text, size_t pos) { return pos + 1 < text.size() && IS_HIGH_SURROGATE(text[pos]) && IS_LOW_SURROGATE(text[pos + 1]); }

size_t SnapBoundary(std::wstring_view text, size_t pos)
{
    pos = std::min(pos, text.size());
    if (pos > 0 && pos < text.size() && IS_HIGH_SURROGATE(text[pos - 1]) && IS_LOW_SURROGATE(text[pos]))
        --pos;
    return pos;
}

CharKind ClassifyAt(std::wstring_view text, size_t pos)
{
    if (IsSurrogatePairAt(text, pos))
        return CharKind::Word;
    const wchar_t ch = text[pos];
    if (ch == L'_')
        return CharKind::Word;
    WORD type = 0;
    if (GetStringTypeW(CT_CTYPE1, &ch, 1, &type) == FALSE)
        return CharKind::Word;
    if ((type & (C1_SPACE | C1_BLANK | C1_CNTRL)) != 0)
        return CharKind::Space;
    if ((type & (C1_ALPHA | C1_DIGIT)) != 0)
        return CharKind::Word;
    return CharKind::Punct;
}

std::wstring TruncateToLimit(std::wstring_view value, size_t limit)
{
    size_t count = std::min(value.size(), limit);
    if (count > 0 && IS_HIGH_SURROGATE(value[count - 1]))
        --count;
    return std::wstring(value.substr(0, count));
}

} // namespace

size_t NextCodePoint(std::wstring_view text, size_t pos)
{
    pos = SnapBoundary(text, pos);
    if (pos >= text.size())
        return text.size();
    return IsSurrogatePairAt(text, pos) ? pos + 2 : pos + 1;
}

size_t PrevCodePoint(std::wstring_view text, size_t pos)
{
    pos = SnapBoundary(text, pos);
    if (pos == 0)
        return 0;
    return (pos >= 2 && IS_HIGH_SURROGATE(text[pos - 2]) && IS_LOW_SURROGATE(text[pos - 1])) ? pos - 2 : pos - 1;
}

void TextSelection::Clamp(std::wstring_view text)
{
    anchor = SnapBoundary(text, anchor);
    caret = SnapBoundary(text, caret);
}

void TextSelection::Step(std::wstring_view text, bool right, bool extend)
{
    if (!extend && caret != anchor) {
        MoveTo(right ? End() : Start());
        return;
    }
    MoveTo(right ? NextCodePoint(text, caret) : PrevCodePoint(text, caret), extend);
}

void TextSelection::Replace(std::wstring& text, std::wstring_view value, size_t limit)
{
    const size_t pos = Start(), length = End() - pos;
    const size_t remaining = limit > (text.size() - length) ? limit - (text.size() - length) : 0;
    size_t count = std::min(value.size(), remaining);
    if (count && IS_HIGH_SURROGATE(value[count - 1]))
        --count;
    text.replace(pos, length, value.substr(0, count));
    MoveTo(pos + count);
}

size_t WordLeft(std::wstring_view text, size_t pos)
{
    pos = SnapBoundary(text, pos);
    while (pos > 0) {
        const size_t prev = PrevCodePoint(text, pos);
        if (ClassifyAt(text, prev) != CharKind::Space)
            break;
        pos = prev;
    }
    if (pos == 0)
        return 0;
    const CharKind kind = ClassifyAt(text, PrevCodePoint(text, pos));
    while (pos > 0) {
        const size_t prev = PrevCodePoint(text, pos);
        if (ClassifyAt(text, prev) != kind)
            break;
        pos = prev;
    }
    return pos;
}

size_t WordRight(std::wstring_view text, size_t pos)
{
    pos = SnapBoundary(text, pos);
    if (pos >= text.size())
        return text.size();
    const CharKind kind = ClassifyAt(text, pos);
    if (kind != CharKind::Space) {
        while (pos < text.size() && ClassifyAt(text, pos) == kind)
            pos = NextCodePoint(text, pos);
    }
    while (pos < text.size() && ClassifyAt(text, pos) == CharKind::Space)
        pos = NextCodePoint(text, pos);
    return pos;
}

CharRange WordRangeAt(std::wstring_view text, size_t pos)
{
    if (text.empty())
        return {};
    pos = SnapBoundary(text, pos);
    size_t probe = 0;
    if (pos < text.size() && ClassifyAt(text, pos) != CharKind::Space) {
        probe = pos;
    } else if (pos > 0) {
        const size_t prev = PrevCodePoint(text, pos);
        if (ClassifyAt(text, prev) != CharKind::Space)
            probe = prev;
        else
            probe = pos < text.size() ? pos : prev;
    }
    const CharKind kind = ClassifyAt(text, probe);
    size_t start = probe;
    while (start > 0) {
        const size_t prev = PrevCodePoint(text, start);
        if (ClassifyAt(text, prev) != kind)
            break;
        start = prev;
    }
    size_t end = NextCodePoint(text, probe);
    while (end < text.size() && ClassifyAt(text, end) == kind)
        end = NextCodePoint(text, end);
    return {start, end};
}

std::wstring SanitizeSingleLine(std::wstring_view value)
{
    const size_t eol = value.find_first_of(L"\r\n");
    const std::wstring_view line = value.substr(0, eol);
    std::wstring out;
    out.reserve(line.size());
    for (const wchar_t ch : line) {
        if (ch == L'\t')
            out.push_back(L' ');
        else if (ch >= 32 && ch != 127)
            out.push_back(ch);
    }
    return out;
}

TextEditor::TextEditor(size_t maxLength) : maxLength_(maxLength) {}

void TextEditor::SetMaxLength(size_t maxLength)
{
    maxLength_ = maxLength;
    if (text_.size() > maxLength_) {
        text_ = TruncateToLimit(text_, maxLength_);
        selection_.Clamp(text_);
    }
}

void TextEditor::Reset(std::wstring_view text)
{
    text_ = TruncateToLimit(SanitizeSingleLine(text), maxLength_);
    selection_.MoveTo(text_.size());
    undo_.clear();
    redo_.clear();
}

bool TextEditor::SetText(std::wstring_view text, bool pushUndo)
{
    std::wstring next = TruncateToLimit(SanitizeSingleLine(text), maxLength_);
    if (next == text_) {
        selection_.MoveTo(text_.size());
        return false;
    }
    if (pushUndo) {
        RecordUndo(text_, selection_, UndoGroup::None, 0, false);
    } else {
        undo_.clear();
        redo_.clear();
    }
    text_ = std::move(next);
    selection_.MoveTo(text_.size());
    return true;
}

bool TextEditor::InsertChar(wchar_t ch)
{
    if (ch < 32 || ch == 127)
        return false;
    return ReplaceSelection(std::wstring_view(&ch, 1), true);
}

bool TextEditor::ReplaceSelection(std::wstring_view value, bool allowCoalesce)
{
    const std::wstring prevText = text_;
    const TextSelection prevSel = selection_;
    const bool wasEmpty = prevSel.Empty();
    selection_.Replace(text_, value, maxLength_);
    if (text_ == prevText)
        return false;
    const bool lastSpace = !value.empty() && ClassifyAt(value, PrevCodePoint(value, value.size())) == CharKind::Space;
    const UndoGroup group = (allowCoalesce && wasEmpty) ? UndoGroup::Insert : UndoGroup::None;
    RecordUndo(prevText, prevSel, group, selection_.caret, lastSpace);
    return true;
}

bool TextEditor::DeleteBackward(bool byWord)
{
    if (!selection_.Empty())
        return DeleteRange(selection_.Start(), selection_.End());
    const size_t pos = selection_.caret;
    const size_t target = byWord ? WordLeft(text_, pos) : PrevCodePoint(text_, pos);
    return DeleteRange(target, pos);
}

bool TextEditor::DeleteForward(bool byWord)
{
    if (!selection_.Empty())
        return DeleteRange(selection_.Start(), selection_.End());
    const size_t pos = selection_.caret;
    const size_t target = byWord ? WordRight(text_, pos) : NextCodePoint(text_, pos);
    return DeleteRange(pos, target);
}

bool TextEditor::Clear()
{
    if (text_.empty())
        return false;
    return DeleteRange(0, text_.size());
}

bool TextEditor::MoveLeft(bool byWord, bool extend)
{
    BreakUndoGroup();
    const TextSelection prev = selection_;
    if (byWord)
        selection_.MoveTo(WordLeft(text_, selection_.caret), extend);
    else
        selection_.Step(text_, false, extend);
    return selection_.anchor != prev.anchor || selection_.caret != prev.caret;
}

bool TextEditor::MoveRight(bool byWord, bool extend)
{
    BreakUndoGroup();
    const TextSelection prev = selection_;
    if (byWord)
        selection_.MoveTo(WordRight(text_, selection_.caret), extend);
    else
        selection_.Step(text_, true, extend);
    return selection_.anchor != prev.anchor || selection_.caret != prev.caret;
}

bool TextEditor::MoveHome(bool extend)
{
    BreakUndoGroup();
    const TextSelection prev = selection_;
    selection_.MoveTo(0, extend);
    return selection_.anchor != prev.anchor || selection_.caret != prev.caret;
}

bool TextEditor::MoveEnd(bool extend)
{
    BreakUndoGroup();
    const TextSelection prev = selection_;
    selection_.MoveTo(text_.size(), extend);
    return selection_.anchor != prev.anchor || selection_.caret != prev.caret;
}

bool TextEditor::SelectAll()
{
    BreakUndoGroup();
    const TextSelection prev = selection_;
    selection_ = {0, text_.size()};
    return selection_.anchor != prev.anchor || selection_.caret != prev.caret;
}

bool TextEditor::Select(size_t anchor, size_t caret)
{
    BreakUndoGroup();
    const TextSelection prev = selection_;
    selection_ = {anchor, caret};
    selection_.Clamp(text_);
    return selection_.anchor != prev.anchor || selection_.caret != prev.caret;
}

bool TextEditor::SelectWordAt(size_t pos, CharRange* anchorWordOut)
{
    const CharRange word = WordRangeAt(text_, pos);
    if (anchorWordOut)
        *anchorWordOut = word;
    return Select(word.start, word.end);
}

bool TextEditor::ExtendWordDrag(CharRange anchorWord, size_t pos)
{
    const CharRange current = WordRangeAt(text_, pos);
    if (current.start < anchorWord.start)
        return Select(anchorWord.end, current.start);
    if (current.end > anchorWord.end)
        return Select(anchorWord.start, current.end);
    return Select(anchorWord.start, anchorWord.end);
}

bool TextEditor::Undo()
{
    if (undo_.empty())
        return false;
    UndoEntry entry = std::move(undo_.back());
    undo_.pop_back();
    redo_.push_back({std::move(text_), selection_, UndoGroup::None, 0, false});
    text_ = std::move(entry.text);
    selection_ = entry.selection;
    selection_.Clamp(text_);
    return true;
}

bool TextEditor::Redo()
{
    if (redo_.empty())
        return false;
    UndoEntry entry = std::move(redo_.back());
    redo_.pop_back();
    undo_.push_back({std::move(text_), selection_, UndoGroup::None, 0, false});
    text_ = std::move(entry.text);
    selection_ = entry.selection;
    selection_.Clamp(text_);
    return true;
}

void TextEditor::BreakUndoGroup()
{
    if (!undo_.empty())
        undo_.back().group = UndoGroup::None;
}

void TextEditor::RecordUndo(std::wstring prevText, TextSelection prevSelection, UndoGroup group, size_t insertTail, bool lastWasSpace)
{
    redo_.clear();
    if (group == UndoGroup::Insert && !undo_.empty() && undo_.back().group == UndoGroup::Insert && undo_.back().insertTail == prevSelection.caret &&
        (!undo_.back().lastWasSpace || lastWasSpace)) {
        undo_.back().insertTail = insertTail;
        undo_.back().lastWasSpace = lastWasSpace;
        return;
    }
    undo_.push_back({std::move(prevText), prevSelection, group, insertTail, lastWasSpace});
    if (undo_.size() > kMaxUndo)
        undo_.erase(undo_.begin());
}

bool TextEditor::DeleteRange(size_t start, size_t end)
{
    start = SnapBoundary(text_, start);
    end = SnapBoundary(text_, end);
    if (start >= end)
        return false;
    const std::wstring prevText = text_;
    const TextSelection prevSel = selection_;
    text_.erase(start, end - start);
    selection_.MoveTo(start);
    RecordUndo(prevText, prevSel, UndoGroup::None, 0, false);
    return true;
}

} // namespace atrium
