// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// Turning the wheel over a place on the desktop, and the thin frame around an area that is being
// scrolled or recorded.
#include <windows.h>

void bloodwidow_pointer_to(int x, int y) { SetCursorPos(x, y); }

// Turns the wheel down by `notches` where the pointer is, or up when that is negative.
void bloodwidow_wheel(int notches) {
    INPUT in[16] = {0};
    int up = notches < 0;
    if (up) notches = -notches;
    if (notches > 16) notches = 16;
    for (int i = 0; i < notches; i++) {
        in[i].type = INPUT_MOUSE;
        in[i].mi.dwFlags = MOUSEEVENTF_WHEEL;
        in[i].mi.mouseData = (DWORD)(up ? WHEEL_DELTA : -WHEEL_DELTA);
    }
    if (notches) SendInput((UINT)notches, in, sizeof(INPUT));
}

static LRESULT CALLBACK ring_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_ERASEBKGND) {
        RECT r;
        HBRUSH b = CreateSolidBrush((COLORREF)GetWindowLongPtrW(w, GWLP_USERDATA));
        GetClientRect(w, &r);
        FillRect((HDC)wp, &r, b);
        DeleteObject(b);
        return 1;
    }
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    return DefWindowProcW(w, m, wp, lp);
}

// A frame `t` wide around the area, outside of it. Clicks go through it, and no picture of the screen
// has it. 0 when there can be none; DestroyWindow takes it away.
HWND bloodwidow_ring(int x, int y, int w, int h, int t, UINT colour) {
    static ATOM known = 0;
    HINSTANCE me = GetModuleHandleW(NULL);
    if (!known) {
        WNDCLASSW c = {.lpfnWndProc = ring_proc, .hInstance = me, .lpszClassName = L"BloodWidowRing"};
        known = RegisterClassW(&c);
        if (!known) return NULL;
    }
    HWND r = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"BloodWidowRing", L"", WS_POPUP, x - t, y - t, w + 2 * t, h + 2 * t, NULL, NULL, me, NULL);
    if (!r) return NULL;
    SetWindowLongPtrW(r, GWLP_USERDATA, (LONG_PTR)colour);
    SetLayeredWindowAttributes(r, 0, 255, LWA_ALPHA);
    SetWindowDisplayAffinity(r, WDA_EXCLUDEFROMCAPTURE);
    HRGN all = CreateRectRgn(0, 0, w + 2 * t, h + 2 * t), hole = CreateRectRgn(t, t, w + t, h + t);
    CombineRgn(all, all, hole, RGN_DIFF);
    DeleteObject(hole);
    SetWindowRgn(r, all, FALSE);
    ShowWindow(r, SW_SHOWNOACTIVATE);
    return r;
}
