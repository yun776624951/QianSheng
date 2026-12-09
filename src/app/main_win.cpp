// Win32 entry point: window, Direct3D 11, Dear ImGui, tray icon, message loop.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <shellapi.h>
#include <cstdio>
#include <string>
#include "../../third_party/imgui/imgui.h"
#include "../../third_party/imgui/imgui_impl_dx11.h"
#include "../../third_party/imgui/imgui_impl_win32.h"
#include "app.h"
#include "applog.h"
#include "crashdump.h"
#include "hotkeys.h"
#include "platform.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

constexpr wchar_t kClassName[] = L"QianShengVoiceChangerWnd";
constexpr UINT kWmTray = WM_APP + 2;
constexpr UINT kTrayId = 1;

ID3D11Device* gDevice = nullptr;
ID3D11DeviceContext* gContext = nullptr;
IDXGISwapChain* gSwap = nullptr;
ID3D11RenderTargetView* gRtv = nullptr;
bool gOccluded = false;
UINT gResizeW = 0, gResizeH = 0;
qs::App* gApp = nullptr;
NOTIFYICONDATAW gNid = {};
bool gQuit = false;
bool gVisible = true;

void createRtv() {
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(gSwap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) && back) {
        gDevice->CreateRenderTargetView(back, nullptr, &gRtv);
        back->Release();
    }
}

void cleanupRtv() {
    if (gRtv) { gRtv->Release(); gRtv = nullptr; }
}

bool createDevice(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 3, D3D11_SDK_VERSION, &sd, &gSwap, &gDevice, &got, &gContext);
    if (hr == DXGI_ERROR_UNSUPPORTED || FAILED(hr))  // no usable GPU (VMs, remote desktop): software rasteriser
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 3, D3D11_SDK_VERSION, &sd, &gSwap, &gDevice, &got, &gContext);
    if (FAILED(hr)) return false;
    createRtv();
    return true;
}

void cleanupDevice() {
    cleanupRtv();
    if (gSwap) { gSwap->Release(); gSwap = nullptr; }
    if (gContext) { gContext->Release(); gContext = nullptr; }
    if (gDevice) { gDevice->Release(); gDevice = nullptr; }
}

void addTrayIcon(HWND hwnd) {
    gNid = {};
    gNid.cbSize = sizeof(gNid);
    gNid.hWnd = hwnd;
    gNid.uID = kTrayId;
    gNid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    gNid.uCallbackMessage = kWmTray;
    gNid.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    if (!gNid.hIcon) gNid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpynW(gNid.szTip, qs::gZh ? L"千声 实时变声器" : L"QianSheng voice changer", 127);
    Shell_NotifyIconW(NIM_ADD, &gNid);
}

void showMainWindow(HWND hwnd) {
    ShowWindow(hwnd, SW_SHOW);
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    SetForegroundWindow(hwnd);
    gVisible = true;
}

void hideToTray(HWND hwnd) {
    ShowWindow(hwnd, SW_HIDE);
    gVisible = false;
    if (gApp && !gApp->trayHintShown()) {
        gNid.uFlags = NIF_INFO;
        lstrcpynW(gNid.szInfoTitle, qs::gZh ? L"千声仍在后台运行" : L"QianSheng is still running", 63);
        lstrcpynW(gNid.szInfo, qs::gZh ? L"变声继续生效。双击托盘图标打开，右键可退出。" : L"Voice changing continues. Double-click the tray icon to open; right-click to exit.", 255);
        Shell_NotifyIconW(NIM_MODIFY, &gNid);
        gNid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        gApp->markTrayHintShown();
    }
}

void showTrayMenu(HWND hwnd) {
    HMENU m = CreatePopupMenu();
    const bool zh = qs::gZh;
    AppendMenuW(m, MF_STRING, qs::kTrayShow, zh ? L"打开主界面" : L"Open");
    AppendMenuW(m, MF_STRING | (gApp && gApp->voiceOn() ? MF_CHECKED : 0), qs::kTrayToggleVoice, zh ? L"变声" : L"Voice changer");
    AppendMenuW(m, MF_STRING | (gApp && gApp->muted() ? MF_CHECKED : 0), qs::kTrayToggleMute, zh ? L"静音" : L"Mute");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, qs::kTrayExit, zh ? L"退出" : L"Exit");
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    const int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(m);
    if (cmd == qs::kTrayShow) showMainWindow(hwnd);
    else if (cmd == qs::kTrayExit) { gQuit = true; PostQuitMessage(0); }
    else if (cmd && gApp) gApp->onTrayCommand(cmd);
}

LRESULT WINAPI wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam)) return true;
    switch (msg) {
        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED) return 0;
            gResizeW = (UINT)LOWORD(lParam);
            gResizeH = (UINT)HIWORD(lParam);
            if (gApp) gApp->onResize((int)gResizeW, (int)gResizeH);
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = (MINMAXINFO*)lParam;
            const float scale = hwnd ? ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd) : 1.0f;
            mmi->ptMinTrackSize.x = (LONG)(900.0f * scale);
            mmi->ptMinTrackSize.y = (LONG)(600.0f * scale);
            return 0;
        }
        case WM_DPICHANGED: {
            const float newDpi = (float)HIWORD(wParam) / 96.0f;
            if (gApp) gApp->onDpiChanged(newDpi);
            if (lParam) {
                const RECT* r = reinterpret_cast<const RECT*>(lParam);
                SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;  // no ALT application menu
            break;
        case WM_CLOSE:
            if (gApp && gApp->closeToTray() && !gQuit) { hideToTray(hwnd); return 0; }
            gQuit = true;
            PostQuitMessage(0);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        case qs::kWmHotkey:
            if (gApp) gApp->onHotkey((int)wParam);
            return 0;
        case kWmTray:
            if (LOWORD(lParam) == WM_LBUTTONDBLCLK || LOWORD(lParam) == WM_LBUTTONUP) showMainWindow(hwnd);
            else if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) showTrayMenu(hwnd);
            return 0;
        case WM_APP + 3:  // another instance asked us to show up
            showMainWindow(hwnd);
            return 0;
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Loads a Chinese-capable system font; returns false if none was found.
bool loadFonts(float sizePx) {
    ImGuiIO& io = ImGui::GetIO();
    wchar_t winDir[MAX_PATH];
    GetWindowsDirectoryW(winDir, MAX_PATH);
    const std::string fonts = qs::wideToUtf8(winDir) + "\\Fonts\\";
    struct F { const char* file; int index; };
    const F candidates[] = {{"msyh.ttc", 0}, {"msyh.ttf", 0}, {"msyhl.ttc", 0}, {"Deng.ttf", 0}, {"simhei.ttf", 0}, {"simsun.ttc", 0}};
    bool cjk = false;
    for (const F& c : candidates) {
        const std::string path = fonts + c.file;
        if (!qs::fileExists(path)) continue;
        ImFontConfig cfg;
        cfg.FontNo = (ImU32)c.index;
        cfg.OversampleH = 2;
        if (io.Fonts->AddFontFromFileTTF(path.c_str(), sizePx, &cfg)) { cjk = true; break; }
    }
    if (!cjk) {
        ImFontConfig cfg;
        cfg.SizePixels = sizePx;
        io.Fonts->AddFontDefault(&cfg);
    }
    // Symbols (▶ ■ ★ ✓ ⚠ ...) from Segoe UI Symbol as a fallback.
    const std::string sym = fonts + "seguisym.ttf";
    if (qs::fileExists(sym)) {
        ImFontConfig cfg;
        cfg.MergeMode = true;
        io.Fonts->AddFontFromFileTTF(sym.c_str(), sizePx, &cfg);
    }
    return cjk;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int) {
    // DLLs loaded at run time come from System32 only, never from the exe's folder (portable
    // copies often sit in Downloads next to anything a browser saved). Static imports are
    // covered by the /DEPENDENTLOADFLAG link option.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    // Single instance: bring the running copy to the front instead.
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\QianShengVoiceChangerSingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(kClassName, nullptr);
        if (other) PostMessageW(other, WM_APP + 3, 0, 0);
        return 0;
    }
    const bool startMinimized = cmdLine && wcsstr(cmdLine, L"--minimized") != nullptr;

    ImGui_ImplWin32_EnableDpiAwareness();
    const float dpi = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));

    // Diagnostics before anything else can fail. configDirectory() probes the disk once and caches
    // the result here, so the crash handler is never the first caller.
    const std::string base = qs::configDirectory();
    const std::string logDir = qs::logDirectory(base.c_str());
    if (!logDir.empty()) qs::logStart(logDir.c_str(), qs::kAppVersion);
    if (!qs::installCrashHandler(qs::joinPath(base, "crashes"))) qs::logLine(qs::LogLevel::Warn, "app", "crash handler not installed");
    {
        char line[1024];
        std::snprintf(line, sizeof line, "start version=%s minimized=%d dpi=%.2f base=%s logs=%s", qs::kAppVersion, (int)startMinimized, dpi,
                      base.c_str(), logDir.c_str());
        qs::logLine(qs::LogLevel::Info, "app", line);
    }

    WNDCLASSEXW wc = {sizeof(wc)};
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(1));
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    static qs::App app;
    gApp = &app;
    // Settings are read once, before the window exists (size + language); App::init reuses them,
    // so a recovered/reset settings file is still reported in the UI.
    app.loadSettingsOnce();
    qs::gZh = app.s.language != "en";
    const int w = (int)((app.s.windowW > 0 ? app.s.windowW : 1180) * dpi);
    const int h = (int)((app.s.windowH > 0 ? app.s.windowH : 760) * dpi);
    HWND hwnd = CreateWindowExW(0, kClassName, qs::gZh ? L"千声 · 实时变声器" : L"QianSheng · real-time voice changer", WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, w, h, nullptr, nullptr, hInst, nullptr);
    if (!createDevice(hwnd)) {
        cleanupDevice();
        MessageBoxW(nullptr, L"无法初始化 Direct3D 11。\nDirect3D 11 is required.", L"QianSheng", MB_ICONERROR);
        qs::logLine(qs::LogLevel::Error, "app", "exit: Direct3D 11 could not be initialized");
        qs::logStop();
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // nothing to persist from ImGui itself
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    const bool cjk = loadFonts(17.0f);
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(gDevice, gContext);

    app.init(hwnd, dpi, cjk);
    addTrayIcon(hwnd);
    if (startMinimized) gVisible = false;
    else { ShowWindow(hwnd, SW_SHOWDEFAULT); UpdateWindow(hwnd); }

    LARGE_INTEGER freq, t0;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    auto nowSec = [&]() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return (double)(t.QuadPart - t0.QuadPart) / (double)freq.QuadPart; };

    bool exiting = false;
    for (;;) {
        while (!gQuit) {
            // Sleep until a message arrives or the next frame is due. Hidden/minimised: 10 Hz housekeeping only.
            const bool minimized = IsIconic(hwnd) || !gVisible;
            const bool focused = GetForegroundWindow() == hwnd;
            // Wake immediately on input; cap idle refresh at ~60 Hz (focused) / ~30 Hz (unfocused)
            // instead of burning 144-240 FPS on high-refresh gaming monitors.
            DWORD waitMs = minimized ? 100 : (app.wantsFastRedraw() ? 0 : (focused ? 16 : 33));
            if (waitMs) MsgWaitForMultipleObjects(0, nullptr, FALSE, waitMs, QS_ALLINPUT);
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                if (msg.message == WM_QUIT) gQuit = true;
            }
            if (gQuit) break;
            app.tick(nowSec());
            if (minimized) continue;
            if (gOccluded && gSwap->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED) { Sleep(10); continue; }
            gOccluded = false;
            if (gResizeW && gResizeH) {
                cleanupRtv();
                gSwap->ResizeBuffers(0, gResizeW, gResizeH, DXGI_FORMAT_UNKNOWN, 0);
                gResizeW = gResizeH = 0;
                createRtv();
            }
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            app.frame();
            ImGui::Render();
            const float clear[4] = {0.078f, 0.082f, 0.098f, 1.0f};
            gContext->OMSetRenderTargets(1, &gRtv, nullptr);
            gContext->ClearRenderTargetView(gRtv, clear);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            const HRESULT hr = gSwap->Present(1, 0);
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                ImGui_ImplDX11_Shutdown();
                cleanupDevice();
                if (createDevice(hwnd)) {
                    ImGui_ImplDX11_Init(gDevice, gContext);
                } else {
                    gQuit = true;
                }
                continue;
            }
            gOccluded = hr == DXGI_STATUS_OCCLUDED;
        }
        if (app.shutdown()) {
            exiting = true;
            break;
        }
        gQuit = false;
        showMainWindow(hwnd);
        for (;;) {
            const int choice = MessageBoxW(
                hwnd,
                qs::gZh ? L"设置保存失败，本次修改仍在内存中。\n请检查配置文件夹权限和磁盘空间。\n\n选择“重试”保留程序并重试；选择“取消”放弃未保存修改并退出。"
                        : L"Settings could not be saved; changes are still in memory.\nCheck the settings folder permissions and disk space.\n\nChoose Retry to keep QianSheng open, or Cancel to exit without saving.",
                qs::gZh ? L"无法保存设置" : L"Could not save settings",
                MB_RETRYCANCEL | MB_ICONERROR);
            if (choice == IDCANCEL) {
                app.shutdown(false);
                exiting = true;
                break;
            }
            if (app.saveNow()) break;
            qs::logLine(qs::LogLevel::Warn, "settings", "save retry failed");
        }
        if (exiting) break;
    }

    Shell_NotifyIconW(NIM_DELETE, &gNid);
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    cleanupDevice();
    DestroyWindow(hwnd);
    UnregisterClassW(kClassName, hInst);
    if (mutex) { ReleaseMutex(mutex); CloseHandle(mutex); }
    qs::logLine(qs::LogLevel::Info, "app", "exit");
    qs::logStop();
    return 0;
}
