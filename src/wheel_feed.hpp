#pragma once
// The sound of one online station: its radio engine pushes what it decodes, at the stream's own rate;
// the game pulls it at the station's sound bank rate, in bursts as FMOD reads the bank (see main.cpp).
// Nobody listening: the oldest sound is dropped, so it always plays "live".
// Below the sound it should keep ready (after the game has taken a big piece at once, when a station
// is turned on again), it hands the sound out a little slower (0.4 %, 1 % when low) until the store
// is full again: a pitch change far too small to hear, instead of running dry on the next big piece.

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace fm {

class WheelFeed {
public:
    // The rate the game reads at, and how much sound is kept ready (seconds).
    void configure(unsigned rate, double keep_s);
    // Stereo frames queued.
    size_t queued();
    // Any rate, interleaved stereo 16-bit (radio engine's worker thread).
    void push(const int16_t* stereo, size_t frames, unsigned rate);
    // Drop what is queued (a new station: its sound starts at once).
    void flush();
    // `samples` interleaved stereo samples at the rate set (frames * 2); silence where nothing is queued.
    void read(int16_t* out, size_t samples);

private:
    void put(int16_t l, int16_t r);
    std::mutex mu_;
    std::vector<int16_t> ring_;
    size_t read_ = 0, count_ = 0;   // frames
    unsigned in_rate_ = 0;
    double pos_ = 0.0;              // position between the last two input frames
    int16_t last_[2] = {0, 0};      // the input frame before the current call's first
    unsigned out_rate_ = 48000;
    size_t max_queued_ = 48000 * 3;
    double frac_ = 0.0;             // read position between ring frame read_ and the next
};

} // namespace fm
