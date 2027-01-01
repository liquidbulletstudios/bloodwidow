// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// Fetches one small text file over HTTPS: the newest version's number. It runs in a process of its
// own that ends right after, and winhttp.dll is loaded by hand: the program itself never has it.
#include <windows.h>
#include <winhttp.h>
#include <stdint.h>

#define NAME(name) __typeof__(&name) p##name = (__typeof__(&name))(void *)GetProcAddress(dll, #name)

// `out` gets at most `room` bytes of what is at `host``path`. Gives how many, or -1. Without `secure`
// only this PC itself is asked (for tests).
int64_t bloodwidow_fetch(const WCHAR *host, UINT port, const WCHAR *path, UINT secure, uint8_t *out, uint64_t room) {
    int64_t got = -1;
    HINTERNET s = NULL, c = NULL, r = NULL;
    if (!secure && wcscmp(host, L"127.0.0.1")) return -1;
    HMODULE dll = LoadLibraryExW(L"winhttp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return -1;
    NAME(WinHttpOpen); NAME(WinHttpConnect); NAME(WinHttpOpenRequest); NAME(WinHttpSetTimeouts); NAME(WinHttpSetOption); NAME(WinHttpSendRequest);
    NAME(WinHttpReceiveResponse); NAME(WinHttpQueryHeaders); NAME(WinHttpReadData); NAME(WinHttpCloseHandle);
    if (!pWinHttpOpen || !pWinHttpConnect || !pWinHttpOpenRequest || !pWinHttpSetTimeouts || !pWinHttpSetOption || !pWinHttpSendRequest || !pWinHttpReceiveResponse || !pWinHttpQueryHeaders || !pWinHttpReadData || !pWinHttpCloseHandle) return -1;
    s = pWinHttpOpen(L"BloodWidow", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) goto done;
    pWinHttpSetTimeouts(s, 10000, 10000, 10000, 10000);
    c = pWinHttpConnect(s, host, (INTERNET_PORT)port, 0);
    if (!c) goto done;
    r = pWinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE | WINHTTP_FLAG_REFRESH : WINHTTP_FLAG_REFRESH);
    if (!r) goto done;
    // No cookies, and nobody's sign-in is offered to anyone.
    DWORD off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    pWinHttpSetOption(r, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
    if (!pWinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !pWinHttpReceiveResponse(r, NULL)) goto done;
    DWORD status = 0, n = sizeof status;
    if (!pWinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &n, WINHTTP_NO_HEADER_INDEX) || status != 200) goto done;
    uint64_t have = 0;
    while (have < room) {
        DWORD part = 0;
        if (!pWinHttpReadData(r, out + have, (DWORD)(room - have), &part)) goto done;
        if (!part) break;
        have += part;
    }
    got = (int64_t)have;
done:
    if (r) pWinHttpCloseHandle(r);
    if (c) pWinHttpCloseHandle(c);
    if (s) pWinHttpCloseHandle(s);
    return got;
}

#define NAME_IN(lib, name) __typeof__(&name) p##name = (__typeof__(&name))(void *)GetProcAddress(lib, #name)
#include <bcrypt.h>

// Writes what is at `host``path` into the file `to`, at most `most` bytes, and puts its SHA-256 into
// `digest` (32 bytes). While it comes, the window `hwnd` hears `msg` with how many hundredths are
// there. Gives the number of bytes, or -1; then there is no file. Without `secure` only this PC
// itself is asked (for tests).
int64_t bloodwidow_download(const WCHAR *host, UINT port, const WCHAR *path, UINT secure, const WCHAR *to, uint64_t most, HWND hwnd, UINT msg, uint8_t *digest) {
    int64_t got = -1;
    HINTERNET s = NULL, c = NULL, r = NULL;
    HANDLE file = INVALID_HANDLE_VALUE;
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    uint8_t *part = NULL;
    if (!secure && wcscmp(host, L"127.0.0.1")) return -1;
    HMODULE dll = LoadLibraryExW(L"winhttp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE crypt = LoadLibraryExW(L"bcrypt.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll || !crypt) return -1;
    NAME(WinHttpOpen); NAME(WinHttpConnect); NAME(WinHttpOpenRequest); NAME(WinHttpSetTimeouts); NAME(WinHttpSetOption); NAME(WinHttpSendRequest);
    NAME(WinHttpReceiveResponse); NAME(WinHttpQueryHeaders); NAME(WinHttpReadData); NAME(WinHttpCloseHandle);
    NAME_IN(crypt, BCryptOpenAlgorithmProvider); NAME_IN(crypt, BCryptCreateHash); NAME_IN(crypt, BCryptHashData); NAME_IN(crypt, BCryptFinishHash);
    NAME_IN(crypt, BCryptDestroyHash); NAME_IN(crypt, BCryptCloseAlgorithmProvider);
    if (!pWinHttpOpen || !pWinHttpConnect || !pWinHttpOpenRequest || !pWinHttpSetTimeouts || !pWinHttpSetOption || !pWinHttpSendRequest || !pWinHttpReceiveResponse || !pWinHttpQueryHeaders || !pWinHttpReadData || !pWinHttpCloseHandle) return -1;
    if (!pBCryptOpenAlgorithmProvider || !pBCryptCreateHash || !pBCryptHashData || !pBCryptFinishHash || !pBCryptDestroyHash || !pBCryptCloseAlgorithmProvider) return -1;
    if (pBCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) < 0 || pBCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0) < 0) goto done;
    part = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, 1 << 16);
    if (!part) goto done;
    s = pWinHttpOpen(L"BloodWidow", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) goto done;
    pWinHttpSetTimeouts(s, 10000, 10000, 15000, 30000);
    c = pWinHttpConnect(s, host, (INTERNET_PORT)port, 0);
    if (!c) goto done;
    r = pWinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE | WINHTTP_FLAG_REFRESH : WINHTTP_FLAG_REFRESH);
    if (!r) goto done;
    DWORD off = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    pWinHttpSetOption(r, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
    // The file may be kept somewhere else, but never behind an address without encryption.
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    pWinHttpSetOption(r, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
    if (!pWinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !pWinHttpReceiveResponse(r, NULL)) goto done;
    DWORD status = 0, n = sizeof status;
    if (!pWinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &n, WINHTTP_NO_HEADER_INDEX) || status != 200) goto done;
    DWORD whole = 0;
    n = sizeof whole;
    if (!pWinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &whole, &n, WINHTTP_NO_HEADER_INDEX)) whole = 0;
    if (whole > most) goto done;
    file = CreateFileW(to, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) goto done;
    uint64_t have = 0;
    UINT told = 101;
    for (;;) {
        DWORD came = 0, put = 0;
        if (!pWinHttpReadData(r, part, 1 << 16, &came)) goto done;
        if (!came) break;
        have += came;
        if (have > most || !WriteFile(file, part, came, &put, NULL) || put != came || pBCryptHashData(hash, part, came, 0) < 0) goto done;
        UINT now = whole ? (UINT)(have * 100 / whole) : 0;
        if (now > 99) now = 99;
        if (now != told && hwnd) PostMessageW(hwnd, msg, now, 0);
        told = now;
    }
    if ((whole && have != whole) || pBCryptFinishHash(hash, digest, 32, 0) < 0 || !FlushFileBuffers(file)) goto done;
    got = (int64_t)have;
done:
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    if (got < 0) DeleteFileW(to);
    if (part) HeapFree(GetProcessHeap(), 0, part);
    if (hash) pBCryptDestroyHash(hash);
    if (alg) pBCryptCloseAlgorithmProvider(alg, 0);
    if (r) pWinHttpCloseHandle(r);
    if (c) pWinHttpCloseHandle(c);
    if (s) pWinHttpCloseHandle(s);
    return got;
}
