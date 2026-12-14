// spatial_dsp.hpp  --  makes Custom sound like it comes from a place in the world (stereo, 16-bit).
//
// Used for playback heard from outside (the car from outside, a radio object). Per sample:
//   1. point source: the song's stereo folded towards mono
//   2. the device: a small speaker has less deep bass and less top end; muffling (car body, behind you,
//      distance) is a 12 dB/octave low-pass
//   3. the ears: the ear facing away hears the sound up to 0.65 ms later, duller (head shadow) and a
//      little quieter. Real direction cues, instead of turning one channel down
//   4. the room: a small reverb (4 comb + 2 all-pass filters per ear, Freeverb style); its share grows
//      with distance, which is how distance is heard
// All settings glide to their new values (no clicks). Inactive = the song passes through untouched.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace fm {

struct SpatialParams {
    bool  active = false;
    float pan = 0;      // -1 left .. +1 right (sine of the angle to the source)
    float point = 0;    // 0 = the song's stereo .. 1 = one point
    float muffle = 0;   // 0 = clear .. 1 = heavily muffled
    float device = 0;   // 0 = full range .. 1 = small speaker
    float room = 0;     // 0 = dry .. 1 = mostly reverb (far away)
};

class SpatialDsp {
public:
    void prepare(unsigned rate)
    {
        if (rate == rate_) return;
        rate_ = rate;
        const float k = rate / 44100.0f;
        static const int comb[4] = {1116, 1188, 1277, 1356};
        static const int ap[2] = {556, 441};
        for (int c = 0; c < 2; ++c) {
            const int spread = c ? 23 : 0;
            for (int i = 0; i < 4; ++i) { comb_[c][i].assign((size_t)((comb[i] + spread) * k), 0.f); cpos_[c][i] = 0; cfilt_[c][i] = 0; }
            for (int i = 0; i < 2; ++i) { ap_[c][i].assign((size_t)((ap[i] + spread) * k), 0.f); apos_[c][i] = 0; }
        }
        delay_len_ = (int)(rate * 0.002f) + 4;
        for (auto& d : delay_) d.assign((size_t)delay_len_, 0.f);
        dpos_ = 0;
        max_itd_ = rate * 0.00065f;
    }

    // Processes interleaved stereo in place. gain is the overall level (already ramped by the caller
    // per sample through gain_at).
    template <class GainAt>
    void process(int16_t* data, size_t frames, const SpatialParams& target, GainAt gain_at)
    {
        if (!target.active && !cur_.active) {
            for (size_t f = 0; f < frames; ++f) {
                const float g = gain_at(f);
                for (int c = 0; c < 2; ++c) data[f * 2 + c] = clip(data[f * 2 + c] * g);
            }
            reset_state();
            return;
        }
        if (!cur_.active) { cur_ = target; cur_.active = true; wet_mix_ = 0; }   // start from the target
        // Fade the whole effect in/out (wet_mix_) so switching in and out of a car doesn't click.
        const float want_on = target.active ? 1.f : 0.f;
        const float sm = 1.0f - std::exp(-1.0f / (0.04f * rate_));   // ~40 ms glide
        for (size_t f = 0; f < frames; ++f) {
            if ((f & 31) == 0) update_coefs();
            cur_.pan += (target.pan - cur_.pan) * sm;
            cur_.point += (target.point - cur_.point) * sm;
            cur_.muffle += (target.muffle - cur_.muffle) * sm;
            cur_.device += (target.device - cur_.device) * sm;
            cur_.room += (target.room - cur_.room) * sm;
            wet_mix_ += (want_on - wet_mix_) * sm;

            const float g = gain_at(f);
            const float in[2] = {(float)data[f * 2], (float)data[f * 2 + 1]};
            const float mono = 0.5f * (in[0] + in[1]);
            float x[2];
            for (int c = 0; c < 2; ++c) {
                float v = in[c] + (mono - in[c]) * cur_.point;
                // small speaker: one-pole high-pass (bass) ...
                hp_[c] += hp_a_ * (v - hp_[c]);
                v = v - hp_[c] * cur_.device;
                // ... and the muffling / top-end low-pass (two poles)
                lp1_[c] += lp_a_ * (v - lp1_[c]);
                lp2_[c] += lp_a_ * (lp1_[c] - lp2_[c]);
                x[c] = lp2_[c];
            }
            // Ears: write into the delay lines, read each ear at its own delay.
            delay_[0][dpos_] = x[0];
            delay_[1][dpos_] = x[1];
            float ear[2];
            for (int c = 0; c < 2; ++c) {
                // c = 0 left: far when the source is right (pan > 0)
                const float far = c == 0 ? (cur_.pan > 0 ? cur_.pan : 0) : (cur_.pan < 0 ? -cur_.pan : 0);
                const float d = far * max_itd_;
                const int di = (int)d;
                const float fr = d - (float)di;
                const int p0 = (dpos_ - di + delay_len_) % delay_len_;
                const int p1 = (p0 - 1 + delay_len_) % delay_len_;
                float v = delay_[c][p0] * (1 - fr) + delay_[c][p1] * fr;
                shadow_[c] += shadow_a_[c] * (v - shadow_[c]);
                ear[c] = shadow_[c] * (1.0f - 0.3f * far);
            }
            dpos_ = (dpos_ + 1) % delay_len_;
            // Room: the same (muffled) sound, reverberated, decorrelated per ear.
            const float rin = 0.5f * (x[0] + x[1]) * 0.03f;
            float wet[2];
            for (int c = 0; c < 2; ++c) {
                float acc = 0;
                for (int i = 0; i < 4; ++i) {
                    std::vector<float>& b = comb_[c][i];
                    size_t& pos = cpos_[c][i];
                    const size_t p = pos;
                    const float y = b[p];
                    cfilt_[c][i] = y * 0.6f + cfilt_[c][i] * 0.4f;   // damping
                    b[p] = rin + cfilt_[c][i] * 0.8f;                // room size
                    pos = (p + 1) % b.size();
                    acc += y;
                }
                for (int i = 0; i < 2; ++i) {
                    std::vector<float>& b = ap_[c][i];
                    const size_t p = apos_[c][i];
                    const float bo = b[p];
                    const float out = -acc + bo;
                    b[p] = acc + bo * 0.5f;
                    apos_[c][i] = (p + 1) % b.size();
                    acc = out;
                }
                wet[c] = acc;
            }
            const float dry_part = 1.0f - 0.55f * cur_.room, wet_part = 1.4f * cur_.room;
            for (int c = 0; c < 2; ++c) {
                const float placed = ear[c] * dry_part + wet[c] * wet_part;
                const float v = in[c] + (placed - in[c]) * wet_mix_;
                data[f * 2 + c] = clip(v * g);
            }
        }
        if (!target.active && wet_mix_ < 0.001f) cur_.active = false;
    }

private:
    static int16_t clip(float v) { return (int16_t)(v > 32767.f ? 32767.f : (v < -32768.f ? -32768.f : v)); }

    float coef(float cutoff) const { return 1.0f - std::exp(-6.2831853f * cutoff / (float)rate_); }

    void update_coefs()
    {
        // Top end: muffling (20 kHz -> 500 Hz) and a small speaker (down to 7 kHz), whichever is lower.
        const float m = cur_.muffle < 0 ? 0 : (cur_.muffle > 1 ? 1 : cur_.muffle);
        float cut = 20000.0f * std::pow(500.0f / 20000.0f, m);
        const float dev_cut = 20000.0f - 13000.0f * cur_.device;
        if (dev_cut < cut) cut = dev_cut;
        lp_a_ = coef(cut);
        hp_a_ = coef(160.0f);
        for (int c = 0; c < 2; ++c) {
            const float far = c == 0 ? (cur_.pan > 0 ? cur_.pan : 0) : (cur_.pan < 0 ? -cur_.pan : 0);
            shadow_a_[c] = coef(20000.0f * std::pow(1800.0f / 20000.0f, far));   // head shadow
        }
    }

    void reset_state()
    {
        memset(lp1_, 0, sizeof(lp1_)); memset(lp2_, 0, sizeof(lp2_)); memset(hp_, 0, sizeof(hp_));
        memset(shadow_, 0, sizeof(shadow_));
        for (auto& d : delay_) std::fill(d.begin(), d.end(), 0.f);
        for (int c = 0; c < 2; ++c) {
            for (auto& b : comb_[c]) std::fill(b.begin(), b.end(), 0.f);
            for (auto& b : ap_[c]) std::fill(b.begin(), b.end(), 0.f);
            memset(cfilt_[c], 0, sizeof(cfilt_[c]));
        }
        wet_mix_ = 0;
    }

    unsigned rate_ = 0;
    SpatialParams cur_{};
    float wet_mix_ = 0;
    float lp_a_ = 1, hp_a_ = 0, shadow_a_[2] = {1, 1};
    float lp1_[2] = {}, lp2_[2] = {}, hp_[2] = {}, shadow_[2] = {};
    std::vector<float> delay_[2];
    int delay_len_ = 1, dpos_ = 0;
    float max_itd_ = 0;
    std::vector<float> comb_[2][4], ap_[2][2];
    size_t cpos_[2][4] = {};
    float cfilt_[2][4] = {};
    size_t apos_[2][2] = {};
};

} // namespace fm
