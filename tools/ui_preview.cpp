// Renders the real App UI with GLFW/OpenGL (Linux, Xvfb) and saves screenshots of
// every page. Used to verify layout, fonts and ImGui stack correctness off-Windows.
// usage: ui_preview <outdir> <speech48k.wav> [lang zh|en] [first-run 0|1]
#include <GLFW/glfw3.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include "../src/app/app.h"
#include "../third_party/imgui/imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "wav_io.h"

static void shot(const std::string& path, int w, int h) {
    std::vector<unsigned char> px((size_t)w * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    FILE* f = std::fopen(path.c_str(), "wb");
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; --y)
        for (int x = 0; x < w; ++x) std::fwrite(&px[((size_t)y * w + x) * 4], 1, 3, f);
    std::fclose(f);
}

int main(int argc, char** argv) {
    if (argc < 3) return 1;
    const std::string out = argv[1];
    const bool en = argc > 3 && !std::strcmp(argv[3], "en");
    const bool firstRun = argc > 4 && std::atoi(argv[4]);
    if (!glfwInit()) { std::fprintf(stderr, "glfw init failed\n"); return 1; }
    const int W = 1180, H = 780;
    GLFWwindow* win = glfwCreateWindow(W, H, "preview", nullptr, nullptr);
    if (!win) { std::fprintf(stderr, "no window\n"); return 1; }
    glfwMakeContextCurrent(win);
    glfwSwapInterval(0);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImFontConfig cfg;
    cfg.FontNo = 2;  // Noto Sans CJK SC
    io.Fonts->AddFontFromFileTTF("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 17.0f, &cfg);
    ImFontConfig sym;
    sym.MergeMode = true;
    io.Fonts->AddFontFromFileTTF("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 17.0f, &sym);
    ImGui_ImplGlfw_InitForOpenGL(win, true);
    ImGui_ImplOpenGL3_Init("#version 130");

    static qs::App app;
    app.init(nullptr, 1.0f, true);
    if (en) { qs::gZh = false; app.s.language = "en"; }
    wav::Audio a;
    if (wav::read(argv[2], a)) {
        std::vector<float> x(a.frames());
        for (size_t i = 0; i < x.size(); ++i) x[i] = a.data[i * (size_t)a.channels];
        app.audio.setTestInput(x);
    }
    if (!firstRun) app.setWizard(false);
    if (std::getenv("QS_NOAUDIO")) app.audio.stop();

    auto t0 = std::chrono::steady_clock::now();
    auto now = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    auto render = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            glfwPollEvents();
            app.tick(now());
            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplGlfw_NewFrame();
            ImGui::NewFrame();
            app.frame();
            ImGui::Render();
            int fw, fh;
            glfwGetFramebufferSize(win, &fw, &fh);
            glViewport(0, 0, fw, fh);
            glClearColor(0.078f, 0.082f, 0.098f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            glfwSwapBuffers(win);
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }
    };
    const char* names[] = {"voice", "ai", "effects", "noise", "soundboard", "devices", "hotkeys", "settings"};
    if (firstRun) {
        for (int st = 0; st < 5; ++st) {
            app.debugWizardStep(st);
            render(30);
            shot(out + "/wizard" + std::to_string(st) + ".ppm", W, H);
        }
        app.setWizard(false);
        render(10);
        app.debugCalibrate();
        render(240);
        shot(out + "/calib_running.ppm", W, H);
        for (int i = 0; i < 2000 && app.debugCalibrating(); ++i) render(1);
        render(20);
        shot(out + "/calib_done.ppm", W, H);
        std::printf("calibrated f0=%.1f (%.1f-%.1f)\n", app.s.userF0, app.s.userF0Low, app.s.userF0High);
        app.debugCloseCalibration();
    }
    render(150);  // ~2.5 s of speech for meters and the pitch graph
    for (int t = 0; t < qs::kTabCount; ++t) {
        app.requestTab(t);
        render(t == 0 ? 120 : 30);
        shot(out + "/" + names[t] + ".ppm", W, H);
    }
    if (std::getenv("QS_CAL")) {
        app.requestTab(0);
        render(10);
        app.debugCalibrate();
        for (int i = 0; i < 3000 && app.debugCalibrating(); ++i) render(1);
        render(20);
        shot(out + "/calib_new.ppm", W, H);
        std::printf("calibrated f0=%.1f (%.1f-%.1f)\n", app.s.userF0, app.s.userF0Low, app.s.userF0High);
        app.debugCloseCalibration();
        render(60);
        shot(out + "/voice_after_cal.ppm", W, H);
    }
    if (std::getenv("QS_DIAG")) {
        app.requestTab(qs::kTabSettings);
        render(10);
        app.debugDiagnostics();
        render(60);
        shot(out + "/diag_running.ppm", W, H);
        for (int i = 0; i < 3000 && app.debugDiagRunning(); ++i) render(1);
        render(30);
        shot(out + "/diag_done.ppm", W, H);
        std::printf("diag: %s\n", app.debugDiag().summary.c_str());
    }
    int exitCode = 0;
    if (!app.shutdown()) {
        app.shutdown(false);
        std::fprintf(stderr, "settings save failed; stopped preview resources without retrying\n");
        exitCode = 2;
    }
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();
    glfwDestroyWindow(win);
    glfwTerminate();
    std::printf("ok\n");
    return exitCode;
}
