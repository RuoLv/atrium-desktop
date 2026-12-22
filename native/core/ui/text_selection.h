// Movement, word boundaries, replacement and undo history in a single-line UTF-16 field.
// Positions are code unit offsets.
#pragma once

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace atrium {

struct CharRange {
    size_t start = 0, end = 0;
};

struct TextSelection {
    size_t anchor = 0, caret = 0;

    size_t Start() const { return std::min(anchor, caret); }
    size_t End() const { return std::max(anchor, caret); }
    bool Empty() const { return anchor == caret; }

    void MoveTo(size_t pos, bool extend = false)
    {
        caret = pos;
        if (!extend)
            anchor = caret;
    }

    void Clamp(std::wstring_view text);
    void Step(std::wstring_view text, bool right, bool extend);
    void Replace(std::wstring& text, std::wstring_view value, size_t limit);
};

size_t NextCodePoint(std::wstring_view text, size_t pos);
size_t PrevCodePoint(std::wstring_view text, size_t pos);
size_t WordLeft(std::wstring_view text, size_t pos);
size_t WordRight(std::wstring_view text, size_t pos);
CharRange WordRangeAt(std::wstring_view text, size_t pos);
std::wstring SanitizeSingleLine(std::wstring_view value);

class TextEditor {
public:
    explicit TextEditor(size_t maxLength = 200);

    void SetMaxLength(size_t maxLength);
    size_t MaxLength() const { return maxLength_; }

    const std::wstring& Text() const { return text_; }
    const TextSelection& Selection() const { return selection_; }
    bool CanUndo() const { return !undo_.empty(); }
    bool CanRedo() const { return !redo_.empty(); }

    void Reset(std::wstring_view text = {});
    bool SetText(std::wstring_view text, bool pushUndo = false);

    bool InsertChar(wchar_t ch);
    bool ReplaceSelection(std::wstring_view value, bool allowCoalesce = false);
    bool DeleteBackward(bool byWord);
    bool DeleteForward(bool byWord);
    bool Clear();

    bool MoveLeft(bool byWord, bool extend);
    bool MoveRight(bool byWord, bool extend);
    bool MoveHome(bool extend);
    bool MoveEnd(bool extend);
    bool SelectAll();
    bool Select(size_t anchor, size_t caret);
    bool SelectWordAt(size_t pos, CharRange* anchorWordOut = nullptr);
    bool ExtendWordDrag(CharRange anchorWord, size_t pos);

    bool Undo();
    bool Redo();

private:
    enum class UndoGroup { None, Insert };
    struct UndoEntry {
        std::wstring text;
        TextSelection selection;
        UndoGroup group = UndoGroup::None;
        size_t insertTail = 0;
        bool lastWasSpace = false;
    };

    static constexpr size_t kMaxUndo = 64;

    void BreakUndoGroup();
    void RecordUndo(std::wstring prevText, TextSelection prevSelection, UndoGroup group, size_t insertTail, bool lastWasSpace);
    bool DeleteRange(size_t start, size_t end);

    size_t maxLength_ = 200;
    std::wstring text_;
    TextSelection selection_;
    std::vector<UndoEntry> undo_;
    std::vector<UndoEntry> redo_;
};

} // namespace atrium
