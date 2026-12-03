// MiniLlama Native Windows Desktop App + System Tray + Background Daemon Host
// Compiles cleanly with zero external SDK/DLL dependencies (Clang, GCC & MSVC).
// Uses built-in Windows Edge WebView2 Runtime (EmbeddedBrowserWebView.dll) for a true
// dark-titlebar standalone Desktop App window, with automatic chromeless --app fallback.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------------------
// Minimal Verified Microsoft WebView2 COM Interfaces (Zero External SDK)
// ---------------------------------------------------------------------------

struct EventRegistrationToken {
    int64_t value;
};

struct ICoreWebView2Settings;
struct ICoreWebView2;
struct ICoreWebView2Controller;
struct ICoreWebView2Environment;

// {4E8A3389-C9D8-4BD2-B6B5-124FEE6CC14D}
constexpr IID kIIDEnvCompleted = {
    0x4e8a3389, 0xc9d8, 0x4bd2, {0xb6, 0xb5, 0x12, 0x4f, 0xee, 0x6c, 0xc1, 0x4d}
};

// {6C4819F3-C9B7-4260-8127-C9F5BDE7F68C}
constexpr IID kIIDCtrlCompleted = {
    0x6c4819f3, 0xc9b7, 0x4260, {0x81, 0x27, 0xc9, 0xf5, 0xbd, 0xe7, 0xf6, 0x8c}
};

struct ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Environment* result) = 0;
};

struct ICoreWebView2CreateCoreWebView2ControllerCompletedHandler : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Controller* result) = 0;
};

struct ICoreWebView2Settings : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_IsScriptEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsScriptEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsWebMessageEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsWebMessageEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AreDefaultScriptDialogsEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AreDefaultScriptDialogsEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_IsStatusBarEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsStatusBarEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AreDevToolsEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AreDevToolsEnabled(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AreDefaultContextMenusEnabled(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_AreDefaultContextMenusEnabled(BOOL) = 0;
};

struct ICoreWebView2 : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_Settings(ICoreWebView2Settings**) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Source(LPWSTR*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Navigate(LPCWSTR uri) = 0;
    virtual HRESULT STDMETHODCALLTYPE NavigateToString(LPCWSTR htmlContent) = 0;
};

struct ICoreWebView2Controller : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_IsVisible(BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_IsVisible(BOOL) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Bounds(RECT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_Bounds(RECT) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ZoomFactor(double*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ZoomFactor(double) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_ZoomFactorChanged(IUnknown*, EventRegistrationToken*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_ZoomFactorChanged(EventRegistrationToken) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBoundsAndZoomFactor(RECT, double) = 0;
    virtual HRESULT STDMETHODCALLTYPE MoveFocus(int) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_MoveFocusRequested(IUnknown*, EventRegistrationToken*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_MoveFocusRequested(EventRegistrationToken) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_GotFocus(IUnknown*, EventRegistrationToken*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_GotFocus(EventRegistrationToken) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_LostFocus(IUnknown*, EventRegistrationToken*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_LostFocus(EventRegistrationToken) = 0;
    virtual HRESULT STDMETHODCALLTYPE add_AcceleratorKeyPressed(IUnknown*, EventRegistrationToken*) = 0;
    virtual HRESULT STDMETHODCALLTYPE remove_AcceleratorKeyPressed(EventRegistrationToken) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ParentWindow(HWND*) = 0;
    virtual HRESULT STDMETHODCALLTYPE put_ParentWindow(HWND) = 0;
    virtual HRESULT STDMETHODCALLTYPE NotifyParentWindowPositionChanged(void) = 0;
    virtual HRESULT STDMETHODCALLTYPE Close(void) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_CoreWebView2(ICoreWebView2**) = 0;
};

struct ICoreWebView2Environment : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE CreateCoreWebView2Controller(
        HWND parentWindow,
        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler* handler) = 0;
};

enum class WebView2RuntimeType : int { Installed = 0, Embedded = 1 };

using CreateWebViewEnvironmentWithOptionsInternalFn = HRESULT(STDMETHODCALLTYPE*)(
    bool,
    WebView2RuntimeType,
    PCWSTR,
    IUnknown*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);

// ---------------------------------------------------------------------------
// Constants & State
// ---------------------------------------------------------------------------

constexpr wchar_t kHostWindowClass[] = L"MiniLlamaDesktopHostClass";
constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"MiniLlama";
constexpr int kAppIconResId = 1;

constexpr UINT kMsgTrayIcon = WM_APP + 101;
constexpr UINT kMsgShowApp = WM_APP + 102;
constexpr UINT kMsgQuitApp = WM_APP + 103;
constexpr UINT kMsgWebViewFallback = WM_APP + 104;
constexpr UINT kTrayIconId = 1;

constexpr UINT_PTR kCmdOpenApp = 2001;
constexpr UINT_PTR kCmdOpenBrowser = 2002;
constexpr UINT_PTR kCmdToggleAutostart = 2003;
constexpr UINT_PTR kCmdQuit = 2004;

struct AppHost {
    HINSTANCE hinst = nullptr;
    HWND hwnd = nullptr;
    HICON hIconLarge = nullptr;
    HICON hIconSmall = nullptr;
    HBRUSH hBgBrush = nullptr;
    NOTIFYICONDATAW nid{};
    UINT taskbarCreatedMsg = 0;
    bool trayAdded = false;
    bool showBalloonOnFirstHide = true;
    bool quitting = false;

    int port = 11434;
    std::wstring appDir;
    std::wstring url;

    HANDLE daemonJob = nullptr;
    HANDLE daemonProc = nullptr;
    DWORD daemonPid = 0;

    HMODULE webviewDll = nullptr;
    ICoreWebView2Environment* env = nullptr;
    ICoreWebView2Controller* controller = nullptr;
    ICoreWebView2* webview = nullptr;
    bool webviewInitStarted = false;
    bool webviewReady = false;
    bool webviewFailed = false;
};

AppHost g_host;

// ---------------------------------------------------------------------------
// Utility Helpers
// ---------------------------------------------------------------------------

std::wstring get_self_exe_path() {
    std::vector<wchar_t> buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1) return std::wstring(buf.data(), n);
        buf.resize(buf.size() * 2, L'\0');
    }
}

std::wstring get_known_folder(int csidl) {
    wchar_t buf[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, csidl, nullptr, SHGFP_TYPE_CURRENT, buf))) {
        return std::wstring(buf);
    }
    return {};
}

int read_configured_port() {
    std::wstring appdata = get_known_folder(CSIDL_APPDATA);
    if (appdata.empty()) return 11434;
    fs::path cfg = fs::path(appdata) / L"MiniLlama" / L"config.json";
    std::ifstream ifs(cfg);
    if (!ifs) return 11434;
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    auto pos = content.find("\"port\"");
    if (pos == std::string::npos) return 11434;
    pos = content.find(':', pos);
    if (pos == std::string::npos) return 11434;
    ++pos;
    while (pos < content.size() && (content[pos] == ' ' || content[pos] == '\t' || content[pos] == '\r' || content[pos] == '\n')) {
        ++pos;
    }
    int val = 0;
    bool any = false;
    while (pos < content.size() && content[pos] >= '0' && content[pos] <= '9') {
        val = val * 10 + (content[pos] - '0');
        any = true;
        ++pos;
    }
    return (any && val > 0 && val <= 65535) ? val : 11434;
}

bool http_loopback_request(int port, const wchar_t* method, const wchar_t* path, int timeout_ms) {
    HINTERNET hSession = WinHttpOpen(L"MiniLlamaApp/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, timeout_ms, timeout_ms, timeout_ms, timeout_ms);
    HINTERNET hConnect = WinHttpConnect(hSession, L"127.0.0.1", static_cast<INTERNET_PORT>(port), 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }
    HINTERNET hReq = WinHttpOpenRequest(hConnect, method, path, nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    bool ok = false;
    if (hReq) {
        if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                               WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hReq, nullptr)) {
            DWORD status = 0;
            DWORD sz = sizeof(status);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX)) {
                ok = (status >= 200 && status < 300);
            }
        }
        WinHttpCloseHandle(hReq);
    }
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

bool is_daemon_alive(int port) {
    return http_loopback_request(port, L"GET", L"/healthz", 350);
}

bool ensure_daemon_running(AppHost& host) {
    if (is_daemon_alive(host.port)) {
        return true;
    }

    fs::path cli_exe = fs::path(host.appDir) / L"minillama.exe";
    std::error_code ec;
    if (!fs::is_regular_file(cli_exe, ec)) {
        return false;
    }

    if (!host.daemonJob) {
        host.daemonJob = CreateJobObjectW(nullptr, nullptr);
        if (host.daemonJob) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(host.daemonJob, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        }
    }

    std::wstring cmd = L"\"" + cli_exe.wstring() + L"\" daemon --port " + std::to_wstring(host.port);
    std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;

    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    if (!CreateProcessW(cli_exe.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                        flags, nullptr, host.appDir.c_str(), &si, &pi)) {
        return false;
    }

    if (host.daemonJob) {
        AssignProcessToJobObject(host.daemonJob, pi.hProcess);
    }
    CloseHandle(pi.hThread);
    if (host.daemonProc) {
        CloseHandle(host.daemonProc);
    }
    host.daemonProc = pi.hProcess;
    host.daemonPid = pi.dwProcessId;

    // Wait up to 4 seconds for /healthz
    for (int i = 0; i < 40; ++i) {
        if (is_daemon_alive(host.port)) {
            return true;
        }
        Sleep(100);
    }
    return is_daemon_alive(host.port);
}

void stop_daemon(AppHost& host) {
    // Graceful loopback shutdown first (unloads llama-server and ComfyUI cleanly)
    http_loopback_request(host.port, L"POST", L"/api/shutdown", 800);
    if (host.daemonProc) {
        if (WaitForSingleObject(host.daemonProc, 1500) == WAIT_TIMEOUT) {
            TerminateProcess(host.daemonProc, 0);
        }
        CloseHandle(host.daemonProc);
        host.daemonProc = nullptr;
        host.daemonPid = 0;
    }
    if (host.daemonJob) {
        CloseHandle(host.daemonJob);
        host.daemonJob = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Login Autostart (HKCU\...\Run\MiniLlama)
// ---------------------------------------------------------------------------

void remove_legacy_startup_shortcut() {
    std::wstring appdata = get_known_folder(CSIDL_APPDATA);
    if (appdata.empty()) return;
    fs::path lnk = fs::path(appdata) / L"Microsoft" / L"Windows" / L"Start Menu" / L"Programs" / L"Startup" / L"MiniLlama.lnk";
    std::error_code ec;
    fs::remove(lnk, ec);
}

bool is_autostart_enabled() {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD cb = 0;
    LONG rc = RegQueryValueExW(hkey, kRunValueName, nullptr, &type, nullptr, &cb);
    RegCloseKey(hkey);
    return (rc == ERROR_SUCCESS) && (type == REG_SZ || type == REG_EXPAND_SZ) && (cb > sizeof(wchar_t));
}

bool set_autostart(bool enable) {
    remove_legacy_startup_shortcut();
    HKEY hkey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &hkey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    bool ok = false;
    if (enable) {
        std::wstring self = get_self_exe_path();
        if (!self.empty()) {
            std::wstring cmd = L"\"" + self + L"\" --daemon";
            DWORD bytes = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
            ok = (RegSetValueExW(hkey, kRunValueName, 0, REG_SZ,
                                 reinterpret_cast<const BYTE*>(cmd.c_str()), bytes) == ERROR_SUCCESS);
        }
    } else {
        LONG rc = RegDeleteValueW(hkey, kRunValueName);
        ok = (rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND);
    }
    RegCloseKey(hkey);
    return ok;
}

// ---------------------------------------------------------------------------
// Chromeless Browser Fallback (Brave / Edge / Chrome --app=)
// ---------------------------------------------------------------------------

std::wstring query_reg_string(HKEY root, const wchar_t* subkey, const wchar_t* valname) {
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_QUERY_VALUE, &hkey) != ERROR_SUCCESS) {
        return {};
    }
    DWORD type = 0;
    DWORD cb = 0;
    if (RegQueryValueExW(hkey, valname, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) || cb < sizeof(wchar_t)) {
        RegCloseKey(hkey);
        return {};
    }
    std::wstring out(cb / sizeof(wchar_t), L'\0');
    if (RegQueryValueExW(hkey, valname, nullptr, nullptr, reinterpret_cast<LPBYTE>(out.data()), &cb) != ERROR_SUCCESS) {
        RegCloseKey(hkey);
        return {};
    }
    RegCloseKey(hkey);
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

bool launch_chromeless_fallback(const std::wstring& url) {
    std::vector<std::wstring> candidates;
    const wchar_t* appPathKeys[] = {
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\msedge.exe",
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\brave.exe",
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\chrome.exe",
    };
    for (const wchar_t* k : appPathKeys) {
        for (HKEY root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
            std::wstring p = query_reg_string(root, k, nullptr);
            if (!p.empty()) candidates.push_back(p);
        }
    }
    std::wstring pf86 = get_known_folder(CSIDL_PROGRAM_FILESX86);
    std::wstring pf = get_known_folder(CSIDL_PROGRAM_FILES);
    std::wstring lad = get_known_folder(CSIDL_LOCAL_APPDATA);
    if (!pf86.empty()) candidates.push_back(pf86 + L"\\Microsoft\\Edge\\Application\\msedge.exe");
    if (!pf.empty()) {
        candidates.push_back(pf + L"\\BraveSoftware\\Brave-Browser\\Application\\brave.exe");
        candidates.push_back(pf + L"\\Google\\Chrome\\Application\\chrome.exe");
    }
    if (!lad.empty()) {
        candidates.push_back(lad + L"\\BraveSoftware\\Brave-Browser\\Application\\brave.exe");
        candidates.push_back(lad + L"\\Google\\Chrome\\Application\\chrome.exe");
    }

    std::wstring profileDir = lad.empty() ? L"" : (lad + L"\\MiniLlama\\app_browser_profile");
    std::error_code ec;
    for (const auto& exe : candidates) {
        if (!fs::is_regular_file(exe, ec)) continue;
        std::wstring args = L"--app=" + url + L" --window-size=1360,880";
        if (!profileDir.empty()) {
            args += L" --user-data-dir=\"" + profileDir + L"\"";
        }
        HINSTANCE r = ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(), nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(r) > 32) {
            return true;
        }
    }
    ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return false;
}

// ---------------------------------------------------------------------------
// Native Windows Edge WebView2 Loader (Zero External DLLs)
// ---------------------------------------------------------------------------

std::wstring find_embedded_webview_dll() {
    const wchar_t* archSub =
#if defined(_M_ARM64) || defined(__aarch64__)
        L"EBWebView\\arm64\\EmbeddedBrowserWebView.dll";
#elif defined(_WIN64)
        L"EBWebView\\x64\\EmbeddedBrowserWebView.dll";
#else
        L"EBWebView\\x86\\EmbeddedBrowserWebView.dll";
#endif

    std::vector<fs::path> baseDirs;
    std::wstring pf86 = get_known_folder(CSIDL_PROGRAM_FILESX86);
    std::wstring pf = get_known_folder(CSIDL_PROGRAM_FILES);
    std::wstring lad = get_known_folder(CSIDL_LOCAL_APPDATA);

    // Check registry version first for exact active runtime
    const wchar_t* regKeys[] = {
        L"SOFTWARE\\WOW6432Node\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}",
        L"SOFTWARE\\Microsoft\\EdgeUpdate\\Clients\\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}",
    };
    std::error_code ec;
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        for (const wchar_t* k : regKeys) {
            std::wstring pv = query_reg_string(root, k, L"pv");
            if (pv.empty() || pv == L"0.0.0.0") continue;
            if (!pf86.empty()) {
                fs::path p = fs::path(pf86) / L"Microsoft" / L"EdgeWebView" / L"Application" / pv / archSub;
                if (fs::is_regular_file(p, ec)) return p.wstring();
            }
            if (!lad.empty()) {
                fs::path p = fs::path(lad) / L"Microsoft" / L"EdgeWebView" / L"Application" / pv / archSub;
                if (fs::is_regular_file(p, ec)) return p.wstring();
            }
        }
    }

    // Fallback: scan EdgeWebView\Application directories for highest version
    if (!pf86.empty()) baseDirs.push_back(fs::path(pf86) / L"Microsoft" / L"EdgeWebView" / L"Application");
    if (!pf.empty()) baseDirs.push_back(fs::path(pf) / L"Microsoft" / L"EdgeWebView" / L"Application");
    if (!lad.empty()) baseDirs.push_back(fs::path(lad) / L"Microsoft" / L"EdgeWebView" / L"Application");

    std::vector<fs::path> found;
    for (const auto& base : baseDirs) {
        if (!fs::is_directory(base, ec)) continue;
        for (const auto& entry : fs::directory_iterator(base, ec)) {
            if (!entry.is_directory(ec)) continue;
            fs::path dll = entry.path() / archSub;
            if (fs::is_regular_file(dll, ec)) {
                found.push_back(dll);
            }
        }
    }
    if (!found.empty()) {
        std::sort(found.begin(), found.end());
        return found.back().wstring();
    }
    return {};
}

void log_app(const std::string& msg) {
    wchar_t dbg[8]{};
    if (GetEnvironmentVariableW(L"MINILLAMA_DEBUG_APP", dbg, 8) == 0 || dbg[0] != L'1') {
        return;
    }
    try {
        std::wstring lad = get_known_folder(CSIDL_LOCAL_APPDATA);
        if (lad.empty()) return;
        fs::path logdir = fs::path(lad) / L"MiniLlama" / L"logs";
        std::error_code ec;
        fs::create_directories(logdir, ec);
        std::ofstream ofs(logdir / L"desktop-app.log", std::ios::app);
        if (ofs) {
            ofs << "[pid=" << GetCurrentProcessId() << "] " << msg << "\n";
        }
    } catch (...) {}
}

class ControllerCompletedHandler final : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public:
    explicit ControllerCompletedHandler(AppHost* host) : host_(host) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIIDCtrlCompleted)) {
            *ppv = static_cast<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = static_cast<ULONG>(--ref_);
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Controller* controller) override {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "ControllerCompleted hr=0x%08lx ctrl=%p", static_cast<unsigned long>(errorCode), static_cast<void*>(controller));
        log_app(buf);
        if (FAILED(errorCode) || !controller || host_->quitting) {
            host_->webviewFailed = true;
            PostMessageW(host_->hwnd, kMsgWebViewFallback, 0, 0);
            return S_OK;
        }
        host_->controller = controller;
        host_->controller->AddRef();

        ICoreWebView2* wv = nullptr;
        HRESULT hrWv = controller->get_CoreWebView2(&wv);
        std::snprintf(buf, sizeof(buf), "get_CoreWebView2 hr=0x%08lx wv=%p", static_cast<unsigned long>(hrWv), static_cast<void*>(wv));
        log_app(buf);
        if (SUCCEEDED(hrWv) && wv) {
            host_->webview = wv;
            ICoreWebView2Settings* settings = nullptr;
            if (SUCCEEDED(wv->get_Settings(&settings)) && settings) {
                settings->put_IsScriptEnabled(TRUE);
                settings->put_AreDefaultScriptDialogsEnabled(TRUE);
                settings->put_IsStatusBarEnabled(FALSE);
                settings->put_AreDevToolsEnabled(TRUE);
                settings->Release();
            }
            RECT rc{};
            GetClientRect(host_->hwnd, &rc);
            controller->put_Bounds(rc);
            controller->put_IsVisible(TRUE);
            HRESULT hrNav = wv->Navigate(host_->url.c_str());
            std::snprintf(buf, sizeof(buf), "Navigate hr=0x%08lx", static_cast<unsigned long>(hrNav));
            log_app(buf);
            host_->webviewReady = true;
        } else {
            host_->webviewFailed = true;
            PostMessageW(host_->hwnd, kMsgWebViewFallback, 0, 0);
        }
        return S_OK;
    }

private:
    AppHost* host_;
    std::atomic<long> ref_{1};
};

class EnvironmentCompletedHandler final : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public:
    explicit EnvironmentCompletedHandler(AppHost* host) : host_(host) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIIDEnvCompleted)) {
            *ppv = static_cast<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(++ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = static_cast<ULONG>(--ref_);
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE Invoke(HRESULT errorCode, ICoreWebView2Environment* env) override {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "EnvironmentCompleted hr=0x%08lx env=%p", static_cast<unsigned long>(errorCode), static_cast<void*>(env));
        log_app(buf);
        if (FAILED(errorCode) || !env || host_->quitting) {
            host_->webviewFailed = true;
            PostMessageW(host_->hwnd, kMsgWebViewFallback, 0, 0);
            return S_OK;
        }
        host_->env = env;
        host_->env->AddRef();
        auto* ctrlHandler = new ControllerCompletedHandler(host_);
        HRESULT hr = env->CreateCoreWebView2Controller(host_->hwnd, ctrlHandler);
        ctrlHandler->Release();
        std::snprintf(buf, sizeof(buf), "CreateCoreWebView2Controller hr=0x%08lx", static_cast<unsigned long>(hr));
        log_app(buf);
        if (FAILED(hr)) {
            host_->webviewFailed = true;
            PostMessageW(host_->hwnd, kMsgWebViewFallback, 0, 0);
        }
        return S_OK;
    }

private:
    AppHost* host_;
    std::atomic<long> ref_{1};
};

void init_webview_if_needed(AppHost& host) {
    if (host.webviewInitStarted || host.webviewReady) return;
    host.webviewInitStarted = true;

    std::wstring dllPath = find_embedded_webview_dll();
    if (dllPath.empty()) {
        host.webviewFailed = true;
        PostMessageW(host.hwnd, kMsgWebViewFallback, 0, 0);
        return;
    }

    host.webviewDll = LoadLibraryW(dllPath.c_str());
    if (!host.webviewDll) {
        host.webviewFailed = true;
        PostMessageW(host.hwnd, kMsgWebViewFallback, 0, 0);
        return;
    }

    auto fn = reinterpret_cast<CreateWebViewEnvironmentWithOptionsInternalFn>(
        GetProcAddress(host.webviewDll, "CreateWebViewEnvironmentWithOptionsInternal"));
    if (!fn) {
        host.webviewFailed = true;
        PostMessageW(host.hwnd, kMsgWebViewFallback, 0, 0);
        return;
    }

    std::wstring lad = get_known_folder(CSIDL_LOCAL_APPDATA);
    fs::path userDataDir = lad.empty()
        ? (fs::path(host.appDir) / L"webview2_profile")
        : (fs::path(lad) / L"MiniLlama" / L"webview2_profile");
    std::error_code ec;
    fs::create_directories(userDataDir, ec);

    auto* envHandler = new EnvironmentCompletedHandler(&host);
    HRESULT hr = fn(true, WebView2RuntimeType::Installed, userDataDir.c_str(), nullptr, envHandler);
    envHandler->Release();
    char buf[128];
    std::snprintf(buf, sizeof(buf), "CreateWebViewEnvironmentWithOptionsInternal hr=0x%08lx", static_cast<unsigned long>(hr));
    log_app(buf);
    if (FAILED(hr)) {
        host.webviewFailed = true;
        PostMessageW(host.hwnd, kMsgWebViewFallback, 0, 0);
    }
}

void show_desktop_app_window(AppHost& host) {
    ensure_daemon_running(host);
    if (host.webviewFailed) {
        launch_chromeless_fallback(host.url);
        return;
    }
    ShowWindow(host.hwnd, IsIconic(host.hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(host.hwnd);
    BringWindowToTop(host.hwnd);
    init_webview_if_needed(host);
    if (host.controller) {
        RECT rc{};
        GetClientRect(host.hwnd, &rc);
        host.controller->put_Bounds(rc);
        host.controller->put_IsVisible(TRUE);
    }
}

void show_tray_context_menu(AppHost& host) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, kCmdOpenApp, L"Open MiniLlama App");
    SetMenuDefaultItem(menu, static_cast<UINT>(kCmdOpenApp), FALSE);
    AppendMenuW(menu, MF_STRING, kCmdOpenBrowser, L"Open in Browser");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    const UINT autoFlags = MF_STRING | (is_autostart_enabled() ? MF_CHECKED : MF_UNCHECKED);
    AppendMenuW(menu, autoFlags, kCmdToggleAutostart, L"Start Automatically at Login");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdQuit, L"Quit MiniLlama");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(host.hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_BOTTOMALIGN,
                   pt.x, pt.y, 0, host.hwnd, nullptr);
    PostMessageW(host.hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

void add_tray_icon(AppHost& host) {
    ZeroMemory(&host.nid, sizeof(host.nid));
    host.nid.cbSize = sizeof(NOTIFYICONDATAW);
    host.nid.hWnd = host.hwnd;
    host.nid.uID = kTrayIconId;
    host.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    host.nid.uCallbackMessage = kMsgTrayIcon;
    host.nid.hIcon = host.hIconSmall ? host.hIconSmall : host.hIconLarge;

    const std::wstring tip = L"MiniLlama (http://127.0.0.1:" + std::to_wstring(host.port) + L")";
    std::wcsncpy(host.nid.szTip, tip.c_str(), (sizeof(host.nid.szTip) / sizeof(wchar_t)) - 1);
    host.nid.szTip[(sizeof(host.nid.szTip) / sizeof(wchar_t)) - 1] = L'\0';

    if (Shell_NotifyIconW(NIM_ADD, &host.nid)) {
        host.trayAdded = true;
        log_app("Shell_NotifyIconW(NIM_ADD) succeeded");
    } else {
        log_app("Shell_NotifyIconW(NIM_ADD) FAILED err=" + std::to_string(GetLastError()));
    }
}

LRESULT CALLBACK host_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (g_host.taskbarCreatedMsg != 0 && msg == g_host.taskbarCreatedMsg) {
        add_tray_icon(g_host);
        return 0;
    }

    switch (msg) {
    case kMsgTrayIcon: {
        const UINT ev = static_cast<UINT>(lparam & 0xFFFF);
        if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
            show_desktop_app_window(g_host);
        } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            show_tray_context_menu(g_host);
        }
        return 0;
    }

    case kMsgShowApp:
        show_desktop_app_window(g_host);
        return 0;

    case kMsgQuitApp:
        g_host.quitting = true;
        DestroyWindow(hwnd);
        return 0;

    case kMsgWebViewFallback:
        ShowWindow(hwnd, SW_HIDE);
        launch_chromeless_fallback(g_host.url);
        return 0;

    case WM_COMMAND: {
        const UINT_PTR cmd = LOWORD(wparam);
        if (cmd == kCmdOpenApp) {
            show_desktop_app_window(g_host);
        } else if (cmd == kCmdOpenBrowser) {
            ensure_daemon_running(g_host);
            ShellExecuteW(nullptr, L"open", g_host.url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (cmd == kCmdToggleAutostart) {
            set_autostart(!is_autostart_enabled());
        } else if (cmd == kCmdQuit) {
            g_host.quitting = true;
            DestroyWindow(hwnd);
        }
        return 0;
    }

    case WM_SIZE:
        if (g_host.controller) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            g_host.controller->put_Bounds(rc);
        }
        return 0;

    case WM_MOVE:
    case WM_MOVING:
        if (g_host.controller) {
            g_host.controller->NotifyParentWindowPositionChanged();
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
        mmi->ptMinTrackSize.x = 820;
        mmi->ptMinTrackSize.y = 540;
        return 0;
    }

    case WM_CLOSE:
        if (!g_host.quitting) {
            // Hide to system tray so MiniLlama keeps running continuously in the background
            ShowWindow(hwnd, SW_HIDE);
            if (g_host.controller) {
                g_host.controller->put_IsVisible(FALSE);
            }
            if (g_host.trayAdded && g_host.showBalloonOnFirstHide) {
                g_host.showBalloonOnFirstHide = false;
                NOTIFYICONDATAW b = g_host.nid;
                b.uFlags = NIF_INFO;
                b.dwInfoFlags = NIIF_NONE | NIIF_NOSOUND;
                std::wcsncpy(b.szInfoTitle, L"MiniLlama is running in the background",
                             (sizeof(b.szInfoTitle) / sizeof(wchar_t)) - 1);
                std::wcsncpy(b.szInfo, L"Click the tray icon anytime to reopen MiniLlama.",
                             (sizeof(b.szInfo) / sizeof(wchar_t)) - 1);
                Shell_NotifyIconW(NIM_MODIFY, &b);
            }
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_host.trayAdded) {
            Shell_NotifyIconW(NIM_DELETE, &g_host.nid);
            g_host.trayAdded = false;
        }
        if (g_host.controller) {
            g_host.controller->Close();
            g_host.controller->Release();
            g_host.controller = nullptr;
        }
        if (g_host.webview) {
            g_host.webview->Release();
            g_host.webview = nullptr;
        }
        if (g_host.env) {
            g_host.env->Release();
            g_host.env = nullptr;
        }
        stop_daemon(g_host);
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

void enable_dark_titlebar(HWND hwnd) {
    const BOOL dark = TRUE;
    // DWMWA_USE_IMMERSIVE_DARK_MODE (20 on Win10 2004+/Win11, 19 on earlier Win10)
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    // Caption color (#05070a) on Win11
    const COLORREF caption = RGB(5, 7, 10);
    DwmSetWindowAttribute(hwnd, 35, &caption, sizeof(caption));
}

} // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    bool daemonOnly = false;
    bool quitRunning = false;
    int portOverride = 0;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            std::wstring a(argv[i]);
            if (a == L"--daemon" || a == L"--tray" || a == L"--hidden" || a == L"--background") {
                daemonOnly = true;
            } else if (a == L"--quit" || a == L"--stop") {
                quitRunning = true;
            } else if (a == L"--port" && i + 1 < argc) {
                portOverride = _wtoi(argv[++i]);
            }
        }
        LocalFree(argv);
    }

    // Single-instance check: communicate with already-running MiniLlama tray host
    HWND existing = FindWindowW(kHostWindowClass, nullptr);
    if (quitRunning) {
        if (existing) {
            PostMessageW(existing, kMsgQuitApp, 0, 0);
        } else {
            int p = (portOverride > 0) ? portOverride : read_configured_port();
            http_loopback_request(p, L"POST", L"/api/shutdown", 800);
        }
        return 0;
    }

    if (existing) {
        if (!daemonOnly) {
            DWORD pid = 0;
            GetWindowThreadProcessId(existing, &pid);
            if (pid) AllowSetForegroundWindow(pid);
            PostMessageW(existing, kMsgShowApp, 0, 0);
        }
        return 0;
    }

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool didCoInit = SUCCEEDED(coHr);

    g_host.hinst = hinst;
    std::wstring selfPath = get_self_exe_path();
    g_host.appDir = fs::path(selfPath).parent_path().wstring();
    g_host.port = (portOverride > 0) ? portOverride : read_configured_port();
    g_host.url = L"http://127.0.0.1:" + std::to_wstring(g_host.port) + L"/";
    g_host.taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    g_host.hIconLarge = static_cast<HICON>(LoadImageW(
        hinst, MAKEINTRESOURCEW(kAppIconResId), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    g_host.hIconSmall = static_cast<HICON>(LoadImageW(
        hinst, MAKEINTRESOURCEW(kAppIconResId), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    if (!g_host.hIconSmall) {
        fs::path ico = fs::path(g_host.appDir) / L"assets" / L"minillama.ico";
        g_host.hIconSmall = static_cast<HICON>(LoadImageW(
            nullptr, ico.c_str(), IMAGE_ICON, 16, 16, LR_LOADFROMFILE));
    }
    if (!g_host.hIconLarge) {
        g_host.hIconLarge = g_host.hIconSmall;
    }

    g_host.hBgBrush = CreateSolidBrush(RGB(5, 7, 10));

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = host_wnd_proc;
    wc.hInstance = hinst;
    wc.hIcon = g_host.hIconLarge;
    wc.hIconSm = g_host.hIconSmall;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = g_host.hBgBrush;
    wc.lpszClassName = kHostWindowClass;
    if (!RegisterClassExW(&wc)) {
        if (didCoInit) CoUninitialize();
        return 1;
    }

    const int winW = 1360;
    const int winH = 880;
    const int scrW = GetSystemMetrics(SM_CXSCREEN);
    const int scrH = GetSystemMetrics(SM_CYSCREEN);
    const int x = std::max(40, (scrW - winW) / 2);
    const int y = std::max(30, (scrH - winH) / 2);

    g_host.hwnd = CreateWindowExW(
        0,
        kHostWindowClass,
        L"MiniLlama",
        WS_OVERLAPPEDWINDOW,
        x, y, winW, winH,
        nullptr, nullptr, hinst, nullptr);
    if (!g_host.hwnd) {
        if (didCoInit) CoUninitialize();
        return 1;
    }

    enable_dark_titlebar(g_host.hwnd);

    // Start background HTTP daemon & register System Tray icon immediately
    ensure_daemon_running(g_host);
    add_tray_icon(g_host);

    if (!daemonOnly) {
        show_desktop_app_window(g_host);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_host.hBgBrush) DeleteObject(g_host.hBgBrush);
    if (g_host.webviewDll) FreeLibrary(g_host.webviewDll);
    if (didCoInit) CoUninitialize();
    return static_cast<int>(msg.wParam);
}
