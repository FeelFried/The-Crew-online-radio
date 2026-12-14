// radio_engine.hpp  --  GTA6 Custom Radio: audio side (no game code here).
//
// Owns one worker thread that decodes the current station and feeds it to the
// Windows waveOut device. The game thread only sends commands through the
// thread-safe methods below; nothing here touches game memory.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <vector>

#include "spatial_dsp.hpp"
#include "youtube.hpp"

namespace fm {

class WheelFeed;   // wheel_feed.hpp

using LogFn = void (*)(const char* fmt, ...);

struct Station {
    std::wstring name;   // shown in the log
    std::string  url;    // empty = local music station; otherwise an internet radio stream (or a YouTube link)
    bool youtube = false;   // url is a YouTube / YouTube Music link (songs come from set_tracks)
    int  media = 0;         // 1 = Spotify, 2 = Apple Music: an app / web player steered through Windows' media controls
    std::wstring logo;      // internet radio: its own logo picture (full path), empty = Custom's logo
    int slot = 0;           // radio_stations.txt [slotN] section (wheel_stations=1), 0 = none
};

struct NowPlaying {
    std::string text;     // "Artist - Title" (or the title / file name / stream title alone)
    std::string title;    // song title alone
    std::string artist;   // empty when the file has no artist tag
    double pos_s = 0, len_s = 0;   // position / length of the current song in seconds (0 = unknown)
};

// Text that may be in an old 8-bit code page (playlist files, stream titles) as UTF-8 (see stream_codepage).
std::string text_to_utf8(const std::string& s);

class RadioEngine {
public:
    void start(LogFn log, std::vector<Station> stations, std::vector<std::wstring> local_files,
               bool shuffle, int volume, int start_station);
    void stop();

    // Commands (any thread).
    void set_playing(bool playing);   // false = paused (device paused, stream dropped after a while)
    void next_station();
    void prev_station();
    void next_track();                // local music: next file; radio station: next radio station
    void prev_track();                // local music: previous file (restart if >3 s in); radio station: previous one
    void change_volume(int delta);
    void set_gain(float g) { gain_ = g; }
    // Not null: the music goes to this place on the radio wheel (wheel_feed.cpp), not to the speakers.
    void set_wheel_feed(WheelFeed* feed) { wheel_feed_ = feed; }
    // Play station i (no-op if it already is the one).
    void select_station(int i);
    // Where the sound comes from, for playback heard from outside (see spatial_dsp.hpp); smoothed.
    void set_spatial(const SpatialParams& p) { std::lock_guard<std::mutex> lk(spatial_mx_); spatial_ = p; }
    void seek_by(int ms);             // scrub the current song (local files); negative = back
    void set_shuffle(bool on);
    void heartbeat();                 // called every game tick; audio pauses if ticks stop (game paused)
    void set_tracks(int station, std::vector<YtTrack> tracks);   // a YouTube station's songs (any thread)
    // Code page of internet radio song titles that aren't UTF-8: 0 = guess (1251 Cyrillic / 1252 Western).
    static void set_stream_codepage(int cp);
    // Internet radio loudness: on = brought to a normal music level automatically; boost_db on top.
    static void set_radio_level(bool on, float boost_db);

    int          volume() const { return volume_.load(); }
    int          station_index() const { return station_.load(); }
    size_t       station_count() const;
    std::wstring station_name(int i) const;
    bool         station_is_radio(int i) const;   // an internet radio station
    // New internet radio stations (radio_stations.txt changed): they replace the ones at the end of the
    // list (any thread; applied by the player within a moment). The station playing keeps playing if
    // it is still there (by name); otherwise Custom moves to the first radio station.

    // Now playing, from the file's tags (or the file name / stream title).
    // now_playing_seq() changes every time it changes, so callers can poll cheaply.
    NowPlaying   now_playing() const;
    unsigned     now_playing_seq() const { return title_seq_.load(); }

    void replace_radios(std::vector<Station> radios);

private:
    void worker();
    void apply_radios(int& src_station, int& src_gen);   // worker thread only
    bool step_radio(int dir);
    void publish_title(const std::string& text, const std::string& song, const std::string& artist);

    mutable std::mutex title_mx_;
    NowPlaying np_;
    std::atomic<unsigned> title_seq_{0};

    LogFn log_ = nullptr;
    // Changed only by the worker thread (apply_radios, under an exclusive lock); other threads read it
    // under a shared lock, the worker reads it freely.
    std::vector<Station> stations_;
    mutable std::shared_mutex st_mx_;
    std::mutex pending_mx_;
    std::vector<Station> pending_radios_;
    std::atomic<bool> has_pending_{false};
    std::vector<std::wstring> files_;
    std::mutex yt_mu_;
    std::vector<std::vector<YtTrack>> yt_;   // per station
    std::vector<int> yt_state_;              // 0 = still loading, 1 = loaded, 2 = failed / empty
    std::atomic<bool> shuffle_{true};
    std::atomic<bool> reshuffle_req_{false};

    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::atomic<bool> playing_{false};
    std::atomic<int>  volume_{35};
    std::atomic<float> gain_{1.0f};
    std::atomic<WheelFeed*> wheel_feed_{nullptr};
    mutable std::mutex spatial_mx_;
    SpatialParams spatial_{};
    SpatialParams spatial() const { std::lock_guard<std::mutex> lk(spatial_mx_); return spatial_; }
    std::atomic<int>  station_{0};
    std::atomic<int>  station_gen_{0};   // bumped on station change / skip
    std::atomic<unsigned long long> hb_ms_{0};
    std::atomic<int>  track_cmd_{0};
    std::atomic<int>  seek_ms_{0};     // 0 = next file, 2 = previous file
    std::atomic<unsigned long long> np_pos_{0}, np_len_{0};   // frames
    std::atomic<unsigned> np_rate_{0};
    bool is_stream(int i) const { return i >= 0 && i < (int)stations_.size() && !stations_[i].url.empty() && !stations_[i].youtube; }
    bool is_spotify(int i) const { return i >= 0 && i < (int)stations_.size() && stations_[i].media != 0; }
};

} // namespace fm
