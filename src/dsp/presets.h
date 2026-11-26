// Built-in voice presets.
#pragma once
#include <string>
#include <vector>
#include "params.h"

namespace qs {

enum class PresetCategory : int { Gender = 0, Character = 1, Fun = 2, Scene = 3, Music = 4, User = 5 };

struct Preset {
    std::string id;       // stable ascii id ("m2f_natural"); user presets start with "user:"
    std::string nameZh, nameEn;
    std::string descZh, descEn;
    PresetCategory category = PresetCategory::Fun;
    VoiceParams params;
    bool needsCalibration = false;  // uses pitchAdaptive / targetF0
};

const std::vector<Preset>& builtinPresets();
const Preset* findBuiltinPreset(const std::string& id);

}  // namespace qs
