// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// Work done beside a capture, on a thread that waits for it: the window is uncloaked while the
// pictures are put in. Windows takes a sixth of a millisecond over that, and a waiting thread
// starts on it about ten microseconds after it is called. Until then it sleeps and costs nothing.
#include <windows.h>
#include <dwmapi.h>
#include <stdint.h>

static HANDLE beside_thread, beside_go, beside_done;
static HWND beside_window;
static int beside_busy;
static HRESULT beside_result = E_FAIL;

static void beside_do(void) {
    if (!beside_window) return;
    BOOL no = FALSE;
    beside_result = DwmSetWindowAttribute(beside_window, DWMWA_CLOAK, &no, sizeof no);
}

static DWORD WINAPI beside_main(LPVOID p) {
    (void)p;
    for (;;) {
        WaitForSingleObject(beside_go, INFINITE);
        beside_do();
        SetEvent(beside_done);
    }
}

static void beside_wait(void) {
    if (!beside_busy) return;
    WaitForSingleObject(beside_done, INFINITE);
    beside_busy = 0;
}

static void beside_start(HWND window) {
    beside_wait();
    if (!beside_thread) {
        if (!beside_go) beside_go = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!beside_done) beside_done = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (beside_go && beside_done) beside_thread = CreateThread(NULL, 64 * 1024, beside_main, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    }
    beside_window = window;
    beside_result = E_FAIL;
    // Without a thread it is done here and now.
    if (!beside_thread) { beside_do(); return; }
    beside_busy = 1;
    SetEvent(beside_go);
}

// Has the thread there and awake once, so that a capture needn't make it.
void bloodwidow_beside_ready(void) {
    if (beside_thread) return;
    beside_start(NULL);
    beside_wait();
}

void bloodwidow_beside_uncloak(uint64_t window) { beside_start((HWND)(uintptr_t)window); }

// Waits for it. 1 when the window can be seen.
uint32_t bloodwidow_beside_uncloaked(void) {
    beside_wait();
    return beside_window && SUCCEEDED(beside_result);
}
