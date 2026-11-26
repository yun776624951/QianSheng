#include "presets.h"

namespace qs {

namespace {

Preset make(const char* id, const char* zh, const char* en, PresetCategory cat, const char* dzh, const char* den) {
    Preset p;
    p.id = id;
    p.nameZh = zh;
    p.nameEn = en;
    p.category = cat;
    p.descZh = dzh;
    p.descEn = den;
    return p;
}

// Gender presets aim the *median* pitch at a target (needs the 5-second calibration);
// `fallback` semitones are used until the user has calibrated.
void gender(Preset& p, float targetHz, float fallback, float formant, float expr) {
    p.params.pitchAdaptive = true;
    p.params.targetF0 = targetHz;
    p.params.pitch = fallback;
    p.params.formant = formant;
    p.params.expressiveness = expr;
    p.needsCalibration = true;
}

std::vector<Preset> build() {
    using C = PresetCategory;
    std::vector<Preset> v;

    // ------------------------------------------------------------ gender / natural voices
    {
        Preset p = make("original", "原声", "Original", C::Gender,
                        "不变声，只做降噪、噪声门和音量控制，适合正常开麦。",
                        "No voice change: just noise removal, gate and level control.");
        p.params.voiceOn = false;
        v.push_back(p);
    }
    {
        Preset p = make("m2f_natural", "男变女 · 自然", "Male to female · natural", C::Gender,
                        "音高抬到典型女声区间，同时把共振峰抬高约 17%（相当于声道缩短约 15%），避免“花栗鼠”感；语调起伏更大一些。",
                        "Raises pitch into the typical female range and shortens the vocal tract (formants +17%) so it does not sound like a chipmunk.");
        gender(p, 205.0f, 8.0f, 1.17f, 1.25f);
        p.params.breath = 0.10f;
        p.params.eqLowDb = -2.0f;
        p.params.eqHighDb = 2.0f;
        v.push_back(p);
    }
    {
        Preset p = make("m2f_sweet", "男变女 · 甜美", "Male to female · sweet", C::Gender,
                        "更高更亮的年轻女声，气声多一点，语调更活泼。",
                        "Higher, brighter young female voice with a little more breath and livelier intonation.");
        gender(p, 245.0f, 10.0f, 1.22f, 1.35f);
        p.params.breath = 0.15f;
        p.params.eqLowDb = -3.0f;
        p.params.eqMidDb = 1.5f;
        p.params.eqMidHz = 2500.0f;
        p.params.eqHighDb = 3.0f;
        v.push_back(p);
    }
    {
        Preset p = make("m2f_mature", "男变女 · 御姐", "Male to female · mature", C::Gender,
                        "偏低、沉稳的成熟女声，变化幅度最小，最不容易被听出来。",
                        "Lower, calm mature female voice; the smallest change and the hardest to detect.");
        gender(p, 180.0f, 6.0f, 1.13f, 1.10f);
        p.params.breath = 0.06f;
        p.params.eqLowDb = -1.0f;
        p.params.eqMidDb = 1.0f;
        p.params.eqMidHz = 1200.0f;
        p.params.eqHighDb = 1.0f;
        v.push_back(p);
    }
    {
        Preset p = make("f2m_natural", "女变男 · 自然", "Female to male · natural", C::Gender,
                        "音高降到典型男声区间，共振峰拉长约 14%，语调略收敛。",
                        "Lowers pitch into the typical male range and lengthens the vocal tract (formants -14%).");
        gender(p, 118.0f, -8.0f, 0.86f, 0.85f);
        p.params.eqLowDb = 2.0f;
        p.params.eqHighDb = -1.0f;
        v.push_back(p);
    }
    {
        Preset p = make("f2m_deep", "女变男 · 低音炮", "Female to male · deep", C::Gender,
                        "低沉有磁性的男声。",
                        "Deep, resonant male voice.");
        gender(p, 88.0f, -11.0f, 0.80f, 0.75f);
        p.params.eqLowDb = 3.5f;
        p.params.eqHighDb = -1.5f;
        p.params.compThresholdDb = -24.0f;
        v.push_back(p);
    }
    {
        Preset p = make("uncle", "大叔", "Mature man", C::Gender,
                        "成熟浑厚的中年男声，男女声输入都适用。",
                        "Mature, full middle-aged male voice; works from any input voice.");
        gender(p, 98.0f, -4.0f, 0.90f, 0.80f);
        p.params.eqLowDb = 2.5f;
        v.push_back(p);
    }
    {
        Preset p = make("young_man", "阳光青年", "Young man", C::Gender,
                        "清亮、有活力的年轻男声。",
                        "Clear, energetic young adult male voice.");
        gender(p, 145.0f, 2.0f, 1.05f, 1.20f);
        p.params.eqHighDb = 1.5f;
        v.push_back(p);
    }

    // ------------------------------------------------------------ characters
    {
        Preset p = make("robot", "机器人", "Robot", C::Character, "固定音高 + 金属感的经典机器人。", "Monotone pitch with a metallic edge.");
        p.params.robot = true;
        p.params.robotHz = 105.0f;
        p.params.ringOn = true;
        p.params.ringHz = 70.0f;
        p.params.ringMix = 0.35f;
        p.params.eqMidDb = 3.0f;
        p.params.eqMidHz = 2200.0f;
        p.params.distOn = true;
        p.params.distDriveDb = 6.0f;
        p.params.distMix = 0.2f;
        v.push_back(p);
    }
    {
        Preset p = make("alien", "外星人", "Alien", C::Character, "颤动的高音 + 共振怪异的外星生物。", "Wobbly, oddly resonant creature.");
        p.params.pitch = 5.0f;
        p.params.formant = 1.35f;
        p.params.vibratoRate = 7.0f;
        p.params.vibratoCents = 70.0f;
        p.params.ringOn = true;
        p.params.ringHz = 380.0f;
        p.params.ringMix = 0.18f;
        p.params.chorusOn = true;
        p.params.chorusRate = 1.5f;
        p.params.chorusDepthMs = 4.0f;
        p.params.chorusMix = 0.4f;
        v.push_back(p);
    }
    {
        Preset p = make("monster", "怪兽", "Monster", C::Character, "低沉、粗糙的怪兽吼声。", "Deep, gritty monster growl.");
        p.params.pitch = -10.0f;
        p.params.formant = 0.72f;
        p.params.expressiveness = 0.7f;
        p.params.distOn = true;
        p.params.distDriveDb = 16.0f;
        p.params.distMix = 0.35f;
        p.params.eqLowDb = 4.0f;
        p.params.reverbOn = true;
        p.params.reverbSize = 0.35f;
        p.params.reverbMix = 0.15f;
        v.push_back(p);
    }
    {
        Preset p = make("demon", "恶魔", "Demon", C::Character, "低沉变声与原声叠在一起的双重恶魔音。", "Low shifted voice layered over your own.");
        p.params.pitch = -7.0f;
        p.params.formant = 0.80f;
        p.params.dryMix = 0.35f;
        p.params.distOn = true;
        p.params.distDriveDb = 10.0f;
        p.params.distMix = 0.25f;
        p.params.reverbOn = true;
        p.params.reverbSize = 0.6f;
        p.params.reverbMix = 0.25f;
        p.params.eqLowDb = 3.0f;
        v.push_back(p);
    }
    {
        Preset p = make("ghost", "幽灵", "Ghost", C::Character, "空灵飘忽的气声 + 长混响。", "Airy, floating whisper with a long tail.");
        p.params.pitch = 3.0f;
        p.params.formant = 1.08f;
        p.params.breath = 0.45f;
        p.params.vibratoRate = 3.5f;
        p.params.vibratoCents = 45.0f;
        p.params.reverbOn = true;
        p.params.reverbSize = 0.9f;
        p.params.reverbMix = 0.45f;
        p.params.chorusOn = true;
        p.params.chorusRate = 0.4f;
        p.params.chorusDepthMs = 5.0f;
        p.params.chorusMix = 0.35f;
        p.params.eqLowDb = -4.0f;
        v.push_back(p);
    }
    {
        Preset p = make("chipmunk", "花栗鼠", "Chipmunk", C::Character, "音高和共振峰一起抬高的卡通音。", "Cartoon voice: pitch and formants both way up.");
        p.params.pitch = 12.0f;
        p.params.formant = 1.45f;
        p.params.expressiveness = 1.3f;
        v.push_back(p);
    }
    {
        Preset p = make("giant", "巨人", "Giant", C::Character, "庞大、缓慢、带空间感的巨人。", "Huge, slow voice in a big space.");
        p.params.pitch = -12.0f;
        p.params.formant = 0.70f;
        p.params.expressiveness = 0.8f;
        p.params.eqLowDb = 3.0f;
        p.params.reverbOn = true;
        p.params.reverbSize = 0.7f;
        p.params.reverbMix = 0.2f;
        v.push_back(p);
    }

    // ------------------------------------------------------------ fun
    {
        Preset p = make("telephone", "电话", "Telephone", C::Fun, "老式电话的窄带音质。", "Narrow-band phone line.");
        p.params.bandOn = true;
        p.params.bandLowHz = 300.0f;
        p.params.bandHighHz = 3400.0f;
        p.params.distOn = true;
        p.params.distDriveDb = 8.0f;
        p.params.distMix = 0.25f;
        p.params.compThresholdDb = -26.0f;
        p.params.compRatio = 4.0f;
        v.push_back(p);
    }
    {
        Preset p = make("walkie", "对讲机", "Walkie-talkie", C::Fun, "失真、低码率的无线电对讲机。", "Crunchy, low-bit-rate radio.");
        p.params.bandOn = true;
        p.params.bandLowHz = 450.0f;
        p.params.bandHighHz = 2700.0f;
        p.params.distOn = true;
        p.params.distDriveDb = 18.0f;
        p.params.distMix = 0.5f;
        p.params.crushOn = true;
        p.params.crushBits = 9.0f;
        p.params.crushDown = 2.0f;
        p.params.crushMix = 0.5f;
        p.params.gateThresholdDb = -42.0f;
        v.push_back(p);
    }
    {
        Preset p = make("megaphone", "大喇叭", "Megaphone", C::Fun, "广场大喇叭/扩音器。", "Loudhailer.");
        p.params.bandOn = true;
        p.params.bandLowHz = 600.0f;
        p.params.bandHighHz = 3200.0f;
        p.params.distOn = true;
        p.params.distDriveDb = 20.0f;
        p.params.distMix = 0.6f;
        p.params.eqMidDb = 4.0f;
        p.params.eqMidHz = 1800.0f;
        v.push_back(p);
    }
    {
        Preset p = make("radio_dj", "电台主播", "Radio host", C::Fun, "饱满、有压缩感的播音腔。", "Full, compressed broadcast voice.");
        p.params.pitch = -1.0f;
        p.params.formant = 0.97f;
        p.params.eqLowDb = 3.0f;
        p.params.eqMidDb = 1.5f;
        p.params.eqMidHz = 3000.0f;
        p.params.eqHighDb = 1.0f;
        p.params.compThresholdDb = -26.0f;
        p.params.compRatio = 4.0f;
        v.push_back(p);
    }
    {
        Preset p = make("game8bit", "8-bit 游戏机", "8-bit console", C::Fun, "像素游戏机里的芯片音。", "Chiptune console voice.");
        p.params.pitch = 3.0f;
        p.params.autotune = true;
        p.params.retuneMs = 0.0f;
        p.params.crushOn = true;
        p.params.crushBits = 5.0f;
        p.params.crushDown = 6.0f;
        p.params.crushMix = 1.0f;
        p.params.bandOn = true;
        p.params.bandLowHz = 150.0f;
        p.params.bandHighHz = 7000.0f;
        v.push_back(p);
    }
    {
        Preset p = make("underwater", "水下", "Underwater", C::Fun, "闷闷的、晃动的水下声音。", "Muffled, wobbling underwater sound.");
        p.params.bandOn = true;
        p.params.bandLowHz = 80.0f;
        p.params.bandHighHz = 900.0f;
        p.params.chorusOn = true;
        p.params.chorusRate = 0.6f;
        p.params.chorusDepthMs = 6.0f;
        p.params.chorusMix = 0.6f;
        p.params.vibratoRate = 2.0f;
        p.params.vibratoCents = 30.0f;
        v.push_back(p);
    }

    // ------------------------------------------------------------ scenes
    {
        Preset p = make("cave", "山洞回声", "Cave", C::Scene, "空旷山洞里的回声。", "Echoing cave.");
        p.params.reverbOn = true;
        p.params.reverbSize = 0.85f;
        p.params.reverbDamp = 0.3f;
        p.params.reverbMix = 0.4f;
        p.params.echoOn = true;
        p.params.echoMs = 380.0f;
        p.params.echoFeedback = 0.35f;
        p.params.echoMix = 0.22f;
        v.push_back(p);
    }
    {
        Preset p = make("hall", "大礼堂", "Hall", C::Scene, "礼堂/演讲厅的混响。", "Auditorium reverb.");
        p.params.reverbOn = true;
        p.params.reverbSize = 0.75f;
        p.params.reverbMix = 0.3f;
        v.push_back(p);
    }

    // ------------------------------------------------------------ music
    {
        Preset p = make("autotune_hard", "电音修音", "Hard auto-tune", C::Music, "音高瞬间吸附到半音上，经典“电音”效果，唱歌说话都好玩。", "Instant snap to the nearest semitone: the classic robotic tune effect.");
        p.params.autotune = true;
        p.params.retuneMs = 0.0f;
        p.params.autotuneAmount = 1.0f;
        p.params.reverbOn = true;
        p.params.reverbSize = 0.4f;
        p.params.reverbMix = 0.12f;
        v.push_back(p);
    }
    {
        Preset p = make("autotune_soft", "自然修音", "Gentle pitch correction", C::Music, "唱歌时轻柔地把跑调拉回音准，可在“声音”页选调式。", "Gently pulls singing back in tune; pick a key on the Voice page.");
        p.params.autotune = true;
        p.params.retuneMs = 60.0f;
        p.params.autotuneAmount = 0.8f;
        p.params.reverbOn = true;
        p.params.reverbSize = 0.5f;
        p.params.reverbMix = 0.18f;
        v.push_back(p);
    }
    {
        Preset p = make("harmony", "和声", "Harmony", C::Music, "原声加一条高五度的和声，像两个人一起唱。", "Adds a voice a fifth above yours, like a duet.");
        p.params.pitch = 7.0f;
        p.params.dryMix = 0.8f;
        p.params.reverbOn = true;
        p.params.reverbSize = 0.5f;
        p.params.reverbMix = 0.15f;
        v.push_back(p);
    }
    return v;
}

}  // namespace

const std::vector<Preset>& builtinPresets() {
    static const std::vector<Preset> v = build();
    return v;
}

const Preset* findBuiltinPreset(const std::string& id) {
    for (const auto& p : builtinPresets())
        if (p.id == id) return &p;
    return nullptr;
}

}  // namespace qs
