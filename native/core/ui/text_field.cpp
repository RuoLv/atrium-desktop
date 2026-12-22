// Reusable single-line text field implementation: pointer/keyboard editing, clipboard, IME and painting.
#include "ui/text_field.h"

#include "clock.h"

#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace atrium::kit {

namespace {

bool InRect(const D2D1_RECT_F& r, D2D1_POINT_2F p)
{
    return r.right > r.left && r.bottom > r.top && p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom;
}

bool PlainCtrlHeld() { return (GetKeyState(VK_CONTROL) & 0x8000) != 0 && (GetKeyState(VK_MENU) & 0x8000) == 0; }

} // namespace

bool CopyClipboardText(HWND hwnd, std::wstring_view text)
{
    if (!OpenClipboard(hwnd))
        return false;
    bool copied = false;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* dst = GlobalLock(mem)) {
            if (!text.empty())
                std::memcpy(dst, text.data(), text.size() * sizeof(wchar_t));
            static_cast<wchar_t*>(dst)[text.size()] = L'\0';
            GlobalUnlock(mem);
            copied = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
            if (!copied)
                GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
    return copied;
}

std::wstring ReadClipboardText(HWND hwnd)
{
    std::wstring text;
    if (!OpenClipboard(hwnd))
        return text;
    if (HANDLE handle = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* ptr = static_cast<const wchar_t*>(GlobalLock(handle))) {
            text = ptr;
            GlobalUnlock(handle);
        }
    }
    CloseClipboard();
    return text;
}

TextField::TextField(Surface& surface, UINT_PTR caretTimerId, TextFieldOptions options)
    : surface_(surface),
      caretTimerId_(caretTimerId),
      options_(std::move(options)),
      editor_(options_.maxLength)
{
}

TextField::~TextField() { KillCaretTimer(); }

void TextField::SetPlaceholder(std::wstring placeholder, bool invalidate)
{
    if (placeholder == options_.placeholder)
        return;
    options_.placeholder = std::move(placeholder);
    if (invalidate)
        surface_.Invalidate();
}

void TextField::SetOptions(const TextFieldOptions& options)
{
    options_ = options;
    editor_.SetMaxLength(options_.maxLength);
    surface_.Invalidate();
}

void TextField::Reset(std::wstring_view text)
{
    CancelComposition();
    editor_.Reset(text);
    pendingHigh_ = 0;
    scroll_ = 0.f;
    origin_ = 0.f;
    caretX_ = 0.f;
    clearRect_.reset();
    hovered_ = false;
    clearHovered_ = false;
    clearPressed_ = false;
    selectingDrag_ = false;
    clickCount_ = 0;
    states_.Clear();
    if (focused_)
        ResetBlink();
}

void TextField::SetText(std::wstring_view text, bool pushUndo)
{
    CancelComposition();
    const bool changed = editor_.SetText(text, pushUndo);
    pendingHigh_ = 0;
    scroll_ = 0.f;
    if (changed)
        clearRect_.reset();
    if (focused_) {
        ResetBlink();
        const uint64_t before = paintSeq_;
        surface_.Invalidate();
        if (paintSeq_ != before)
            PlaceIme();
    } else if (changed) {
        surface_.Invalidate();
    }
}

void TextField::Clear()
{
    const bool hadComposition = !composition_.empty();
    CancelComposition();
    pendingHigh_ = 0;
    scroll_ = 0.f;
    clearPressed_ = false;
    clearHovered_ = false;
    const bool changed = editor_.Clear();
    ResetBlink();
    NotifyAfterEdit(changed, hadComposition);
}

std::wstring TextField::DisplayText() const
{
    if (composition_.empty())
        return editor_.Text();
    const TextSelection& sel = editor_.Selection();
    return editor_.Text().substr(0, sel.Start()) + composition_ + editor_.Text().substr(sel.End());
}

void TextField::SetFocused(bool focused)
{
    if (focused == focused_)
        return;
    focused_ = focused;
    if (focused_) {
        ResetBlink();
        const uint64_t before = paintSeq_;
        surface_.Invalidate();
        if (paintSeq_ != before || rect_.right > rect_.left)
            PlaceIme();
        return;
    }
    KillCaretTimer();
    CancelComposition();
    pendingHigh_ = 0;
    if (selectingDrag_ || clearPressed_) {
        selectingDrag_ = false;
        clearPressed_ = false;
        if (GetCapture() == surface_.Hwnd())
            ReleaseCapture();
    }
    surface_.Invalidate();
}

void TextField::ClearHover()
{
    if (!hovered_ && !clearHovered_)
        return;
    hovered_ = false;
    clearHovered_ = false;
    surface_.Invalidate();
}

D2D1_POINT_2F TextField::ToDip(POINT pt) const
{
    const float s = std::max(1.f, surface_.Scale());
    return D2D1::Point2F(static_cast<float>(pt.x) / s, static_cast<float>(pt.y) / s);
}

float TextField::TextLeft() const
{
    const float inset = options_.large ? design::kControlFieldIconInsetLarge : design::kControlFieldIconInset;
    if (!options_.leadingIcon)
        return rect_.left + inset;
    const float box = options_.large ? design::kIconMdBox : design::kIconSmBox;
    const float gap = options_.large ? design::kControlFieldTextGapLarge : design::kControlFieldTextGap;
    return rect_.left + inset + box + gap;
}

bool TextField::OnClear(D2D1_POINT_2F pt) const
{
    if (!clearRect_ || Empty())
        return false;
    return pt.x >= clearRect_->left - 4.f && pt.x < clearRect_->right + 4.f && pt.y >= clearRect_->top - 4.f && pt.y < clearRect_->bottom + 4.f;
}

bool TextField::Contains(POINT contentPx) const { return ContainsDip(ToDip(contentPx)); }

bool TextField::ContainsDip(D2D1_POINT_2F pt) const { return InRect(rect_, pt) || OnClear(pt); }

size_t TextField::HitTestPosition(float dipX) const
{
    if (editor_.Text().empty())
        return 0;
    Canvas metrics(surface_, nullptr, std::max(1.f, surface_.Scale()));
    const float textX = paintSeq_ > 0 ? origin_ : TextLeft();
    const float size = options_.large ? design::kTypeTitle : design::kTypeBody;
    const float h = std::max(1.f, rect_.bottom - rect_.top);
    const D2D1_RECT_F bounds = D2D1::RectF(textX, 0.f, textX + 100000.f, h);
    return metrics.TextPosition(editor_.Text(), bounds, size, DWRITE_FONT_WEIGHT_NORMAL, D2D1::Point2F(dipX, 0.f));
}

void TextField::ResetBlink()
{
    blinkStartMs_ = ClockMs();
    RestartCaretTimer();
}

void TextField::RestartCaretTimer()
{
    const HWND hwnd = surface_.Hwnd();
    if (!hwnd)
        return;
    const UINT blink = GetCaretBlinkTime();
    if (focused_ && blink != INFINITE) {
        SetTimer(hwnd, caretTimerId_, std::max(1u, blink), nullptr);
        timerRunning_ = true;
    } else {
        KillCaretTimer();
    }
}

void TextField::KillCaretTimer()
{
    if (!timerRunning_)
        return;
    timerRunning_ = false;
    const HWND hwnd = surface_.Hwnd();
    if (hwnd && IsWindow(hwnd))
        KillTimer(hwnd, caretTimerId_);
}

void TextField::CancelComposition()
{
    if (composition_.empty())
        return;
    composition_.clear();
    const HWND hwnd = surface_.Hwnd();
    if (hwnd && IsWindow(hwnd)) {
        if (HIMC imc = ImmGetContext(hwnd)) {
            ImmNotifyIME(imc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
            ImmReleaseContext(hwnd, imc);
        }
    }
}

void TextField::NotifyAfterEdit(bool textChanged, bool visualChanged)
{
    if (!textChanged && !visualChanged)
        return;
    const uint64_t before = paintSeq_;
    if (textChanged && onChanged)
        onChanged();
    if (paintSeq_ == before)
        surface_.Invalidate();
    if (focused_)
        PlaceIme();
}

void TextField::Paint(Canvas& c, const Theme& t, D2D1_RECT_F rect, bool showCaret)
{
    rect_ = rect;
    const UINT blink = GetCaretBlinkTime();
    const double elapsed = std::max(0.0, c.now - blinkStartMs_);
    const bool caretOn = focused_ && showCaret && (blink == INFINITE || (static_cast<ULONGLONG>(elapsed) / std::max(1u, blink)) % 2 == 0);
    const kit::State fieldState = states_.Of(c, L"field", hovered_, false);
    const kit::State clearState = states_.Of(c, L"clear", clearHovered_, clearPressed_);

    kit::FieldText ft;
    ft.text = editor_.Text();
    ft.composition = composition_;
    ft.placeholder = options_.placeholder;
    ft.focused = focused_;
    ft.caretOn = caretOn;
    ft.search = options_.leadingIcon == Icon::Search;
    ft.centred = options_.centred;
    ft.selection = &editor_.Selection();
    ft.scroll = scroll_;
    ft.icon = options_.leadingIcon;
    ft.clearButton = options_.clearable;

    const kit::FieldParts parts = kit::Field(c, t, rect_, ft, options_.large, fieldState, clearState);
    scroll_ = parts.scroll;
    origin_ = parts.origin;
    caretX_ = parts.caretX;
    clearRect_ = parts.clear;
    if (!clearRect_) {
        clearHovered_ = false;
        clearPressed_ = false;
    }
    ++paintSeq_;
}

void TextField::PlaceIme()
{
    if (!focused_ || rect_.right <= rect_.left)
        return;
    const HWND hwnd = surface_.Hwnd();
    if (!hwnd)
        return;
    if (HIMC imc = ImmGetContext(hwnd)) {
        RECT win{};
        GetWindowRect(hwnd, &win);
        const RECT content = surface_.Rect();
        const float s = std::max(1.f, surface_.Scale());
        const float x = caretX_ > 0.f ? caretX_ : (options_.centred ? (rect_.left + rect_.right) * 0.5f : TextLeft());
        const float y = options_.large ? (rect_.bottom - 8.f) : (rect_.bottom + 4.f);
        const POINT pos{content.left - win.left + std::lround(x * s), content.top - win.top + std::lround(y * s)};
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = pos;
        ImmSetCompositionWindow(imc, &cf);
        CANDIDATEFORM cand{0, CFS_CANDIDATEPOS, pos, {}};
        ImmSetCandidateWindow(imc, &cand);
        ImmReleaseContext(hwnd, imc);
    }
}

bool TextField::HandleMessage(UINT msg, WPARAM w, LPARAM l, LRESULT& result)
{
    const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    switch (msg) {
    case WM_TIMER:
        if (w == caretTimerId_ && focused_) {
            surface_.Invalidate();
            result = 0;
            return true;
        }
        return false;
    case WM_MOUSEMOVE:
        if (OnMouseMove(pt)) {
            result = 0;
            return true;
        }
        return false;
    case WM_MOUSELEAVE:
        if (!selectingDrag_ && !clearPressed_)
            ClearHover();
        return false;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
        if (OnMouseDown(pt, msg == WM_LBUTTONDBLCLK)) {
            result = 0;
            return true;
        }
        return false;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        if (OnMouseUp(msg, pt)) {
            result = 0;
            return true;
        }
        return false;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (OnKeyDown(w)) {
            result = 0;
            return true;
        }
        return false;
    case WM_CHAR:
        if (OnChar(static_cast<wchar_t>(w))) {
            result = 0;
            return true;
        }
        return false;
    case WM_IME_SETCONTEXT:
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
    case WM_IME_ENDCOMPOSITION: return OnIme(msg, w, l, result);
    default: return false;
    }
}

bool TextField::OnMouseDown(POINT pt, bool forceDoubleClick)
{
    const D2D1_POINT_2F p = ToDip(pt);
    if (OnClear(p)) {
        SetFocused(true);
        clearPressed_ = true;
        clearHovered_ = true;
        SetCapture(surface_.Hwnd());
        surface_.Invalidate();
        return true;
    }
    if (!ContainsDip(p))
        return false;

    SetFocused(true);
    CancelComposition();
    const size_t pos = HitTestPosition(p.x);
    const ULONGLONG now = GetTickCount64();
    const int dblX = std::max(2, GetSystemMetrics(SM_CXDOUBLECLK) / 2);
    const int dblY = std::max(2, GetSystemMetrics(SM_CYDOUBLECLK) / 2);
    const bool withinDbl =
        clickCount_ > 0 && (now - lastClickMs_) <= GetDoubleClickTime() && std::abs(pt.x - lastClickPt_.x) <= dblX && std::abs(pt.y - lastClickPt_.y) <= dblY;
    if (forceDoubleClick)
        clickCount_ = 2;
    else
        clickCount_ = withinDbl ? (clickCount_ >= 3 ? 1 : clickCount_ + 1) : 1;
    lastClickMs_ = now;
    lastClickPt_ = pt;

    if (clickCount_ == 1) {
        const bool extend = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        editor_.Select(extend ? editor_.Selection().anchor : pos, pos);
        dragMode_ = DragMode::Char;
    } else if (clickCount_ == 2) {
        editor_.SelectWordAt(pos, &anchorWord_);
        dragMode_ = DragMode::Word;
    } else {
        editor_.SelectAll();
        dragMode_ = DragMode::All;
    }
    selectingDrag_ = true;
    SetCapture(surface_.Hwnd());
    ResetBlink();
    surface_.Invalidate();
    PlaceIme();
    return true;
}

bool TextField::OnMouseMove(POINT pt)
{
    const D2D1_POINT_2F p = ToDip(pt);
    if (clearPressed_) {
        const bool over = OnClear(p);
        if (over != clearHovered_) {
            clearHovered_ = over;
            surface_.Invalidate();
        }
        return true;
    }
    if (selectingDrag_) {
        const size_t pos = HitTestPosition(p.x);
        bool changed = false;
        if (dragMode_ == DragMode::Char)
            changed = editor_.Select(editor_.Selection().anchor, pos);
        else if (dragMode_ == DragMode::Word)
            changed = editor_.ExtendWordDrag(anchorWord_, pos);
        if (changed) {
            ResetBlink();
            surface_.Invalidate();
            PlaceIme();
        }
        return true;
    }
    const bool over = ContainsDip(p);
    const bool clr = over && OnClear(p);
    if (over != hovered_ || clr != clearHovered_) {
        hovered_ = over;
        clearHovered_ = clr;
        surface_.Invalidate();
    }
    return false;
}

bool TextField::OnMouseUp(UINT msg, POINT pt)
{
    if (clearPressed_) {
        const bool wasPressed = clearPressed_;
        clearPressed_ = false;
        if (msg == WM_LBUTTONUP && GetCapture() == surface_.Hwnd())
            ReleaseCapture();
        const bool over = msg == WM_LBUTTONUP && OnClear(ToDip(pt));
        if (wasPressed && over)
            Clear();
        else
            surface_.Invalidate();
        return true;
    }
    if (selectingDrag_) {
        selectingDrag_ = false;
        if (msg == WM_LBUTTONUP && GetCapture() == surface_.Hwnd())
            ReleaseCapture();
        surface_.Invalidate();
        return true;
    }
    return false;
}

bool TextField::OnKeyDown(WPARAM key)
{
    if (!focused_ || (GetKeyState(VK_MENU) & 0x8000) != 0)
        return false;
    const bool ctrl = PlainCtrlHeld();
    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

    bool navChanged = false;
    bool handledNav = false;
    bool textChanged = false;
    bool handledEdit = false;

    switch (key) {
    case VK_LEFT:
        navChanged = editor_.MoveLeft(ctrl, shift);
        handledNav = true;
        break;
    case VK_RIGHT:
        navChanged = editor_.MoveRight(ctrl, shift);
        handledNav = true;
        break;
    case VK_HOME:
        navChanged = editor_.MoveHome(shift);
        handledNav = true;
        break;
    case VK_END:
        navChanged = editor_.MoveEnd(shift);
        handledNav = true;
        break;
    case 'A':
        if (!ctrl || shift)
            return false;
        navChanged = editor_.SelectAll();
        handledNav = true;
        break;
    case 'C':
        if (!ctrl || shift)
            return false;
        CopySelection();
        return true;
    case 'X':
        if (!ctrl || shift)
            return false;
        textChanged = CutSelection();
        handledEdit = true;
        break;
    case 'V':
        if (!ctrl || shift)
            return false;
        PasteClipboard();
        return true;
    case 'Z':
        if (!ctrl)
            return false;
        textChanged = shift ? editor_.Redo() : editor_.Undo();
        handledEdit = true;
        break;
    case 'Y':
        if (!ctrl || shift)
            return false;
        textChanged = editor_.Redo();
        handledEdit = true;
        break;
    case VK_BACK:
        textChanged = editor_.DeleteBackward(ctrl);
        handledEdit = true;
        break;
    case VK_DELETE:
        textChanged = editor_.DeleteForward(ctrl);
        handledEdit = true;
        break;
    default: return false;
    }

    if (handledNav) {
        ResetBlink();
        if (navChanged) {
            surface_.Invalidate();
            PlaceIme();
        }
        return true;
    }
    if (handledEdit) {
        ResetBlink();
        NotifyAfterEdit(textChanged, textChanged);
        return true;
    }
    return false;
}

bool TextField::OnChar(wchar_t ch)
{
    if (!focused_)
        return false;
    if (PlainCtrlHeld())
        return true;
    if (IS_HIGH_SURROGATE(ch)) {
        pendingHigh_ = ch;
        return true;
    }
    const wchar_t high = std::exchange(pendingHigh_, wchar_t{});
    const TextSelection prevSel = editor_.Selection();
    bool textChanged = false;
    if (IS_LOW_SURROGATE(ch)) {
        if (high) {
            const wchar_t pair[2]{high, ch};
            textChanged = editor_.ReplaceSelection(std::wstring_view(pair, 2), true);
        }
    } else if (ch >= 32 && ch != 127) {
        textChanged = editor_.InsertChar(ch);
    } else {
        return true;
    }
    const bool selChanged = editor_.Selection().anchor != prevSel.anchor || editor_.Selection().caret != prevSel.caret;
    if (textChanged || selChanged) {
        ResetBlink();
        NotifyAfterEdit(textChanged, selChanged);
    }
    return true;
}

bool TextField::OnIme(UINT msg, WPARAM w, LPARAM l, LRESULT& result)
{
    const HWND hwnd = surface_.Hwnd();
    if (msg == WM_IME_SETCONTEXT) {
        result = DefWindowProcW(hwnd, msg, w, l & ~LPARAM(ISC_SHOWUICOMPOSITIONWINDOW));
        return true;
    }
    if (!focused_)
        return false;
    switch (msg) {
    case WM_IME_STARTCOMPOSITION:
        PlaceIme();
        result = 0;
        return true;
    case WM_IME_COMPOSITION:
        if (l & GCS_COMPSTR) {
            if (HIMC imc = ImmGetContext(hwnd)) {
                const LONG bytes = ImmGetCompositionStringW(imc, GCS_COMPSTR, nullptr, 0);
                composition_.assign(bytes > 0 ? static_cast<size_t>(bytes) / sizeof(wchar_t) : 0, L'\0');
                if (bytes > 0) {
                    const LONG got = ImmGetCompositionStringW(imc, GCS_COMPSTR, composition_.data(), static_cast<DWORD>(bytes));
                    composition_.resize(got > 0 ? static_cast<size_t>(got) / sizeof(wchar_t) : 0);
                }
                ImmReleaseContext(hwnd, imc);
            }
        } else if (l == 0 || (l & GCS_RESULTSTR)) {
            composition_.clear();
        }
        surface_.Invalidate();
        PlaceIme();
        if (l & GCS_RESULTSTR)
            return false; // DefWindowProcW posts WM_CHAR for the committed text
        result = 0;
        return true;
    case WM_IME_ENDCOMPOSITION:
        composition_.clear();
        surface_.Invalidate();
        PlaceIme();
        result = 0;
        return true;
    default: return false;
    }
}

bool TextField::CopySelection() const
{
    const TextSelection& sel = editor_.Selection();
    if (sel.Empty())
        return false;
    const size_t first = sel.Start(), last = sel.End();
    return CopyClipboardText(surface_.Hwnd(), std::wstring_view(editor_.Text()).substr(first, last - first));
}

bool TextField::CutSelection()
{
    if (!CopySelection())
        return false;
    return editor_.ReplaceSelection({}, false);
}

bool TextField::PasteClipboard()
{
    const std::wstring text = SanitizeSingleLine(ReadClipboardText(surface_.Hwnd()));
    if (text.empty())
        return false;
    const TextSelection prevSel = editor_.Selection();
    const bool textChanged = editor_.ReplaceSelection(text, false);
    const bool selChanged = editor_.Selection().anchor != prevSel.anchor || editor_.Selection().caret != prevSel.caret;
    if (textChanged || selChanged) {
        ResetBlink();
        NotifyAfterEdit(textChanged, selChanged);
    }
    return true;
}

} // namespace atrium::kit
