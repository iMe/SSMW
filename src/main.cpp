#include "metrics.h"
#include "renderer.h"
#include "resource.h"
#include "updater.h"

#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>

#include <cstdio>
#include <format>
#include <memory>
#include <string>
#include <thread>

namespace {

constexpr wchar_t kAppName[] = L"SSMW";  // window class, startup entry and other internal names
constexpr wchar_t kDisplayName[] = L"Simple System Monitor Widget";
constexpr wchar_t kVersion[] = L"" APP_VERSION_STRING;
constexpr wchar_t kSettingsKey[] = L"Software\\SSMW";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr DWORD kSampleIntervalMs = 1000;
constexpr int kMargin = 12;  // distance from the screen edges, in device-independent pixels

constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_SAMPLE = WM_APP + 2;           // lParam owns a Snapshot*
constexpr UINT WM_APP_UPDATE_CHECKED = WM_APP + 3;   // lParam owns an UpdateCheck*
constexpr UINT WM_APP_UPDATE_INSTALLED = WM_APP + 4; // lParam owns a std::wstring* error, empty on success
constexpr UINT_PTR kZOrderTimer = 1;

enum Command : UINT { kShow = 1, kAlwaysOnTop, kStartWithWindows, kCheckForUpdates, kInstallUpdate, kExit };

enum class UpdateState { Idle, Checking, Available, Installing };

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
    int Run(HINSTANCE instance, bool afterUpdate);

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    static void CALLBACK ForegroundChanged(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD);
    LRESULT Handle(UINT message, WPARAM wParam, LPARAM lParam);

    void AddTrayIcon();
    void Notify(const wchar_t* title, const std::wstring& text, bool warning = false);
    void ShowMenu(POINT at);
    void StartUpdateCheck(bool manual);
    void StartUpdateInstall();
    void UpdateChecked(const UpdateCheck& check);
    void UpdateInstalled(const std::wstring& error);
    void SetVisible(bool visible);
    void PinToCorner();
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
    UpdateState updateState_ = UpdateState::Idle;
    bool manualCheck_ = false;  // report the result even when there is no update
    Release update_;            // the newer version, while updateState_ is Available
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
    wcscpy_s(data.szTip, kDisplayName);
    Shell_NotifyIconW(NIM_ADD, &data);
    data.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &data);
}

// Shows a Windows notification from the tray icon.
void App::Notify(const wchar_t* title, const std::wstring& text, bool warning) {
    NOTIFYICONDATAW data{sizeof(data)};
    data.hWnd = hwnd_;
    data.uID = 1;
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = warning ? NIIF_WARNING : NIIF_INFO;
    wcsncpy_s(data.szInfoTitle, title, _TRUNCATE);
    wcsncpy_s(data.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void App::ShowMenu(POINT at) {
    HMENU menu = CreatePopupMenu();
    const auto add = [&](UINT id, const std::wstring& text, bool checked = false, bool enabled = true) {
        AppendMenuW(menu, MF_STRING | (checked ? MF_CHECKED : 0u) | (enabled ? 0u : MF_GRAYED), id, text.c_str());
    };
    add(0, std::format(L"SSMW {}", kVersion), false, false);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    add(kShow, L"Show widget", visible_);
    add(kAlwaysOnTop, L"Always on top", alwaysOnTop_);
    add(kStartWithWindows, L"Start with Windows", StartsWithWindows());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    switch (updateState_) {
        case UpdateState::Idle:
            add(kCheckForUpdates, L"&Check for updates");
            break;
        case UpdateState::Checking:
            add(0, L"Checking for updates\u2026", false, false);
            break;
        case UpdateState::Available:
            add(kInstallUpdate, std::format(L"&Update to version {}", update_.version));
            break;
        case UpdateState::Installing:
            add(0, L"Updating\u2026", false, false);
            break;
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    add(kExit, L"Exit");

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
        case kCheckForUpdates:
            StartUpdateCheck(true);
            break;
        case kInstallUpdate:
            StartUpdateInstall();
            break;
        case kExit:
            DestroyWindow(hwnd_);
            break;
    }
}

// Update checks and installs run on their own threads and report back with a message. The
// threads are detached: if the app exits first, the message has nowhere to go and is dropped.
void App::StartUpdateCheck(bool manual) {
    if (updateState_ == UpdateState::Checking || updateState_ == UpdateState::Installing) return;
    manualCheck_ = manual;
    updateState_ = UpdateState::Checking;
    std::thread([hwnd = hwnd_] {
        auto check = std::make_unique<UpdateCheck>(CheckForUpdate());
        if (PostMessageW(hwnd, WM_APP_UPDATE_CHECKED, 0, reinterpret_cast<LPARAM>(check.get()))) check.release();
    }).detach();
}

void App::StartUpdateInstall() {
    if (updateState_ != UpdateState::Available) return;
    updateState_ = UpdateState::Installing;
    std::thread([hwnd = hwnd_, release = update_] {
        auto error = std::make_unique<std::wstring>(DownloadAndInstall(release));
        if (PostMessageW(hwnd, WM_APP_UPDATE_INSTALLED, 0, reinterpret_cast<LPARAM>(error.get()))) error.release();
    }).detach();
}

void App::UpdateChecked(const UpdateCheck& check) {
    updateState_ = UpdateState::Idle;
    switch (check.result) {
        case UpdateCheck::Result::UpdateAvailable:
            update_ = check.release;
            updateState_ = UpdateState::Available;
            Notify(L"Update available",
                   std::format(L"Version {} is available. Right-click the SSMW tray icon and choose Update to install it.",
                               update_.version));
            break;
        case UpdateCheck::Result::UpToDate:
            if (manualCheck_) Notify(L"No update available", std::format(L"You have the latest version, {}.", kVersion));
            break;
        case UpdateCheck::Result::NoReleases:
            if (manualCheck_) Notify(L"No update available", L"No version has been released yet.");
            break;
        case UpdateCheck::Result::Failed:
            // Checks at startup fail quietly, for example when the PC isn't online yet.
            if (manualCheck_) Notify(L"Couldn't check for updates", check.error, true);
            break;
    }
}

void App::UpdateInstalled(const std::wstring& error) {
    if (!error.empty()) {
        updateState_ = UpdateState::Available;  // the current version keeps running; the user can try again
        Notify(L"Update failed", error, true);
        return;
    }
    updateState_ = UpdateState::Idle;
    if (LaunchUpdatedVersion())
        DestroyWindow(hwnd_);  // the new version starts once this one has exited
    else
        Notify(L"Update installed", L"Exit SSMW and start it again to use the new version.");
}

void App::SetVisible(bool visible) {
    visible_ = visible;
    sampler_.SetActive(visible);
    // Before the first sample there is nothing to draw; WM_APP_SAMPLE shows the window then.
    if (hasSample_) ShowWindow(hwnd_, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (visible) UpdateZOrder();
}

// Keeps the widget in the top right corner of the primary monitor, clear of the taskbar.
void App::PinToCorner() {
    RECT window;
    RECT work;
    GetWindowRect(hwnd_, &window);
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int margin = MulDiv(kMargin, GetDpiForWindow(hwnd_), 96);
    const LONG x = work.right - (window.right - window.left) - margin;
    const LONG y = work.top + margin;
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
            PinToCorner();
            if (!hasSample_) {
                hasSample_ = true;
                if (visible_) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            }
            UpdateZOrder();
            return 0;
        }
        case WM_TIMER:
            KillTimer(hwnd_, wParam);
            UpdateZOrder();
            return 0;
        case WM_APP_UPDATE_CHECKED: {
            const std::unique_ptr<UpdateCheck> check(reinterpret_cast<UpdateCheck*>(lParam));
            UpdateChecked(*check);
            return 0;
        }
        case WM_APP_UPDATE_INSTALLED: {
            const std::unique_ptr<std::wstring> error(reinterpret_cast<std::wstring*>(lParam));
            UpdateInstalled(*error);
            return 0;
        }

        case WM_WINDOWPOSCHANGING: {
            // Clicking a window normally raises it. Keep ours where it belongs.
            auto* position = reinterpret_cast<WINDOWPOS*>(lParam);
            if (!(position->flags & SWP_NOZORDER)) position->hwndInsertAfter = InsertAfter();
            return 0;
        }

        case WM_DPICHANGED:
            if (hasSample_) renderer_.Draw(hwnd_);
            PinToCorner();
            return 0;
        case WM_DISPLAYCHANGE:
        case WM_SETTINGCHANGE:  // includes the taskbar moving or resizing
            PinToCorner();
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

int App::Run(HINSTANCE instance, bool afterUpdate) {
    self_ = this;
    instance_ = instance;
    showExisting_ = RegisterWindowMessageW(L"SSMW.ShowExisting");

    const HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\SSMW.SingleInstance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        PostMessageW(HWND_BROADCAST, showExisting_, 0, 0);
        return 0;
    }
    CleanUpAfterUpdate();
    if (FAILED(renderer_.Initialize())) {
        MessageBoxW(nullptr, L"Direct2D could not be started.", kDisplayName, MB_ICONERROR);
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

    // WS_EX_TRANSPARENT with WS_EX_LAYERED lets all mouse input pass through to the windows below.
    constexpr DWORD exStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    if (!CreateWindowExW(exStyle, kAppName, kDisplayName, WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr))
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
    if (afterUpdate) Notify(L"SSMW updated", std::format(L"You now have version {}.", kVersion));
    StartUpdateCheck(false);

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
        for (const Core& core : s.cores) fprintf(file, "%.0f%s,", core.percent, core.efficiency ? "e" : "");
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

// "--check-update <file>": writes the result of an update check to a text file and exits.
int LogUpdateCheck(const wchar_t* path) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"w, ccs=UTF-8") != 0) return 1;
    const UpdateCheck check = CheckForUpdate();
    constexpr const wchar_t* results[] = {L"update-available", L"up-to-date", L"no-releases", L"failed"};
    fwprintf(file, L"current=%s result=%s version=%s url=%s sha256=%hs error=%s\n", kVersion,
             results[static_cast<int>(check.result)], check.release.version.c_str(), check.release.downloadUrl.c_str(),
             check.release.sha256.c_str(), check.error.c_str());
    fclose(file);
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    if (__argc == 3 && wcscmp(__wargv[1], L"--log") == 0) return LogSamples(__wargv[2]);
    if (__argc == 3 && wcscmp(__wargv[1], L"--check-update") == 0) return LogUpdateCheck(__wargv[2]);

    // Started by an update: wait for the previous version to exit, so it can't block this one.
    const bool afterUpdate = __argc == 3 && wcscmp(__wargv[1], L"--after-update") == 0;
    if (afterUpdate) {
        if (const HANDLE previous = OpenProcess(SYNCHRONIZE, FALSE, wcstoul(__wargv[2], nullptr, 10))) {
            WaitForSingleObject(previous, 15000);
            CloseHandle(previous);
        }
    }
    App app;
    return app.Run(instance, afterUpdate);
}
