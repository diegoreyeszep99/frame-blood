// SPDX-License-Identifier: GPL-3.0-only
// Start with Windows: read, set and remove the HKCU Run value for this exe.
// All functions use g_autostart_subkey, which tests can point at a private
// HKCU\Software\frame-blood-test\<pid> key.

#include <windows.h>
#ifdef _WIN32_WINNT
#undef _WIN32_WINNT
#endif
#define _WIN32_WINNT 0x0600
#include <winreg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FB_AUTOSTART_VALUE_NAME L"frame-blood"
#define FB_AUTOSTART_RUN_SUBKEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define FB_AUTOSTART_TEST_PARENT L"Software\\frame-blood-test"
#define FB_AUTOSTART_MAX_WCHARS 4096u
#define FB_AUTOSTART_MAX_UTF8 ((FB_AUTOSTART_MAX_WCHARS * 3u) + 1u)

static wchar_t g_autostart_subkey[512] = FB_AUTOSTART_RUN_SUBKEY;

static void autostart_delete_test_key(void) {
    HKEY key = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, g_autostart_subkey, 0, KEY_SET_VALUE | DELETE, &key) == ERROR_SUCCESS) {
        (void)RegDeleteValueW(key, FB_AUTOSTART_VALUE_NAME);
        RegCloseKey(key);
    }
    (void)RegDeleteKeyW(HKEY_CURRENT_USER, g_autostart_subkey);
    // Non-recursive delete only removes the parent when no sibling test key remains.
    (void)RegDeleteKeyW(HKEY_CURRENT_USER, FB_AUTOSTART_TEST_PARENT);
}

int32_t fb_autostart_test_begin(void) {
    swprintf(g_autostart_subkey, sizeof(g_autostart_subkey) / sizeof(g_autostart_subkey[0]),
             L"%ls\\%lu", FB_AUTOSTART_TEST_PARENT, (unsigned long)GetCurrentProcessId());
    g_autostart_subkey[sizeof(g_autostart_subkey) / sizeof(g_autostart_subkey[0]) - 1] = 0;
    autostart_delete_test_key();
    HKEY key = NULL;
    LONG r = RegCreateKeyExW(HKEY_CURRENT_USER, g_autostart_subkey, 0, NULL, REG_OPTION_VOLATILE,
                             KEY_SET_VALUE | KEY_QUERY_VALUE | DELETE, NULL, &key, NULL);
    if (r != ERROR_SUCCESS) {
        return 0;
    }
    RegCloseKey(key);
    return 1;
}

// Stays pointed at the test key once test mode was entered; never back to Run.
void fb_autostart_test_end(void) {
    autostart_delete_test_key();
}

int32_t fb_autostart_test_mode(void) {
    return wcscmp(g_autostart_subkey, FB_AUTOSTART_RUN_SUBKEY) != 0 ? 1 : 0;
}

int32_t fb_autostart_test_write_sz(const uint8_t *value, size_t value_len, uint32_t kind,
                                   uint32_t terminated) {
    if (!value && value_len > 0) {
        return ERROR_INVALID_PARAMETER;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0, (const char *)value, (int)value_len, NULL, 0);
    if (need < 0 || (value_len > 0 && need == 0) || (uint32_t)need > FB_AUTOSTART_MAX_WCHARS) {
        return ERROR_INVALID_PARAMETER;
    }
    wchar_t *w = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, ((size_t)need + 1u) * sizeof(wchar_t));
    if (!w) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    if (need > 0) {
        MultiByteToWideChar(CP_UTF8, 0, (const char *)value, (int)value_len, w, need);
    }
    size_t units = (size_t)need;
    if (terminated != 0u) {
        w[units++] = 0;
    }
    DWORD bytes = (DWORD)(units * sizeof(wchar_t));
    HKEY key = NULL;
    LONG r = RegCreateKeyExW(HKEY_CURRENT_USER, g_autostart_subkey, 0, NULL, 0, KEY_SET_VALUE,
                             NULL, &key, NULL);
    if (r == ERROR_SUCCESS) {
        r = RegSetValueExW(key, FB_AUTOSTART_VALUE_NAME, 0, (DWORD)kind,
                           (const BYTE *)w, bytes);
        RegCloseKey(key);
    }
    HeapFree(GetProcessHeap(), 0, w);
    return (int32_t)r;
}

int64_t fb_autostart_self_path(uint8_t *out, size_t cap) {
    if (!out || cap == 0) {
        return -1;
    }
    wchar_t wbuf[FB_AUTOSTART_MAX_WCHARS];
    DWORD n = GetModuleFileNameW(NULL, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])));
    if (n == 0 || n >= sizeof(wbuf) / sizeof(wbuf[0])) {
        return -1;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)n, NULL, 0, NULL, NULL);
    if (need < 0 || (size_t)need + 1u > cap) {
        return -1;
    }
    int got = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)n, (char *)out, (int)cap, NULL, NULL);
    if (got < 0) {
        return -1;
    }
    out[got] = 0;
    return (int64_t)got;
}

// Returns 1 for a valid REG_SZ value copied to out, 0 when the value or key is
// missing, -1 for a value that is the wrong type, too long or malformed (off),
// and -2 for a registry error with the Win32 code written to err_out.
int32_t fb_autostart_read(uint8_t *out, size_t cap, uint32_t *err_out) {
    if (err_out) {
        *err_out = 0u;
    }
    if (!out || cap == 0) {
        if (err_out) *err_out = ERROR_INVALID_PARAMETER;
        return -2;
    }
    out[0] = 0;
    HKEY key = NULL;
    LONG r = RegOpenKeyExW(HKEY_CURRENT_USER, g_autostart_subkey, 0, KEY_QUERY_VALUE, &key);
    if (r == ERROR_FILE_NOT_FOUND) {
        return 0;
    }
    if (r != ERROR_SUCCESS) {
        if (err_out) *err_out = (uint32_t)r;
        return -2;
    }
    DWORD type = 0;
    DWORD bytes = 0;
    r = RegQueryValueExW(key, FB_AUTOSTART_VALUE_NAME, NULL, &type, NULL, &bytes);
    if (r == ERROR_FILE_NOT_FOUND) {
        RegCloseKey(key);
        return 0;
    }
    if (r != ERROR_SUCCESS) {
        if (err_out) *err_out = (uint32_t)r;
        RegCloseKey(key);
        return -2;
    }
    if (type != REG_SZ) {
        RegCloseKey(key);
        return -1;
    }
    if (bytes < sizeof(wchar_t) || (bytes % sizeof(wchar_t)) != 0 ||
        bytes / sizeof(wchar_t) > FB_AUTOSTART_MAX_WCHARS) {
        RegCloseKey(key);
        return -1;
    }
    wchar_t wbuf[FB_AUTOSTART_MAX_WCHARS];
    DWORD got = bytes;
    DWORD got_type = 0;
    r = RegQueryValueExW(key, FB_AUTOSTART_VALUE_NAME, NULL, &got_type, (LPBYTE)wbuf, &got);
    RegCloseKey(key);
    if (r != ERROR_SUCCESS) {
        if (err_out) *err_out = (uint32_t)r;
        return -2;
    }
    if (got_type != REG_SZ || got != bytes || got < sizeof(wchar_t) ||
        (got % sizeof(wchar_t)) != 0) {
        return -1;
    }
    size_t units = got / sizeof(wchar_t);
    size_t len = 0;
    while (len < units && wbuf[len] != 0) {
        len++;
    }
    if (len >= units) {
        // Defensive: reject a declared REG_SZ length with no NUL terminator.
        // (RegQueryValueExW on Windows 11 itself returns a terminated buffer.)
        return -1;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)len, NULL, 0, NULL, NULL);
    if (need < 0 || (size_t)need + 1u > cap) {
        return -1;
    }
    if (need > 0) {
        WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)len, (char *)out, (int)cap, NULL, NULL);
    }
    out[need] = 0;
    return 1;
}

int32_t fb_autostart_enable(void) {
    wchar_t self[FB_AUTOSTART_MAX_WCHARS];
    DWORD n = GetModuleFileNameW(NULL, self, (DWORD)(sizeof(self) / sizeof(self[0])));
    if (n == 0 || n >= sizeof(self) / sizeof(self[0]) - 2u) {
        return ERROR_FILE_NOT_FOUND;
    }
    wchar_t data[FB_AUTOSTART_MAX_WCHARS + 2u];
    data[0] = L'"';
    memcpy(data + 1, self, (size_t)n * sizeof(wchar_t));
    data[n + 1] = L'"';
    data[n + 2] = 0;
    DWORD bytes = (DWORD)((n + 3u) * sizeof(wchar_t));
    HKEY key = NULL;
    LONG r = RegCreateKeyExW(HKEY_CURRENT_USER, g_autostart_subkey, 0, NULL, 0, KEY_SET_VALUE,
                             NULL, &key, NULL);
    if (r != ERROR_SUCCESS) {
        return (int32_t)(r != 0 ? r : ERROR_GEN_FAILURE);
    }
    r = RegSetValueExW(key, FB_AUTOSTART_VALUE_NAME, 0, REG_SZ, (const BYTE *)data, bytes);
    RegCloseKey(key);
    return (int32_t)(r != 0 ? r : 0);
}

int32_t fb_autostart_disable(void) {
    HKEY key = NULL;
    LONG r = RegOpenKeyExW(HKEY_CURRENT_USER, g_autostart_subkey, 0, KEY_SET_VALUE, &key);
    if (r == ERROR_FILE_NOT_FOUND) {
        return 0;
    }
    if (r != ERROR_SUCCESS) {
        return (int32_t)r;
    }
    r = RegDeleteValueW(key, FB_AUTOSTART_VALUE_NAME);
    RegCloseKey(key);
    if (r == ERROR_FILE_NOT_FOUND) {
        return 0;
    }
    return (int32_t)r;
}
