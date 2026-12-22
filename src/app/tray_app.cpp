#include "app/tray_app.h"
#include "app/vitool_tray.h"

#include "app/resource.h"
#include "app/settings_dialog.h"
#include "app/theme.h"
#include "core/http.h"
#include "core/network.h"
#include "core/paths.h"

#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>

namespace lazo {

namespace {

constexpr UINT WM_APP_TRAY = WM_APP + 10;
constexpr UINT WM_APP_SERVER = WM_APP + 11;

constexpr UINT_PTR kTickTimer = 1;
// Four times a second while recording, to mute the speakers right as a
// device starts listening; once a second otherwise.
constexpr UINT kTickMs = 250;
constexpr UINT kIdleTickMs = 1000;
constexpr ULONGLONG kNetworkCheckMs = 10'000;

enum MenuId {
    kMenuOpen = 1,
    kMenuCopyLink,
    kMenuPauseResume,
    kMenuSettings,
    kMenuAutostart,
    kMenuExit,
};

std::wstring ComputerName() {
    wchar_t name[256]{};
    DWORD size = static_cast<DWORD>(std::size(name));
    if (!GetComputerNameExW(ComputerNameDnsHostname, name, &size)) return L"your PC";
    return name;
}

// The PNG embedded for the phone's home screen.
std::string LoadTouchIcon(HINSTANCE instance) {
    HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(IDR_TOUCH_ICON), RT_RCDATA);
    if (!resource) return {};
    HGLOBAL loaded = LoadResource(instance, resource);
    const void* data = loaded ? LockResource(loaded) : nullptr;
    if (!data) return {};
    return std::string(static_cast<const char*>(data), SizeofResource(instance, resource));
}

// The app icon with a green dot in its lower right corner.
HICON CreateLiveIcon(HICON base, int size) {
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB};
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(screen);
    ReleaseDC(nullptr, screen);
    HBITMAP color = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color) {
        DeleteDC(dc);
        return nullptr;
    }
    HGDIOBJ previous = SelectObject(dc, color);
    DrawIconEx(dc, 0, 0, base, size, size, 0, nullptr, DI_NORMAL);
    SelectObject(dc, previous);
    DeleteDC(dc);

    // Premultiplied BGRA; a white ring around the dot keeps it apart from the logo.
    auto* pixels = static_cast<uint32_t*>(bits);
    const float radius = size * 0.24f;
    const float ring = std::max(1.0f, size * 0.07f);
    const float cx = size - radius - 0.5f;
    const float cy = size - radius - 0.5f;
    const auto blend = [](uint32_t under, uint32_t r, uint32_t g, uint32_t b, float alpha) {
        const auto channel = [&](int shift, uint32_t value) {
            const float u = static_cast<float>((under >> shift) & 0xFF);
            return static_cast<uint32_t>(u * (1 - alpha) + value * alpha + 0.5f) << shift;
        };
        return channel(24, 255) | channel(16, r) | channel(8, g) | channel(0, b);
    };
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float distance = std::hypot(x + 0.5f - cx - 0.5f, y + 0.5f - cy - 0.5f);
            uint32_t& pixel = pixels[y * size + x];
            const float outer = std::clamp(radius + ring - distance + 0.5f, 0.0f, 1.0f);
            if (outer > 0) pixel = blend(pixel, 255, 255, 255, outer);
            const float inner = std::clamp(radius - distance + 0.5f, 0.0f, 1.0f);
            if (inner > 0) pixel = blend(pixel, 40, 180, 90, inner);
        }
    }
    HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
    ICONINFO icon{TRUE, 0, 0, mask, color};
    HICON result = CreateIconIndirect(&icon);
    DeleteObject(mask);
    DeleteObject(color);
    return result;
}

// The question about a page that wants the new link. It closes itself when
// the request stops waiting: an answer would no longer reach the device.
struct LinkQuestion {
    const Server* server = nullptr;
    uint32_t id = 0;
    bool expired = false;
};

constexpr int kAllowButton = 100;
constexpr int kRefuseButton = 101;

HRESULT CALLBACK LinkQuestionProc(HWND dialog, UINT notification, WPARAM, LPARAM, LONG_PTR data) {
    auto* question = reinterpret_cast<LinkQuestion*>(data);
    if (notification == TDN_CREATED) {
        SetWindowPos(dialog, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(dialog);
    } else if (notification == TDN_TIMER && !question->expired && !question->server->IsLinkRequestWaiting(question->id)) {
        question->expired = true;
        SendMessageW(dialog, TDM_CLICK_BUTTON, kRefuseButton, 0);
    }
    return S_OK;
}

bool CopyToClipboard(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    bool done = false;
    if (HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        memcpy(GlobalLock(memory), text.c_str(), bytes);
        GlobalUnlock(memory);
        done = SetClipboardData(CF_UNICODETEXT, memory) != nullptr;
        if (!done) GlobalFree(memory);
    }
    CloseClipboard();
    return done;
}

}  // namespace

TrayApp::TrayApp() = default;

TrayApp::~TrayApp() {
    capture_.Stop();
    server_.Stop();
    RestoreMute();
}

bool TrayApp::Initialize(HINSTANCE instance, bool startedInBackground) {
    instance_ = instance;
    settings_ = Settings::Load();
    // Undo a mute left behind by a crash.
    RestoreMute();
    if (settings_.token.empty()) {
        settings_.token = GenerateToken();
        settings_.Save();
    }
    touchIcon_ = LoadTouchIcon(instance);
    pcName_ = ComputerName();
    hostLabel_ = LinkHostLabel(pcName_);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = kTrayWindowClass;
    if (!RegisterClassExW(&wc)) return false;
    // A hidden top-level window rather than a message-only one: it must
    // receive the TaskbarCreated broadcast, and the installer finds it by class.
    window_ = CreateWindowExW(0, kTrayWindowClass, L"Lazo Audio Link", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, this);
    if (!window_) return false;
    server_.SetNotifyWindow(window_, WM_APP_SERVER);

    taskbarCreatedMessage_ = RegisterWindowMessageW(L"TaskbarCreated");
    AddTrayIcon();

    mainWindow_.view = [this] { return View(); };
    mainWindow_.onCopyLink = [this] { CopyLink(); };
    mainWindow_.onNewLink = [this] { NewLink(); };
    mainWindow_.onPauseResume = [this] {
        if (state_ == StreamState::Streaming) {
            PauseServer(StreamState::Paused);
        } else {
            StartServer();
        }
    };
    mainWindow_.onSettings = [this] { OpenSettings(); };
    mainWindow_.onClosed = [this] { OnWindowClosed(); };
    if (!mainWindow_.Create(instance)) return false;

    StartServer();
    SetTimer(window_, kTickTimer, kIdleTickMs, nullptr);
    if (!startedInBackground) mainWindow_.Show();
    return true;
}

bool TrayApp::PreTranslate(MSG& message) { return mainWindow_.PreTranslate(message); }

// --- Tray icon ---------------------------------------------------------------

void TrayApp::AddTrayIcon() {
    icon_ = {sizeof(icon_)};
    icon_.hWnd = window_;
    icon_.uID = 1;
    icon_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    icon_.uCallbackMessage = WM_APP_TRAY;
    if (!idleIcon_) {
        LoadIconMetric(instance_, MAKEINTRESOURCEW(IDI_LAZO), LIM_SMALL, &idleIcon_);
        liveIcon_ = CreateLiveIcon(idleIcon_, GetSystemMetrics(SM_CXSMICON));
    }
    showingLive_ = !listeners_.empty() && liveIcon_;
    icon_.hIcon = showingLive_ ? liveIcon_ : idleIcon_;
    wcscpy_s(icon_.szTip, L"Lazo Audio Link");
    vitool_tray::NotifyIcon(NIM_ADD, &icon_);
    icon_.uVersion = NOTIFYICON_VERSION_4;
    vitool_tray::NotifyIcon(NIM_SETVERSION, &icon_);
    trayTip_.clear();
    UpdateTrayTip();
}

void TrayApp::UpdateTrayTip() {
    std::wstring tip = L"Lazo Audio Link · ";
    switch (state_) {
        case StreamState::Streaming:
            tip += listeners_.empty()          ? L"waiting for a device"
                   : listeners_.size() == 1 ? L"1 device listening"
                                            : std::to_wstring(listeners_.size()) + L" devices listening";
            break;
        case StreamState::Paused:
        case StreamState::Idle: tip += L"paused"; break;
        case StreamState::NoNetwork: tip += L"no local network"; break;
        case StreamState::PortBusy: tip += L"could not start"; break;
    }
    if (tip == trayTip_) return;
    trayTip_ = tip;
    wcsncpy_s(icon_.szTip, tip.c_str(), _TRUNCATE);
    NOTIFYICONDATAW data = icon_;
    data.uFlags = NIF_TIP | NIF_SHOWTIP;
    vitool_tray::NotifyIcon(NIM_MODIFY, &data);
}

void TrayApp::UpdateTrayIcon() {
    const bool live = !listeners_.empty() && liveIcon_;
    if (live == showingLive_) return;
    showingLive_ = live;
    icon_.hIcon = live ? liveIcon_ : idleIcon_;
    NOTIFYICONDATAW data = icon_;
    data.uFlags = NIF_ICON;
    vitool_tray::NotifyIcon(NIM_MODIFY, &data);
}

void TrayApp::ShowTrayMenu(POINT point) {
    const bool streaming = state_ == StreamState::Streaming;
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kMenuOpen, L"Open Lazo");
    AppendMenuW(menu, MF_STRING | (streaming ? 0 : MF_GRAYED), kMenuCopyLink, L"Copy link");
    AppendMenuW(menu, MF_STRING | (state_ == StreamState::NoNetwork ? MF_GRAYED : 0), kMenuPauseResume,
                streaming ? L"Pause streaming" : L"Resume streaming");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuSettings, L"Settings");
    AppendMenuW(menu, MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : 0), kMenuAutostart, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExit, L"Exit Lazo");
    SetMenuDefaultItem(menu, kMenuOpen, FALSE);

    // Required so the menu closes when clicking elsewhere.
    SetForegroundWindow(window_);
    const UINT command = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, point.x, point.y, window_, nullptr);
    DestroyMenu(menu);
    switch (command) {
        case kMenuOpen: ShowWindow(); break;
        case kMenuCopyLink: CopyLink(); break;
        case kMenuPauseResume:
            if (streaming) {
                PauseServer(StreamState::Paused);
            } else {
                StartServer();
            }
            break;
        case kMenuSettings: OpenSettings(); break;
        case kMenuAutostart: ToggleAutostart(); break;
        case kMenuExit: Exit(); break;
    }
    mainWindow_.Refresh();
}

void TrayApp::Notify(const std::wstring& message) {
    NOTIFYICONDATAW data = icon_;
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
    wcscpy_s(data.szInfoTitle, L"Lazo Audio Link");
    wcsncpy_s(data.szInfo, message.c_str(), _TRUNCATE);
    vitool_tray::NotifyIcon(NIM_MODIFY, &data);
}

// --- Streaming ------------------------------------------------------------------

void TrayApp::StartServer() {
    capture_.Stop();
    server_.Stop();
    mdns_.Stop();
    listeners_.clear();
    const auto address = FindLocalAddress();
    lastNetworkCheck_ = GetTickCount64();
    if (!address) {
        state_ = StreamState::NoNetwork;
    } else {
        address_ = *address;
        ServerOptions options;
        options.address = address_;
        options.port = settings_.port;
        options.token = settings_.token;
        options.pcName = pcName_;
        options.touchIcon = touchIcon_;
        // The stable link: the PC answers its own .local name, so a saved
        // link survives a new IP. Without the responder, the IP it is.
        const std::string host = hostLabel_ + ".local";
        if (settings_.stableLink && mdns_.Start(host, address_)) options.hostName = host;
        state_ = server_.Start(options) ? StreamState::Streaming : StreamState::PortBusy;
        if (state_ != StreamState::Streaming) mdns_.Stop();
    }
    UpdateMute();
    UpdateTrayTip();
    UpdateTrayIcon();
    mainWindow_.Refresh();
}

void TrayApp::PauseServer(StreamState reason) {
    capture_.Stop();
    server_.Stop();
    mdns_.Stop();
    listeners_.clear();
    state_ = reason;
    UpdateMute();
    UpdateTrayTip();
    UpdateTrayIcon();
    mainWindow_.Refresh();
}

void TrayApp::AnswerLinkRequests() {
    // One question at a time; requests that arrive meanwhile are asked next.
    if (askingAboutLink_) return;
    askingAboutLink_ = true;
    while (const auto request = server_.PendingLinkRequest()) {
        const std::wstring content = request->device + L" (" + FormatIPv4(request->address) +
                                     L") is asking for Lazo's link to listen.\n\n"
                                     L"Allow it only if it's a device you know.";
        // Its own buttons: the common Yes and No follow the Windows language,
        // and the page tells the user to click Allow.
        const TASKDIALOG_BUTTON buttons[] = {{kAllowButton, L"Allow"}, {kRefuseButton, L"Don't allow"}};
        LinkQuestion question{&server_, request->id};
        TASKDIALOGCONFIG config{sizeof(config)};
        config.hwndParent = mainWindow_.IsVisible() ? mainWindow_.window() : nullptr;
        config.hInstance = instance_;
        config.dwFlags = TDF_CALLBACK_TIMER | TDF_POSITION_RELATIVE_TO_WINDOW;
        config.pszWindowTitle = L"Lazo Audio Link";
        config.pszMainInstruction = L"Allow this device?";
        config.pszContent = content.c_str();
        config.cButtons = static_cast<UINT>(std::size(buttons));
        config.pButtons = buttons;
        config.nDefaultButton = kRefuseButton;
        config.pfCallback = LinkQuestionProc;
        config.lpCallbackData = reinterpret_cast<LONG_PTR>(&question);
        int answer = 0;
        const HRESULT shown = TaskDialogIndirect(&config, &answer, nullptr, nullptr);
        // Without a dialog nobody can answer; the request times out by itself.
        if (exiting_ || FAILED(shown)) break;
        if (!question.expired) server_.AnswerLinkRequest(request->id, answer == kAllowButton);
    }
    askingAboutLink_ = false;
}

void TrayApp::NewLink() {
    if (!listeners_.empty() &&
        MessageBoxW(mainWindow_.IsVisible() ? mainWindow_.window() : window_,
                    L"Devices listening now will stop. To listen again they need the new code, or they can ask for the "
                    L"new link from their page and you allow it here. Make a new link?",
                    L"Lazo Audio Link",
                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    settings_.token = GenerateToken();
    settings_.Save();
    StartServer();
}

void TrayApp::CheckNetworkAndIdle() {
    const ULONGLONG now = GetTickCount64();
    if (state_ == StreamState::Streaming && settings_.idleStopMinutes > 0 && listeners_.empty() &&
        now - server_.LastListening() > static_cast<ULONGLONG>(settings_.idleStopMinutes) * 60'000) {
        PauseServer(StreamState::Idle);
        return;
    }
    if (now - lastNetworkCheck_ < kNetworkCheckMs) return;
    lastNetworkCheck_ = now;
    if (state_ != StreamState::Streaming && state_ != StreamState::NoNetwork) return;
    const auto address = FindLocalAddress();
    // Joined a network, or moved to another one: listen on the new address.
    if ((state_ == StreamState::NoNetwork && address) || (state_ == StreamState::Streaming && (!address || *address != address_))) {
        StartServer();
    }
}

void TrayApp::OnListenersChanged() {
    std::vector<Listener> current = server_.IsRunning() ? server_.Listeners() : std::vector<Listener>{};
    const auto has = [](const std::vector<Listener>& list, uint32_t id) {
        return std::any_of(list.begin(), list.end(), [id](const Listener& listener) { return listener.id == id; });
    };
    if (settings_.notifyConnections) {
        for (const Listener& listener : current) {
            if (!has(listeners_, listener.id)) Notify(listener.device + L" is listening.");
        }
        for (const Listener& listener : listeners_) {
            if (!has(current, listener.id)) Notify(listener.device + L" stopped listening.");
        }
    }
    listeners_ = std::move(current);

    // The output is only recorded while someone listens.
    if (!listeners_.empty() && !capture_.IsRunning()) {
        capture_.Start(
            Source(), [this](const int16_t* stereo, size_t frames) { server_.Broadcast(stereo, frames); },
            [this](uint32_t rate, size_t framesPerPacket) { server_.SetFormat(rate, framesPerPacket); });
    } else if (listeners_.empty() && capture_.IsRunning()) {
        capture_.Stop();
    }
    UpdateMute();
    UpdateTrayTip();
    UpdateTrayIcon();
    SetTimer(window_, kTickTimer, capture_.IsRunning() ? kTickMs : kIdleTickMs, nullptr);
    mainWindow_.Refresh();
}

CaptureSource TrayApp::Source() const {
    CaptureSource source;
    source.outputId = settings_.outputId;
    if (AppCaptureSupported()) {
        source.appExe = settings_.appExe;
        source.appName = settings_.appName;
    }
    return source;
}

// The PC's speakers are muted while a device listens, if asked, and given
// back exactly as they were. Windows keeps sending the sound to the
// loopback when the output is muted. With one application, its sound is
// muted on the default output, where applications usually play.
void TrayApp::UpdateMute() {
    std::wstring wanted;
    if (settings_.muteSpeakers && capture_.IsRunning()) {
        wanted = Source().appExe.empty() ? capture_.DeviceId() : DefaultOutputId();
    }
    if (wanted == settings_.mutedOutputId) return;
    if (!wanted.empty() && IsOutputMuted(wanted)) return;  // muted by the user: leave it alone
    RestoreMute();
    if (!wanted.empty() && SetOutputMuted(wanted, true)) {
        settings_.mutedOutputId = wanted;
        settings_.Save();
    }
}

void TrayApp::RestoreMute() {
    if (settings_.mutedOutputId.empty()) return;
    SetOutputMuted(settings_.mutedOutputId, false);
    settings_.mutedOutputId.clear();
    settings_.Save();
}

ViewState TrayApp::View() const {
    ViewState view;
    view.state = state_;
    if (state_ == StreamState::Streaming) {
        view.url = server_.Url();
        view.address = server_.Address();
        view.listeners = server_.Listeners();
    }
    view.output = capture_.DeviceName();
    view.appSource = !Source().appExe.empty();
    if (view.output.empty() && view.appSource) {
        // The application is closed, or nobody listens yet.
        view.output = settings_.appName.empty() ? settings_.appExe : settings_.appName;
        if (capture_.IsRunning()) view.output += L" (not open)";
    } else if (view.output.empty()) {
        // Not recording right now: show what will be recorded, looked up
        // every few seconds rather than on every repaint.
        const ULONGLONG now = GetTickCount64();
        if (now - idleOutputAt_ > 3000 || idleOutputAt_ == 0) {
            idleOutputAt_ = now;
            std::wstring name = settings_.outputId.empty() ? std::wstring() : OutputName(settings_.outputId);
            if (name.empty()) {
                const std::wstring id = DefaultOutputId();
                if (!id.empty()) name = OutputName(id);
            }
            idleOutputName_ = name;
        }
        view.output = idleOutputName_;
    }
    view.level = capture_.Level();
    view.speakersMuted = !settings_.mutedOutputId.empty();
    view.port = settings_.port;
    view.idleMinutes = settings_.idleStopMinutes;
    return view;
}

// --- Window and commands ---------------------------------------------------------

void TrayApp::ShowWindow() { mainWindow_.Show(); }

void TrayApp::OnWindowClosed() {
    if (closeHintShown_) return;
    closeHintShown_ = true;
    Notify(state_ == StreamState::Streaming ? L"Lazo keeps streaming from the notification area. Exit it from the icon's menu."
                                            : L"Lazo is still in the notification area. Exit it from the icon's menu.");
}

void TrayApp::CopyLink() {
    if (state_ != StreamState::Streaming) return;
    if (!CopyToClipboard(window_, server_.Url())) Notify(L"Couldn't access the clipboard. Try again.");
}

void TrayApp::OpenSettings() {
    ShowSettingsDialog(
        instance_, mainWindow_.IsVisible() ? mainWindow_.window() : nullptr, settings_, EnumerateOutputs(),
        AppCaptureSupported() ? EnumerateAudioApps() : std::vector<AudioApp>{}, AppCaptureSupported(),
        [this](const Settings& settings, bool autostart, std::wstring& error) { return ApplySettings(settings, autostart, error); });
    mainWindow_.Refresh();
}

bool TrayApp::ApplySettings(const Settings& settings, bool autostart, std::wstring& error) {
    if (!IsValidPort(settings.port)) {
        error = L"Choose a port from 1024 to 65535.";
        return false;
    }
    if (autostart != IsAutostartEnabled() && !SetAutostartEnabled(autostart, ExecutablePath().wstring())) {
        error = L"Could not change Start with Windows.";
        return false;
    }
    const bool portChanged = settings.port != settings_.port || settings.stableLink != settings_.stableLink;
    const bool outputChanged = settings.outputId != settings_.outputId || settings.appExe != settings_.appExe;
    // Only the choices made in the dialog; the link and the mute record stay.
    settings_.port = settings.port;
    settings_.stableLink = settings.stableLink;
    settings_.outputId = settings.outputId;
    settings_.appExe = settings.appExe;
    settings_.appName = settings.appName;
    settings_.idleStopMinutes = settings.idleStopMinutes;
    settings_.muteSpeakers = settings.muteSpeakers;
    settings_.notifyConnections = settings.notifyConnections;
    idleOutputAt_ = 0;
    if (!settings_.Save()) {
        error = L"Could not save the settings.";
        return false;
    }
    if (portChanged && state_ != StreamState::Paused && state_ != StreamState::Idle) {
        StartServer();
    } else if (outputChanged && capture_.IsRunning()) {
        RestoreMute();
        capture_.Stop();
        OnListenersChanged();
    }
    UpdateMute();
    return true;
}

void TrayApp::ToggleAutostart() {
    if (!SetAutostartEnabled(!IsAutostartEnabled(), ExecutablePath().wstring())) Notify(L"Could not change Start with Windows.");
}

void TrayApp::Exit() {
    if (exiting_) return;
    exiting_ = true;
    KillTimer(window_, kTickTimer);
    capture_.Stop();
    server_.Stop();
    mdns_.Stop();
    RestoreMute();
    mainWindow_.Destroy();
    vitool_tray::NotifyIcon(NIM_DELETE, &icon_);
    if (idleIcon_) DestroyIcon(idleIcon_);
    if (liveIcon_) DestroyIcon(liveIcon_);
    idleIcon_ = liveIcon_ = nullptr;
    DestroyWindow(window_);
}

// --- Window procedure ----------------------------------------------------------

LRESULT CALLBACK TrayApp::WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* app = static_cast<TrayApp*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        app->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    auto* app = reinterpret_cast<TrayApp*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    return app ? app->HandleMessage(message, wParam, lParam) : DefWindowProcW(window, message, wParam, lParam);
}

LRESULT TrayApp::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam) {
    if (vitool_tray::HandleMessage(message, wParam)) return 0;
    if (message == taskbarCreatedMessage_ && taskbarCreatedMessage_ != 0) {
        AddTrayIcon();  // Explorer restarted.
        return 0;
    }
    switch (message) {
        case WM_APP_TRAY:
            switch (LOWORD(lParam)) {
                case NIN_SELECT:
                case NIN_KEYSELECT:
                case NIN_BALLOONUSERCLICK:
                    ShowWindow();
                    break;
                case WM_CONTEXTMENU:
                    ShowTrayMenu({GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
                    break;
            }
            return 0;
        case WM_APP_SERVER:
            if (exiting_) return 0;
            if (static_cast<ServerEvent>(wParam) == ServerEvent::LinkRequested) {
                AnswerLinkRequests();
            } else {
                OnListenersChanged();
            }
            return 0;
        case WM_APP_SHOW_WINDOW:
            ShowWindow();
            return 0;
        case WM_TIMER:
            if (wParam == kTickTimer && !exiting_) {
                CheckNetworkAndIdle();
                UpdateMute();
                UpdateTrayTip();
            }
            return 0;
        case WM_CLOSE:  // Sent by the installer before upgrading or uninstalling.
        case WM_ENDSESSION:
            if (message == WM_CLOSE || wParam) Exit();
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window_, message, wParam, lParam);
}

}  // namespace lazo
