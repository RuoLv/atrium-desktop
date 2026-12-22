// Pure single-line text editing tests: selection, word boundaries, deletion, sanitization and undo/redo.
#include "ui/text_selection.h"

#include <gtest/gtest.h>

TEST(TextSelectionTest, ReplaceAndDeleteInMiddle)
{
    std::wstring text = L"ab\U0001F50Ecd";
    atrium::TextSelection selection{2, 2};
    selection.Step(text, true, true);
    EXPECT_EQ(selection.End(), 4u);
    selection.Replace(text, L"中", 200);
    EXPECT_EQ(text, L"ab中cd");
    EXPECT_EQ(selection.caret, 3u);
    selection.Step(text, false, true);
    selection.Replace(text, {}, 200);
    EXPECT_EQ(text, L"abcd");
    selection.Replace(text, L"X\U0001F50E", 6);
    EXPECT_EQ(text, L"abXcd");
}

TEST(TextSelectionTest, ArrowCollapsesSelection)
{
    const std::wstring text = L"\U0001F50Eabc";
    atrium::TextSelection selection{5, 0};
    selection.Step(text, true, false);
    EXPECT_EQ(selection.Start(), 5u);
    selection.MoveTo(2);
    selection.Step(text, false, false);
    EXPECT_EQ(selection.caret, 0u);
}

TEST(TextSelectionTest, WordBoundariesAsciiAndPunctuation)
{
    const std::wstring_view text = L"  hello, world_2! foo.bar  ";
    EXPECT_EQ(atrium::WordRight(text, 0), 2u);
    EXPECT_EQ(atrium::WordRight(text, 2), 7u);
    EXPECT_EQ(atrium::WordRight(text, 7), 9u);
    EXPECT_EQ(atrium::WordRight(text, 9), 16u);
    EXPECT_EQ(atrium::WordRight(text, 16), 18u);
    EXPECT_EQ(atrium::WordRight(text, 18), 21u);
    EXPECT_EQ(atrium::WordRight(text, 21), 22u);
    EXPECT_EQ(atrium::WordRight(text, 22), text.size());

    EXPECT_EQ(atrium::WordLeft(text, text.size()), 22u);
    EXPECT_EQ(atrium::WordLeft(text, 22), 21u);
    EXPECT_EQ(atrium::WordLeft(text, 21), 18u);
    EXPECT_EQ(atrium::WordLeft(text, 18), 16u);
    EXPECT_EQ(atrium::WordLeft(text, 16), 9u);
    EXPECT_EQ(atrium::WordLeft(text, 9), 7u);
    EXPECT_EQ(atrium::WordLeft(text, 7), 2u);
    EXPECT_EQ(atrium::WordLeft(text, 2), 0u);
}

TEST(TextSelectionTest, WordBoundariesSurrogateSafeAndUnicode)
{
    const std::wstring_view text = L"你好 world \U0001F50E测";
    EXPECT_EQ(atrium::NextCodePoint(text, 9), 11u);
    EXPECT_EQ(atrium::PrevCodePoint(text, 11), 9u);
    EXPECT_EQ(atrium::WordRight(text, 0), 3u);
    EXPECT_EQ(atrium::WordRight(text, 3), 9u);
    EXPECT_EQ(atrium::WordRight(text, 9), 12u);
    EXPECT_EQ(atrium::WordLeft(text, 12), 9u);
    EXPECT_EQ(atrium::WordLeft(text, 9), 3u);
    EXPECT_EQ(atrium::WordLeft(text, 3), 0u);
}

TEST(TextSelectionTest, WordRangeAtDoubleClick)
{
    const atrium::CharRange emptyRange = atrium::WordRangeAt(L"", 0);
    EXPECT_EQ(emptyRange.start, 0u);
    EXPECT_EQ(emptyRange.end, 0u);

    const std::wstring_view text = L"foo_bar   baz.qux";
    EXPECT_EQ(atrium::WordRangeAt(text, 0).start, 0u);
    EXPECT_EQ(atrium::WordRangeAt(text, 0).end, 7u);
    // Trailing edge of word before whitespace still picks the word.
    EXPECT_EQ(atrium::WordRangeAt(text, 7).start, 0u);
    EXPECT_EQ(atrium::WordRangeAt(text, 7).end, 7u);
    // Middle of whitespace run picks whitespace.
    EXPECT_EQ(atrium::WordRangeAt(text, 8).start, 7u);
    EXPECT_EQ(atrium::WordRangeAt(text, 8).end, 10u);
    // End of string selects last word.
    EXPECT_EQ(atrium::WordRangeAt(text, text.size()).start, 14u);
    EXPECT_EQ(atrium::WordRangeAt(text, text.size()).end, 17u);
    // Punctuation dot selects itself.
    EXPECT_EQ(atrium::WordRangeAt(text, 13).start, 13u);
    EXPECT_EQ(atrium::WordRangeAt(text, 13).end, 14u);
}

TEST(TextSelectionTest, TextEditorDeletionAndNavigation)
{
    atrium::TextEditor ed(100);
    ed.Reset(L"alpha beta gamma");
    EXPECT_TRUE(ed.MoveLeft(true, false));
    EXPECT_EQ(ed.Selection().caret, 11u);
    EXPECT_TRUE(ed.DeleteBackward(true));
    EXPECT_EQ(ed.Text(), L"alpha gamma");
    EXPECT_EQ(ed.Selection().caret, 6u);
    EXPECT_TRUE(ed.DeleteForward(true));
    EXPECT_EQ(ed.Text(), L"alpha ");
    EXPECT_EQ(ed.Selection().caret, 6u);

    EXPECT_TRUE(ed.MoveHome(false));
    EXPECT_TRUE(ed.MoveRight(true, true));
    EXPECT_EQ(ed.Selection().Start(), 0u);
    EXPECT_EQ(ed.Selection().End(), 6u);
    EXPECT_TRUE(ed.DeleteForward(false));
    EXPECT_EQ(ed.Text(), L"");
    EXPECT_FALSE(ed.DeleteBackward(false));
    EXPECT_FALSE(ed.DeleteForward(true));
}

TEST(TextSelectionTest, TextEditorUndoRedoAndCoalescing)
{
    atrium::TextEditor ed(50);
    for (wchar_t ch : std::wstring_view(L"hello world"))
        EXPECT_TRUE(ed.InsertChar(ch));
    EXPECT_EQ(ed.Text(), L"hello world");

    // Word-level typing coalescing undoes "world", then "hello ".
    EXPECT_TRUE(ed.Undo());
    EXPECT_EQ(ed.Text(), L"hello ");
    EXPECT_TRUE(ed.Undo());
    EXPECT_EQ(ed.Text(), L"");
    EXPECT_FALSE(ed.Undo());

    EXPECT_TRUE(ed.Redo());
    EXPECT_EQ(ed.Text(), L"hello ");
    EXPECT_TRUE(ed.Redo());
    EXPECT_EQ(ed.Text(), L"hello world");
    EXPECT_FALSE(ed.Redo());

    // Moving caret breaks coalescing; new edit clears redo stack.
    EXPECT_TRUE(ed.MoveLeft(false, false));
    EXPECT_TRUE(ed.InsertChar(L'X'));
    EXPECT_EQ(ed.Text(), L"hello worlXd");
    EXPECT_TRUE(ed.Undo());
    EXPECT_EQ(ed.Text(), L"hello world");
    EXPECT_EQ(ed.Selection().caret, 10u);

    // Clear is undoable; Reset discards history.
    EXPECT_TRUE(ed.Clear());
    EXPECT_EQ(ed.Text(), L"");
    EXPECT_TRUE(ed.Undo());
    EXPECT_EQ(ed.Text(), L"hello world");
    EXPECT_TRUE(ed.SetText(L"world", true));
    EXPECT_EQ(ed.Text(), L"world");
    EXPECT_TRUE(ed.Undo());
    EXPECT_EQ(ed.Text(), L"hello world");
    ed.Reset(L"fresh");
    EXPECT_FALSE(ed.CanUndo());
    EXPECT_FALSE(ed.CanRedo());
}

TEST(TextSelectionTest, TextEditorWordDragSanitizeAndLimit)
{
    atrium::TextEditor ed(6);
    ed.Reset(L"aa bb cc");
    EXPECT_EQ(ed.Text(), L"aa bb ");
    EXPECT_FALSE(ed.InsertChar(L'z'));
    EXPECT_FALSE(ed.CanUndo());

    ed.SetMaxLength(32);
    ed.Reset(L"one two three");
    atrium::CharRange anchor{};
    EXPECT_TRUE(ed.SelectWordAt(5, &anchor));
    EXPECT_EQ(anchor.start, 4u);
    EXPECT_EQ(anchor.end, 7u);
    EXPECT_TRUE(ed.ExtendWordDrag(anchor, 10));
    EXPECT_EQ(ed.Selection().Start(), 4u);
    EXPECT_EQ(ed.Selection().End(), 13u);
    EXPECT_TRUE(ed.ExtendWordDrag(anchor, 1));
    EXPECT_EQ(ed.Selection().Start(), 0u);
    EXPECT_EQ(ed.Selection().End(), 7u);

    EXPECT_EQ(atrium::SanitizeSingleLine(L"first\tline\r\nsecond"), L"first line");
    EXPECT_EQ(atrium::SanitizeSingleLine(L"a\u0001b\u007Fc"), L"abc");
}
