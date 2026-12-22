// Reusable single-line text field control built on kit::Field, TextEditor, Surface and IMM32.
#pragma once

#include "ui/kit.h"
#include "ui/surface.h"
#include "ui/text_selection.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace atrium::kit {

struct TextFieldOptions {
    std::wstring placeholder;
    std::optional<Icon> leadingIcon = Icon::Search;
    bool clearable = true;
    bool centred = false;
    bool large = false;
    size_t maxLength = 200;
};

class TextField {
public:
    TextField(Surface& surface, UINT_PTR caretTimerId, TextFieldOptions options = {});
    ~TextField();
    TextField(const TextField&) = delete;
    TextField& operator=(const TextField&) = delete;

    std::function<void()> onChanged;

    void SetPlaceholder(std::wstring placeholder, bool invalidate = true);
    void SetOptions(const TextFieldOptions& options);
    void Reset(std::wstring_view text = {});
    void SetText(std::wstring_view text, bool pushUndo = false);
    void Clear();

    const std::wstring& Text() const { return editor_.Text(); }
    const std::wstring& Composition() const { return composition_; }
    std::wstring DisplayText() const;
    bool Empty() const { return editor_.Text().empty() && composition_.empty(); }

    void SetFocused(bool focused);
    bool Focused() const { return focused_; }
    bool Capturing() const { return selectingDrag_ || clearPressed_; }
    void ClearHover();

    bool Contains(POINT contentPx) const;
    bool ContainsDip(D2D1_POINT_2F pt) const;
    void Paint(Canvas& c, const Theme& t, D2D1_RECT_F rect, bool showCaret = true);
    void PlaceIme();

    // Owner forwards window messages (mouse positions in Surface content px).
    // Passive hover moves return false so the owner can update sibling hover states.
    bool HandleMessage(UINT msg, WPARAM w, LPARAM l, LRESULT& result);

private:
    enum class DragMode { Char, Word, All };

    D2D1_POINT_2F ToDip(POINT pt) const;
    float TextLeft() const;
    bool OnClear(D2D1_POINT_2F pt) const;
    size_t HitTestPosition(float dipX) const;

    void ResetBlink();
    void RestartCaretTimer();
    void KillCaretTimer();
    void CancelComposition();
    void NotifyAfterEdit(bool textChanged, bool visualChanged);

    bool OnMouseDown(POINT pt, bool forceDoubleClick);
    bool OnMouseMove(POINT pt);
    bool OnMouseUp(UINT msg, POINT pt);
    bool OnKeyDown(WPARAM key);
    bool OnChar(wchar_t ch);
    bool OnIme(UINT msg, WPARAM w, LPARAM l, LRESULT& result);

    bool CopySelection() const;
    bool CutSelection();
    bool PasteClipboard();

    Surface& surface_;
    UINT_PTR caretTimerId_ = 0;
    TextFieldOptions options_;
    TextEditor editor_;

    std::wstring composition_;
    wchar_t pendingHigh_ = 0;
    bool focused_ = false;
    double blinkStartMs_ = 0.0;
    bool timerRunning_ = false;

    D2D1_RECT_F rect_{};
    std::optional<D2D1_RECT_F> clearRect_;
    float scroll_ = 0.f;
    float origin_ = 0.f;
    float caretX_ = 0.f;
    uint64_t paintSeq_ = 0;

    bool hovered_ = false;
    bool clearHovered_ = false;
    bool clearPressed_ = false;
    bool selectingDrag_ = false;
    DragMode dragMode_ = DragMode::Char;
    CharRange anchorWord_{};
    ULONGLONG lastClickMs_ = 0;
    POINT lastClickPt_{};
    int clickCount_ = 0;

    kit::States states_;
};

bool CopyClipboardText(HWND hwnd, std::wstring_view text);
std::wstring ReadClipboardText(HWND hwnd);

} // namespace atrium::kit
