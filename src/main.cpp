#include "metrics.h"
#include "renderer.h"
#include "resource.h"

#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

namespace {

constexpr wchar_t kAppName[] = L"SystemWidget";
constexpr wchar_t kSettingsKey[] = L"Software\\SystemWidget";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr DWORD kSampleIntervalMs = 1000;

constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_SAMPLE = WM_APP + 2;  // lParam owns a Snapshot*
constexpr UINT_PTR kZOrderTimer = 1;

enum Command : UINT { kShow = 1, kAlwaysOnTop, kStartWithWindows, kExit };

DWORD ReadSetting(const wchar_t* name, DWORD fallback) {
    DWORD value = 0;
    DWORD size = sizeof(value);
    return RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS
               ? value
               : fallback;
}

void WriteSetting(const wchar_t* name, DWORD value) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, name, REG_DWORD, &value, sizeof(value));
}

std::wstring StartupCommand() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return L"\"" + path + L"\"";
}

bool StartsWithWindows() {
    std::wstring value(32768, L'\0');
    DWORD size = static_cast<DWORD>(value.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kAppName, RRF_RT_REG_SZ, nullptr, value.data(), &size) != ERROR_SUCCESS)
        return false;
    return _wcsicmp(value.c_str(), StartupCommand().c_str()) == 0;
}

void SetStartWithWindows(bool enable) {
    if (enable) {
        const std::wstring command = StartupCommand();
        RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kAppName, REG_SZ, command.c_str(),
                        static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kAppName);
    }
}

// Samples on its own thread, because collecting the counters can take long enough to stutter a drag.
class Sampler {
public:
    ~Sampler() {
        if (!thread_.joinable()) return;
        SetEvent(stop_);
        thread_.join();
        CloseHandle(stop_);
        CloseHandle(active_);
    }

    void Start(HWND hwnd) {
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        active_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread_ = std::thread([this, hwnd] { Run(hwnd); });
    }

    void SetActive(bool active) { active ? SetEvent(active_) : ResetEvent(active_); }

private:
    void Run(HWND hwnd) {
        Metrics metrics;
        const HANDLE events[] = {stop_, active_};
        while (WaitForSingleObject(stop_, kSampleIntervalMs) == WAIT_TIMEOUT) {
            // Blocks here while the widget is hidden.
            if (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0) return;
            auto snapshot = std::make_unique<Snapshot>(metrics.Sample());
            if (PostMessageW(hwnd, WM_APP_SAMPLE, 0, reinterpret_cast<LPARAM>(snapshot.get()))) snapshot.release();
        }
    }

    HANDLE stop_ = nullptr;
    HANDLE active_ = nullptr;
    std::thread thread_;
};

class App {
public:
    int Run(HINSTANCE instance);

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    static void CALLBACK ForegroundChanged(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);
    LRESULT Handle(UINT message, WPARAM wParam, LPARAM lParam);

    void AddTrayIcon();
    void ShowMenu(POINT at);
    void SetVisible(bool visible);
    void PlaceInitially();
    void KeepOnScreen();
    void UpdateZOrder();
    bool DesktopIsRaised() const;
    HWND InsertAfter() const { return alwaysOnTop_ || desktopRaised_ ? HWND_TOPMOST : HWND_BOTTOM; }

    static App* self_;
    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND anchor_ = nullptr;  // hidden window that always stays at the bottom, see DesktopIsRaised
    HICON icon_ = nullptr;
    UINT taskbarCreated_ = 0;
    UINT showExisting_ = 0;
    bool visible_ = true;
    bool alwaysOnTop_ = false;
    bool desktopRaised_ = false;
    bool hasSample_ = false;
    Renderer renderer_;
    Sampler sampler_;
};

App* App::self_ = nullptr;

void App::AddTrayIcon() {
    NOTIFYICONDATAW data{sizeof(data)};
    data.hWnd = hwnd_;
    data.uID = 1;
    data.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    data.uCallbackMessage = WM_APP_TRAY;
    data.hIcon = icon_;
    wcscpy_s(data.szTip, L"System Widget");
    Shell_NotifyIconW(NIM_ADD, &data);
    data.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &data);
}

void App::ShowMenu(POINT at) {
    HMENU menu = CreatePopupMenu();
    const auto add = [&](Command id, const wchar_t* text, bool checked) {
        AppendMenuW(menu, MF_STRING | (checked ? MF_CHECKED : 0u), id, text);
    };
    add(kShow, L"Show widget", visible_);
    add(kAlwaysOnTop, L"Always on top", alwaysOnTop_);
    add(kStartWithWindows, L"Start with Windows", StartsWithWindows());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    add(kExit, L"Exit", false);

    SetForegroundWindow(hwnd_);  // otherwise the menu doesn't close when clicking elsewhere
    const UINT command = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, at.x, at.y, hwnd_, nullptr);
    DestroyMenu(menu);

    switch (command) {
        case kShow:
            SetVisible(!visible_);
            break;
        case kAlwaysOnTop:
            alwaysOnTop_ = !alwaysOnTop_;
            WriteSetting(L"AlwaysOnTop", alwaysOnTop_);
            UpdateZOrder();
            break;
        case kStartWithWindows:
            SetStartWithWindows(!StartsWithWindows());
            break;
        case kExit:
            DestroyWindow(hwnd_);
            break;
    }
}

void App::SetVisible(bool visible) {
    visible_ = visible;
    sampler_.SetActive(visible);
    // Before the first sample there is nothing to draw; WM_APP_SAMPLE shows the window then.
    if (hasSample_) ShowWindow(hwnd_, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (visible) UpdateZOrder();
}

void App::PlaceInitially() {
    RECT window;
    GetWindowRect(hwnd_, &window);
    constexpr DWORD unset = 0x80000000;
    const DWORD x = ReadSetting(L"X", unset);
    const DWORD y = ReadSetting(L"Y", unset);
    POINT position;
    if (x != unset && y != unset) {
        position = {static_cast<LONG>(x), static_cast<LONG>(y)};
    } else {
        RECT work;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int margin = MulDiv(24, GetDpiForWindow(hwnd_), 96);
        position = {work.right - (window.right - window.left) - margin, work.top + margin};
    }
    SetWindowPos(hwnd_, nullptr, position.x, position.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// Moves the widget back when a monitor was unplugged or the resolution changed.
void App::KeepOnScreen() {
    RECT window;
    GetWindowRect(hwnd_, &window);
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromRect(&window, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& work = monitor.rcWork;
    const LONG x = std::max(work.left, std::min(window.left, work.right - (window.right - window.left)));
    const LONG y = std::max(work.top, std::min(window.top, work.bottom - (window.bottom - window.top)));
    if (x != window.left || y != window.top)
        SetWindowPos(hwnd_, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// "Show desktop" (Win+D) lifts the desktop window above all normal windows, including ours.
// The desktop is normally below everything, so it is raised if it's above our bottom-most anchor.
bool App::DesktopIsRaised() const {
    HWND desktop = nullptr;
    EnumWindows(
        [](HWND hwnd, LPARAM result) -> BOOL {
            if (!FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr)) return TRUE;
            *reinterpret_cast<HWND*>(result) = hwnd;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&desktop));
    // The limit guards against the window order changing while we walk it.
    int remaining = 10000;
    for (HWND hwnd = desktop; hwnd && remaining-- > 0; hwnd = GetWindow(hwnd, GW_HWNDNEXT))
        if (hwnd == anchor_) return true;
    return false;
}

void App::UpdateZOrder() {
    desktopRaised_ = DesktopIsRaised();
    const bool isTopmost = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST;
    const bool wantTopmost = InsertAfter() == HWND_TOPMOST;
    if (isTopmost != wantTopmost)
        SetWindowPos(hwnd_, InsertAfter(), 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void CALLBACK App::ForegroundChanged(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
    // Explorer reorders the windows around this event, so look once things have settled.
    SetTimer(self_->hwnd_, kZOrderTimer, 50, nullptr);
}

LRESULT App::Handle(UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == taskbarCreated_ && taskbarCreated_) {  // Explorer restarted
        AddTrayIcon();
        return 0;
    }
    if (message == showExisting_ && showExisting_) {
        SetVisible(true);
        return 0;
    }

    switch (message) {
        case WM_APP_SAMPLE: {
            const std::unique_ptr<Snapshot> snapshot(reinterpret_cast<Snapshot*>(lParam));
            renderer_.AddSample(*snapshot);
            if (FAILED(renderer_.Draw(hwnd_))) return 0;
            if (!hasSample_) {
                hasSample_ = true;
                PlaceInitially();
                if (visible_) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            }
            if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) KeepOnScreen();  // not in the middle of a drag
            UpdateZOrder();
            return 0;
        }
        case WM_TIMER:
            KillTimer(hwnd_, wParam);
            UpdateZOrder();
            return 0;

        case WM_NCHITTEST:
            return HTCAPTION;  // drag from anywhere
        case WM_NCRBUTTONUP:
            ShowMenu({GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
            return 0;
        case WM_EXITSIZEMOVE: {
            KeepOnScreen();
            RECT window;
            GetWindowRect(hwnd_, &window);
            WriteSetting(L"X", static_cast<DWORD>(window.left));
            WriteSetting(L"Y", static_cast<DWORD>(window.top));
            return 0;
        }
        case WM_WINDOWPOSCHANGING: {
            // Clicking a window normally raises it. Keep ours where it belongs.
            auto* position = reinterpret_cast<WINDOWPOS*>(lParam);
            if (!(position->flags & SWP_NOZORDER)) position->hwndInsertAfter = InsertAfter();
            return 0;
        }

        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd_, nullptr, suggested->left, suggested->top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            if (hasSample_) renderer_.Draw(hwnd_);
            return 0;
        }
        case WM_DISPLAYCHANGE:
            if (hasSample_) KeepOnScreen();
            return 0;

        case WM_APP_TRAY:
            switch (LOWORD(lParam)) {
                case NIN_SELECT:
                case NIN_KEYSELECT:
                    SetVisible(!visible_);
                    break;
                case WM_CONTEXTMENU:
                    ShowMenu({GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
                    break;
            }
            return 0;

        case WM_DESTROY: {
            NOTIFYICONDATAW data{sizeof(data)};
            data.hWnd = hwnd_;
            data.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &data);
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hwnd_, message, wParam, lParam);
}

LRESULT CALLBACK App::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (!self_->hwnd_) self_->hwnd_ = hwnd;
    return hwnd == self_->hwnd_ ? self_->Handle(message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
}

int App::Run(HINSTANCE instance) {
    self_ = this;
    instance_ = instance;
    showExisting_ = RegisterWindowMessageW(L"SystemWidget.ShowExisting");

    const HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\SystemWidget.SingleInstance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        PostMessageW(HWND_BROADCAST, showExisting_, 0, 0);
        return 0;
    }
    if (FAILED(renderer_.Initialize())) {
        MessageBoxW(nullptr, L"Direct2D could not be started.", L"System Widget", MB_ICONERROR);
        return 1;
    }

    taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    alwaysOnTop_ = ReadSetting(L"AlwaysOnTop", 0) != 0;
    LoadIconMetric(instance, MAKEINTRESOURCEW(IDI_APP), LIM_SMALL, &icon_);

    WNDCLASSEXW windowClass{sizeof(windowClass)};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kAppName;
    RegisterClassExW(&windowClass);

    constexpr DWORD exStyle = WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    if (!CreateWindowExW(exStyle, kAppName, L"System Widget", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr))
        return 1;
    anchor_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP | WS_DISABLED, 0, 0, 0, 0,
                              nullptr, nullptr, instance, nullptr);
    SetWindowPos(anchor_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(hwnd_, InsertAfter(), 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    AddTrayIcon();
    const HWINEVENTHOOK hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                               ForegroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
    sampler_.Start(hwnd_);
    sampler_.SetActive(true);

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    UnhookWinEvent(hook);
    DestroyIcon(icon_);
    return static_cast<int>(message.wParam);
}

// "--log <file>": writes five samples to a text file and exits, to see what a PC reports.
int LogSamples(const wchar_t* path) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"w") != 0) return 1;
    const auto print = [&](const char* name, const std::optional<double>& v) {
        v ? fprintf(file, "%s=%.2f ", name, *v) : fprintf(file, "%s=n/a ", name);
    };
    Metrics metrics;
    for (int i = 0; i < 5; ++i) {
        Sleep(kSampleIntervalMs);
        const auto start = std::chrono::steady_clock::now();
        const Snapshot s = metrics.Sample();
        const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
        print("cpu%", s.cpuPercent);
        fprintf(file, "cores%%=");
        for (const double percent : s.corePercents) fprintf(file, "%.0f,", percent);
        fprintf(file, " ");
        print("cpuGHz", s.cpuGhz);
        print("cpuW", s.cpuWatts);
        print("tempC", s.temperatureC);
        print("gpu%", s.gpuPercent);
        print("gpuMemB", s.gpuMemoryBytes);
        print("ramUsedB", s.ramUsedBytes);
        print("ramTotalB", s.ramTotalBytes);
        for (const Drive& drive : s.drives)
            fprintf(file, "%lc:=%.0f/%.0f ", drive.letter, drive.usedBytes, drive.totalBytes);
        print("downB/s", s.netDownBytesPerSec);
        print("upB/s", s.netUpBytesPerSec);
        if (s.battery) {
            fprintf(file, "battery%%=%d pluggedIn=%d charging=%d ", s.battery->percent, s.battery->pluggedIn, s.battery->charging);
            print("batteryW", s.battery->watts);
        } else {
            fprintf(file, "battery=n/a ");
        }
        fprintf(file, "sampleMs=%.1f\n", elapsed.count());
    }
    fclose(file);
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    if (__argc == 3 && wcscmp(__wargv[1], L"--log") == 0) return LogSamples(__wargv[2]);
    App app;
    return app.Run(instance);
}
