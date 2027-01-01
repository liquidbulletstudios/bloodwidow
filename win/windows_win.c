// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// The windows on the desktop, for picking one with a click.
#include <windows.h>
#include <dwmapi.h>
#include <wchar.h>
#include <stdint.h>

typedef struct { RECT *out; UINT room, n; HWND skip; } List;

// Whether somebody looking at the desktop would call this a window.
static BOOL counts(HWND w) {
    if (!IsWindowVisible(w) || IsIconic(w)) return FALSE;
    LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    // Clicks go through it: something laid over the screen, like a frame counter.
    if (ex & WS_EX_TRANSPARENT) return FALSE;
    if (ex & WS_EX_LAYERED) {
        BYTE alpha = 255; DWORD how = 0;
        if (GetLayeredWindowAttributes(w, NULL, &alpha, &how) && (how & LWA_ALPHA) && alpha == 0) return FALSE;
    }
    // On another virtual desktop, or an app that is only kept ready.
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) return FALSE;
    WCHAR name[32];
    if (GetClassNameW(w, name, 32) && (!wcscmp(name, L"Progman") || !wcscmp(name, L"WorkerW"))) return FALSE;
    return TRUE;
}

static BOOL CALLBACK one(HWND w, LPARAM p) {
    List *l = (List *)p;
    if (w == l->skip || !counts(w)) return TRUE;
    // Without the invisible border Windows keeps around a window for resizing it.
    RECT r;
    if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r)) && !GetWindowRect(w, &r)) return TRUE;
    if (r.right - r.left < 16 || r.bottom - r.top < 16) return TRUE;
    l->out[l->n++] = r;
    return l->n < l->room;
}

// Their places, the one in front first. Not `skip`.
UINT bloodwidow_windows(RECT *out, UINT room, HWND skip) {
    List l = { out, room, 0, skip };
    if (room) EnumWindows(one, (LPARAM)&l);
    return l.n;
}

// A window nobody can see or touch, over the given area, shown and cloaked like the capture window
// while it waits. A test that must not show a capture on the desktop uncloaks this one in its
// place, which takes Windows as long. 0 if Windows would not cloak it.
uint64_t bloodwidow_twin(int32_t x, int32_t y, int32_t w, int32_t h) {
    static ATOM made;
    HINSTANCE me = GetModuleHandleW(NULL);
    if (!made) {
        WNDCLASSW c = { .lpfnWndProc = DefWindowProcW, .hInstance = me, .lpszClassName = L"bloodwidow-twin" };
        made = RegisterClassW(&c);
        if (!made) return 0;
    }
    HWND t = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT,
        L"bloodwidow-twin", L"", WS_POPUP, x, y, w, h, NULL, NULL, me, NULL);
    if (!t) return 0;
    BOOL on = TRUE;
    DWORD cloaked = 0;
    if (FAILED(DwmSetWindowAttribute(t, DWMWA_CLOAK, &on, sizeof on)) || FAILED(DwmGetWindowAttribute(t, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) || !cloaked) {
        DestroyWindow(t);
        return 0;
    }
    // Under everything, so that it changes nothing for the windows it is measured next to.
    SetWindowPos(t, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return (uint64_t)(uintptr_t)t;
}

void bloodwidow_twin_drop(uint64_t t) { if (t) DestroyWindow((HWND)(uintptr_t)t); }

// Whether a shown window has nothing above it that can be seen and that it could get over. Windows
// keeps the Start menu and the like in layers of their own, above every program's windows; hidden
// and cloaked windows above it don't matter. Then it needn't be brought to the top, which for a
// window over all displays takes Windows half a millisecond.
uint32_t bloodwidow_on_top(uint64_t window) {
    typedef BOOL (WINAPI *BandOf)(HWND, DWORD *);
    static BandOf band_of;
    static int looked;
    HWND w = (HWND)(uintptr_t)window;
    if (!w || !IsWindowVisible(w)) return 0;
    if (!looked) {
        looked = 1;
        HMODULE user = GetModuleHandleW(L"user32.dll");
        if (user) band_of = (BandOf)(void *)GetProcAddress(user, "GetWindowBand");
    }
    DWORD mine = 0;
    BOOL known = band_of && band_of(w, &mine);
    int n = 0;
    for (HWND h = GetWindow(w, GW_HWNDPREV); h; h = GetWindow(h, GW_HWNDPREV)) {
        // Somebody is rearranging them: better to ask Windows.
        if (++n > 512) return 0;
        if (!IsWindowVisible(h)) continue;
        DWORD theirs = 0;
        if (known && band_of(h, &theirs) && theirs != mine) continue;
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked) continue;
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// The keys before a shortcut, while a game's picture is held back
// ---------------------------------------------------------------------------

// A thread of its own hears of the keyboard (raw input, no hook) and looks at nothing but Ctrl,
// Alt, Shift and the Windows key: when one of them goes down, the program is told which of them
// are held now. It only runs while a picture is held back.
static HANDLE keys_thread;
static DWORD keys_thread_id;
static HWND keys_host;
static UINT keys_message;
static unsigned keys_said;

static unsigned mods_now(void) {
    unsigned m = 0;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) m |= 1;
    if (GetAsyncKeyState(VK_MENU) & 0x8000) m |= 2;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) m |= 4;
    if ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) m |= 8;
    return m;
}

static unsigned mod_of(USHORT vk) {
    switch (vk) {
        case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return 1;
        case VK_MENU: case VK_LMENU: case VK_RMENU: return 2;
        case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return 4;
        case VK_LWIN: case VK_RWIN: return 8;
    }
    return 0;
}

static LRESULT CALLBACK keys_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_INPUT) {
        RAWINPUT in;
        UINT size = sizeof in;
        // Keys that programs make up come without a device and are left alone.
        if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &in, &size, sizeof(RAWINPUTHEADER)) != (UINT)-1 && in.header.dwType == RIM_TYPEKEYBOARD && in.header.hDevice) {
            unsigned bit = mod_of(in.data.keyboard.VKey);
            if (bit && (in.data.keyboard.Flags & RI_KEY_BREAK)) {
                keys_said = mods_now() & ~bit;
            } else if (bit) {
                unsigned held = mods_now() | bit;
                // Once for each press: a held key repeats.
                if (held != keys_said) {
                    keys_said = held;
                    PostMessageW(keys_host, keys_message, held, 0);
                }
            }
        }
    }
    return DefWindowProcW(w, m, wp, lp);
}

static DWORD WINAPI keys_main(LPVOID ready) {
    WNDCLASSW c = {0};
    c.lpfnWndProc = keys_proc;
    c.hInstance = GetModuleHandleW(NULL);
    c.lpszClassName = L"BloodWidowKeys";
    RegisterClassW(&c);
    HWND w = CreateWindowExW(0, c.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, c.hInstance, NULL);
    RAWINPUTDEVICE d = { 1, 6, RIDEV_INPUTSINK, w };
    BOOL ok = w && RegisterRawInputDevices(&d, 1, sizeof d);
    MSG m;
    PeekMessageW(&m, NULL, WM_USER, WM_USER, PM_NOREMOVE);
    SetEvent((HANDLE)ready);
    if (ok) {
        while (GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);
        d.dwFlags = RIDEV_REMOVE;
        d.hwndTarget = NULL;
        RegisterRawInputDevices(&d, 1, sizeof d);
    }
    if (w) DestroyWindow(w);
    return ok ? 0 : 1;
}

// Starts it: `message` goes to `host` with the held ones in its first number (1 Ctrl, 2 Alt,
// 4 Shift, 8 Windows). 1 when it runs.
uint32_t bloodwidow_keys_watch(uint64_t host, uint32_t message) {
    if (keys_thread) {
        if (WaitForSingleObject(keys_thread, 0) == WAIT_TIMEOUT) return 1;
        CloseHandle(keys_thread);
        keys_thread = NULL;
    }
    keys_host = (HWND)(uintptr_t)host;
    keys_message = message;
    keys_said = 0;
    HANDLE ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!ready) return 0;
    keys_thread = CreateThread(NULL, 64 * 1024, keys_main, ready, STACK_SIZE_PARAM_IS_A_RESERVATION, &keys_thread_id);
    if (keys_thread) WaitForSingleObject(ready, 2000);
    CloseHandle(ready);
    return keys_thread != NULL;
}

void bloodwidow_keys_leave(void) {
    if (!keys_thread) return;
    PostThreadMessageW(keys_thread_id, WM_QUIT, 0, 0);
    WaitForSingleObject(keys_thread, 2000);
    CloseHandle(keys_thread);
    keys_thread = NULL;
}
