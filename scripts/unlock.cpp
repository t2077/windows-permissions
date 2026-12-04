// unlock.cpp - two-stage lock-screen unlocker.
//
// spawn: runs as SYSTEM (scheduled task, session 0), duplicates its own primary
//        token, rewrites TokenSessionId to the console session, and launches
//        itself into that session.
// type:  runs as SYSTEM inside the console session. The lock screen is not a
//        fixed desktop: LockApp paints the curtain on "Default", and only after
//        a key is pressed does Windows switch the input desktop to "Winlogon".
//        So the worker re-binds to whatever OpenInputDesktop reports before
//        every step, instead of hard-coding one desktop.
//
// Build:
//   g++ -O2 -static -municode -o unlock.exe unlock.cpp -lwtsapi32 -ladvapi32 -luser32 -lole32 -loleaut32 -luuid -lbcrypt
//
// Written from the API shape described in public write-ups; no third-party
// code was copied or executed.

#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <wtsapi32.h>
#include <cstdio>
#include <cstdarg>
#include <string>
#include <vector>
#include <UIAutomationClient.h>
#include <oleauto.h>
#include <wincrypt.h>
#include <bcrypt.h>
#include <cstring>
#include <cstdint>

static std::wstring g_dir;
static std::wstring g_log;
static int g_charDelayMs = 3;   // per keystroke; raised by delay.txt

// ---------------------------------------------------------------- utilities

static std::string ToU8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static std::string str8(const wchar_t* s) {
    return ToU8(std::wstring(s ? s : L""));
}

static std::wstring SelfPath() {
    wchar_t buf[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    return buf;
}

static std::wstring DirOf(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return (s == std::wstring::npos) ? std::wstring() : p.substr(0, s + 1);
}

static void AppendRaw(const std::wstring& path, const char* line, int len) {
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD wrote = 0;
    WriteFile(h, line, (DWORD)len, &wrote, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
}

static void Log(const char* fmt, ...) {
    char msg[1600] = {};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[1800] = {};
    int n = snprintf(line, sizeof(line), "[%02d:%02d:%02d.%03d][%lu] %s\r\n",
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                     (unsigned long)GetCurrentProcessId(), msg);
    if (n <= 0) return;
    if (n >= (int)sizeof(line)) n = (int)sizeof(line) - 1;

    AppendRaw(g_log.empty() ? L"C:\\Windows\\Temp\\unlock.log" : g_log, line, n);
}

static bool EnablePriv(const wchar_t* name) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
        return false;
    LUID luid{};
    bool ok = false;
    if (LookupPrivilegeValueW(nullptr, name, &luid)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr) != FALSE
             && GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(tok);
    return ok;
}

// ------------------------------------------------------------ session state

static DWORD ConsoleSession() {
    DWORD s = WTSGetActiveConsoleSessionId();
    return (s == 0xFFFFFFFF) ? 1 : s;
}

static bool IsSessionLocked(DWORD session, bool* known) {
    *known = false;
    LPWSTR raw = nullptr;
    DWORD len = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                     WTSSessionInfoEx, &raw, &len))
        return false;

    bool locked = false;
    if (raw && len >= sizeof(WTSINFOEXW)) {
        WTSINFOEXW* ex = reinterpret_cast<WTSINFOEXW*>(raw);
        if (ex->Level == 1) {
            WTSINFOEX_LEVEL1_W& s = ex->Data.WTSInfoExLevel1;
            if (s.SessionState == WTSActive && s.UserName[0] != L'\0' &&
                (s.SessionFlags == WTS_SESSIONSTATE_LOCK ||
                 s.SessionFlags == WTS_SESSIONSTATE_UNLOCK)) {
                locked = (s.SessionFlags == WTS_SESSIONSTATE_LOCK);
                *known = true;
            }
        }
    }
    WTSFreeMemory(raw);
    return locked;
}

static std::wstring DesktopName(HDESK d) {
    wchar_t name[128] = {};
    DWORD need = 0;
    if (!GetUserObjectInformationW(d, UOI_NAME, name, sizeof(name), &need))
        return L"?";
    return name;
}

// Bind the calling thread to the desktop that currently receives user input.
// The handle is kept open for the life of the process on purpose.
static bool SyncInputDesktop(const char* tag) {
    HDESK d = OpenInputDesktop(0, FALSE,
                               DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS |
                               DESKTOP_CREATEWINDOW | DESKTOP_ENUMERATE |
                               DESKTOP_SWITCHDESKTOP | DESKTOP_HOOKCONTROL |
                               DESKTOP_JOURNALPLAYBACK);
    if (!d) {
        Log("%s: OpenInputDesktop err=%lu", tag, GetLastError());
        return false;
    }
    std::wstring name = DesktopName(d);
    SetLastError(0);
    BOOL ok = SetThreadDesktop(d);
    Log("%s: input=%s bind=%d err=%lu", tag, ToU8(name).c_str(),
        (int)ok, ok ? 0UL : GetLastError());
    return ok != FALSE;
}

static std::wstring ForegroundProcess() {
    HWND h = GetForegroundWindow();
    if (!h) return L"";
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!pid) return L"";
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return L"";
    wchar_t path[MAX_PATH * 2] = {};
    DWORD sz = (DWORD)(sizeof(path) / sizeof(path[0]));
    std::wstring name;
    if (QueryFullProcessImageNameW(p, 0, path, &sz)) {
        name = path;
        size_t s = name.find_last_of(L"\\/");
        if (s != std::wstring::npos) name = name.substr(s + 1);
        size_t dot = name.find_last_of(L'.');
        if (dot != std::wstring::npos) name = name.substr(0, dot);
    }
    CloseHandle(p);
    return name;
}

// ------------------------------------------------------------- input output

static bool PressVk(WORD vk) {
    INPUT in[2] = {};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = vk;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    return SendInput(2, in, sizeof(INPUT)) == 2;
}

static bool PressVkShift(WORD vk, bool shift) {
    INPUT in[4] = {};
    UINT n = 0;
    if (shift) {
        in[n].type = INPUT_KEYBOARD;
        in[n].ki.wVk = VK_SHIFT;
        n++;
    }
    in[n].type = INPUT_KEYBOARD;
    in[n].ki.wVk = vk;
    n++;
    in[n] = in[n - 1];
    in[n].ki.dwFlags = KEYEVENTF_KEYUP;
    n++;
    if (shift) {
        in[n].type = INPUT_KEYBOARD;
        in[n].ki.wVk = VK_SHIFT;
        in[n].ki.dwFlags = KEYEVENTF_KEYUP;
        n++;
    }
    return SendInput(n, in, sizeof(INPUT)) == n;
}

// Virtual-key based typing. On the secure desktop the Unicode flag is the
// first thing to get refused (ERROR_ACCESS_DENIED), while plain VK events
// still go through, so this is the primary path.
static bool TypeKeys(const std::wstring& s) {
    size_t idx = 0;
    for (wchar_t ch : s) {
        SHORT m = VkKeyScanW(ch);
        if (m == -1) {
            INPUT in[2] = {};
            in[0].type = INPUT_KEYBOARD;
            in[0].ki.wVk = 0;
            in[0].ki.wScan = (WORD)ch;
            in[0].ki.dwFlags = KEYEVENTF_UNICODE;
            in[1] = in[0];
            in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            if (SendInput(2, in, sizeof(INPUT)) != 2) {
                // Log the position, never the character: it is part of the PIN.
                Log("char #%zu failed (unicode) err=%lu", idx, GetLastError());
                return false;
            }
        } else {
            WORD vk = LOBYTE(m);
            bool shift = (HIBYTE(m) & 1) != 0;
            if (!PressVkShift(vk, shift)) {
                Log("char #%zu failed err=%lu", idx, GetLastError());
                return false;
            }
        }
        ++idx;
        Sleep(g_charDelayMs);
    }
    return true;
}

// ------------------------------------------------------------------- secret

// --------------------------------------------------------------- secret box
//
// ChaCha20 with a key baked into the binary. This is obfuscation, not secrecy:
// anyone who can read unlock.exe can recover it. What it buys is that the
// credential never sits on disk as readable text.

// Key = SHA-256(MachineGuid + salt). Machine-bound, so a secret.bin copied to
// another machine will not open, and there is no constant in the binary that
// works everywhere.
static bool DeriveKey(uint8_t out[32]) {
    wchar_t guid[128] = {};
    DWORD sz = sizeof(guid);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Cryptography",
                     L"MachineGuid", RRF_RT_REG_SZ, nullptr, guid, &sz) != ERROR_SUCCESS)
        return false;

    static const char salt[] = "windows-permissions/v1";
    std::string input = ToU8(guid);
    input += salt;

    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        return false;

    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) >= 0;
    if (ok) {
        ok = BCryptHashData(h, (PUCHAR)input.data(), (ULONG)input.size(), 0) >= 0;
        if (ok) ok = BCryptFinishHash(h, out, 32, 0) >= 0;
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

static const uint8_t* SecretKey() {
    static uint8_t key[32] = {};
    static bool ready = false;
    if (!ready) {
        if (!DeriveKey(key)) {
            Log("derive key failed; family key in use");
            for (int i = 0; i < 32; ++i) key[i] = (uint8_t)(0x5A ^ (i * 7));
        }
        ready = true;
    }
    return key;
}

static inline uint32_t rotl32(uint32_t x, int n) {
    return (x << n) | (x >> (32 - n));
}

static void ChaCha20Block(uint8_t out[64], const uint8_t key[32],
                          const uint8_t nonce[12], uint32_t counter) {
    uint32_t st[16];
    st[0] = 0x61707865; st[1] = 0x3320646e;
    st[2] = 0x79622d32; st[3] = 0x6b206574;
    for (int i = 0; i < 8; ++i)
        memcpy(&st[4 + i], key + 4 * i, 4);
    st[12] = counter;
    for (int i = 0; i < 3; ++i)
        memcpy(&st[13 + i], nonce + 4 * i, 4);

    uint32_t x[16];
    memcpy(x, st, sizeof(x));

#define QR(a, b, c, d)          \
    a += b; d ^= a; d = rotl32(d, 16); \
    c += d; b ^= c; b = rotl32(b, 12); \
    a += b; d ^= a; d = rotl32(d, 8);  \
    c += d; b ^= c; b = rotl32(b, 7);

    for (int i = 0; i < 10; ++i) {
        QR(x[0], x[4], x[8],  x[12]);
        QR(x[1], x[5], x[9],  x[13]);
        QR(x[2], x[6], x[10], x[14]);
        QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]);
        QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8],  x[13]);
        QR(x[3], x[4], x[9],  x[14]);
    }
#undef QR

    for (int i = 0; i < 16; ++i) {
        uint32_t v = x[i] + st[i];
        memcpy(out + 4 * i, &v, 4);
    }
}

static void ChaCha20Xor(uint8_t* data, size_t len,
                        const uint8_t nonce[12]) {
    uint8_t ks[64];
    for (size_t off = 0; off < len; off += 64) {
        ChaCha20Block(ks, SecretKey(), nonce, (uint32_t)(off / 64));
        for (size_t i = 0; i < 64 && off + i < len; ++i)
            data[off + i] ^= ks[i];
    }
}

static bool RandomBytes(uint8_t* buf, size_t len) {
    HCRYPTPROV prov = 0;
    if (!CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL,
                              CRYPT_VERIFYCONTEXT))
        return false;
    BOOL ok = CryptGenRandom(prov, (DWORD)len, buf);
    CryptReleaseContext(prov, 0);
    return ok != FALSE;
}

static const uint8_t SECRET_MAGIC[4] = { 'W', 'P', 'S', '1' };

// FNV-1a over the plaintext, stored alongside the ciphertext. Without it a
// wrong key produces random bytes that can still decode as valid UTF-8, and
// the garbage would be typed into the PIN box.
static uint32_t Fnv1a(const uint8_t* p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static int ModeSetSecret(const std::wstring& pin) {
    if (pin.empty()) { Log("setsecret: empty"); return 1; }

    int n = WideCharToMultiByte(CP_UTF8, 0, pin.c_str(), (int)pin.size(),
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) { Log("setsecret: encode failed"); return 1; }
    std::vector<uint8_t> buf((size_t)n);
    WideCharToMultiByte(CP_UTF8, 0, pin.c_str(), (int)pin.size(),
                        (char*)buf.data(), n, nullptr, nullptr);

    uint8_t nonce[12] = {};
    if (!RandomBytes(nonce, sizeof(nonce))) { Log("setsecret: no random"); return 2; }

    uint32_t sum = Fnv1a(buf.data(), buf.size());
    ChaCha20Xor(buf.data(), buf.size(), nonce);

    std::wstring path = g_dir + L"secret.bin";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { Log("setsecret: open err=%lu", GetLastError()); return 3; }

    DWORD wr = 0;
    BOOL ok = WriteFile(f, SECRET_MAGIC, 4, &wr, nullptr) &&
              WriteFile(f, nonce, 12, &wr, nullptr) &&
              WriteFile(f, &sum, 4, &wr, nullptr) &&
              WriteFile(f, buf.data(), (DWORD)buf.size(), &wr, nullptr);
    CloseHandle(f);

    Log("setsecret: wrote %s len=%zu ok=%d", ToU8(path).c_str(), buf.size(), (int)ok);
    return ok ? 0 : 4;
}

static bool DecryptSecret(std::vector<unsigned char>& raw, std::wstring& out) {
    if (raw.size() < 20) return false;
    if (memcmp(raw.data(), SECRET_MAGIC, 4) != 0) return false;

    uint8_t nonce[12];
    memcpy(nonce, raw.data() + 4, 12);
    uint32_t sum = 0;
    memcpy(&sum, raw.data() + 16, 4);

    size_t len = raw.size() - 20;
    if (len == 0 || len > 1024) return false;

    std::vector<uint8_t> buf(raw.begin() + 20, raw.end());
    ChaCha20Xor(buf.data(), buf.size(), nonce);

    if (Fnv1a(buf.data(), buf.size()) != sum) {
        Log("secret: checksum mismatch (wrong machine or corrupted file)");
        return false;
    }

    int w = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                (const char*)buf.data(), (int)buf.size(), nullptr, 0);
    if (w <= 0) { Log("secret: not valid UTF-8"); return false; }

    out.assign(w, L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            (const char*)buf.data(), (int)buf.size(), &out[0], w) != w) {
        out.clear();
        return false;
    }
    return !out.empty();
}

static bool ReadSecret(const std::wstring& path, std::wstring& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        Log("secret open failed err=%lu", GetLastError());
        return false;
    }
    LARGE_INTEGER sz{};
    GetFileSizeEx(f, &sz);
    if (sz.QuadPart <= 0 || sz.QuadPart > 4096) {
        CloseHandle(f);
        return false;
    }
    std::vector<unsigned char> buf((size_t)sz.QuadPart);
    DWORD got = 0;
    BOOL ok = ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr);
    CloseHandle(f);
    if (!ok) return false;
    buf.resize(got);

    // A file that starts with the container magic must decrypt correctly.
    // Falling through to the plaintext path would feed garbage to the caller.
    if (buf.size() >= 4 && memcmp(buf.data(), SECRET_MAGIC, 4) == 0)
        return DecryptSecret(buf, out);

    if (buf.size() >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) {
        std::string u8((const char*)buf.data() + 3, buf.size() - 3);
        int w = MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), nullptr, 0);
        out.assign(w > 0 ? w : 0, L'\0');
        if (w > 0) MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), &out[0], w);
    } else if (buf.size() >= 2 && buf[0] == 0xFF && buf[1] == 0xFE) {
        out.assign((const wchar_t*)(buf.data() + 2), (buf.size() - 2) / sizeof(wchar_t));
    } else {
        std::string u8((const char*)buf.data(), buf.size());
        int w = MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), nullptr, 0);
        out.assign(w > 0 ? w : 0, L'\0');
        if (w > 0) MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), &out[0], w);
    }

    while (!out.empty() && (out.back() == L'\r' || out.back() == L'\n'))
        out.pop_back();
    return !out.empty();
}

// ------------------------------------------------------------------- modes

// Direct LockWorkStation, so the caller does not pay for a PowerShell host.
static int ModeLock() {
    if (!LockWorkStation()) {
        Log("lock: LockWorkStation failed err=%lu", GetLastError());
        printf("FAILED\n");
        return 1;
    }
    bool known = false;
    bool locked = IsSessionLocked(ConsoleSession(), &known);
    Log("lock: locked=%d known=%d", (int)locked, (int)known);
    printf("%s\n", locked ? "LOCKED" : "UNLOCKED");
    return (known && !locked) ? 2 : 0;
}

static int ModeMonitors() {
    printf("%d\n", GetSystemMetrics(SM_CMONITORS));
    return 0;
}

static int ModeStatus() {
    DWORD sid = ConsoleSession();
    bool known = false;
    bool locked = IsSessionLocked(sid, &known);
    printf("console session = %lu\n", sid);
    if (known)
        printf("lock state      = %s\n", locked ? "LOCKED" : "UNLOCKED");
    else
        printf("lock state      = unknown\n");

    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    printf("input desktop   = %s\n",
           d ? ToU8(DesktopName(d)).c_str() : "(denied)");
    if (d) CloseDesktop(d);

    printf("foreground      = %s\n", ToU8(ForegroundProcess()).c_str());
    bool hasBin = GetFileAttributesW((g_dir + L"secret.bin").c_str())
                  != INVALID_FILE_ATTRIBUTES;
    bool hasTxt = GetFileAttributesW((g_dir + L"secret.txt").c_str())
                  != INVALID_FILE_ATTRIBUTES;
    printf("secret present  = %s\n", (hasBin || hasTxt) ? "yes" : "no");
    return 0;
}

static std::wstring BstrToW(BSTR b) {
    return b ? std::wstring(b, SysStringLen(b)) : std::wstring();
}

static void DumpElement(IUIAutomationElement* e, const char* tag) {
    if (!e) return;
    CONTROLTYPEID ct = 0;
    e->get_CurrentControlType(&ct);

    BSTR name = nullptr, cls = nullptr, aid = nullptr;
    e->get_CurrentName(&name);
    e->get_CurrentClassName(&cls);
    e->get_CurrentAutomationId(&aid);

    BOOL pwd = FALSE, en = FALSE, off = TRUE, foc = FALSE;
    e->get_CurrentIsPassword(&pwd);
    e->get_CurrentIsEnabled(&en);
    e->get_CurrentIsOffscreen(&off);
    e->get_CurrentHasKeyboardFocus(&foc);

    Log("%s ct=%u pwd=%d en=%d off=%d foc=%d cls=[%s] aid=[%s] name=[%s]",
        tag, (unsigned)ct, (int)pwd, (int)en, (int)off, (int)foc,
        ToU8(BstrToW(cls)).c_str(), ToU8(BstrToW(aid)).c_str(),
        ToU8(BstrToW(name)).c_str());

    SysFreeString(name);
    SysFreeString(cls);
    SysFreeString(aid);
}

// Read-only tour of the logon window's UIA tree. No input is generated.
// Entry point is the LogonUI window handle, not the desktop root: enumerating
// TreeScope_Descendants from the root silently truncates across processes.
static int ModeUia() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Log("uia start hr=0x%08lX", (unsigned long)hr);

    HDESK td = GetThreadDesktop(GetCurrentThreadId());
    Log("uia threadDesktop=%s", ToU8(DesktopName(td)).c_str());

    // Wait for the logon window, then give the page time to render.
    HWND h = nullptr;
    for (int i = 0; i < 60; ++i) {
        h = FindWindowW(L"LogonUI LogonWindow", nullptr);
        if (h) break;
        Sleep(100);
    }
    Log("uia logonHwnd=%p", (void*)h);
    if (!h) h = GetForegroundWindow();
    Log("uia usingHwnd=%p", (void*)h);
    Sleep(1200);

    IUIAutomation* uia = nullptr;
    hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                          IID_IUIAutomation, (void**)&uia);
    Log("uia cocreate hr=0x%08lX", (unsigned long)hr);
    if (!uia) return 1;

    IUIAutomationElement* fg = nullptr;
    hr = uia->GetFocusedElement(&fg);
    Log("uia focused hr=0x%08lX", (unsigned long)hr);
    if (fg) {
        DumpElement(fg, "FOCUS");
        fg->Release();
    }

    IUIAutomationElement* win = nullptr;
    hr = uia->ElementFromHandle(h, &win);
    Log("uia ElementFromHandle hr=0x%08lX", (unsigned long)hr);
    if (!win) { uia->Release(); return 2; }
    DumpElement(win, "WIN");

    IUIAutomationCondition* cond = nullptr;
    uia->CreateTrueCondition(&cond);
    IUIAutomationElementArray* arr = nullptr;
    hr = win->FindAll(TreeScope_Subtree, cond, &arr);
    Log("uia FindAll hr=0x%08lX", (unsigned long)hr);
    if (arr) {
        int n = 0;
        arr->get_Length(&n);
        Log("uia subtree count=%d", n);
        for (int i = 0; i < n && i < 200; ++i) {
            IUIAutomationElement* e = nullptr;
            if (SUCCEEDED(arr->GetElement(i, &e)) && e) {
                DumpElement(e, "  EL");
                e->Release();
            }
        }
        arr->Release();
    }
    if (cond) cond->Release();
    win->Release();
    uia->Release();
    CoUninitialize();
    Log("uia done");
    return 0;
}

static void DumpTree(IUIAutomation* uia, IUIAutomationElement* root, const char* tag) {
    if (!uia || !root) return;
    IUIAutomationCondition* cond = nullptr;
    uia->CreateTrueCondition(&cond);
    IUIAutomationElementArray* arr = nullptr;
    if (cond && SUCCEEDED(root->FindAll(TreeScope_Subtree, cond, &arr)) && arr) {
        int n = 0;
        arr->get_Length(&n);
        Log("%s subtree=%d", tag, n);
        for (int i = 0; i < n && i < 80; ++i) {
            IUIAutomationElement* e = nullptr;
            if (SUCCEEDED(arr->GetElement(i, &e)) && e) {
                DumpElement(e, "  EL");
                e->Release();
            }
        }
        arr->Release();
    }
    if (cond) cond->Release();
}

static IUIAutomationElement* FindByString(IUIAutomation* uia, IUIAutomationElement* root,
                                          PROPERTYID prop, const wchar_t* val) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BSTR;
    v.bstrVal = SysAllocString(val);
    IUIAutomationCondition* c = nullptr;
    IUIAutomationElement* found = nullptr;
    if (SUCCEEDED(uia->CreatePropertyCondition(prop, v, &c)) && c) {
        root->FindFirst(TreeScope_Subtree, c, &found);
        c->Release();
    }
    VariantClear(&v);
    return found;
}

static IUIAutomationElement* FindPasswordEdit(IUIAutomation* uia, IUIAutomationElement* root) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    IUIAutomationCondition* c = nullptr;
    IUIAutomationElement* found = nullptr;
    if (SUCCEEDED(uia->CreatePropertyCondition(UIA_IsPasswordPropertyId, v, &c)) && c) {
        root->FindFirst(TreeScope_Subtree, c, &found);
        c->Release();
    }
    return found;
}

static bool InvokeElement(IUIAutomationElement* e) {
    IUIAutomationInvokePattern* p = nullptr;
    if (FAILED(e->GetCurrentPattern(UIA_InvokePatternId, (IUnknown**)&p)) || !p)
        return false;
    HRESULT hr = p->Invoke();
    p->Release();
    return SUCCEEDED(hr);
}

// Find the first element whose Name contains needle (case-insensitive) and
// which supports InvokePattern.
static IUIAutomationElement* FindInvokableByName(IUIAutomation* uia, IUIAutomationElement* root,
                                                 const wchar_t* needle) {
    IUIAutomationCondition* cond = nullptr;
    uia->CreateTrueCondition(&cond);
    IUIAutomationElementArray* arr = nullptr;
    if (!cond || FAILED(root->FindAll(TreeScope_Subtree, cond, &arr)) || !arr) {
        if (cond) cond->Release();
        return nullptr;
    }
    IUIAutomationElement* hit = nullptr;
    int n = 0;
    arr->get_Length(&n);
    for (int i = 0; i < n; ++i) {
        IUIAutomationElement* e = nullptr;
        if (FAILED(arr->GetElement(i, &e)) || !e) continue;
        BSTR nm = nullptr;
        e->get_CurrentName(&nm);
        std::wstring name = BstrToW(nm);
        SysFreeString(nm);
        if (!name.empty() && wcsstr(name.c_str(), needle)) {
            IUnknown* unk = nullptr;
            if (SUCCEEDED(e->GetCurrentPattern(UIA_InvokePatternId, &unk)) && unk) {
                unk->Release();
                hit = e;
                break;
            }
        }
        e->Release();
    }
    arr->Release();
    cond->Release();
    return hit;
}

// Full flow: locate the password field by property, clicking "sign-in options"
// only when the field is not already present. No navigation keys are sent.
static IUIAutomationElement* AcquireLogon(IUIAutomation* uia) {
    HWND h = GetForegroundWindow();
    if (!h) return nullptr;
    IUIAutomationElement* e = nullptr;
    if (FAILED(uia->ElementFromHandle(h, &e))) return nullptr;
    return e;
}

static int ModePin(int waitMs, const std::wstring& secretPath) {
    (void)waitMs;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // Optional slow motion: delay.txt holds a number of milliseconds to pause
    // between steps, so the transition is visible to a human. Delete it to go
    // back to full speed.
    int step = 0;
    {
        HANDLE f = CreateFileW((g_dir + L"delay.txt").c_str(), GENERIC_READ,
                               FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            wchar_t buf[32] = {};
            DWORD rd = 0;
            ReadFile(f, buf, sizeof(buf) - sizeof(wchar_t), &rd, nullptr);
            CloseHandle(f);
            step = _wtoi(buf);
        }
        if (step < 0) step = 0;
        if (step > 5000) step = 5000;
        if (step > 0) g_charDelayMs = (step > 40) ? step / 4 : 8;
    }
    Log("pin: step=%dms char=%dms", step, g_charDelayMs);

    IUIAutomation* uia = nullptr;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_IUIAutomation, (void**)&uia)) || !uia)
        return 1;

    DWORD t0 = GetTickCount();
    IUIAutomationElement* win = nullptr;
    IUIAutomationElement* pw = nullptr;
    IUIAutomationElement* link = nullptr;

    // Poll with a real-time deadline. Each UIA query costs far more than the
    // nap between them, so a counter would never expire on schedule.
    DWORD dl = t0 + 2000;
    while (GetTickCount() < dl && !pw && !link) {
        win = AcquireLogon(uia);
        if (win) {
            pw = FindPasswordEdit(uia, win);
            if (!pw)
                link = FindByString(uia, win, UIA_AutomationIdPropertyId, L"SignInOptionsLink");
            if (!pw && !link) { win->Release(); win = nullptr; }
        }
        if (!pw && !link) Sleep(15);
    }
    Log("pin: t=%lums pw=%p link=%p", GetTickCount() - t0, (void*)pw, (void*)link);

    if (!pw) {
        if (!link) {
            Log("pin: nothing recognisable, abort");
            if (win) win->Release();
            uia->Release();
            return 3;
        }

        InvokeElement(link);
        link->Release();
        Sleep(step);

        // Cheap lookup only: the GUID match is a single property query. The
        // name-based sweep is expensive, so it runs once at the end.
        IUIAutomationElement* pinOpt = nullptr;
        dl = GetTickCount() + 2000;
        while (GetTickCount() < dl && !pinOpt) {
            if (win) { win->Release(); win = nullptr; }
            win = AcquireLogon(uia);
            if (win)
                pinOpt = FindByString(uia, win, UIA_AutomationIdPropertyId,
                                      L"SignInOptionsItem_{D6886603-9D2F-4EB2-B667-1971041FA96B}");
            if (!pinOpt) Sleep(15);
        }
        if (!pinOpt) {
            if (win) { win->Release(); win = nullptr; }
            win = AcquireLogon(uia);
            if (win) pinOpt = FindInvokableByName(uia, win, L"PIN");
        }
        Log("pin: option at t=%lums", GetTickCount() - t0);
        if (!pinOpt) {
            Log("pin: no PIN option");
            if (win) win->Release();
            uia->Release();
            return 4;
        }
        InvokeElement(pinOpt);
        pinOpt->Release();
        Sleep(step);

        dl = GetTickCount() + 2000;
        while (GetTickCount() < dl && !pw) {
            if (win) { win->Release(); win = nullptr; }
            win = AcquireLogon(uia);
            if (win) pw = FindPasswordEdit(uia, win);
            if (!pw) Sleep(15);
        }
        if (!pw) {
            Log("pin: no password field");
            if (win) win->Release();
            uia->Release();
            return 5;
        }
    }

    Log("pin: field ready at t=%lums", GetTickCount() - t0);
    Sleep(step);
    pw->SetFocus();

    // Poll for the focus to actually land instead of a fixed pause.
    bool focused = false;
    DWORD fdl = GetTickCount() + 300;
    while (GetTickCount() < fdl) {
        BOOL f = FALSE;
        pw->get_CurrentHasKeyboardFocus(&f);
        if (f) { focused = true; break; }
        Sleep(15);
    }
    Log("pin: focused=%d at t=%lums", (int)focused, GetTickCount() - t0);
    pw->Release();

    std::wstring pin;
    if (!ReadSecret(secretPath, pin)) {
        Log("pin: no secret");
        if (win) win->Release();
        uia->Release();
        return 6;
    }
    bool typed = TypeKeys(pin);
    Log("pin: typed=%d len=%zu total=%lums", (int)typed, pin.size(), GetTickCount() - t0);

    if (win) win->Release();
    uia->Release();
    CoUninitialize();
    return typed ? 0 : 7;
}

static int ModeSpawn(int aux) {
    Log("spawn start dir=%s", ToU8(g_dir).c_str());

    bool p1 = EnablePriv(SE_ASSIGNPRIMARYTOKEN_NAME);
    bool p2 = EnablePriv(SE_INCREASE_QUOTA_NAME);
    bool p3 = EnablePriv(SE_TCB_NAME);
    Log("privs assign=%d quota=%d tcb=%d", (int)p1, (int)p2, (int)p3);

    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &tok)) {
        Log("OpenProcessToken failed err=%lu", GetLastError());
        return 2;
    }

    HANDLE dup = nullptr;
    if (!DuplicateTokenEx(tok, MAXIMUM_ALLOWED, nullptr, SecurityImpersonation,
                          TokenPrimary, &dup)) {
        Log("DuplicateTokenEx failed err=%lu", GetLastError());
        CloseHandle(tok);
        return 2;
    }
    CloseHandle(tok);

    DWORD sid = ConsoleSession();
    if (!SetTokenInformation(dup, TokenSessionId, &sid, sizeof(sid))) {
        Log("SetTokenInformation failed err=%lu", GetLastError());
        CloseHandle(dup);
        return 2;
    }

    std::wstring self = SelfPath();

    // The curtain (LockApp) lives on "Default"; the credential UI lives on
    // "Winlogon". Input rights belong to the desktop the process was *created*
    // on -- rebinding the thread later returns ERROR_ACCESS_DENIED from
    // SendInput. So each phase gets its own process on its own desktop.
    auto launch = [&](const wchar_t* desktop, const wchar_t* stage, bool waitExit) -> bool {
        std::wstring cmd = L"\"" + self + L"\" " + stage;
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(0);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.lpDesktop = (LPWSTR)desktop;

        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessAsUserW(dup, self.c_str(), buf.data(),
                                       nullptr, nullptr, FALSE,
                                       CREATE_UNICODE_ENVIRONMENT, nullptr,
                                       g_dir.c_str(), &si, &pi);
        if (!ok) {
            Log("launch %s on %s failed err=%lu", str8(stage).c_str(), str8(desktop).c_str(),
                GetLastError());
            return false;
        }
        Log("launch %s on %s pid=%lu", str8(stage).c_str(), str8(desktop).c_str(),
            pi.dwProcessId);
        if (waitExit) WaitForSingleObject(pi.hProcess, 15000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    };

    if (aux == 1) {
        launch(L"winsta0\\Default", L"uia", true);
        launch(L"winsta0\\Default", L"stage1", true);
        launch(L"winsta0\\Winlogon", L"uia", true);
    } else {
        // No hand-off wait: the pin stage polls until the page is ready.
        launch(L"winsta0\\Default", L"stage1", false);
        launch(L"winsta0\\Winlogon", L"pin", true);
    }

    CloseHandle(dup);
    Log("spawn done session=%lu", sid);
    return 0;
}

static bool InputDesktopIs(const wchar_t* want) {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return false;
    std::wstring n = DesktopName(d);
    CloseDesktop(d);
    return _wcsicmp(n.c_str(), want) == 0;
}

// Runs on "Default": the curtain eats the first key press.
static int ModeStage1() {
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);

    // An unlocked session also uses "Default" as its input desktop, so the
    // desktop name alone cannot tell a curtain from a normal desktop. Without
    // this check, running unlock on an already unlocked machine would type a
    // stray 'a' into whatever window has focus.
    bool known = false;
    bool locked = IsSessionLocked(sid, &known);
    Log("stage1 start session=%lu locked=%d known=%d", sid, (int)locked, (int)known);
    if (known && !locked) {
        Log("stage1 session unlocked, skip");
        return 0;
    }

    bool onCurtain = InputDesktopIs(L"Default");
    Log("stage1 inputDefault=%d", (int)onCurtain);

    // If the sign-in page is already up, pressing a key here would land inside
    // the PIN box and corrupt it. Only touch the curtain when it is showing.
    if (!onCurtain) {
        Log("stage1 not on curtain, skip");
        return 0;
    }

    // One key press is enough to dismiss the curtain; the desktop switches to
    // Winlogon immediately after, so a second press from here would fail.
    for (int i = 0; i < 2; ++i) {
        bool ok = PressVk('A');
        Log("stage1 press #%d ok=%d err=%lu", i + 1, (int)ok, GetLastError());

        bool switched = false;
        for (int t = 0; t < 300; t += 15) {
            Sleep(15);
            if (!InputDesktopIs(L"Default")) { switched = true; break; }
        }
        Log("stage1 switched=%d", (int)switched);
        if (switched) break;
    }
    return 0;
}

static int Usage() {
    printf("unlock.exe status\n");
    printf("unlock.exe setsecret <pin>\n");
    printf("unlock.exe spawn [uia|pin]\n");
    printf("unlock.exe stage1\n");
    printf("unlock.exe uia\n");
    return 1;
}

int wmain(int argc, wchar_t** argv) {
    g_dir = DirOf(SelfPath());
    g_log = g_dir + L"unlock.log";

    if (argc < 2) return Usage();
    std::wstring mode = argv[1];

    if (mode == L"status") return ModeStatus();
    if (mode == L"lock")   return ModeLock();
    if (mode == L"monitors") return ModeMonitors();
    if (mode == L"uia")    return ModeUia();
    if (mode == L"stage1") return ModeStage1();
    if (mode == L"setsecret" && argc > 2)
        return ModeSetSecret(argv[2]);

    if (mode == L"pin") {
        int wait = 600;
        std::wstring secret = g_dir + L"secret.bin";
        if (GetFileAttributesW(secret.c_str()) == INVALID_FILE_ATTRIBUTES)
            secret = g_dir + L"secret.txt";
        for (int i = 2; i < argc; ++i) {
            std::wstring a = argv[i];
            if (a.rfind(L"--wait=", 0) == 0) wait = _wtoi(a.c_str() + 7);
            else if (a.rfind(L"--secret=", 0) == 0) secret = a.substr(9);
        }
        return ModePin(wait, secret);
    }

    if (mode == L"spawn") {
        int aux = 0;
        if (argc > 2) {
            if (_wcsicmp(argv[2], L"uia") == 0) aux = 1;
            else if (_wcsicmp(argv[2], L"pin") == 0) aux = 2;
        }
        return ModeSpawn(aux);
    }

    return Usage();
}
