// Offscreen screenshots of the QianSheng UI on Windows (D3D11, no window, no audio devices, no
// hotkeys: App::initPreview instead of App::init).
//   qs_ui_shot.exe <out-dir> [zh|en] [tab[:height] ...]
// tabs: voice ai effects noise soundboard devices hotkeys settings savefail (default: all; ai is 1600 px tall).
// Writes <out-dir>\<tab>.png. Build: cmake --build <dir> --target qs_ui_shot
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>
#include "../src/app/app.h"
#include "../src/app/platform.h"
#include "../third_party/imgui/imgui.h"
#include "../third_party/imgui/imgui_impl_dx11.h"

namespace {

bool loadFonts(float sizePx) {  // same choice as main_win.cpp
    ImGuiIO& io = ImGui::GetIO();
    wchar_t winDir[MAX_PATH];
    GetWindowsDirectoryW(winDir, MAX_PATH);
    const std::string fonts = qs::wideToUtf8(winDir) + "\\Fonts\\";
    const char* candidates[] = {"msyh.ttc", "msyh.ttf", "msyhl.ttc", "Deng.ttf", "simhei.ttf", "simsun.ttc"};
    bool cjk = false;
    for (const char* c : candidates) {
        const std::string path = fonts + c;
        if (!qs::fileExists(path)) continue;
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        if (io.Fonts->AddFontFromFileTTF(path.c_str(), sizePx, &cfg)) { cjk = true; break; }
    }
    if (!cjk) {
        ImFontConfig cfg;
        cfg.SizePixels = sizePx;
        io.Fonts->AddFontDefault(&cfg);
    }
    const std::string sym = fonts + "seguisym.ttf";
    if (qs::fileExists(sym)) {
        ImFontConfig cfg;
        cfg.MergeMode = true;
        io.Fonts->AddFontFromFileTTF(sym.c_str(), sizePx, &cfg);
    }
    return cjk;
}

bool savePng(const std::wstring& path, std::vector<unsigned char>& bgra, int w, int h) {
    IWICImagingFactory* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    IWICStream* s = nullptr;
    IWICBitmapEncoder* e = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    IPropertyBag2* props = nullptr;
    bool ok = SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &e)) && SUCCEEDED(e->Initialize(s, WICBitmapEncoderNoCache)) &&
              SUCCEEDED(e->CreateNewFrame(&fr, &props)) && SUCCEEDED(fr->Initialize(props)) && SUCCEEDED(fr->SetSize((UINT)w, (UINT)h));
    if (ok) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        ok = SUCCEEDED(fr->SetPixelFormat(&fmt)) && IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA) &&
             SUCCEEDED(fr->WritePixels((UINT)h, (UINT)w * 4, (UINT)bgra.size(), bgra.data())) && SUCCEEDED(fr->Commit()) && SUCCEEDED(e->Commit());
    }
    if (props) props->Release();
    if (fr) fr->Release();
    if (e) e->Release();
    if (s) s->Release();
    f->Release();
    return ok;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const std::wstring outDir = argc > 1 ? argv[1] : L".";
    const bool en = argc > 2 && std::wstring(argv[2]) == L"en";
    struct Shot { std::string name; int tab; int h; };
    static const char* const kNames[qs::kTabCount] = {"voice", "ai", "effects", "noise", "soundboard", "devices", "hotkeys", "settings"};
    std::vector<Shot> shots;
    for (int i = 3; i < argc; ++i) {
        std::string a = qs::wideToUtf8(argv[i]);
        int h = 0;
        const size_t c = a.find(':');
        if (c != std::string::npos) { h = std::atoi(a.c_str() + c + 1); a.resize(c); }
        for (int t = 0; t < qs::kTabCount; ++t)
            if (a == kNames[t]) shots.push_back({a, t, h});
        if (a == "savefail") shots.push_back({a, qs::kTabSettings, h});
    }
    if (shots.empty())
        for (int t = 0; t < qs::kTabCount; ++t) shots.push_back({kNames[t], t, t == qs::kTabAi ? 1600 : 0});
    const int W = 1180, Hdef = 780, Hmax = 2400;

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx)) &&
        FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx))) {
        std::fprintf(stderr, "no D3D11 device\n");
        return 1;
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W;
    td.Height = Hmax;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* rt = nullptr;
    ID3D11Texture2D* staging = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    dev->CreateTexture2D(&td, nullptr, &rt);
    dev->CreateRenderTargetView(rt, nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &staging);

    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    const bool cjk = loadFonts(18.0f);
    ImGui_ImplDX11_Init(dev, ctx);

    static qs::App app;  // static: destroyed after main returns, like the real app object
    app.initPreview(1.0f, cjk);
    if (en) {
        qs::gZh = false;
        app.s.language = "en";
    }
    const auto t0 = std::chrono::steady_clock::now();
    auto now = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    auto render = [&](int frames, int h) {
        for (int i = 0; i < frames; ++i) {
            app.tick(now());
            io.DisplaySize = ImVec2((float)W, (float)h);
            io.DeltaTime = 1.0f / 60.0f;
            ImGui_ImplDX11_NewFrame();
            ImGui::NewFrame();
            app.frame();
            ImGui::Render();
            D3D11_VIEWPORT vp = {0, 0, (float)W, (float)h, 0, 1};
            ctx->RSSetViewports(1, &vp);
            const float clear[4] = {0.078f, 0.082f, 0.098f, 1.0f};
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            ctx->ClearRenderTargetView(rtv, clear);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    };
    int failures = 0;
    for (const Shot& s : shots) {
        const int h = s.h > 0 ? std::min(s.h, Hmax) : Hdef;
        app.requestTab(s.tab);
        if (s.name == "savefail") app.debugSaveFailure();
        render(s.tab == qs::kTabAi ? 300 : 30, h);  // the AI page runs an environment check first
        ctx->CopyResource(staging, rt);
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) { ++failures; continue; }
        std::vector<unsigned char> px((size_t)W * h * 4);
        for (int y = 0; y < h; ++y) {
            const unsigned char* row = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
            for (int x = 0; x < W; ++x) {
                unsigned char* d = &px[((size_t)y * W + x) * 4];
                d[0] = row[x * 4 + 0];
                d[1] = row[x * 4 + 1];
                d[2] = row[x * 4 + 2];
                d[3] = 255;
            }
        }
        ctx->Unmap(staging, 0);
        const std::wstring path = outDir + L"\\" + qs::utf8ToWide(s.name) + L".png";
        if (savePng(path, px, W, h)) std::printf("wrote %s\n", qs::wideToUtf8(path).c_str());
        else { std::printf("FAILED %s\n", qs::wideToUtf8(path).c_str()); ++failures; }
    }
    int exitCode = failures ? 1 : 0;
    if (!app.shutdown()) {
        app.shutdown(false);
        std::fprintf(stderr, "settings save failed; stopped preview resources without retrying\n");
        exitCode = 1;
    }
    ImGui_ImplDX11_Shutdown();
    ImGui::DestroyContext();
    staging->Release();
    rtv->Release();
    rt->Release();
    ctx->Release();
    dev->Release();
    CoUninitialize();
    return exitCode;
}
