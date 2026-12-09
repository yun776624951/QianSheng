#include "soundboard.h"
#include <algorithm>
#include <cmath>
#include "../../third_party/miniaudio.h"
#include "platform.h"

namespace qs {

bool Soundboard::load(int slot, const std::string& utf8Path, std::string& error) {
    if (slot < 0 || slot >= kSlots) return false;
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 1, 48000);
    ma_decoder dec;
#ifdef _WIN32
    const std::wstring wp = utf8ToWide(utf8Path);
    ma_result r = ma_decoder_init_file_w(wp.c_str(), &cfg, &dec);
#else
    ma_result r = ma_decoder_init_file(utf8Path.c_str(), &cfg, &dec);
#endif
    if (r != MA_SUCCESS) {
        error = "decode";
        return false;
    }
    auto clip = std::make_unique<Clip>();
    const size_t maxFrames = (size_t)(kMaxSeconds * 48000.0f);
    std::vector<float> chunk(4800);
    for (;;) {
        ma_uint64 got = 0;
        if (ma_decoder_read_pcm_frames(&dec, chunk.data(), chunk.size(), &got) != MA_SUCCESS && got == 0) break;
        if (got == 0) break;
        clip->data.insert(clip->data.end(), chunk.begin(), chunk.begin() + (long)got);
        if (clip->data.size() >= maxFrames) { clip->data.resize(maxFrames); break; }
    }
    ma_decoder_uninit(&dec);
    if (clip->data.empty()) {
        error = "empty";
        return false;
    }
    // Normalise very quiet/loud clips to a sensible peak so sliders behave the same everywhere.
    float pk = 0.0f;
    for (float v : clip->data) pk = std::max(pk, std::fabs(v));
    if (pk > 1e-4f) {
        const float g = std::min(0.8f / pk, 8.0f);
        for (float& v : clip->data) v *= g;
    }
    const float dur = (float)clip->data.size() / 48000.0f;
    std::unique_ptr<Clip> old;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        old = std::move(clips_[(size_t)slot]);
        clips_[(size_t)slot] = std::move(clip);
        active_[(size_t)slot] = false;
        pos_[(size_t)slot] = 0;
    }
    clipDur_[(size_t)slot].store(dur, std::memory_order_release);
    playingFlag_[(size_t)slot].store(false);
    prog_[(size_t)slot].store(0.0f);
    return true;  // `old` is freed here, outside the lock
}

void Soundboard::clear(int slot) {
    if (slot < 0 || slot >= kSlots) return;
    std::unique_ptr<Clip> old;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        old = std::move(clips_[(size_t)slot]);
        active_[(size_t)slot] = false;
    }
    clipDur_[(size_t)slot].store(0.0f, std::memory_order_release);
    playingFlag_[(size_t)slot].store(false);
}

bool Soundboard::hasClip(int slot) const {
    if (slot < 0 || slot >= kSlots) return false;
    return clipDur_[(size_t)slot].load(std::memory_order_acquire) > 0.0f;
}

float Soundboard::clipSeconds(int slot) const {
    if (slot < 0 || slot >= kSlots) return 0.0f;
    return clipDur_[(size_t)slot].load(std::memory_order_acquire);
}

void Soundboard::play(int slot) {
    if (slot >= 0 && slot < kSlots) cmd_[(size_t)slot].store(1);
}
void Soundboard::stop(int slot) {
    if (slot >= 0 && slot < kSlots) cmd_[(size_t)slot].store(2);
}
void Soundboard::stopAll() { stopAll_.store(true); }

bool Soundboard::render(float* out, int n) {
    std::fill(out, out + n, 0.0f);
    std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
    if (!lk.owns_lock()) return false;  // UI is swapping a clip; skip one block
    const bool killAll = stopAll_.exchange(false);
    const float master = master_.load();
    bool any = false;
    for (int s = 0; s < kSlots; ++s) {
        const int c = cmd_[(size_t)s].exchange(0);
        Clip* clip = clips_[(size_t)s].get();
        if (killAll || c == 2) active_[(size_t)s] = false;
        if (c == 1 && clip) { active_[(size_t)s] = true; pos_[(size_t)s] = 0; }
        if (!active_[(size_t)s] || !clip) {
            playingFlag_[(size_t)s].store(false);
            continue;
        }
        const float g = vol_[(size_t)s].load() * master;
        size_t p = pos_[(size_t)s];
        const size_t len = clip->data.size();
        int i = 0;
        // short fade-in on (re)start avoids a click
        for (; i < n && p < len; ++i, ++p) {
            const float fade = p < 96 ? (float)p / 96.0f : 1.0f;
            out[i] += clip->data[p] * g * fade;
        }
        pos_[(size_t)s] = p;
        if (p >= len) active_[(size_t)s] = false;
        playingFlag_[(size_t)s].store(active_[(size_t)s]);
        prog_[(size_t)s].store(len ? (float)p / (float)len : 0.0f);
        any = true;
    }
    return any;
}

}  // namespace qs
