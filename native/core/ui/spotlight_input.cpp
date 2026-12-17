// Spotlight pointer, keyboard, clipboard and IME input.
#include "ui/spotlight.h"
#include "clock.h"

#include <imm.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace atrium {

// ---- Input ----

bool Spotlight::OnTimer(WPARAM id)
{
    if (id == kCaretTimer) {
        surface_.Invalidate();
        return true;
    }
    if (id == kQueryTimer) {
        KillTimer(surface_.Hwnd(), kQueryTimer);
        AskFiles();
        return true;
    }
    if (id == kCloseTimer) {
        Finish();
        return true;
    }
    if (id == kScrollFadeTimer) {
        KillTimer(surface_.Hwnd(), kScrollFadeTimer);
        surface_.Invalidate();
        return true;
    }
    return false;
}

void Spotlight::OnMouseMove(POINT pt)
{
    if (scrollDragging_) {
        DragScrollTo(float(pt.y) / surface_.Scale());
        return;
    }
    if (!tracking_) {
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, surface_.Hwnd(), 0};
        tracking_ = TrackMouseEvent(&tme) != FALSE;
    }
    const bool onBar = OnScrollbar(pt);
    if (onBar != scrollHover_) {
        scrollHover_ = onBar;
        if (onBar)
            NoteScrollActivity();
        surface_.Invalidate();
    }
    const int hdr = onBar ? -1 : HeaderActionAt(pt);
    if (hdr != headerActionHover_) {
        headerActionHover_ = hdr;
        surface_.Invalidate();
    }
    const int row = (onBar || hdr >= 0) ? -1 : RowAt(pt);
    const bool rev = row >= 0 && OnReveal(pt, row);
    if (row != hover_ || rev != revealHover_) {
        hover_ = row;
        revealHover_ = rev;
        surface_.Invalidate();
    }
    if (const int scope = ScopeAt(pt); scope != scopeHover_) {
        scopeHover_ = scope;
        surface_.Invalidate();
    }
    if (const bool clr = OnClear(pt); clr != clearHover_) {
        clearHover_ = clr;
        surface_.Invalidate();
    }
}

void Spotlight::OnMouseDown(POINT pt)
{
    if (OnClear(pt)) {
        ClearQuery();
        return;
    }
    if (const int scope = ScopeAt(pt); scope >= 0) {
        SetScope(Scope(scope + 1));
        return;
    }
    if (float(pt.y) < kFieldH * surface_.Scale()) {
        Canvas metrics(surface_, nullptr, surface_.Scale());
        const auto bounds = D2D1::RectF(textOrigin_, 0, textOrigin_ + 100000, kFieldH);
        const auto point = D2D1::Point2F(float(pt.x) / surface_.Scale(), 0);
        selection_.MoveTo(metrics.TextPosition(query_, bounds, design::kTypeTitle, DWRITE_FONT_WEIGHT_NORMAL, point), (GetKeyState(VK_SHIFT) & 0x8000) != 0);
        surface_.Invalidate();
        return;
    }
    if (OnScrollbar(pt)) {
        float trackTop = 0, trackBottom = 0, thumbTop = 0, thumbH = 0;
        if (ScrollbarThumbRect(trackTop, trackBottom, thumbTop, thumbH)) {
            const float y = float(pt.y) / surface_.Scale();
            scrollDragging_ = true;
            scrollHover_ = true;
            scrollDragOffset_ = (y >= thumbTop && y <= thumbTop + thumbH) ? (y - thumbTop) : (thumbH * 0.5f);
            SetCapture(surface_.Hwnd());
            DragScrollTo(y);
        }
        return;
    }
    if (const int hdr = HeaderActionAt(pt); hdr >= 0) {
        ToggleSection(rows_[size_t(hdr)].section);
        return;
    }
    if (const int row = RowAt(pt); row >= 0) {
        sel_ = row;
        OpenRow(row, (GetKeyState(VK_CONTROL) & 0x8000) != 0 || OnReveal(pt, row)); // the button at its end: where it is
    }
}

bool Spotlight::Message(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    switch (m) {
    case kOutsideClickMsg:
        OutsideMouseDown(pt);
        result = 0;
        return true;
    case kIconMsg:
        OnIconsReady();
        result = 0;
        return true;
    case kFilesMsg:
        if (Visible() && !closing_)
            OnFiles(uint32_t(w));
        result = 0;
        return true;
    case WM_TIMER: return OnTimer(w);
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE)
            Close();
        return false;
    case WM_MOUSEMOVE: OnMouseMove(pt); return true;
    case WM_MOUSELEAVE:
        tracking_ = false;
        if (scrollDragging_)
            return true;
        scopeHover_ = -1;
        revealHover_ = false;
        if (hover_ != -1 || headerActionHover_ != -1 || scrollHover_ || clearHover_) {
            hover_ = -1;
            headerActionHover_ = -1;
            scrollHover_ = false;
            clearHover_ = false;
            surface_.Invalidate();
        }
        return true;
    case WM_LBUTTONDOWN:
        OnMouseDown(pt);
        result = 0;
        return true;
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        if (scrollDragging_) {
            scrollDragging_ = false;
            if (m == WM_LBUTTONUP && GetCapture() == surface_.Hwnd())
                ReleaseCapture();
            NoteScrollActivity();
            surface_.Invalidate();
        }
        result = 0;
        return true;
    case WM_MOUSEWHEEL: {
        const float maxS = MaxScroll();
        if (maxS > 0.5f) {
            scrollTarget_ = std::clamp(scrollTarget_ - float(GET_WHEEL_DELTA_WPARAM(w)) / 120.f * kRowH * kScrollWheelRows, 0.f, maxS);
            NoteScrollActivity();
            surface_.Invalidate();
        }
        result = 0;
        return true;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (Key(w)) {
            result = 0;
            return true;
        }
        return false;
    case WM_CHAR:
        Type(wchar_t(w));
        result = 0;
        return true;
    default: return ImeMessage(m, w, l, result);
    }
}

bool Spotlight::EditKey(WPARAM key, bool ctrl)
{
    const bool extend = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    switch (key) {
    case VK_LEFT:
    case VK_RIGHT: selection_.Step(query_, key == VK_RIGHT, extend); break;
    case VK_HOME: selection_.MoveTo(0, extend); break;
    case VK_END: selection_.MoveTo(query_.size(), extend); break;
    case VK_DELETE: DeleteText(true); return true;
    case 'A':
        if (!ctrl)
            return false;
        selection_ = {0, query_.size()};
        break;
    case 'C':
    case 'X': {
        if (!ctrl)
            return false;
        const auto first = selection_.Start(), last = selection_.End();
        if (first != last && CopyText(query_.substr(first, last - first)) && key == 'X')
            ReplaceSelection({});
        return true;
    }
    default: return false;
    }
    surface_.Invalidate();
    return true;
}

bool Spotlight::Key(WPARAM key)
{
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    switch (key) {
    case VK_ESCAPE:
        if (!query_.empty())
            ClearQuery();
        else
            Close();
        return true;
    case VK_DOWN: Move(1); return true;
    case VK_UP: Move(-1); return true;
    case VK_NEXT: Move(8); return true;
    case VK_PRIOR: Move(-8); return true;
    case VK_RETURN: OpenRow(sel_, ctrl); return true;
    case VK_TAB: // the next scope, round to all again (Shift: back)
        SetScope((GetKeyState(VK_SHIFT) & 0x8000) ? Scope((int(scope_) + 3) % 4) : Scope((int(scope_) + 1) % 4));
        return true;
    case '1':
    case '2':
    case '3':
        if (!ctrl)
            return false;
        SetScope(Scope(int(key - '0')));
        return true;
    case VK_BACK:
        if (ctrl)
            ClearQuery();
        return ctrl;
    case 'V':
        if (ctrl && OpenClipboard(surface_.Hwnd())) {
            std::wstring text;
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
                if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                    text = p;
                    GlobalUnlock(h);
                }
            CloseClipboard();
            text = text.substr(0, text.find_first_of(L"\r\n"));
            if (!text.empty())
                ReplaceSelection(text);
            return true;
        }
        return false;
    default: return EditKey(key, ctrl);
    }
}

void Spotlight::DeleteText(bool forward)
{
    if (selection_.anchor == selection_.caret)
        selection_.Step(query_, forward, true);
    if (selection_.anchor != selection_.caret)
        ReplaceSelection({});
}

void Spotlight::Type(wchar_t ch)
{
    if (IS_HIGH_SURROGATE(ch)) {
        pendingHigh_ = ch;
        return;
    }
    const wchar_t high = std::exchange(pendingHigh_, wchar_t{});
    if (ch == 8)
        DeleteText(false);
    else if (IS_LOW_SURROGATE(ch)) {
        if (high)
            ReplaceSelection(std::wstring{high, ch});
    } else if (ch >= 32 && ch != 127)
        ReplaceSelection(std::wstring_view(&ch, 1));
}

void Spotlight::OutsideMouseDown(POINT screen)
{
    if (!Visible() || closing_ || scrollDragging_)
        return;
    const POINT p = surface_.ScreenToContent(screen);
    const float s = surface_.Scale(), x = float(p.x) / s, y = float(p.y) / s;
    if (x >= 0 && y >= 0 && x < w_ && y < shownH_)
        return;
    previous_ = nullptr; // the press puts the focus where it landed
    Close();
}

void Spotlight::PlaceIme()
{
    const HWND hwnd = surface_.Hwnd();
    if (HIMC imc = ImmGetContext(hwnd)) {
        RECT win{};
        GetWindowRect(hwnd, &win);
        const RECT content = surface_.Rect();
        const float s = surface_.Scale();
        const float x = caretX_ > 0 ? caretX_ : kTextX;
        const POINT pos{content.left - win.left + LONG(x * s), content.top - win.top + LONG((kFieldH - 8) * s)};
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = pos;
        ImmSetCompositionWindow(imc, &cf);
        CANDIDATEFORM cand{0, CFS_CANDIDATEPOS, pos, {}};
        ImmSetCandidateWindow(imc, &cand);
        ImmReleaseContext(hwnd, imc);
    }
}

bool Spotlight::ImeMessage(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    switch (m) {
    case WM_IME_SETCONTEXT: result = DefWindowProcW(surface_.Hwnd(), m, w, l & ~LPARAM(ISC_SHOWUICOMPOSITIONWINDOW)); return true;
    case WM_IME_STARTCOMPOSITION:
        PlaceIme();
        result = 0;
        return true;
    case WM_IME_COMPOSITION:
        if (l & GCS_COMPSTR) {
            if (HIMC imc = ImmGetContext(surface_.Hwnd())) {
                const LONG bytes = ImmGetCompositionStringW(imc, GCS_COMPSTR, nullptr, 0);
                composition_.assign(bytes > 0 ? size_t(bytes) / sizeof(wchar_t) : 0, L'\0');
                if (bytes > 0) {
                    const LONG got = ImmGetCompositionStringW(imc, GCS_COMPSTR, composition_.data(), DWORD(bytes));
                    composition_.resize(got > 0 ? size_t(got) / sizeof(wchar_t) : 0);
                }
                ImmReleaseContext(surface_.Hwnd(), imc);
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
        result = 0;
        return true;
    default: return false;
    }
}

} // namespace atrium
