// spotify.cpp  --  Spotify through Windows' media controls (SMTC) and the per-app volume mixer.
#include "spotify.hpp"
#include "mixer_session.hpp"
#include "mixer_record.hpp"
#include <map>
#include <wrl/client.h>
#include "apple_music.hpp"
#include "spotify_capture.hpp"
#include "spotify_playback.hpp"
#include "linux_bridge.hpp"

#include <windows.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <propsys.h>
#include <tlhelp32.h>
#include <winhttp.h>
#include <winreg.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <vector>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <cwctype>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <cstdlib>

namespace fm {
namespace {

using namespace winrt::Windows::Media::Control;

LogFn g_log = nullptr;
bool g_in_helper = false;
SpotifySelection g_selection;
std::thread g_service;
std::mutex g_service_mu;
std::condition_variable g_service_cv;
bool g_available = false, g_capture = false, g_stopping = false;
std::atomic<bool> g_quit{false};
std::mutex g_mu;
SpotifyState g_state;
enum : LONG { kCmdNext = 1, kCmdPrev = 2, kCmdShuffleOn = 3, kCmdShuffleOff = 4, kCmdRepeatOff = 5,
              kCmdRepeatOn = 100 };   // kCmdRepeatOn + n: repeat the song n more times (0 = until stopped)
std::deque<LONG> g_cmds;
std::atomic<SpotifyPlayback> g_playback{};
const char* const kName[6] = {"", "Spotify", "Apple Music", "TIDAL", "media app", "Yandex Music"};
const wchar_t* const kYandexExe = L"\u042F\u043D\u0434\u0435\u043A\u0441 \u041C\u0443\u0437\u044B\u043A\u0430.exe";
std::atomic<int> g_seek_ms{0};

#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring lower(std::wstring s)
{
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

// Spotify, or Spotifast (a lighter Spotify app: spotifast.exe, issue #65); "spotify" is not in "spotifast".
bool is_spotify_app(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    return a.find(L"spotify") != std::wstring::npos || a.find(L"spotifast") != std::wstring::npos;
}
bool is_tidal_app(const std::wstring& aumid) { return lower(aumid).find(L"tidal") != std::wstring::npos; }   // com.squirrel.TIDAL.TIDAL
// The Yandex Music desktop app (ru.yandex.desktop.music) or the older Store app (...Yandex.Music_...).
// Not Yandex Browser: that one is a browser with music.yandex.ru (or anything else) open.
bool is_yandex_app(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    return a.find(L"yandex.desktop.music") != std::wstring::npos || a.find(L"yandex.music") != std::wstring::npos ||
           a.find(L"yandexmusic") != std::wstring::npos;
}
bool same_name(const std::wstring& a, const std::wstring& b)
{
    return CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}
// Any media app (#113): a player that isn't one of the dedicated sources.
bool is_other_app(const std::wstring& aumid)
{
    return !aumid.empty() && !is_spotify_app(aumid) && !is_tidal_app(aumid) && !apple_is_app(aumid) && !is_yandex_app(aumid);
}
bool is_app(int target, const std::wstring& aumid)
{
    if (target == 4) return is_other_app(aumid);
    if (target == 5) return is_yandex_app(aumid);
    return target == 1 ? is_spotify_app(aumid) : target == 3 ? is_tidal_app(aumid) : apple_is_app(aumid);
}

// ---- mixer guard (in the game process) ------------------------------------------------------
// While an app is recorded through the game, its mixer volume is turned almost to zero
// (about -66 dB), and Windows remembers that level for the app. A normal exit gives the volume
// back, but if the game ends without the plugin's shutdown (a crash, the process being killed),
// the app can stay silent outside the game. Also, a new sound stream of the app can take the
// remembered level. So:
// - the level left by the recording is never taken as the app's own volume (MixerSession::own_level);
// - every app the mod turns down is written to %LOCALAPPDATA%\gta6-custom-radio\mixer-guard.txt;
// - if the game crashes, an unhandled-exception filter in the game process turns those apps back up
//   (to the volume they had, or full volume) before the process ends; it then passes the crash on;
// - a normal exit turns them back up itself (the controller restores the mixer when it stops);
// - if the game is killed and neither could run, the next start of the game does the same check.
// No separate process is started: Windows Defender flags a separate process that loads an unsigned .asi.
struct GuardShared {
    volatile LONG count;
    struct App { wchar_t exe[64]; float original; } apps[32];
};
DWORD g_game_pid = 0;                 // the game whose guard keeps the list (also set in the helper)
HANDLE g_guard_map = nullptr;
GuardShared* g_guard = nullptr;
std::mutex g_guard_mu;

std::wstring guard_name(DWORD pid) { return L"Local\\GTA6CustomRadio_MixerGuard_" + std::to_wstring(pid); }
// Exists while a game with the plugin runs: a guard never turns apps up under a running game.
const wchar_t* const kGameRunning = L"Local\\GTA6CustomRadio_GameRunning";

std::wstring guard_file()
{
    wchar_t base[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    const std::wstring dir = std::wstring(base) + L"\\gta6-custom-radio";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\mixer-guard.txt";
}

bool guard_map(DWORD pid, bool create)
{
    g_guard_map = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(GuardShared), guard_name(pid).c_str())
                         : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, guard_name(pid).c_str());
    if (!g_guard_map) return false;
    g_guard = static_cast<GuardShared*>(MapViewOfFile(g_guard_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(GuardShared)));
    if (!g_guard) { CloseHandle(g_guard_map); g_guard_map = nullptr; return false; }
    if (create) memset(g_guard, 0, sizeof(GuardShared));
    return true;
}

// The saved list: one line per app, "<original volume>\t<exe name>".
std::vector<std::pair<std::wstring, float>> guard_read_file()
{
    std::vector<std::pair<std::wstring, float>> out;
    const std::wstring path = guard_file();
    FILE* f = path.empty() ? nullptr : _wfopen(path.c_str(), L"rb");
    if (!f) return out;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char* tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        std::string name = tab + 1;
        while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
        if (name.empty()) continue;
        const int len = MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, nullptr, 0);
        std::wstring w(len > 0 ? len - 1 : 0, L'\0');
        if (len > 0) MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, w.data(), len);
        out.push_back({w, (float)atof(line)});
    }
    fclose(f);
    return out;
}

void guard_write_file_locked()
{
    const std::wstring path = guard_file();
    if (path.empty() || !g_guard) return;
    const LONG count = std::clamp<LONG>(LONG(g_guard->count), 0, 32);
    if (count == 0) { DeleteFileW(path.c_str()); return; }
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return;
    for (LONG i = 0; i < count; ++i) {
        char name[256] = {};
        WideCharToMultiByte(CP_UTF8, 0, g_guard->apps[i].exe, -1, name, sizeof name, nullptr, nullptr);
        fprintf(f, "%.4f\t%s\n", g_guard->apps[i].original, name);
    }
    fclose(f);
}

// Called whenever the mod turns an app's mixer session down to the recording level.
void guard_mark(const std::wstring& exe, float original)
{
    if (exe.empty()) return;
    std::lock_guard<std::mutex> lk(g_guard_mu);
    if (!g_guard && g_game_pid) guard_map(g_game_pid, false);
    if (!g_guard) return;
    const LONG count = std::clamp<LONG>(LONG(g_guard->count), 0, 32);
    for (LONG i = 0; i < count; ++i)
        if (same_name(g_guard->apps[i].exe, exe)) return;
    if (count >= 32) return;
    wcsncpy_s(g_guard->apps[count].exe, exe.c_str(), _TRUNCATE);
    g_guard->apps[count].original = MixerSession::own_level(original);
    InterlockedExchange(&g_guard->count, count + 1);
    guard_write_file_locked();
}

// Turns the listed apps' sessions that are still at the recording level back up. Returns, per app,
// whether it has a sound session right now (seen: nothing more to do for it).
std::vector<char> guard_heal(const std::vector<std::pair<std::wstring, float>>& apps)
{
    std::vector<char> seen(apps.size(), 0);
    if (apps.empty()) return seen;
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en))))
        return seen;
    IMMDeviceCollection* devs = nullptr;
    UINT ndev = 0;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) devs->GetCount(&ndev);
    for (UINT d = 0; d < ndev; ++d) {
        IMMDevice* dev = nullptr;
        if (FAILED(devs->Item(d, &dev))) continue;
        IAudioSessionManager2* mgr = nullptr;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr)))) {
            IAudioSessionEnumerator* list = nullptr;
            if (SUCCEEDED(mgr->GetSessionEnumerator(&list))) {
                int count = 0;
                list->GetCount(&count);
                for (int i = 0; i < count; ++i) {
                    IAudioSessionControl* ctl = nullptr;
                    if (FAILED(list->GetSession(i, &ctl))) continue;
                    IAudioSessionControl2* ctl2 = nullptr;
                    if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&ctl2)))) {
                        DWORD pid = 0;
                        ctl2->GetProcessId(&pid);
                        wchar_t path[MAX_PATH] = {};
                        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                            DWORD n = MAX_PATH;
                            QueryFullProcessImageNameW(h, 0, path, &n);
                            CloseHandle(h);
                        }
                        std::wstring exe = path;
                        exe = exe.substr(exe.find_last_of(L'\\') + 1);
                        for (size_t a = 0; a < apps.size(); ++a) {
                            if (!same_name(apps[a].first, exe)) continue;
                            seen[a] = 1;
                            ISimpleAudioVolume* vol = nullptr;
                            if (SUCCEEDED(ctl->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&vol)))) {
                                float v = 0.f;
                                if (SUCCEEDED(vol->GetMasterVolume(&v)) && MixerSession::left_quiet(v)) {
                                    const float back = apps[a].second > 0.0011f && apps[a].second <= 1.f ? apps[a].second : 1.0f;
                                    vol->SetMasterVolume(back, nullptr);
                                }
                                vol->Release();
                            }
                        }
                        ctl2->Release();
                    }
                    ctl->Release();
                }
                list->Release();
            }
            mgr->Release();
        }
        dev->Release();
    }
    if (devs) devs->Release();
    en->Release();
    return seen;
}

std::vector<std::pair<std::wstring, float>> guard_list()
{
    std::vector<std::pair<std::wstring, float>> out;
    std::lock_guard<std::mutex> lk(g_guard_mu);
    if (!g_guard) return out;
    const LONG count = std::clamp<LONG>(LONG(g_guard->count), 0, 32);
    for (LONG i = 0; i < count; ++i) out.push_back({g_guard->apps[i].exe, g_guard->apps[i].original});
    return out;
}

void guard_install_crash_filter();
void guard_install_exit_hooks();

// Started once per game run, from the game (not from the helper).
void guard_start()
{
    static HANDLE running = nullptr;
    if (running) return;
    running = CreateMutexW(nullptr, FALSE, kGameRunning);
    guard_install_crash_filter();
    guard_install_exit_hooks();
    g_game_pid = GetCurrentProcessId();
    {
        std::lock_guard<std::mutex> lk(g_guard_mu);
        if (!guard_map(g_game_pid, true)) return;
        // Apps left almost silent by an earlier run that crashed or was killed.
        const auto left = guard_read_file();
        if (!left.empty()) {
            const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const auto seen = guard_heal(left);
            if (SUCCEEDED(co)) CoUninitialize();
            LONG n = 0;
            for (size_t i = 0; i < left.size() && n < 32; ++i)
                if (!seen[i]) {   // not running now: a later start checks it again
                    wcsncpy_s(g_guard->apps[n].exe, left[i].first.c_str(), _TRUNCATE);
                    g_guard->apps[n].original = left[i].second;
                    ++n;
                }
            InterlockedExchange(&g_guard->count, n);
            guard_write_file_locked();
            L("media: checked the Windows volume mixer for apps left silent by an earlier run (%zu)", left.size());
        }
    }
}

// Crash recovery inside the game process. Reads the saved list without locks (the crashing thread
// may hold them) and turns the listed apps that are still at the recording level back up.
void guard_crash_restore()
{
    const std::wstring path = guard_file();
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    const auto left = guard_read_file();
    if (left.empty()) return;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const auto seen = guard_heal(left);
    if (SUCCEEDED(co)) CoUninitialize();
    std::vector<std::pair<std::wstring, float>> rest;
    for (size_t i = 0; i < left.size(); ++i)
        if (!seen[i]) rest.push_back(left[i]);   // not running now: the next start checks it again
    if (rest.empty()) { DeleteFileW(path.c_str()); return; }
    if (rest.size() == left.size()) return;
    if (FILE* f = _wfopen(path.c_str(), L"wb")) {
        for (const auto& [exe, original] : rest) {
            char name[256] = {};
            WideCharToMultiByte(CP_UTF8, 0, exe.c_str(), -1, name, sizeof name, nullptr, nullptr);
            fprintf(f, "%.4f\t%s\n", original, name);
        }
        fclose(f);
    }
}

LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter = nullptr;
volatile LONG g_crash_restored = 0;

LONG WINAPI guard_crash_filter(EXCEPTION_POINTERS* info)
{
    if (InterlockedExchange(&g_crash_restored, 1) == 0) guard_crash_restore();
    // Never swallow the crash: hand it to the filter that was installed before ours.
    if (g_prev_filter && g_prev_filter != &guard_crash_filter) return g_prev_filter(info);
    return EXCEPTION_CONTINUE_SEARCH;
}

void guard_install_crash_filter()
{
    static bool installed = false;
    if (installed) return;
    installed = true;
    g_prev_filter = SetUnhandledExceptionFilter(&guard_crash_filter);
}

// Normal exit without the plugin's shutdown (the runner ends the process itself): the C runtime
// runs atexit handlers during ExitProcess, while COM audio calls still work. Idempotent.
void guard_exit_restore()
{
    guard_crash_restore();
}

// The game's main window (visible, unowned, not one of the plugin's overlay windows).
BOOL CALLBACK guard_find_window(HWND w, LPARAM out)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
    wchar_t cls[64] = {};
    GetClassNameW(w, cls, 64);
    if (!wcsncmp(cls, L"GTA6CR_", 7)) return TRUE;
    RECT r{};
    GetClientRect(w, &r);
    if (r.right - r.left < 320) return TRUE;
    *reinterpret_cast<HWND*>(out) = w;
    return FALSE;
}

HWND g_exit_hwnd = nullptr;
WNDPROC g_exit_prev_proc = nullptr;

LRESULT CALLBACK guard_exit_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    // Closing the window (Exit Game, Alt+F4, the close button): give the apps their volume back
    // before the game tears down, in case the process is then ended without any cleanup.
    if (m == WM_CLOSE || m == WM_DESTROY || m == WM_NCDESTROY || (m == WM_ENDSESSION && w) ||
        (m == WM_SYSCOMMAND && (w & 0xFFF0) == SC_CLOSE))
        guard_crash_restore();
    const WNDPROC prev = g_exit_prev_proc;
    return prev ? CallWindowProcW(prev, h, m, w, l) : DefWindowProcW(h, m, w, l);
}

// Subclasses the game window once it exists (checked from the controller every ~250 ms).
void guard_hook_window()
{
    if (g_in_helper) return;
    if (g_exit_hwnd && IsWindow(g_exit_hwnd) &&
        reinterpret_cast<WNDPROC>(GetWindowLongPtrW(g_exit_hwnd, GWLP_WNDPROC)) == &guard_exit_wndproc)
        return;
    if (g_exit_hwnd && IsWindow(g_exit_hwnd)) return;   // someone else subclassed after us: leave it
    HWND game = nullptr;
    EnumWindows(guard_find_window, reinterpret_cast<LPARAM>(&game));
    if (!game) return;
    const LONG_PTR prev = SetWindowLongPtrW(game, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&guard_exit_wndproc));
    if (!prev) return;
    g_exit_prev_proc = reinterpret_cast<WNDPROC>(prev);
    g_exit_hwnd = game;
}

void guard_install_exit_hooks()
{
    static bool installed = false;
    if (installed || g_in_helper) return;
    installed = true;
    std::atexit(&guard_exit_restore);
}


bool is_browser(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    // Apps that show web pages inside themselves (OBS, Discord, Teams, ...) use Edge's web view
    // (msedgewebview2.exe): those aren't a browser with the web player open.
    if (a.find(L"webview") != std::wstring::npos) return false;
    if (is_yandex_app(a)) return false;
    for (const wchar_t* b : {L"chrome", L"msedge", L"firefox", L"opera", L"brave", L"vivaldi", L"yandex", L"308046b0af4a39cb"})
        if (a.find(b) != std::wstring::npos) return true;
    return false;
}

// The player's process names in the Windows volume mixer.
std::vector<std::wstring> mixer_names(const std::wstring& aumid)
{
    const std::wstring a = lower(aumid);
    if (is_spotify_app(a)) return {L"spotify.exe", L"spotifast.exe"};
    if (is_tidal_app(a)) return {L"tidalplayer.exe", L"tidal.exe"};   // TIDAL renders its audio in TIDALPlayer.exe
    if (is_yandex_app(a)) return {kYandexExe, L"yandex.music.exe", L"yandexmusic.exe"};
    if (apple_is_app(a)) return apple_mixer_names();
    if (a.find(L"yandex") != std::wstring::npos) return {L"browser.exe"};   // Yandex Browser
    if (a.find(L"msedge") != std::wstring::npos) return {L"msedge.exe"};
    if (a.find(L"firefox") != std::wstring::npos || a.find(L"308046b0af4a39cb") != std::wstring::npos) return {L"firefox.exe"};
    if (a.find(L"opera") != std::wstring::npos) return {L"opera.exe"};
    if (a.find(L"brave") != std::wstring::npos) return {L"brave.exe"};
    if (a.find(L"vivaldi") != std::wstring::npos) return {L"vivaldi.exe"};
    return {L"chrome.exe"};
}

// The program (lower-case "name.exe") of a process id; empty if it can't be read.
std::wstring exe_of_pid(DWORD pid)
{
    std::wstring name;
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH];
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, path, &n)) {
            name.assign(path, n);
            const size_t slash = name.find_last_of(L"\\/");
            if (slash != std::wstring::npos) name = name.substr(slash + 1);
        }
        CloseHandle(h);
    }
    return lower(name);
}

// A player Windows lists only by an id (no program name), such as Helium's "Helium.TRIUVDAG...": the program of the
// window that carries that id (browsers built on Chromium mark their windows so), else a running "<first part>.exe".
std::wstring exe_from_windows(const std::wstring& aumid)
{
    struct Find { const std::wstring* id; DWORD pid = 0; } f{&aumid};
    // PKEY_AppUserModel_ID ({9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3}, 5), here so no extra library is needed.
    static const PROPERTYKEY kAumid = {{0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};
    EnumWindows([](HWND w, LPARAM p) -> BOOL {
        auto& f = *reinterpret_cast<Find*>(p);
        if (!IsWindowVisible(w)) return TRUE;
        IPropertyStore* store = nullptr;
        if (FAILED(SHGetPropertyStoreForWindow(w, IID_PPV_ARGS(&store))) || !store) return TRUE;
        PROPVARIANT v;
        PropVariantInit(&v);
        bool match = false;
        if (SUCCEEDED(store->GetValue(kAumid, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
            match = _wcsicmp(v.pwszVal, f.id->c_str()) == 0;
        PropVariantClear(&v);
        store->Release();
        if (match) { GetWindowThreadProcessId(w, &f.pid); return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&f));
    if (f.pid) {
        const std::wstring exe = exe_of_pid(f.pid);
        if (!exe.empty()) return exe;
    }
    // "<Name>.<anything>" with a running "<name>.exe".
    const size_t dot = aumid.find(L'.');
    if (dot == 0 || dot == std::wstring::npos) return {};
    const std::wstring want = lower(aumid.substr(0, dot)) + L".exe";
    std::wstring found;
    if (HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{sizeof pe};
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
            if (!_wcsicmp(pe.szExeFile, want.c_str())) { found = want; break; }
        CloseHandle(snap);
    }
    return found;
}

// Any media app (#113): the program whose sound is recorded and turned down, from what Windows calls the player:
// a browser, a desktop program whose name is "<something>.exe", or the program of the window that carries the
// player's id. Empty when it can't be told (a Store app): that one plays directly, not through the game.
std::wstring other_exe(const std::wstring& aumid)
{
    if (is_browser(aumid)) return mixer_names(aumid).front();
    std::wstring a = lower(aumid);
    const size_t slash = a.find_last_of(L"\\/");
    if (slash != std::wstring::npos) a = a.substr(slash + 1);
    if (a.size() > 4 && a.compare(a.size() - 4, 4, L".exe") == 0 && a.find(L'!') == std::wstring::npos) return a;
    if (aumid.find(L'!') != std::wstring::npos) return {};   // a Store app's id ("Package!App"): its own sandbox
    // Looked up at most every 5 s per player (this is asked on every poll).
    static std::wstring s_id, s_exe;
    static ULONGLONG s_at = 0;
    if (aumid != s_id || GetTickCount64() - s_at > 5000) {
        s_id = aumid;
        s_exe = exe_from_windows(aumid);
        s_at = GetTickCount64();
    }
    return s_exe;
}

// What the mod turned down, kept on disk until it is turned back up (#126). Only the controlling thread uses it.
MixerRecord g_mixer_record;

// Only the controlling thread (in process or in the helper) owns mixer writes.
// Hold a reference to exactly the session touched, not every future stream of
// the same executable. Delayed release lets an outgoing player pause first.
struct MixerSessions {
    struct Entry {
        Microsoft::WRL::ComPtr<ISimpleAudioVolume> volume;
        MixerSession level;
        ULONGLONG due=0;
    };
    std::map<std::wstring,Entry> sessions;
    void release_later(){
        const auto due=GetTickCount64()+1200;
        for(auto& [id,e]:sessions) if(!e.due)e.due=due;
    }
    void restore_due(ULONGLONG now){
        bool any=false;
        for(auto it=sessions.begin();it!=sessions.end();){
            auto& e=it->second;
            if(e.due && now>=e.due){
                e.level.restore(e.volume.Get());
                it=sessions.erase(it);
                any=true;
            }else ++it;
        }
        if(any && sessions.empty())g_mixer_record.clear();
    }
    void restore_all(){
        const bool had=!sessions.empty();
        for(auto& [id,e]:sessions)e.level.restore(e.volume.Get());
        sessions.clear();
        if(had)g_mixer_record.clear();
    }
    ~MixerSessions(){restore_all();}
};
int set_mixer_volume(MixerSessions& owner,const std::vector<std::wstring>& names,float v,bool unmute=false,
                     SpotifyMixerCheck* check=nullptr)
{
    int changed = 0;
    v = std::clamp(v, 0.0f, 1.0f);
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en)))) {
        if (check) check->failed = true;
        return 0;
    }
    IMMDeviceCollection* devs = nullptr;
    UINT ndev = 0;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) devs->GetCount(&ndev);
    if (check && !ndev) check->failed = true;
    for (UINT d = 0; d < ndev; ++d) {
        IMMDevice* dev = nullptr;
        if (FAILED(devs->Item(d, &dev))) continue;
        IAudioSessionManager2* mgr = nullptr;
        if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr)))) {
            IAudioSessionEnumerator* list = nullptr;
            if (SUCCEEDED(mgr->GetSessionEnumerator(&list))) {
                int count = 0;
                list->GetCount(&count);
                for (int i = 0; i < count; ++i) {
                    IAudioSessionControl* ctl = nullptr;
                    if (FAILED(list->GetSession(i, &ctl))) continue;
                    IAudioSessionControl2* ctl2 = nullptr;
                    if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void**>(&ctl2)))) {
                        DWORD pid = 0;
                        ctl2->GetProcessId(&pid);
                        wchar_t path[MAX_PATH] = {};
                        if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                            DWORD n = MAX_PATH;
                            QueryFullProcessImageNameW(h, 0, path, &n);
                            CloseHandle(h);
                        }
                        std::wstring exe = path;
                        exe = exe.substr(exe.find_last_of(L'\\') + 1);
                        if (std::any_of(names.begin(), names.end(), [&](const std::wstring& n) { return same_name(n, exe); })) {
                            bool quiet = false;
                            ISimpleAudioVolume* vol = nullptr;
                            if (SUCCEEDED(ctl->QueryInterface(__uuidof(ISimpleAudioVolume), reinterpret_cast<void**>(&vol)))) {
                                LPWSTR id=nullptr;
                                if(SUCCEEDED(ctl2->GetSessionInstanceIdentifier(&id)) && id){
                                    auto& entry=owner.sessions[id];
                                    CoTaskMemFree(id);
                                    entry.volume=vol;
                                    entry.due=0;
                                    float now_level=0.f;
                                    const float base=SUCCEEDED(vol->GetMasterVolume(&now_level))
                                                         ? g_mixer_record.baseline(exe,now_level) : -1.f;
                                    if(entry.level.apply(vol,v,unmute,base))++changed;
                                    if(entry.level.volume_owned)g_mixer_record.note(exe,entry.level.original);
                                    if(MixerSession::left_quiet(v))guard_mark(exe,entry.level.original);
                                    float actual;
                                    quiet = check && SUCCEEDED(vol->GetMasterVolume(&actual)) && MixerSession::same(actual,v);
                                }
                                vol->Release();
                            }
                            if (check) check->observe(quiet);
                        }
                        ctl2->Release();
                    }
                    ctl->Release();
                }
                list->Release();
            }
            mgr->Release();
        }
        dev->Release();
    }
    if (devs) devs->Release();
    en->Release();
    return changed;
}

// Windows only says a browser is playing, not which site. The Spotify (and Apple Music) web player always
// names the song's album; a YouTube video or most other sites don't. So with player=auto a browser only
// counts when what it plays has an album, and a YouTube tab isn't taken for the web player.
bool has_album(GlobalSystemMediaTransportControlsSession const& s)
{
    try {
        const auto p = s.TryGetMediaPropertiesAsync().get();
        return p && !p.AlbumTitle().empty();
    } catch (...) {
        return false;
    }
}

// The song's cover picture, as the player publishes it to Windows' media controls (Spotify's album
// art, for one). The encoded picture (JPEG, PNG, …), read once per song.
std::shared_ptr<const std::vector<uint8_t>> read_thumbnail(GlobalSystemMediaTransportControlsSessionMediaProperties const& p)
{
    try {
        const auto ref = p.Thumbnail();
        if (!ref) return {};
        const auto stream = ref.OpenReadAsync().get();
        if (!stream) return {};
        const uint64_t size = stream.Size();
        if (!size || size > (8u << 20)) return {};
        winrt::Windows::Storage::Streams::DataReader reader(stream.GetInputStreamAt(0));
        if (!reader.LoadAsync((uint32_t)size).get()) return {};
        std::vector<uint8_t> bytes((size_t)size);
        reader.ReadBytes(winrt::array_view<uint8_t>(bytes.data(), bytes.data() + bytes.size()));
        return std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
    } catch (...) {
        return {};
    }
}

// Picks the player session for the target: its app first (unless player=browser), then a browser.
GlobalSystemMediaTransportControlsSession pick(GlobalSystemMediaTransportControlsSessionManager const& mgr, int target, std::string_view player)
{
    GlobalSystemMediaTransportControlsSession app{nullptr}, browser{nullptr}, any_browser{nullptr};
    if (target == 4) {
        // Any media app: the one playing; then the one Windows shows as current; then any.
        GlobalSystemMediaTransportControlsSession first{nullptr};
        for (auto const& s : mgr.GetSessions()) {
            if (!is_other_app(std::wstring{s.SourceAppUserModelId()})) continue;
            if (!first) first = s;
            const auto pb = s.GetPlaybackInfo();
            if (pb && pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing) return s;
        }
        if (auto c = mgr.GetCurrentSession(); c && is_other_app(std::wstring{c.SourceAppUserModelId()})) return c;
        return first;
    }
    if (target < 1 || target > 5) return app;
    for (auto const& s : mgr.GetSessions()) {
        const std::wstring id{s.SourceAppUserModelId()};
        if (!app && is_app(target, id)) app = s;
        else if (is_browser(id)) {
            if (!any_browser) any_browser = s;
            if (!browser && has_album(s)) browser = s;
        }
    }
    if (player == "app") return app;
    if (player == "browser") return any_browser;
    return app ? app : browser;
}

void launch_app(int target)
{
    if (target == 1) ShellExecuteW(nullptr, L"open", L"spotify:", nullptr, nullptr, SW_SHOWMINNOACTIVE);
    else if (target == 3) ShellExecuteW(nullptr, L"open", L"tidal:", nullptr, nullptr, SW_SHOWMINNOACTIVE);   // protocol registered by the TIDAL desktop app
    else if (target == 5) {
        wchar_t base[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
        const std::wstring exe = (n && n < MAX_PATH) ? std::wstring(base) + L"\\Programs\\YandexMusic\\" + kYandexExe : std::wstring{};
        if (!exe.empty() && GetFileAttributesW(exe.c_str()) != INVALID_FILE_ATTRIBUTES)
            ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, nullptr, SW_SHOWMINNOACTIVE);
        else
            ShellExecuteW(nullptr, L"open", L"explorer.exe", L"shell:AppsFolder\\ru.yandex.desktop.music", nullptr, SW_SHOWMINNOACTIVE);
    }
    else apple_launch_app();
}

bool start_helper();

void queue(LONG c)
{
    std::lock_guard<std::mutex> lk(g_mu);
    g_cmds.push_back(c);
}

// Under Wine: hand the wishes to the Linux bridge and take the player's state from it, in place of
// Windows' media controls. Returns when the controller is told to quit.
void run_linux_bridge()
{
    BridgeFile file;
    auto* c = static_cast<BridgeControl*>(file.open(L"control.bin", sizeof(BridgeControl)));
    if (!c) {
        L("spotify: couldn't open the file shared with the Linux bridge (%lu)", GetLastError());
        return;
    }
    c->want_play = 0;
    c->activation = 0;
    c->seek_total_ms = 0;
    c->volume = 0.f;
    c->cmd_w = 0;
    c->closing = 0;
    c->magic = kBridgeMagic;
    MemoryBarrier();
    c->session = static_cast<uint32_t>(GetTickCount64()) | 1u;
    L("spotify: running on Linux: Spotify is steered through the bridge");
    uint32_t beat = c->bridge_beat;
    ULONGLONG beat_at = 0;
    int told = -1;   // last thing said about the bridge: 1 here, 0 gone
    int chosen = 0;
    uint32_t old_state = 0;   // state_seq when Spotify was chosen: until it moves on, the file tells the past
    while (!g_quit) {
        Sleep(20);
        const ULONGLONG now = GetTickCount64();
        c->game_beat = c->game_beat + 1;
        const auto request = g_playback.load();
        c->volume = request.volume;
        c->activation = g_selection.current();
        c->want_play = request.playing;
        if (const int ms = g_seek_ms.exchange(0)) c->seek_total_ms += ms;
        if (c->bridge_beat != beat) { beat = c->bridge_beat; beat_at = now; }
        const bool here = beat_at && now - beat_at < kBridgeStaleMs;
        if (here != (told == 1) && (here || now - beat_at > 5000)) {
            told = here ? 1 : 0;
            L(here ? "spotify: the Linux bridge answers" : "spotify: the Linux bridge isn't running, so Spotify can't be used");
        }
        const int target = SpotifySelection::target(g_selection.current());
        std::lock_guard<std::mutex> lk(g_mu);
        while (!g_cmds.empty()) {
            c->cmds[c->cmd_w % 16] = static_cast<uint32_t>(g_cmds.front());
            g_cmds.pop_front();
            MemoryBarrier();
            c->cmd_w = c->cmd_w + 1;
        }
        if (target != chosen) { chosen = target; old_state = c->state_seq; }
        if (!here || target != 1) {
            g_state = SpotifyState{};
            g_state.target = target;
            continue;
        }
        const uint32_t a = c->state_seq;
        if (a == old_state) { g_state = SpotifyState{}; continue; }   // a moment without an answer is not "Spotify is closed"
        MemoryBarrier();
        if (a & 1) continue;
        SpotifyState st;
        st.target = 1;
        st.found = c->found != 0;
        st.playing = c->playing != 0;
        st.desktop_app = true;
        st.song_id = c->song_id;
        st.repeat = c->repeating != 0;
        st.pos_s = c->pos_s;
        st.len_s = c->len_s;
        st.title.assign(c->title, strnlen(c->title, sizeof c->title - 1));
        st.artist.assign(c->artist, strnlen(c->artist, sizeof c->artist - 1));
        MemoryBarrier();
        if (c->state_seq == a) g_state = std::move(st);
    }
    c->want_play = 0;
    c->closing = 1;
}

// The apps the mod turned down last time and couldn't turn back up (the game closed first): back to their level.
// One that isn't open now is put back when the mod next finds it, through the record's baseline.
void repair_left_turned_down()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&repair_left_turned_down), &self);
    wchar_t path[MAX_PATH * 2] = {};
    GetModuleFileNameW(self, path, MAX_PATH * 2);
    std::wstring dir = path;
    dir = dir.substr(0, dir.find_last_of(L'\\') + 1) + L"gta6-custom-radio";
    if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    g_mixer_record.file = dir + L"\\mixer-restore.txt";
    g_mixer_record.load();
    if (g_mixer_record.volumes.empty()) return;
    std::vector<std::wstring> names;
    for (const auto& [exe, v] : g_mixer_record.volumes) names.push_back(exe);
    // set_mixer_volume's own lease, given back at once: it writes the kept level and leaves it there.
    for (const auto& [exe, v] : g_mixer_record.volumes)
        L("media: %s was left turned down last time (the game closed before the mod could turn it back up); "
          "turning it back up to %.0f%%", narrow(exe).c_str(), v * 100.0f);
    {
        MixerSessions once;
        for (const auto& [exe, v] : g_mixer_record.volumes) set_mixer_volume(once, {exe}, v);
        for (auto& [id, e] : once.sessions) e.level = {};   // not ours to turn back down
    }
}

void run()
{
    if (under_wine()) { run_linux_bridge(); return; }
    apple_music_init(g_log);
    GlobalSystemMediaTransportControlsSessionManager mgr{nullptr};
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        mgr = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
    } catch (winrt::hresult_error const& e) {
        L("spotify: Windows media controls unavailable in this process (0x%08X)", (unsigned)e.code().value);
    } catch (...) {
        L("spotify: Windows media controls unavailable in this process");
    }
    repair_left_turned_down();
    if (!mgr && g_in_helper) {
        // Error 0x80070422 = a Windows service this needs is disabled: list the disabled services.
        if (SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE)) {
            DWORD need = 0, count = 0, resume = 0;
            EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32 | SERVICE_USER_SERVICE, SERVICE_STATE_ALL, nullptr, 0,
                                  &need, &count, &resume, nullptr);
            std::vector<BYTE> buf(need + 4096);
            resume = 0;
            if (EnumServicesStatusExW(scm, SC_ENUM_PROCESS_INFO, SERVICE_WIN32 | SERVICE_USER_SERVICE, SERVICE_STATE_ALL,
                                      buf.data(), (DWORD)buf.size(), &need, &count, &resume, nullptr)) {
                auto* e = reinterpret_cast<ENUM_SERVICE_STATUS_PROCESSW*>(buf.data());
                std::string off;
                for (DWORD i = 0; i < count; ++i) {
                    SC_HANDLE sv = OpenServiceW(scm, e[i].lpServiceName, SERVICE_QUERY_CONFIG);
                    if (!sv) continue;
                    DWORD n2 = 0;
                    QueryServiceConfigW(sv, nullptr, 0, &n2);
                    std::vector<BYTE> cb(n2 + 16);
                    auto* qc = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(cb.data());
                    if (QueryServiceConfigW(sv, qc, (DWORD)cb.size(), &n2) && qc->dwStartType == SERVICE_DISABLED) {
                        std::string n = narrow(e[i].lpServiceName);
                        if (off.size() + n.size() > 150) { L("spotify: disabled services: %s", off.c_str()); off.clear(); }
                        off += (off.empty() ? "" : ", ") + n;
                    }
                    CloseServiceHandle(sv);
                }
                if (!off.empty()) L("spotify: disabled services: %s", off.c_str());
            }
            CloseServiceHandle(scm);
        }
    }
    if (!mgr) {
        // The game runner blocks them here: run the controller in a small helper process instead.
        if (!g_in_helper && start_helper()) return;
        L("media: Windows media controls aren't available, so Spotify / Apple Music can't be controlled");
        return;
    }
    std::wstring last_key, last_aumid;
    unsigned song_id = 0;
    // Cover art retry: Yandex Music often publishes the title first and the picture up to ~1-2 s later.
    int art_tries = 0;
    ULONGLONG art_retry_at = 0;
    bool art_have = false;
    // Repeat (issue #57). Spotify accepts Windows' repeat-one request and then ignores it, so the
    // controller repeats the song itself: just before it ends, back to its start. Each jump is one
    // more play; rep_left -1 = until stopped. A new song (a skip) ends it.
    bool rep_on = false;
    int rep_left = 0;
    unsigned rep_song = 0;
    ULONGLONG rep_jump_at = 0;
    bool launched = false, logged_none = false;
    float applied_vol = -1.f;
    ULONGLONG vol_check_at = 0;   // when to look at the player's sound streams again
    bool told_new_stream = false;
    int last_play = -1, cur_target = 0, last_status = -1;
    uint32_t cur_activation = 0;
    GlobalSystemMediaTransportControlsSession cur{nullptr};   // the player being steered
    bool you_paused = false;      // you paused the player in its app while Custom played it
    ULONGLONG our_pause_at = 0;   // when Custom last paused the player (its status lags behind)
    ULONGLONG play_asked_at = 0;  // when Custom last asked it to play (a play that lands mid-pause is dropped: asked again)
    bool seen_playing = false;    // playing at the last look
    bool unmute_next = false;     // unmute it with the next volume change
    ULONGLONG next_poll = 0;
    AppleWindowController apple;
    MixerSessions mixer;
    ULONGLONG lost_at = 0;               // Yandex Music: when its media session went missing (0 = it's there)
    SpotifyMixerPause pause;
    std::uint64_t mixer_deadline = 0;
    bool had_native_mixer = false; // survives a transiently missing Windows media session
    ULONGLONG fast_scan_until = 0;
    ULONGLONG window_hook_at = 0;   // next look for the game window (exit volume restore)
    ULONGLONG idle_since = 0;       // since when Custom isn't playing the app (game paused / exit menu)
    const AppleWindowHost apple_host{
        [&](float v, bool unmute) { set_mixer_volume(mixer, apple_mixer_names(), v, unmute); },
        [&]() { mixer.release_later(); },
        [&](bool play) {
            try {
                for (auto const& s : mgr.GetSessions())
                    if (apple_is_app(std::wstring{s.SourceAppUserModelId()})) {
                        if (play) s.TryPlayAsync().get(); else s.TryPauseAsync().get();
                        break;
                    }
            } catch (...) {}
        }
    };
    double seek_pos = 0;                 // Apple Music: where the last scrub sent it
    ULONGLONG seek_tick = 0, seek_hold_until = 0;

    while (!g_quit) {
        Sleep(GetTickCount64() < fast_scan_until ? 15 : 50);
        apple_music_tick();
        mixer.restore_due(GetTickCount64());
        if (GetTickCount64() >= window_hook_at) {
            window_hook_at = GetTickCount64() + 250;
            guard_hook_window();
        }
        // Custom stopped playing the app (game paused, exit menu, radio off): a menu pause keeps the
        // app quiet in the mixer on purpose, so resuming is seamless. But the game can then be closed
        // from that menu without any cleanup, and the app would stay silent. So once the app has been
        // idle for 1.5 s, give it its own volume back; playing again turns it quiet again first.
        {
            const auto idle_req = g_playback.load();
            const bool idle = !idle_req.playing && !mixer.sessions.empty();
            if (!idle) idle_since = 0;
            else if (!idle_since) idle_since = GetTickCount64();
            else if (GetTickCount64() - idle_since >= 1500) {
                mixer.restore_all();
                idle_since = 0;
                applied_vol = -1.f;
                L("media: Custom isn't playing the app for 1.5 s; its Windows mixer volume is back to normal");
            }
        }
        const auto activation = g_selection.current();
        const auto request = g_playback.load();
        const int target = SpotifySelection::target(activation);
        const auto player = SpotifySelection::player(activation);
        const bool launch = SpotifySelection::launch(activation);
        // Leaving a player (other source, other app, or none): pause it and give it its volume back.
        if (activation != cur_activation) {
            cur_activation = activation;
            if(cur){
                try { cur.TryPauseAsync().get(); } catch (...) {}
                mixer.release_later();
            }
            apple_window_leave(apple, apple_host);
            cur = nullptr;
            pause = {};
            had_native_mixer = false;
            mixer_deadline = 0;
            cur_target = target;
            launched = logged_none = false;
            applied_vol = -1.f;
            unmute_next = target != 0;   // picked as the source: a player muted in the mixer gets unmuted
            last_play = -1;
            last_status = -1;
            last_key.clear();
            last_aumid.clear();
            lost_at = 0;
            std::lock_guard<std::mutex> lk(g_mu);
            g_state = SpotifyState{};
            g_state.target = target;
            g_cmds.clear();
        }
        // A remembered selection alone is not consent to launch an app or
        // change a mixer. An already controlled player can still be paused.
        if (!target || (!request.playing && !cur && !apple.active)) continue;
        // Apple Music window mode (see apple_music.cpp / apple_uia.cpp).
        if (target == 2 && player == "window") {
            if (apple_window_running()) {
                if (cur) { mixer.release_later(); cur = nullptr; last_aumid.clear(); }
                std::vector<AppleWindowCmd> cmds;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    for (const LONG c : g_cmds)
                        if (c == kCmdNext || c == kCmdPrev || c == kCmdShuffleOn || c == kCmdShuffleOff)   // no repeat in window mode
                            cmds.push_back(c == kCmdNext ? AppleWindowCmd::next : c == kCmdPrev ? AppleWindowCmd::prev : AppleWindowCmd::shuffle);
                    g_cmds.clear();
                }
                apple_window_step(apple, request.playing != 0, request.volume, g_seek_ms.exchange(0), cmds, apple_host);
                std::lock_guard<std::mutex> lk(g_mu);
                g_state.target = 2;
                g_state.found = apple.state.found;
                g_state.desktop_app = apple.state.found;
                g_state.playing = apple.state.playing;
                g_state.title = apple.state.title;
                g_state.artist = apple.state.artist;
                g_state.len_s = apple.state.len_s;
                g_state.pos_s = apple.state.pos_s;
                g_state.song_id = apple.state.song_id;
                continue;
            }
            apple_window_leave(apple, apple_host);
            {
                if (!logged_none) { logged_none = true; L("media: the Apple Music app isn't running"); }
                if (request.playing && launch && !launched) { launched = true; launch_app(2); L("media: starting the Apple Music app"); }
                std::lock_guard<std::mutex> lk(g_mu);
                g_state.target = 2;
                g_state.found = false;
                g_cmds.clear();
                continue;
            }
        }
        GlobalSystemMediaTransportControlsSession s{nullptr};
        try { s = request.playing ? pick(mgr, target, player) : cur; } catch (...) {}

        // Yandex Music drops its media session for a moment at every song change and then opens a new
        // one. Wait a little before treating it as closed: otherwise the wheel flashes "Yandex Music",
        // the recording through the game stops and the app is heard directly for a split second.
        if (!s && cur && target == 5 && !last_aumid.empty()) {
            const ULONGLONG now = GetTickCount64();
            if (!lost_at) lost_at = now;
            if (now - lost_at < 2500) {
                if (request.playing && now >= vol_check_at && activation == g_selection.current()) {
                    vol_check_at = now + 100;
                    set_mixer_volume(mixer, mixer_names(last_aumid), applied_vol >= 0.f ? applied_vol : request.volume);
                }
                continue;
            }
        }
        if (s) lost_at = 0;
        if (!s) {
            lost_at = 0;
            if (cur) {
                mixer.release_later();
                cur=nullptr;
                last_aumid.clear();
                unmute_next=true;
                last_play=-1;
                applied_vol=-1.f;
            }
            if (!logged_none) {
                logged_none = true;
                L("media: no %s player is open (start the %s app, or play something in the web player)", kName[target],
                  kName[target]);
            }
            if (SpotifySelection::should_launch(activation,request.playing != 0,launched) &&
                activation==g_selection.current() && !g_quit) {
                launched = true;
                launch_app(target);
                L("media: starting the %s app", kName[target]);
            }
            std::lock_guard<std::mutex> lk(g_mu);
            g_state.target = target;
            g_state.found = false;
            g_cmds.clear();
            last_status = -1;
            last_key.clear();
            continue;
        }
        logged_none = false;
        const std::wstring aumid{s.SourceAppUserModelId()};
        if (aumid != last_aumid) {
            // Switched to another player of the same app (e.g. app -> browser): restore the old one.
            if (cur && !last_aumid.empty()) {
                mixer.release_later();
                unmute_next=true;
            }
            last_aumid = aumid;
            pause = {};
            mixer_deadline = 0;
            L("media: %s: using the player '%s'", kName[target], narrow(aumid).c_str());
            if (target == 4) {
                const std::wstring exe = other_exe(aumid);
                if (exe.empty()) L("media: its sound can't be recorded (no program name, a Store app?); it plays directly");
                else L("media: its sound is recorded from %s", narrow(exe).c_str());
            }
            applied_vol = -1.f;
            last_play = -1;
        }
        cur = s;
        const std::wstring media_exe = target == 4 ? other_exe(aumid) : std::wstring();
        const auto names = target == 4 ? (media_exe.empty() ? std::vector<std::wstring>{} : std::vector<std::wstring>{media_exe})
                                       : mixer_names(aumid);

        try {
            // Repeat: back to the start of the song (the Apple Music app moves by its own slider).
            const auto restart_song = [&](double len_s) {
                rep_jump_at = GetTickCount64();
                if (rep_left > 0 && --rep_left == 0) rep_on = false;   // its last repeat plays out
                L("media: repeat: the song plays again (%s)", rep_on ? (rep_left < 0 ? "until stopped" : (std::to_string(rep_left) + " more").c_str()) : "last time");
                if (cur_target == 2 && apple_is_app(aumid)) {
                    if (apple_seek_uia(0, len_s)) {
                        seek_pos = 0;
                        seek_tick = GetTickCount64();
                        seek_hold_until = seek_tick + 3000;
                        next_poll = 0;
                    } else L("media: couldn't move Apple Music's progress slider");
                } else if (const auto tl = s.GetTimelineProperties(); !tl || !s.TryChangePlaybackPositionAsync(tl.StartTime().count()).get())
                    L("media: the player didn't go back to the start of the song");
            };
            const auto repeating = [&] { return rep_on && song_id == rep_song; };
            if (activation == g_selection.current() && !g_quit) {
                // Volume first (Custom's volume and the distance fade when you're out of the car), so a player
                // that is about to start never plays a moment at its old (full) mixer volume.
                // Checked again a few times a second, not only when it changes: a paused player often has no
                // sound stream at all, and opens a new one (at its own volume) when it starts playing. Set once,
                // that stream played at full volume, straight to the speakers instead of through the game.
                const float v = request.volume;
                const int want = request.playing ? 1 : 0;
                const bool desktop = target == 1 && is_spotify_app(aumid);
                const bool native = desktop && v == kSpotifyQuietVolume;
                if (!native || !want) mixer_deadline = 0;
                if (pause.release(request, desktop, you_paused)) mixer.release_later();
                SpotifyMixerCheck check;
                const ULONGLONG vnow = GetTickCount64();
                const bool changed_v = std::fabs(v - applied_vol) > 0.004f || unmute_next;
                if (want && (changed_v || vnow >= vol_check_at || last_play!=1)) {
                    applied_vol = v;
                    if (desktop && last_play != 1 && !mixer_deadline) fast_scan_until = vnow + 500;
                    vol_check_at = vnow + (vnow < fast_scan_until ? 15 : 100);
                    const int n = set_mixer_volume(mixer,names,v,unmute_next,native ? &check : nullptr);
                    pause.verified = native && (pause.verified || check.verified());
                    if (pause.verified) had_native_mixer = true;
                    unmute_next = native && !check.verified();
                    if (!changed_v && n > 0 && !told_new_stream) {
                        told_new_stream = true;
                        L("media: %s opened a new sound stream; it's turned to Custom's volume too", kName[target]);
                    }
                }
                // Commands from the game (next, previous, shuffle).
                std::deque<LONG> cmds;
                {
                    std::lock_guard<std::mutex> lk(g_mu);
                    cmds.swap(g_cmds);
                }
                for (const LONG c : cmds) {
                    if (c == kCmdNext) s.TrySkipNextAsync().get();
                    else if (c == kCmdPrev) s.TrySkipPreviousAsync().get();
                    else if (c == kCmdShuffleOn || c == kCmdShuffleOff) s.TryChangeShuffleActiveAsync(c == kCmdShuffleOn).get();
                    else if (c == kCmdRepeatOff) {
                        rep_on = false;
                        L("media: repeat off");
                    } else if (c >= kCmdRepeatOn) {
                        rep_on = true;
                        rep_left = c - kCmdRepeatOn > 0 ? c - kCmdRepeatOn : -1;
                        rep_song = song_id;
                        rep_jump_at = 0;
                        L("media: %s: repeating this song (%d more time(s), -1 = until stopped)", kName[target], rep_left);
                    }
                }
                // Play / pause with the game, the car and the radio. Picking the source (or Custom becoming heard)
                // starts it; Custom stopping being heard (car radio off, out of range, game paused) pauses it.
                // A pause you make in the player's app while Custom plays it is kept until you press play there.
                // A session that is going away (track change, player closing) can hand back null objects with
                // S_OK. Calling into one is an access violation, which catch (...) doesn't stop: skip this round.
                const auto pb_now = s.GetPlaybackInfo();
                if (!pb_now) continue;
                const bool is_playing =
                    pb_now.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                const bool starting = want && last_play != 1 && (!you_paused || last_play == -1);
                const auto ready = native && starting ?
                    check.resume(lower(aumid), last_play == -1 && !had_native_mixer, GetTickCount64(), mixer_deadline) :
                    SpotifyMixerCheck::ready;
                // No delayed Play after a different request arrived while Windows enumerated sessions.
                if (starting && (g_playback.load().packed() != request.packed() ||
                                 activation != g_selection.current() || g_quit)) continue;
                if (ready == SpotifyMixerCheck::stop) {
                    last_play = want; // retry only after another deliberate pause/play or source change
                    L("media: Spotify resume skipped: no verified quiet mixer session after 2 s");
                } else if (ready == SpotifyMixerCheck::wait) {
                    // Keep reporting the session to the HUD while Windows reopens it.
                } else if (last_play == -1) {
                    // Just became the source. At game start (not heard yet) whatever plays is left alone.
                    last_play = want;
                    you_paused = false;
                    if (want && !is_playing) s.TryPlayAsync().get();
                } else if (want != last_play) {
                    last_play = want;
                    if (!want) {
                        unmute_next=true;
                        if(is_playing)s.TryPauseAsync().get();
                        our_pause_at = GetTickCount64();
                    }
                    // Played again soon after Custom paused it: the player may still report playing
                    // (its status lags), so ask it to play anyway, or it stays paused.
                    else if (want && !you_paused && (!is_playing || GetTickCount64() - our_pause_at < 3000)) {
                        s.TryPlayAsync().get();
                        play_asked_at = GetTickCount64();
                    }
                } else if (want && !you_paused && !is_playing && GetTickCount64() - our_pause_at < 6000 &&
                           GetTickCount64() - play_asked_at >= 700) {
                    // Asked to play while its own pause was still landing: the player dropped the play. Ask again
                    // (for a few seconds after Custom's pause only: a pause you make in the app is still kept).
                    s.TryPlayAsync().get();
                    play_asked_at = GetTickCount64();
                    L("media: %s: asked to play again (the last play came while it was still pausing)", kName[target]);
                } else if (want && seen_playing && !is_playing && GetTickCount64() - our_pause_at >= 3000) {
                    // Paused in its app while Custom plays it (not Custom's own pause catching up).
                    you_paused = true;   // you paused it in the app while Custom played it
                }
                if (is_playing) you_paused = false;
                seen_playing = is_playing;
                // Scrubbing.
                if (const int ms = g_seek_ms.exchange(0)) {
                    const auto tl = s.GetTimelineProperties();
                    const auto pb = s.GetPlaybackInfo();
                    if (!tl || !pb) {
                        L("media: the player has no timeline right now, the scrub is dropped");
                        continue;
                    }
                    const bool is_playing = pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                    auto pos = tl.Position();
                    if (is_playing) pos += winrt::clock::now() - tl.LastUpdatedTime();
                    const double len_s = std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count();
                    double from_s = std::chrono::duration<double>(pos - tl.StartTime()).count();
                    if (cur_target == 2 && apple_is_app(aumid)) {
                        // The Apple Music app ignores seek requests and reports its new position late:
                        // move its own slider and count from where we sent it for a few seconds.
                        if (seek_hold_until > GetTickCount64())
                            from_s = seek_pos + (is_playing ? (GetTickCount64() - seek_tick) / 1000.0 : 0);
                        const double to_s = std::max(0.0, from_s + ms / 1000.0);
                        if (len_s > 0 && to_s >= len_s && repeating()) restart_song(len_s);
                        else if (len_s > 0 && to_s >= len_s) s.TrySkipNextAsync().get();
                        else if (apple_seek_uia(to_s, len_s)) {
                            seek_pos = to_s;
                            seek_tick = GetTickCount64();
                            seek_hold_until = seek_tick + 3000;
                            next_poll = 0;
                        } else L("media: couldn't move Apple Music's progress slider");
                    } else {
                        auto target = pos + std::chrono::milliseconds(ms);
                        if (target.count() < 0) target = {};
                        if (target >= tl.EndTime() && repeating()) restart_song(len_s);
                        else if (target >= tl.EndTime()) s.TrySkipNextAsync().get();
                        else if (!s.TryChangePlaybackPositionAsync(target.count()).get())
                            L("media: this player doesn't allow scrubbing");
                    }
                }
            }

            // Song info and progress for the wheel (a few times a second).
            double restart_len = 0;
            if (GetTickCount64() >= next_poll) {
                next_poll = GetTickCount64() + 200;
                const auto props = s.TryGetMediaPropertiesAsync().get();
                const auto tl = s.GetTimelineProperties();
                const auto pb = s.GetPlaybackInfo();
                if (!props || !tl || !pb) continue;   // session going away: poll again in 200 ms
                const bool playing = pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
                auto pos = tl.Position();
                if (playing) pos += winrt::clock::now() - tl.LastUpdatedTime();
                std::wstring title{props.Title()}, artist{props.Artist()};
                if (target == 2) apple_clean_artist(artist);
                const int status = (int)pb.PlaybackStatus();
                const bool song_changed = title + L"\n" + artist != last_key;
                std::shared_ptr<const std::vector<uint8_t>> art;
                if (song_changed) {
                    art = read_thumbnail(props);
                    art_have = art && !art->empty();
                    art_tries = 0;
                    art_retry_at = GetTickCount64() + 600;
                } else if (!art_have && target == 5 && art_tries < 4 && playing && GetTickCount64() >= art_retry_at) {
                    // Same song, still no picture: look again at about 0.6, 1.4, 2.4 and 3.6 s.
                    static constexpr ULONGLONG kArtRetryMs[] = {800, 1000, 1200};
                    ++art_tries;
                    art_retry_at = GetTickCount64() + kArtRetryMs[art_tries < 3 ? art_tries - 1 : 2];
                    auto late = read_thumbnail(props);
                    if (late && !late->empty()) {
                        art_have = true;
                        std::lock_guard<std::mutex> lk(g_mu);
                        if (g_state.song_id == song_id) g_state.art = std::move(late);
                    }
                }
                if (song_changed || status != last_status) {
                    if (song_changed) ++song_id;
                    last_key = title + L"\n" + artist;
                    last_status = status;
                    static const char* const kStatus[] = {"closed", "opened", "changing", "stopped", "playing", "paused"};
                    L("media: %s reports %s, song '%s', artist '%s', length %.0f s", kName[target],
                      status >= 0 && status <= 5 ? kStatus[status] : "?", narrow(title).c_str(), narrow(artist).c_str(),
                      std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count());
                }
                std::lock_guard<std::mutex> lk(g_mu);
                g_state.target = target;
                g_state.found = true;
                // The capturable desktop players: Spotify.exe, Apple Music, and TIDAL (its audio
                // renders in the child TIDALPlayer.exe, inside the captured process tree).
                g_state.desktop_app = (target == 1 && is_spotify_app(aumid)) || (target == 2 && apple_is_app(aumid)) ||
                                      (target == 3 && is_tidal_app(aumid)) || (target == 4 && !media_exe.empty()) ||
                                      (target == 5 && is_yandex_app(aumid));
                g_state.exe = media_exe;
                g_state.playing = playing;
                g_state.title = narrow(title);
                g_state.artist = narrow(artist);
                g_state.len_s = std::chrono::duration<double>(tl.EndTime() - tl.StartTime()).count();
                double at_s = std::chrono::duration<double>(pos - tl.StartTime()).count();
                if (seek_hold_until > GetTickCount64()) at_s = seek_pos + (playing ? (GetTickCount64() - seek_tick) / 1000.0 : 0);
                g_state.pos_s = std::clamp(at_s, 0.0, g_state.len_s);
                g_state.song_id = song_id;
                if (song_changed) g_state.art = std::move(art);
                if (rep_on && song_id != rep_song) {
                    rep_on = false;
                    L("media: repeat off (another song)");
                } else if (rep_on && playing && g_state.len_s > 3 && at_s >= g_state.len_s - 1.2 &&
                           GetTickCount64() - rep_jump_at > 3000) {
                    restart_len = g_state.len_s;   // about a second before the end: from the start again
                }
                g_state.repeat = rep_on;
            }
            if (restart_len > 0) restart_song(restart_len);   // outside the state lock: it waits on the player
        } catch (...) {
            // The player closed or is busy; try again next round.
        }
    }
    apple_window_leave(apple, apple_host);
    LockSetForegroundWindow(LSFW_UNLOCK);
    try {
        if (cur) {
            cur.TryPauseAsync().get();
            Sleep(400);
        }
    } catch (...) {}
    mixer.restore_all();
}


// ---- helper process (rundll32 "<this .asi>",SpotifyHelper <game pid>) ----------------------
// Shared memory: the game writes the wishes and commands, the helper writes the player state.
struct Shared {
    volatile LONG activation, seek_ms, shutdown;
    alignas(8) volatile LONG64 playback;
    volatile LONG cmd_w, cmd_r;
    LONG cmds[16];
    volatile LONG state_seq;          // odd while the helper writes the state
    LONG found, playing, desktop_app;
    unsigned song_id;
    double pos_s, len_s;
    char title[256], artist[256];
    volatile LONG log_w;
    char log[16][200];
    volatile ULONGLONG helper_ms;     // helper heartbeat
    LONG target;                      // which app the state belongs to
    LONG repeat;                      // the player repeats the song (issue #57)
    wchar_t exe[64];                  // target 4: the program recorded
};
Shared* g_shm = nullptr;
HANDLE g_map = nullptr;
void unmap_shared()
{
    if (g_shm) { UnmapViewOfFile(g_shm); g_shm = nullptr; }
    if (g_map) { CloseHandle(g_map); g_map = nullptr; }
}

std::wstring shm_name(DWORD pid) { return L"Local\\GTA6CustomRadio_Spotify_" + std::to_wstring(pid); }

bool map_shared(DWORD pid, bool create)
{
    g_map = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), shm_name(pid).c_str())
                   : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shm_name(pid).c_str());
    if (!g_map) return false;
    g_shm = static_cast<Shared*>(MapViewOfFile(g_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (g_shm && create) memset(g_shm, 0, sizeof(Shared));
    if (!g_shm) { unmap_shared(); return false; }
    return true;
}

bool start_helper()
{
    if (!map_shared(GetCurrentProcessId(), true)) return false;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&start_helper), &self);
    wchar_t path[MAX_PATH * 2] = {}, sys[MAX_PATH] = {};
    GetModuleFileNameW(self, path, MAX_PATH * 2);
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(sys) + L"\\rundll32.exe\" \"" + path + L"\",SpotifyHelper " +
                       std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    // Out of the runner's job if it allows that: a runner that ends everything the game started when it closes
    // would end the helper before it turns the player back up (#126). If it doesn't allow it, as before.
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB,
                        nullptr, nullptr, &si, &pi) &&
        !CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        L("spotify: could not start the helper (%lu)", GetLastError());
        unmap_shared();
        return false;
    }
    CloseHandle(pi.hThread);
    L("media: controlling Spotify / Apple Music through a helper process");
    LONG log_r = 0;
    // The controller thread owns the mapping and the process, including teardown. No engine
    // or game thread can dereference a partially initialized or already unmapped bridge.
    while (!g_quit && WaitForSingleObject(pi.hProcess, 30) == WAIT_TIMEOUT) {
        InterlockedExchange64(&g_shm->playback, g_playback.load().packed());
        InterlockedExchange(&g_shm->activation, static_cast<LONG>(g_selection.current()));
        if (int ms = g_seek_ms.exchange(0)) InterlockedExchangeAdd(&g_shm->seek_ms, ms);
        {
            std::lock_guard<std::mutex> lk(g_mu);
            while (!g_cmds.empty() && g_shm->cmd_w-g_shm->cmd_r<16) {
                g_shm->cmds[g_shm->cmd_w%16] = g_cmds.front();
                g_cmds.pop_front();
                InterlockedIncrement(&g_shm->cmd_w);
            }
            const LONG a = InterlockedCompareExchange(&g_shm->state_seq,0,0);
            if (!(a & 1)) {
                SpotifyState st;
                st.found = g_shm->found != 0;
                st.playing = g_shm->playing != 0;
                st.desktop_app = g_shm->desktop_app != 0;
                st.target = g_shm->target;
                st.exe.assign(g_shm->exe, wcsnlen(g_shm->exe, 63));
                st.song_id = g_shm->song_id;
                st.repeat = g_shm->repeat != 0;
                st.pos_s = g_shm->pos_s;
                st.len_s = g_shm->len_s;
                st.title.assign(g_shm->title, strnlen(g_shm->title,255));
                st.artist.assign(g_shm->artist, strnlen(g_shm->artist,255));
                if (InterlockedCompareExchange(&g_shm->state_seq,0,0)==a) g_state=std::move(st);
            }
        }
        while (log_r < g_shm->log_w) {
            char line[201];
            memcpy(line, g_shm->log[log_r++ % 16], 200);
            line[200] = 0;
            L("%s", line);
        }
    }
    InterlockedExchange(&g_shm->shutdown, 1); // helper pauses, restores the mixer, then exits
    WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hProcess);
    unmap_shared();
    return true;
}

void helper_log(const char* fmt, ...)
{
    if (!g_shm) return;
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    const LONG i = g_shm->log_w;
    memcpy(g_shm->log[i % 16], buf, sizeof buf);
    InterlockedIncrement(&g_shm->log_w);
}

} // namespace

namespace { bool g_apps_on = false, g_media_app_on = false; }
void spotify_set_available(bool spotify, bool apple, bool tidal, bool yandex)
{
    {
        std::lock_guard<std::mutex> lk(g_service_mu);
        g_apps_on = spotify || apple || tidal || yandex;
        g_available = g_apps_on || g_media_app_on;
        g_capture = g_available;   // all of them are captured through the game (process loopback)
    }
    g_service_cv.notify_one();
}
void spotify_set_media_app(bool on)
{
    {
        std::lock_guard<std::mutex> lk(g_service_mu);
        g_media_app_on = on;
        g_available = g_apps_on || g_media_app_on;
        g_capture = g_available;
    }
    g_service_cv.notify_one();
}

namespace {
bool (*g_app_installed_probe)(int) = nullptr;

bool protocol_registered(const wchar_t *protocol)
{
    HKEY key = nullptr;
    const std::wstring path = std::wstring(protocol) + L"\\shell\\open\\command";
    if (RegOpenKeyExW(HKEY_CLASSES_ROOT, path.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) return false;
    RegCloseKey(key);
    return true;
}

bool file_installed(const wchar_t *env_var, const wchar_t *relative)
{
    wchar_t base[MAX_PATH]{};
    if (!GetEnvironmentVariableW(env_var, base, MAX_PATH)) return false;
    const DWORD attrs = GetFileAttributesW((std::wstring(base) + L"\\" + relative).c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

// A Microsoft Store app: its per-user data folder %LOCALAPPDATA%\Packages\<family>_<publisher id> is made
// on install. The Store's Spotify registers no spotify: command and has no %APPDATA% exe (issue #62).
bool store_package_installed(const wchar_t *family_prefix)
{
    wchar_t base[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) return false;
    WIN32_FIND_DATAW fd;
    const HANDLE h = FindFirstFileW((std::wstring(base) + L"\\Packages\\" + family_prefix + L"_*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do found = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0; while (!found && FindNextFileW(h, &fd));
    FindClose(h);
    return found;
}
} // namespace

bool streaming_app_installed(int target)
{
    if (target == 1 && !g_app_installed_probe && under_wine()) return true;   // a Linux app: only the bridge can see it
    if (g_app_installed_probe) return g_app_installed_probe(target);
    // The desktop installers register their URL protocol; their install folders and the Microsoft Store
    // packages (Spotify's SpotifyAB.SpotifyMusic, TIDAL's WiMPMusic) are checked too.
    if (target == 1)
        return protocol_registered(L"spotify") || file_installed(L"APPDATA", L"Spotify\\Spotify.exe") ||
               store_package_installed(L"SpotifyAB.SpotifyMusic") ||
               file_installed(L"LOCALAPPDATA", L"Programs\\Spotifast\\spotifast.exe");   // Spotifast (#65)
    if (target == 3)
        return protocol_registered(L"tidal") || file_installed(L"LOCALAPPDATA", L"TIDAL\\TIDAL.exe") ||
               store_package_installed(L"WiMPMusic.27241E05630EA");
    if (target == 5)
        return file_installed(L"LOCALAPPDATA", L"Programs\\YandexMusic\\\u042F\u043D\u0434\u0435\u043A\u0441 \u041C\u0443\u0437\u044B\u043A\u0430.exe") ||
               protocol_registered(L"yandexmusic") || store_package_installed(L"Yandex.Music");
    return false;
}

void set_app_installed_probe(bool (*probe)(int)) { g_app_installed_probe = probe; }

void spotify_set_tidal_launch(bool launch) { g_selection.tidal_preferences("auto", launch); }

void spotify_set_preferences(const std::string& player, bool launch) { g_selection.preferences(player, launch); }

void spotify_set_apple_preferences(const std::string& player, bool launch)
{
    g_selection.apple_preferences(player, launch);
}

void spotify_set_yandex_preferences(const std::string& player, bool launch)
{
    g_selection.yandex_preferences(player, launch);
}

void spotify_start(LogFn log, const SpotifyConfig& cfg)
{
    if (g_service.joinable()) return;
    g_log = log;
    g_selection.preferences(cfg.player, cfg.launch);
    g_selection.apple_preferences(cfg.apple_player, cfg.apple_launch);
    g_selection.tidal_preferences("auto", cfg.tidal_launch);   // TIDAL: app only (no player choice)
    g_selection.yandex_preferences(cfg.yandex_player, cfg.yandex_launch);
    guard_start();
    g_stopping = false;
    // Serialize potentially slow OS startup/teardown away from the tick, including rapid
    // off/on edits. Apple can retain its controller while only Spotify capture stops.
    g_service = std::thread([] {
        std::thread controller;
        bool capture = false;
        for (;;) {
            std::unique_lock<std::mutex> lk(g_service_mu);
            g_service_cv.wait(lk, [&] {
                return g_stopping || g_available != controller.joinable() || g_capture != capture;
            });
            const bool stopping=g_stopping, media=!stopping && g_available, cap=!stopping && g_capture;
            lk.unlock();
            if (!media && controller.joinable()) {
                g_quit = true;
                controller.join();
                std::lock_guard<std::mutex> state(g_mu);
                g_state = {};
                g_cmds.clear();
                g_seek_ms = 0;
            }
            if (cap != capture) {
                if (cap) spotcap_start(g_log); else spotcap_stop();
                capture=cap;
            }
            if (media && !controller.joinable()) { g_quit=false; controller=std::thread(run); }
            if (stopping) return;
        }
    });
}

void spotify_window_closed() { g_quit=true; guard_crash_restore(); }


namespace {

std::string url_encode_utf8(const std::string& s)
{
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back((char)c);
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

bool winhttp_yandex_req(const wchar_t* method, const std::wstring& path, const std::string& token,
                        int& status_out, std::string& body_out)
{
    status_out = 0;
    body_out.clear();
    HINTERNET ses = WinHttpOpen(L"GTA6-Yandex-Music-Radio/2.0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return false;
    WinHttpSetTimeouts(ses, 4000, 4000, 5000, 5000);
    HINTERNET con = WinHttpConnect(ses, L"api.music.yandex.net", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!con) { WinHttpCloseHandle(ses); return false; }
    HINTERNET req = WinHttpOpenRequest(con, method, path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                       WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) { WinHttpCloseHandle(con); WinHttpCloseHandle(ses); return false; }
    std::wstring hdr = L"Authorization: OAuth ";
    for (unsigned char c : token) hdr.push_back((wchar_t)c);
    hdr += L"\r\nAccept: application/json\r\n";
    BOOL ok = WinHttpSendRequest(req, hdr.c_str(), (DWORD)hdr.size(), WINHTTP_NO_REQUEST_DATA, 0, 0, 0);
    if (ok) ok = WinHttpReceiveResponse(req, nullptr);
    if (ok) {
        DWORD code = 0, sz = sizeof(code);
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX))
            status_out = (int)code;
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
            if (body_out.size() > 512 * 1024) break;
            const size_t cur = body_out.size();
            body_out.resize(cur + avail);
            DWORD got = 0;
            if (!WinHttpReadData(req, body_out.data() + cur, avail, &got) || got == 0) {
                body_out.resize(cur);
                break;
            }
            body_out.resize(cur + got);
        }
    }
    WinHttpCloseHandle(req);
    WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok != FALSE;
}

std::string json_find_first_number_after(const std::string& json, const std::string& anchor, const std::string& key)
{
    size_t pos = anchor.empty() ? 0 : json.find(anchor);
    if (pos == std::string::npos) return {};
    pos = json.find(key, pos);
    if (pos == std::string::npos) return {};
    pos += key.size();
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == ':' || json[pos] == '"')) ++pos;
    size_t end = pos;
    while (end < json.size() && json[end] >= '0' && json[end] <= '9') ++end;
    return end > pos ? json.substr(pos, end - pos) : std::string{};
}

struct YandexWinFind {
    std::vector<DWORD> pids;
    HWND top = nullptr;
};

BOOL CALLBACK find_yandex_hwnd_cb(HWND hwnd, LPARAM lp)
{
    auto* f = reinterpret_cast<YandexWinFind*>(lp);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (std::find(f->pids.begin(), f->pids.end(), pid) == f->pids.end()) return TRUE;
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, 64);
    if (wcsncmp(cls, L"Chrome_WidgetWin_", 17) != 0) return TRUE;
    // Prefer the main app window (non-zero title or visible).
    if (!f->top || IsWindowVisible(hwnd) || GetWindowTextLengthW(hwnd) > 0) {
        f->top = hwnd;
        if (IsWindowVisible(hwnd) && GetWindowTextLengthW(hwnd) > 0) return FALSE;
    }
    return TRUE;
}

bool send_yandex_desktop_like_key()
{
    YandexWinFind finder;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, kYandexExe) == 0 ||
            _wcsicmp(pe.szExeFile, L"yandex.music.exe") == 0 ||
            _wcsicmp(pe.szExeFile, L"yandexmusic.exe") == 0) {
            finder.pids.push_back(pe.th32ProcessID);
        }
    }
    CloseHandle(snap);
    if (finder.pids.empty()) return false;
    EnumWindows(find_yandex_hwnd_cb, reinterpret_cast<LPARAM>(&finder));
    if (!finder.top) return false;
    HWND target = FindWindowExW(finder.top, nullptr, L"Chrome_RenderWidgetHostHWND", nullptr);
    if (!target) target = finder.top;
    // Physical scan code 0x21 = KeyF (Yandex Music desktop built-in LIKE shortcut, layout-independent).
    const UINT scan = MapVirtualKeyW('F', MAPVK_VK_TO_VSC);
    const LPARAM ldown = (LPARAM)(((scan ? scan : 0x21u) << 16) | 1u);
    const LPARAM lup   = ldown | (1L << 30) | (1L << 31);
    const BOOL ok1 = PostMessageW(target, WM_KEYDOWN, 'F', ldown);
    const BOOL ok2 = PostMessageW(target, WM_KEYUP, 'F', lup);
    if (g_log) g_log("yandex-music: posted KeyF like shortcut to desktop window (ok=%d/%d)", (int)ok1, (int)ok2);
    return ok1 && ok2;
}

std::mutex g_ym_uid_mu;
std::string g_ym_uid_token;
std::string g_ym_uid_cached;

} // namespace

void spotify_like_yandex(const std::string& artist, const std::string& title, const std::string& token,
                         std::function<void(bool ok, const std::string& message)> on_done)
{
    std::thread([artist, title, token, on_done = std::move(on_done)]() {
        const std::string label = (!artist.empty() && !title.empty()) ? (artist + " - " + title)
                                : !title.empty() ? title : artist;
        if (!token.empty() && !label.empty()) {
            std::string uid;
            {
                std::lock_guard<std::mutex> lk(g_ym_uid_mu);
                if (g_ym_uid_token == token) uid = g_ym_uid_cached;
            }
            if (uid.empty()) {
                int st = 0; std::string body;
                if (winhttp_yandex_req(L"GET", L"/account/status", token, st, body) && st == 200) {
                    uid = json_find_first_number_after(body, "\"account\"", "\"uid\"");
                    if (!uid.empty()) {
                        std::lock_guard<std::mutex> lk(g_ym_uid_mu);
                        g_ym_uid_token = token;
                        g_ym_uid_cached = uid;
                    }
                }
            }
            if (!uid.empty()) {
                const std::string q = url_encode_utf8(label);
                std::wstring spath = L"/search?type=track&page=0&text=";
                for (unsigned char c : q) spath.push_back((wchar_t)c);
                int st = 0; std::string body;
                if (winhttp_yandex_req(L"GET", spath, token, st, body) && st == 200) {
                    const std::string tid = json_find_first_number_after(body, "\"tracks\"", "\"id\"");
                    if (!tid.empty()) {
                        std::wstring lpath = L"/users/";
                        for (unsigned char c : uid) lpath.push_back((wchar_t)c);
                        lpath += L"/likes/tracks/add-multiple?track-ids=";
                        for (unsigned char c : tid) lpath.push_back((wchar_t)c);
                        int st2 = 0; std::string body2;
                        if (winhttp_yandex_req(L"POST", lpath, token, st2, body2) && st2 >= 200 && st2 < 300) {
                            if (g_log) g_log("yandex-music: liked track %s via API (%s)", tid.c_str(), label.c_str());
                            if (on_done) on_done(true, "Liked: " + label);
                            return;
                        }
                    }
                }
            }
            if (g_log) g_log("yandex-music: API like failed, trying desktop shortcut fallback");
        }
        if (send_yandex_desktop_like_key()) {
            if (on_done) on_done(true, label.empty() ? "Liked track" : ("Liked: " + label));
            return;
        }
        if (on_done) {
            on_done(false, token.empty()
                ? "Like: open Yandex Music app or set yandex_music_token"
                : "Like failed (check yandex_music_token)");
        }
    }).detach();
}

void spotify_stop()
{
    {
        std::lock_guard<std::mutex> lk(g_service_mu);
        g_stopping = true;
    }
    g_service_cv.notify_one();
    if (g_service.joinable()) g_service.join();
    g_selection.select(0);
}

void spotify_set_active(int target) { g_selection.select(target); }
void spotify_set_playback(bool playing, float volume) { g_playback.store({playing ? 1u : 0u, volume}); }
void spotify_next() { queue(kCmdNext); }
void spotify_prev() { queue(kCmdPrev); }
void spotify_seek_by(int ms) { g_seek_ms += ms; }
void spotify_set_shuffle(bool on) { queue(on ? kCmdShuffleOn : kCmdShuffleOff); }
void spotify_repeat(bool on, int times) { queue(on ? kCmdRepeatOn + std::clamp(times, 0, 99) : kCmdRepeatOff); }

SpotifyState spotify_state()
{
    std::lock_guard<std::mutex> lk(g_mu);
    return g_state;
}

} // namespace fm

// Entry point of the helper process: rundll32 "<plugin>.asi",SpotifyHelper <game pid>.
// It runs the same controller and mirrors everything through the shared memory; it ends with the game.
extern "C" __declspec(dllexport) void CALLBACK SpotifyHelperW(HWND, HINSTANCE, LPWSTR args, int)
{
    using namespace fm;
    const DWORD pid = wcstoul(args, nullptr, 10);
    HANDLE game = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!game) return;
    if (!map_shared(pid, false)) { CloseHandle(game); return; }
    g_in_helper = true;
    g_game_pid = pid;
    g_log = &helper_log;
    g_quit = false;
    std::thread worker(run);
    LONG cmd_r = 0;
    while (!InterlockedCompareExchange(&g_shm->shutdown,0,0) && WaitForSingleObject(game, 30) == WAIT_TIMEOUT) {
        g_shm->helper_ms = GetTickCount64();
        g_selection.receive(static_cast<uint32_t>(InterlockedCompareExchange(&g_shm->activation,0,0)));
        g_playback.store(SpotifyPlayback::unpack(InterlockedCompareExchange64(&g_shm->playback,0,0)));
        if (const LONG ms = InterlockedExchange(&g_shm->seek_ms, 0)) g_seek_ms += ms;
        while (cmd_r < g_shm->cmd_w) {
            const LONG c = g_shm->cmds[cmd_r % 16];
            ++cmd_r;
            queue(c);
        }
        InterlockedExchange(&g_shm->cmd_r,cmd_r);
        SpotifyState st;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            st = g_state;
        }
        InterlockedIncrement(&g_shm->state_seq);
        g_shm->found = st.found;
        g_shm->desktop_app = st.desktop_app;
        g_shm->playing = st.playing;
        g_shm->song_id = st.song_id;
        g_shm->repeat = st.repeat;
        g_shm->target = st.target;
        wcsncpy(g_shm->exe, st.exe.c_str(), 63);
        g_shm->exe[63] = 0;
        g_shm->pos_s = st.pos_s;
        g_shm->len_s = st.len_s;
        strncpy(g_shm->title, st.title.c_str(), 255);
        g_shm->title[255] = 0;
        strncpy(g_shm->artist, st.artist.c_str(), 255);
        g_shm->artist[255] = 0;
        InterlockedIncrement(&g_shm->state_seq);
    }
    // run() pauses the player and restores the mixer before returning.
    g_quit = true;
    worker.join();
    unmap_shared();
    CloseHandle(game);
}

namespace fm {

} // namespace fm
