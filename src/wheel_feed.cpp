#include "wheel_feed.hpp"

#include <algorithm>
#include <cstring>

namespace fm {
namespace {

constexpr size_t kRing = 96000 * 8;           // frames held at most (8 s at 96 kHz)

} // namespace

void WheelFeed::configure(unsigned rate, double keep_s)
{
    std::lock_guard<std::mutex> lk(mu_);
    out_rate_ = rate ? rate : 48000;
    max_queued_ = std::min<size_t>(kRing - 1, (size_t)(out_rate_ * keep_s));
    in_rate_ = 0;   // the resampler starts over
}

size_t WheelFeed::queued()
{
    std::lock_guard<std::mutex> lk(mu_);
    return count_;
}

void WheelFeed::put(int16_t l, int16_t r)
{
    if (ring_.empty()) ring_.assign(kRing * 2, 0);
    if (count_ == kRing) { read_ = (read_ + 1) % kRing; --count_; }
    const size_t w = (read_ + count_) % kRing;
    ring_[w * 2] = l;
    ring_[w * 2 + 1] = r;
    ++count_;
}

void WheelFeed::push(const int16_t* in, size_t frames, unsigned rate)
{
    if (!frames || !rate) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (rate != in_rate_) {
        in_rate_ = rate;
        pos_ = 0.0;
        last_[0] = in[0];
        last_[1] = in[1];
    }
    if (rate == out_rate_) {
        for (size_t f = 0; f < frames; ++f) put(in[f * 2], in[f * 2 + 1]);
    } else {
        // Linear resampling: output frame at input position pos_, between frame (i-1) and i, where
        // frame -1 is the last one of the previous call.
        const double step = (double)rate / out_rate_;
        while (pos_ < (double)frames) {
            const size_t i = (size_t)pos_;
            const float t = (float)(pos_ - (double)i);
            const int16_t* a = i == 0 ? last_ : in + (i - 1) * 2;
            const int16_t* b = in + i * 2;
            put((int16_t)(a[0] + (b[0] - a[0]) * t), (int16_t)(a[1] + (b[1] - a[1]) * t));
            pos_ += step;
        }
        pos_ -= (double)frames;
        last_[0] = in[(frames - 1) * 2];
        last_[1] = in[(frames - 1) * 2 + 1];
    }
    while (count_ > max_queued_) { read_ = (read_ + 1) % kRing; --count_; }
}

void WheelFeed::flush()
{
    std::lock_guard<std::mutex> lk(mu_);
    read_ = 0;
    count_ = 0;
    frac_ = 0.0;
}

void WheelFeed::read(int16_t* out, size_t samples)
{
    std::lock_guard<std::mutex> lk(mu_);
    const size_t frames = samples / 2;
    // Full (or nearly): the sound as it is. Short: a little slower, until it is full again.
    const size_t full = max_queued_ > out_rate_ / 4 ? max_queued_ - out_rate_ / 4 : max_queued_;
    const double step = count_ >= full ? 1.0 : count_ < (size_t)out_rate_ * 2 ? 0.99 : 0.996;
    size_t f = 0;
    if (step == 1.0) frac_ = 0.0;   // full again: back to the frames as they are (a fraction of a frame)
    if (step == 1.0) {
        const size_t n = std::min(frames, count_);
        for (; f < n; ++f) {
            out[f * 2] = ring_[read_ * 2];
            out[f * 2 + 1] = ring_[read_ * 2 + 1];
            read_ = (read_ + 1) % kRing;
        }
        count_ -= n;
    } else {
        for (; f < frames && count_ >= 2; ++f) {
            const size_t nx = (read_ + 1) % kRing;
            const float t = (float)frac_;
            out[f * 2] = (int16_t)(ring_[read_ * 2] + (ring_[nx * 2] - ring_[read_ * 2]) * t);
            out[f * 2 + 1] = (int16_t)(ring_[read_ * 2 + 1] + (ring_[nx * 2 + 1] - ring_[read_ * 2 + 1]) * t);
            frac_ += step;
            while (frac_ >= 1.0 && count_ >= 2) { frac_ -= 1.0; read_ = (read_ + 1) % kRing; --count_; }
        }
    }
    std::memset(out + f * 2, 0, (samples - f * 2) * sizeof(int16_t));
}

} // namespace fm
