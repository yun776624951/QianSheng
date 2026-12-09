// Link chain bar: microphone -> voice -> virtual cable -> listeners ("who is listening to your
// changed voice"). The rules live in link_status.h; this file only feeds them the current app
// state and draws the result: the bar under the top bar, the one-time listener tips and the
// self check on the Devices page.
#include "applog.h"
#include "app.h"
#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>
#include "../../third_party/imgui/imgui.h"
#include "link_status.h"

namespace qs {

namespace {

// Same palette as app.cpp / ai_page.cpp (every translation unit keeps its own copy).
const ImVec4 kWarn(0.961f, 0.620f, 0.043f, 1.0f);
const ImVec4 kOk(0.133f, 0.773f, 0.369f, 1.0f);
const ImVec4 kDim(0.56f, 0.57f, 0.63f, 1.0f);

std::string fmt(const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

// One log line, printf-style. Never called from the audio callback (it does file IO).
void logf(LogLevel level, const char* tag, const char* f, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    logLine(level, tag, b);
}

const ImVec4& levelColor(LinkLevel level) {
    return level == LinkLevel::Ok ? kOk : (level == LinkLevel::Warn ? kWarn : kDim);
}

const char* levelMark(LinkLevel level) {
    return level == LinkLevel::Ok ? "✓" : (level == LinkLevel::Warn ? "⚠" : "—");
}

// Node names in display order: microphone, voice, cable, listeners.
const char* nodeName(int node) {
    switch (node) {
        case 0: return TR("麦克风", "Microphone");
        case 1: return TR("变声", "Voice");
        case 2: return TR("虚拟声卡", "Virtual cable");
        default: return TR("正在听", "Listening");
    }
}

// What a listening program is called in the UI: its exe, or its display name when unknown.
std::vector<std::string> listenerNames(const LinkSnapshot& snap) {
    std::vector<std::string> names;
    for (const auto& l : snap.listeners) names.push_back(l.exe.empty() ? l.display : l.exe);
    return names;
}

std::string joinApps(const std::vector<std::string>& apps) {
    std::string out;
    for (size_t i = 0; i < apps.size(); ++i) {
        if (i) out += TR("、", ", ");
        out += apps[i];
    }
    return out;
}

// Short text of one node in the bar, picked by the reason code from link_status.h.
std::string nodeLabel(int node, const LinkNodeStatus& st, const std::vector<std::string>& apps) {
    const std::string reason = st.reason;
    switch (node) {
        case 0:
            if (reason == "ok") return TR("麦克风 ✓", "Microphone ✓");
            if (reason == "not_running") return TR("麦克风 —", "Microphone —");
            if (reason == "no_input") return TR("麦克风 ⚠ 未选择", "Microphone ⚠ not selected");
            if (reason == "loopback") return TR("麦克风 ⚠ 会形成回路", "Microphone ⚠ feedback loop");
            return TR("麦克风 ⚠ 没有声音", "Microphone ⚠ no sound");
        case 1:
            if (reason == "ok") return TR("变声 ✓", "Voice ✓");
            if (reason == "off") return TR("变声 ⚠ 未开启", "Voice ⚠ off");
            if (reason == "muted") return TR("变声 ⚠ 已静音", "Voice ⚠ muted");
            return TR("变声 ⚠ 等待按键", "Voice ⚠ waiting for key");
        case 2:
            if (reason == "ok") return TR("虚拟声卡 ✓", "Virtual cable ✓");
            if (reason == "not_running") return TR("虚拟声卡 —", "Virtual cable —");
            if (reason == "no_output") return TR("虚拟声卡 ⚠ 未选择", "Virtual cable ⚠ not selected");
            return TR("虚拟声卡 ⚠ 不是虚拟声卡", "Virtual cable ⚠ not a virtual cable");
        default:
            if (reason == "ok") return fmt(TR("正在听：%s", "Listening: %s"), joinApps(apps).c_str());
            if (reason == "none") return TR("正在听 ⚠ 还没有程序在听", "Listening ⚠ nothing is listening yet");
            if (reason == "no_endpoint") return TR("正在听 ⚠ 找不到接收端", "Listening ⚠ no receiving end found");
            if (reason == "unknown") return TR("正在听 …", "Listening ...");
            return TR("正在听 —", "Listening —");
    }
}

// One sentence about the node plus the action that fixes it (no second line = nothing to do).
std::string nodeDetail(int node, const LinkNodeStatus& st, const std::vector<std::string>& apps) {
    const std::string reason = st.reason;
    const std::string fixRestart = TR("请在「设备」页点「重启音频」。", "Press \"Restart audio\" on the Devices page.");
    switch (node) {
        case 0:
            if (reason == "ok") return TR("麦克风正在拾音。", "The microphone is picking up sound.");
            if (reason == "not_running") return std::string(TR("音频没有启动，无法判断麦克风。", "Audio is not running, so the microphone cannot be judged.")) + "\n" + fixRestart;
            if (reason == "no_input")
                return std::string(TR("还没有选中麦克风。", "No microphone is selected.")) + "\n" +
                       TR("请在「设备」页的「麦克风（输入）」里选一个。", "Pick one under \"Microphone (input)\" on the Devices page.");
            if (reason == "loopback")
                return std::string(TR("当前输入是虚拟声卡或混音设备，录到的可能正是千声自己的输出。", "The input is a virtual cable or a mix device, so it may record QianSheng's own output.")) + "\n" +
                       TR("请在「设备」页把麦克风换成真实麦克风。", "Switch to a real microphone on the Devices page.");
            return std::string(TR("麦克风已经连续几秒完全无声。", "The microphone has delivered pure silence for several seconds.")) + "\n" +
                   TR("检查麦克风的静音开关、是否选错了设备，以及 Windows 隐私设置里的麦克风权限。",
                      "Check the microphone's mute switch, whether the wrong device is selected, and the microphone permission in Windows privacy settings.");
        case 1:
            if (reason == "ok") return TR("变声已开启，正在处理你的声音。", "Voice changing is on and processing your voice.");
            if (reason == "off")
                return std::string(TR("变声没有开启，对方听到的是你的原声。", "Voice changing is off, so others hear your original voice.")) + "\n" +
                       TR("点顶部的「变声」开关，或用它的热键开启。", "Press the voice switch at the top, or use its hotkey.");
            if (reason == "muted")
                return std::string(TR("输出已静音，对方听不到你。", "The output is muted, so nobody hears you.")) + "\n" +
                       TR("点顶部的「静音」按钮取消静音。", "Press \"Mute\" at the top to unmute.");
            return std::string(TR("按键说话已启用，但说话键还没按下，对方暂时听不到你。", "Push-to-talk is on and its key is up, so nobody hears you right now.")) + "\n" +
                   TR("按住说话键，或在「热键」页关闭按键说话。", "Hold the push-to-talk key, or turn push-to-talk off on the Hotkeys page.");
        case 2:
            if (reason == "ok")
                return std::string(TR("变声后的声音正在送进虚拟声卡。", "The changed voice is being sent into the virtual cable.")) + "\n" +
                       TR("其他软件要把麦克风选成 CABLE Output 才能收到。", "Other apps must select CABLE Output as their microphone to receive it.");
            if (reason == "not_running") return std::string(TR("音频没有启动，无法判断输出设备。", "Audio is not running, so the output device cannot be judged.")) + "\n" + fixRestart;
            if (reason == "no_output")
                return std::string(TR("没有选择输出设备，变声后的声音不会送给任何软件。", "No output device is selected, so the changed voice is not sent anywhere.")) + "\n" +
                       TR("请在「设备」页安装虚拟声卡，并把输出设为 CABLE Input。", "Install the virtual cable on the Devices page and set the output to CABLE Input.");
            return std::string(TR("当前输出不是虚拟声卡，其他软件无法把它当麦克风。", "The output is not a virtual cable, so other apps cannot use it as a microphone.")) + "\n" +
                   TR("请在「设备」页把输出改成 CABLE Input。", "Change the output to CABLE Input on the Devices page.");
        default:
            if (reason == "ok") return fmt(TR("这些程序正在接收你的变声：%s。", "These programs are receiving your changed voice: %s."), joinApps(apps).c_str());
            if (reason == "none")
                return std::string(TR("虚拟声卡已经就绪，但还没有程序在接收。", "The virtual cable is ready, but no program is receiving from it.")) + "\n" +
                       TR("把聊天软件里的麦克风选成 CABLE Output（VB-Audio Virtual Cable）。", "Set the microphone in your chat app to CABLE Output (VB-Audio Virtual Cable).");
            if (reason == "no_endpoint")
                return std::string(TR("找不到与输出设备配对的录音端（例如 CABLE Output）。", "The capture end paired with the output device (e.g. CABLE Output) was not found.")) + "\n" +
                       TR("确认虚拟声卡驱动已安装，然后在「设备」页点「刷新设备列表」。", "Check that the virtual cable driver is installed, then press \"Refresh devices\" on the Devices page.");
            if (reason == "unknown")
                return std::string(TR("暂时读不到正在接收的程序列表。", "The list of receiving programs cannot be read right now.")) + "\n" +
                       TR("稍等一两秒再看。", "Wait a moment and look again.");
            return std::string(TR("输出设备还没就绪，暂时无法判断谁在接收。", "The output is not ready, so who is receiving cannot be judged yet.")) + "\n" +
                   TR("先解决前面的节点。", "Fix the earlier nodes first.");
    }
}

bool isDiscord(const std::string& exe) {
    std::string lower;
    for (char c : exe) lower += (char)std::tolower((unsigned char)c);
    return lower == "discord.exe";
}

}  // namespace

void App::chainTick(double) {
    // The device the changed voice really goes to: the selected one, or the Windows default
    // when the app follows it. Cheap (one string compare), so it runs every tick.
    const std::string name = s.outputDevice.empty() ? audio.defaultPlaybackName() : s.outputDevice;
    if (name != chainDevice_) {
        chainDevice_ = name;
        chain_.setPlaybackDevice(name);
    }
    // Who is listening, whenever the set of programs or the endpoint changes. Sorted: the order
    // the sessions come back in is not stable.
    const LinkSnapshot snap = chain_.snapshot();
    std::vector<std::string> apps = listenerNames(snap);
    std::sort(apps.begin(), apps.end());
    std::string key = snap.endpointName;
    for (const auto& a : apps) key += "\n" + a;
    if (chainLogged_ && key == chainLogKey_) return;
    chainLogged_ = true;
    chainLogKey_ = key;
    std::string list;
    for (size_t i = 0; i < apps.size(); ++i) {
        if (i) list += ",";
        list += apps[i];
    }
    logf(LogLevel::Info, "link", "listeners %s endpoint=%s", list.empty() ? "none" : list.c_str(), snap.endpointName.c_str());
}

std::vector<LinkNodeStatus> App::linkNodes(const LinkSnapshot& snap) const {
    const MeterSnapshot m = audio.meters();

    LinkMicState mic;
    mic.running = m.running;
    // "" means "follow the Windows default": the engine resolves that to a real device, so the
    // resolved name counts as a selected microphone.
    const std::string in = audio.activeInput().empty() ? s.inputDevice : audio.activeInput();
    mic.deviceSet = !in.empty();
    for (const auto& d : audio.captureDevices())
        if (d.name == in) mic.loopbackRisk = d.loopbackRisk;
    mic.silent = m.silentSeconds > 3.0f;  // same threshold as the "pure silence" banner

    LinkVoiceState voice;
    voice.on = s.params.voiceOn;
    voice.muted = audio.muted();
    // outputOpen is the engine's mute + push-to-talk gate: closed while the key is up.
    voice.pttWaiting = s.pttEnabled && !voice.muted && !m.outputOpen;

    LinkCableState cable;
    cable.running = m.running;
    cable.deviceSet = !s.outputDevice.empty();
    cable.virtualCable = outputIsVirtualCable();

    LinkListenerState listeners;
    listeners.known = snap.known;
    listeners.endpointFound = snap.endpointFound;
    listeners.apps = listenerNames(snap);

    return evaluateLink(mic, voice, cable, listeners);
}

void App::drawChainBar() {
    const LinkSnapshot snap = chain_.snapshot();
    const std::vector<LinkNodeStatus> nodes = linkNodes(snap);
    const std::vector<std::string> apps = listenerNames(snap);

    ImGui::TextDisabled("%s", TR("链路", "Link"));
    for (int i = 0; i < 4; ++i) {
        const LinkNodeStatus& st = nodes[(size_t)i];
        ImGui::SameLine();
        if (i) {
            ImGui::TextDisabled("%s", "→");
            ImGui::SameLine();
        }
        ImGui::PushStyleColor(ImGuiCol_Text, levelColor(st.level));
        ImGui::TextUnformatted(nodeLabel(i, st, apps).c_str());
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_DelayNormal)) {
            ImGui::BeginTooltip();
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
            ImGui::TextUnformatted(nodeDetail(i, st, apps).c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }

    // One-time tip for a program we have not warned about yet (remembered in the settings).
    for (const auto& l : snap.listeners) {
        const std::string exe = l.exe.empty() ? l.display : l.exe;
        if (exe.empty()) continue;
        if (std::find(s.linkTipsShown.begin(), s.linkTipsShown.end(), exe) != s.linkTipsShown.end()) continue;
        const std::string text =
            isDiscord(exe)
                ? std::string(TR("检测到 Discord 正在接收你的变声。请在 Discord 里关闭噪声抑制（Krisp）、回声消除和自动增益。",
                                 "Discord is receiving your changed voice. Turn off noise suppression (Krisp), echo cancellation and automatic gain in Discord."))
                : fmt(TR("检测到 %s 正在接收你的变声。如果对方听到的声音断断续续或像机器人，请关闭它自带的降噪、回声消除和自动增益。",
                         "%s is receiving your changed voice. If others hear choppy or robotic audio, turn off its own noise suppression, echo cancellation and automatic gain."),
                      exe.c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, kWarn);
        ImGui::TextWrapped("%s", text.c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::PushID(exe.c_str());
        const bool ok = ImGui::SmallButton(TR("知道了", "OK"));
        ImGui::SameLine();
        const bool never = ImGui::SmallButton(TR("不再提示", "Don't show again"));
        ImGui::PopID();
        if (ok || never) {
            s.linkTipsShown.push_back(exe);  // either button: this tip is shown once per program
            markDirty();
        }
        break;  // one tip at a time; the next unknown program shows once this one is dismissed
    }
}

void App::drawLinkCheck() {
    if (!ImGui::CollapsingHeader(TR("链路自检", "Link check"))) return;
    const LinkSnapshot snap = chain_.snapshot();
    const std::vector<LinkNodeStatus> nodes = linkNodes(snap);
    const std::vector<std::string> apps = listenerNames(snap);
    if (ImGui::BeginTable("##linkcheck", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupColumn("s", ImGuiTableColumnFlags_WidthFixed, 30 * dpi_);
        ImGui::TableSetupColumn("n", ImGuiTableColumnFlags_WidthFixed, 120 * dpi_);
        ImGui::TableSetupColumn("d", ImGuiTableColumnFlags_WidthStretch);
        for (int i = 0; i < 4; ++i) {
            const LinkNodeStatus& st = nodes[(size_t)i];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextColored(levelColor(st.level), "%s", levelMark(st.level));
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(nodeName(i));
            ImGui::TableSetColumnIndex(2);
            ImGui::TextWrapped("%s", nodeDetail(i, st, apps).c_str());
        }
        ImGui::EndTable();
    }
    if (std::string(nodes[3].reason) == "none")
        ImGui::TextWrapped("%s", TR("把聊天软件里的麦克风选成 CABLE Output（VB-Audio Virtual Cable）；各软件步骤见下方。",
                                    "Set the microphone in your chat app to CABLE Output (VB-Audio Virtual Cable); per-app steps are below."));
    if (!snap.error.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, kDim);
        ImGui::TextWrapped("%s", snap.error.c_str());  // why the listener list could not be read
        ImGui::PopStyleColor();
    }
}

}  // namespace qs
