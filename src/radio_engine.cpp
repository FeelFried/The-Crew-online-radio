// radio_engine.cpp  --  GTA6 Custom Radio: decoding + playback thread.
//
// PS5 -> PC changes: the PS5 build decoded in a separate payload and pushed PCM over UDP
// to a ShellUI audio stub. Here the plugin already lives in the game process, so it simply
// opens a waveOut device at the source's own sample rate (no resampler needed) and plays.
// Streams use WinHTTP, so both http:// and https:// station URLs work.

#include "radio_engine.hpp"
#include "tags.hpp"
#include "wheel_feed.hpp"

#include <windows.h>
#include <mmsystem.h>
#include <winhttp.h>
#include <objbase.h>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <thread>

extern "C" {
#include "../third_party/dr_flac.h"
#include "../third_party/dr_mp3.h"
#include "../third_party/dr_wav.h"
}
#define STB_VORBIS_HEADER_ONLY
#include "../third_party/stb_vorbis.c"

namespace fm {
namespace {

std::string narrow(const std::wstring& w)
{
    if (w.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring lower(std::wstring s)
{
    for (auto& c : s)
        c = (wchar_t)towlower(c);
    return s;
}

// ------------------------------------------------------------------------------------------
// Sources
// ------------------------------------------------------------------------------------------
struct Source {
    virtual ~Source() = default;
    unsigned channels = 0;
    unsigned rate = 0;
    std::string title;          // now-playing text (stream metadata or file name)
    std::string song;           // title alone (tag title, or the file name)
    std::string artist;         // artist tag; empty when unknown
    bool title_changed = false;
    // Returns frames written (interleaved s16). 0 = end of source / error.
    virtual size_t read(int16_t* out, size_t frames) = 0;
    // Jump to a PCM frame (local files only). Length in frames, 0 = unknown.
    virtual bool seek(uint64_t) { return false; }
    virtual uint64_t length() { return 0; }
};

struct Mp3File : Source {
    drmp3 mp3{};
    bool ok = false;
    explicit Mp3File(const std::wstring& p)
    {
        ok = drmp3_init_file_w(&mp3, p.c_str(), nullptr) != 0;
        if (ok) { channels = mp3.channels; rate = mp3.sampleRate; }
    }
    ~Mp3File() override { if (ok) drmp3_uninit(&mp3); }
    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drmp3_read_pcm_frames_s16(&mp3, f, o) : 0; }
    std::vector<drmp3_seek_point> points;
    uint64_t len = 0;
    bool indexed = false;
    void index()
    {
        // Built on first seek: lets later jumps go straight to the right spot instead of decoding from the start.
        if (indexed || !ok) return;
        indexed = true;
        const drmp3_uint64 cur = mp3.currentPCMFrame;
        len = drmp3_get_pcm_frame_count(&mp3);
        points.resize(1024);
        drmp3_uint32 n = (drmp3_uint32)points.size();
        if (drmp3_calculate_seek_points(&mp3, &n, points.data())) {
            points.resize(n);
            drmp3_bind_seek_table(&mp3, n, points.data());
        }
        drmp3_seek_to_pcm_frame(&mp3, cur);
    }
    bool seek(uint64_t f) override { index(); return ok && drmp3_seek_to_pcm_frame(&mp3, f); }
    uint64_t length() override { index(); return len; }
};

struct FlacFile : Source {
    drflac* fl = nullptr;
    explicit FlacFile(const std::wstring& p)
    {
        fl = drflac_open_file_w(p.c_str(), nullptr);
        if (fl) { channels = fl->channels; rate = fl->sampleRate; }
    }
    ~FlacFile() override { if (fl) drflac_close(fl); }
    size_t read(int16_t* o, size_t f) override { return fl ? (size_t)drflac_read_pcm_frames_s16(fl, f, o) : 0; }
    bool seek(uint64_t f) override { return fl && drflac_seek_to_pcm_frame(fl, f); }
    uint64_t length() override { return fl ? fl->totalPCMFrameCount : 0; }
};

struct WavFile : Source {
    drwav wav{};
    bool ok = false;
    explicit WavFile(const std::wstring& p)
    {
        ok = drwav_init_file_w(&wav, p.c_str(), nullptr) != 0;
        if (ok) { channels = wav.channels; rate = wav.sampleRate; }
    }
    ~WavFile() override { if (ok) drwav_uninit(&wav); }
    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drwav_read_pcm_frames_s16(&wav, f, o) : 0; }
    bool seek(uint64_t f) override { return ok && drwav_seek_to_pcm_frame(&wav, f); }
    uint64_t length() override { return ok ? wav.totalPCMFrameCount : 0; }
};

struct OggFile : Source {
    stb_vorbis* v = nullptr;
    explicit OggFile(const std::wstring& p)
    {
        FILE* fp = _wfopen(p.c_str(), L"rb");
        if (!fp)
            return;
        int err = 0;
        v = stb_vorbis_open_file(fp, 1, &err, nullptr);   // closes fp on stb_vorbis_close
        if (!v) { fclose(fp); return; }
        const stb_vorbis_info info = stb_vorbis_get_info(v);
        channels = (unsigned)info.channels;
        rate = info.sample_rate;
    }
    ~OggFile() override { if (v) stb_vorbis_close(v); }
    bool seek(uint64_t f) override { return v && stb_vorbis_seek(v, (unsigned)f); }
    uint64_t length() override { return v ? stb_vorbis_stream_length_in_samples(v) : 0; }
    size_t read(int16_t* o, size_t f) override
    {
        if (!v) return 0;
        return (size_t)stb_vorbis_get_samples_short_interleaved(v, (int)channels, o, (int)(f * channels));
    }
};

// A YouTube song: ffmpeg decodes the cached file, or the audio URL, to 48 kHz stereo.
struct YtSource : Source {
    PcmProcess proc;
    std::string input;
    bool is_url = false;
    double duration = 0;
    bool ok = false;
    YtSource(std::string in, bool url, double dur) : input(std::move(in)), is_url(url), duration(dur)
    {
        channels = 2;
        rate = 48000;
        ok = proc.start(input, 0, is_url);
    }
    size_t read(int16_t* o, size_t f) override { return ok ? proc.read(o, f) : 0; }
    bool seek(uint64_t f) override { ok = proc.start(input, (double)f / rate, is_url); return ok; }
    uint64_t length() override { return (uint64_t)(duration * rate); }
};

std::unique_ptr<Source> open_youtube(const YtTrack& t)
{
    std::wstring cached;
    std::unique_ptr<YtSource> s;
    if (yt_cached(t.id, cached)) {
        s = std::make_unique<YtSource>(narrow(cached), false, t.duration);
    } else {
        const std::string url = yt_resolve(t.id);
        if (url.empty()) return nullptr;
        s = std::make_unique<YtSource>(url, true, t.duration);
    }
    if (!s->ok) return nullptr;
    s->song = t.title;
    s->artist = t.artist;
    s->title = t.artist.empty() ? t.title : t.artist + " - " + t.title;
    s->title_changed = true;
    return s;
}

std::unique_ptr<Source> open_file(const std::wstring& path)
{
    const std::wstring l = lower(path);
    auto ends = [&](const wchar_t* e) { const size_t n = wcslen(e); return l.size() >= n && l.compare(l.size() - n, n, e) == 0; };
    std::unique_ptr<Source> s;
    if (ends(L".mp3")) s = std::make_unique<Mp3File>(path);
    else if (ends(L".flac")) s = std::make_unique<FlacFile>(path);
    else if (ends(L".wav")) s = std::make_unique<WavFile>(path);
    else if (ends(L".ogg")) s = std::make_unique<OggFile>(path);
    if (!s || s->channels == 0 || s->channels > 2 || s->rate == 0)
        return nullptr;
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    const size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos) name.resize(dot);
    // Title / artist from the file's tags; the file name when it has none.
    TrackTags tags;
    if (FILE* tf = _wfopen(path.c_str(), L"rb")) {
        read_tags(tf, tags);
        fclose(tf);
    }
    s->title = format_track(tags, narrow(name));
    s->song = tags.title.empty() ? narrow(name) : tags.title;
    s->artist = tags.title.empty() ? std::string() : tags.artist;
    s->title_changed = true;
    return s;
}

// ---- internet radio (WinHTTP, http + https, Shoutcast/Icecast ICY metadata) --------------
class HttpConn {
public:
    ~HttpConn() { close(); }

    void close()
    {
        if (req_) WinHttpCloseHandle(req_);
        if (con_) WinHttpCloseHandle(con_);
        if (ses_) WinHttpCloseHandle(ses_);
        req_ = con_ = ses_ = nullptr;
    }

    // Opens the URL and receives the response headers. Returns HTTP status (0 = failure).
    DWORD open(const std::wstring& url, LogFn log)
    {
        close();
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t host[256] = {}, path[2048] = {};
        uc.lpszHostName = host; uc.dwHostNameLength = 255;
        uc.lpszUrlPath = path; uc.dwUrlPathLength = 2047;
        wchar_t extra[2048] = {};
        uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 2047;
        if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
            log("custom-radio: bad station URL '%s'", narrow(url).c_str());
            return 0;
        }
        std::wstring full_path = std::wstring(path) + extra;
        if (full_path.empty()) full_path = L"/";

        ses_ = WinHttpOpen(L"GTA6-Custom-Radio/1.0 (VISE)", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses_)
            ses_ = WinHttpOpen(L"GTA6-Custom-Radio/1.0 (VISE)", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS, 0);
        if (!ses_) return 0;
        WinHttpSetTimeouts(ses_, 8000, 8000, 8000, 10000);
        con_ = WinHttpConnect(ses_, host, uc.nPort, 0);
        if (!con_) return 0;
        const DWORD flags = uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
        req_ = WinHttpOpenRequest(con_, L"GET", full_path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!req_) return 0;
        const wchar_t* hdr = L"Icy-MetaData: 1\r\n";
        if (!WinHttpSendRequest(req_, hdr, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(req_, nullptr)) {
            log("custom-radio: connect failed for '%s' (error %lu)", narrow(url).c_str(), GetLastError());
            return 0;
        }
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req_, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &sz, WINHTTP_NO_HEADER_INDEX);
        return status;
    }

    std::wstring header(const wchar_t* name)
    {
        wchar_t buf[512] = {};
        DWORD sz = sizeof(buf);
        if (!WinHttpQueryHeaders(req_, WINHTTP_QUERY_CUSTOM, name, buf, &sz, WINHTTP_NO_HEADER_INDEX))
            return {};
        return buf;
    }

    std::wstring content_type()
    {
        wchar_t buf[256] = {};
        DWORD sz = sizeof(buf);
        if (!WinHttpQueryHeaders(req_, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, buf, &sz,
                                 WINHTTP_NO_HEADER_INDEX))
            return {};
        return lower(buf);
    }

    // Blocking read of up to n bytes. 0 = closed/error.
    size_t read(void* dst, size_t n)
    {
        DWORD got = 0;
        if (!req_ || !WinHttpReadData(req_, dst, (DWORD)n, &got))
            return 0;
        return got;
    }

private:
    HINTERNET ses_ = nullptr, con_ = nullptr, req_ = nullptr;
};

int g_stream_codepage = 0;   // 0 = auto (see fix_charset)
bool g_radio_level = true;   // automatic loudness for internet radio
float g_radio_boost = 1.0f;  // linear gain on top

// Automatic level for internet radio: stations range from quiet to heavily compressed, so each is
// measured over the last few seconds and brought to a normal music level (the same one the Spotify
// capture aims at), slowly so it doesn't pump. A soft limiter keeps the peaks from clipping.
struct RadioLevel {
    double ms = -1.0;    // recent mean square (0..1), -1 = not measured yet
    double gain = 1.0;
    void reset() { ms = -1.0; gain = 1.0; }
    void process(int16_t* buf, size_t samples)
    {
        if (!samples) return;
        if (g_radio_level) {
            double sum = 0;
            for (size_t i = 0; i < samples; ++i) { const double x = buf[i] / 32768.0; sum += x * x; }
            const double m = sum / samples;
            if (m > 1e-6) {   // ignore silence (gaps, reconnects)
                const bool first = ms < 0;
                ms = first ? m : ms * 0.97 + m * 0.03;   // ~100 ms blocks: about 3 s memory
                const double target = std::clamp(0.16 / std::sqrt(ms), 0.5, 8.0);   // -6 .. +18 dB
                gain = first ? target : gain + (target - gain) * 0.05;
            }
        } else {
            gain = 1.0;
        }
        const float g = (float)gain * g_radio_boost;
        if (g > 0.999f && g < 1.001f) return;
        for (size_t i = 0; i < samples; ++i) {
            float y = buf[i] / 32768.0f * g;
            const float a = std::fabs(y);
            if (a > 0.8f) y = std::copysign(0.8f + 0.2f * std::tanh((a - 0.8f) / 0.2f), y);   // soft limit
            buf[i] = (int16_t)std::lround(std::clamp(y, -1.0f, 1.0f) * 32767.0f);
        }
    }
};

bool valid_utf8(const std::string& s)
{
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        size_t n;   // continuation bytes
        if (c < 0x80) n = 0;
        else if ((c >> 5) == 6) n = 1;
        else if ((c >> 4) == 14) n = 2;
        else if ((c >> 3) == 30) n = 3;
        else return false;
        if (i + n >= s.size() && n) return false;
        for (size_t k = 1; k <= n; ++k)
            if (((unsigned char)s[i + k] >> 6) != 2) return false;
        i += n + 1;
    }
    return true;
}

// Many stations (Russian ones especially) send their song titles in an old 8-bit code page, not UTF-8.
std::string fix_charset(const std::string& s)
{
    if (s.empty() || (g_stream_codepage == 0 && valid_utf8(s)) || g_stream_codepage == 65001) return s;
    UINT cp = (UINT)g_stream_codepage;
    if (!cp) {
        // Cyrillic text in Windows-1251 is mostly bytes >= 0xC0; Western text in 1252 only has a few accents.
        size_t letters = 0, high = 0;
        for (unsigned char c : s) {
            if (c >= 0xC0) ++high, ++letters;
            else if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') ++letters;
        }
        cp = high * 2 > letters ? 1251 : 1252;
    }
    const int n = MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return s;
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), w.data(), n);
    return narrow(w);
}

// "StreamTitle='Artist - Title';" from an ICY metadata block. Empty when there's none.
std::string icy_title(const std::string& m)
{
    const size_t a = m.find("StreamTitle='");
    if (a == std::string::npos) return {};
    const size_t b = m.find("';", a + 13);
    std::string t = m.substr(a + 13, b == std::string::npos ? std::string::npos : b - (a + 13));
    while (!t.empty() && (t.back() == '\0' || t.back() == ' ')) t.pop_back();
    return fix_charset(t);
}

struct Mp3Stream : Source {
    std::unique_ptr<HttpConn> http;
    drmp3 mp3{};
    bool ok = false;
    int metaint = 0;
    int until_meta = 0;
    const std::atomic<int>* gen = nullptr;
    int my_gen = 0;

    // Raw body bytes with ICY metadata blocks removed.
    size_t raw_read(uint8_t* out, size_t n)
    {
        size_t total = 0;
        while (total < n) {
            if (gen && gen->load() != my_gen)
                return total;   // station changed: let the decoder bail out
            if (metaint > 0 && until_meta == 0) {
                uint8_t len = 0;
                if (http->read(&len, 1) != 1) return total;
                const size_t mlen = (size_t)len * 16;
                std::string meta(mlen, '\0');
                size_t got = 0;
                while (got < mlen) {
                    const size_t r = http->read(meta.data() + got, mlen - got);
                    if (!r) return total;
                    got += r;
                }
                parse_meta(meta);
                until_meta = metaint;
                continue;
            }
            size_t want = n - total;
            if (metaint > 0 && want > (size_t)until_meta) want = (size_t)until_meta;
            const size_t r = http->read(out + total, want);
            if (!r) return total;
            total += r;
            if (metaint > 0) until_meta -= (int)r;
        }
        return total;
    }

    void parse_meta(const std::string& m)
    {
        const std::string t = icy_title(m);
        if (!t.empty() && t != title) { title = t; title_changed = true; }
    }

    static size_t on_read(void* user, void* out, size_t n)
    {
        return static_cast<Mp3Stream*>(user)->raw_read(static_cast<uint8_t*>(out), n);
    }

    ~Mp3Stream() override { if (ok) drmp3_uninit(&mp3); }

    size_t read(int16_t* o, size_t f) override { return ok ? (size_t)drmp3_read_pcm_frames_s16(&mp3, f, o) : 0; }
};

// Any other stream (AAC / AAC+, OGG Vorbis / Opus, FLAC, HLS): ffmpeg decodes it to 48 kHz stereo.
// For Icecast / Shoutcast streams this plugin still does the HTTP itself (so song titles keep coming
// from the ICY metadata) and feeds the audio to ffmpeg's stdin from a small thread. HLS (.m3u8)
// playlists are handed to ffmpeg as a URL.
struct FfStream : Source {
    std::unique_ptr<HttpConn> http;   // null = ffmpeg reads the URL itself
    PcmProcess proc;
    std::thread feeder;
    std::atomic<bool> quit{false};
    int metaint = 0;
    std::mutex meta_mx;
    std::string pending;              // newest title from the feeder thread
    std::atomic<bool> has_pending{false};
    const std::atomic<int>* gen = nullptr;
    int my_gen = 0;
    bool ok = false;

    FfStream() { channels = 2; rate = 48000; }

    void feed()
    {
        std::vector<uint8_t> buf(16384);
        int until_meta = metaint;
        while (!quit) {
            if (metaint > 0 && until_meta == 0) {
                uint8_t len = 0;
                if (http->read(&len, 1) != 1) break;
                std::string meta((size_t)len * 16, '\0');
                size_t got = 0;
                while (got < meta.size()) {
                    const size_t r = http->read(meta.data() + got, meta.size() - got);
                    if (!r) break;
                    got += r;
                }
                if (got < meta.size()) break;
                if (std::string t = icy_title(meta); !t.empty()) {
                    std::lock_guard<std::mutex> lk(meta_mx);
                    pending = std::move(t);
                    has_pending = true;
                }
                until_meta = metaint;
                continue;
            }
            size_t want = buf.size();
            if (metaint > 0 && want > (size_t)until_meta) want = (size_t)until_meta;
            const size_t r = http->read(buf.data(), want);
            if (!r || !proc.write(buf.data(), r)) break;
            if (metaint > 0) until_meta -= (int)r;
        }
        proc.kill();   // connection gone: let read() see the end so the station reconnects
    }

    ~FfStream() override
    {
        quit = true;
        proc.kill();
        if (http) http->close();   // also cancels a read the feeder is blocked in
        if (feeder.joinable()) feeder.join();
        proc.stop();
    }

    size_t read(int16_t* o, size_t f) override
    {
        if (!ok) return 0;
        if (has_pending.exchange(false)) {
            std::lock_guard<std::mutex> lk(meta_mx);
            if (pending != title) { title = pending; title_changed = true; }
        }
        char* p = reinterpret_cast<char*>(o);
        const size_t want = f * 4;
        size_t got = 0;
        ULONGLONG last = GetTickCount64();
        while (got < want) {
            if (gen && gen->load() != my_gen) break;   // station changed
            const long long avail = proc.available();
            if (avail < 0) break;                      // ffmpeg ended
            if (avail == 0) {
                if (GetTickCount64() - last > 15000) break;   // nothing for 15 s: reconnect
                Sleep(5);
                continue;
            }
            const size_t r = proc.read_bytes(p + got, std::min<size_t>((size_t)avail, want - got));
            if (!r) break;
            got += r;
            last = GetTickCount64();
        }
        return got / 4;
    }
};

// Pulls the first stream URL out of an .m3u / .pls playlist body.
std::string playlist_first_url(const std::string& body)
{
    size_t pos = 0;
    while (pos < body.size()) {
        size_t e = body.find_first_of("\r\n", pos);
        if (e == std::string::npos) e = body.size();
        std::string line = body.substr(pos, e - pos);
        pos = e + 1;
        const size_t eq = line.find('=');
        if (line.rfind("File", 0) == 0 && eq != std::string::npos) line = line.substr(eq + 1);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.rfind("http://", 0) == 0 || line.rfind("https://", 0) == 0) return line;
    }
    return {};
}

std::unique_ptr<Source> open_ffmpeg_url(const std::string& url, LogFn log)
{
    if (!ff_ready()) return nullptr;
    auto s = std::make_unique<FfStream>();
    if (!s->proc.start(url, 0, true)) { log("custom-radio: could not start ffmpeg for %s", url.c_str()); return nullptr; }
    s->ok = true;
    log("custom-radio: stream connected through ffmpeg (HLS): %s", url.c_str());
    return s;
}

std::unique_ptr<Source> open_stream(std::string url, LogFn log, const std::atomic<int>* gen, int my_gen)
{
    bool force_ffmpeg = false;   // the MP3 decoder already failed on this stream
    for (int hop = 0; hop < 4; ++hop) {
        bool path_is_list = false;   // .m3u / .m3u8 / .pls: a playlist, whatever the server calls it
        {
            std::string l = url;
            for (auto& c : l) c = (char)tolower((unsigned char)c);
            const std::string path = l.substr(0, l.find('?'));
            for (const char* ext : {".m3u", ".m3u8", ".pls"}) {
                const size_t n = strlen(ext);
                if (path.size() > n && path.compare(path.size() - n, n, ext) == 0) path_is_list = true;
            }
        }
        auto http = std::make_unique<HttpConn>();
        const DWORD status = http->open(widen(url), log);
        if (status == 0) return nullptr;
        if (status >= 400) {
            log("custom-radio: station returned HTTP %lu: %s", status, url.c_str());
            return nullptr;
        }
        const std::wstring ct = http->content_type();
        const bool is_playlist = path_is_list || ct.find(L"mpegurl") != std::wstring::npos || ct.find(L"scpls") != std::wstring::npos ||
                                 ct.find(L"x-pls") != std::wstring::npos || ct.find(L"text/") != std::wstring::npos;
        if (is_playlist) {
            std::string body;
            char buf[4096];
            size_t r;
            while (body.size() < 65536 && (r = http->read(buf, sizeof buf)) > 0) body.append(buf, r);
            if (body.find("#EXT-X-") != std::string::npos) return open_ffmpeg_url(url, log);   // HLS (segments, not a list)
            const std::string next = playlist_first_url(body);
            if (next.empty()) { log("custom-radio: playlist had no stream URL: %s", url.c_str()); return nullptr; }
            log("custom-radio: playlist -> %s", next.c_str());
            url = next;
            continue;
        }
        const std::wstring mi = http->header(L"icy-metaint");
        const int metaint = mi.empty() ? 0 : _wtoi(mi.c_str());
        const std::wstring icy_name = http->header(L"icy-name");
        const bool mp3_type = (ct.find(L"mpeg") != std::wstring::npos || ct.find(L"mp3") != std::wstring::npos);
        const bool unknown_type = ct.empty() || ct.find(L"octet-stream") != std::wstring::npos;

        if (!force_ffmpeg && (mp3_type || unknown_type)) {
            // MP3: decoded right here, no extra tools needed.
            auto s = std::make_unique<Mp3Stream>();
            s->http = std::move(http);
            s->metaint = metaint;
            s->until_meta = metaint;
            s->gen = gen;
            s->my_gen = my_gen;
            if (drmp3_init(&s->mp3, &Mp3Stream::on_read, nullptr, nullptr, nullptr, s.get(), nullptr) &&
                s->mp3.channels >= 1 && s->mp3.channels <= 2 && s->mp3.sampleRate) {
                s->ok = true;
                s->channels = s->mp3.channels;
                s->rate = s->mp3.sampleRate;
                if (s->title.empty() && !icy_name.empty()) { s->title = fix_charset(narrow(icy_name)); s->title_changed = true; }
                log("custom-radio: stream connected (MP3, %u Hz, %u ch, metaint %d): %s", s->rate, s->channels, s->metaint,
                    url.c_str());
                return s;
            }
            // Switched away while connecting: the decoder only stopped because its reads were cut off.
            if (gen && gen->load() != my_gen) return nullptr;
            if (mp3_type) {
                log("custom-radio: could not decode the MP3 stream, trying ffmpeg: %s", url.c_str());
            }
            force_ffmpeg = true;   // reconnect and give it to ffmpeg
            continue;
        }

        // AAC / OGG / Opus / FLAC / anything else: ffmpeg.
        if (!ff_ready()) {
            log("custom-radio: '%s' stream (%s) needs ffmpeg; waiting for it", narrow(ct).c_str(), url.c_str());
            return nullptr;
        }
        auto s = std::make_unique<FfStream>();
        s->http = std::move(http);
        s->metaint = metaint;
        s->gen = gen;
        s->my_gen = my_gen;
        if (!s->proc.start_fed()) { log("custom-radio: could not start ffmpeg for %s", url.c_str()); return nullptr; }
        s->ok = true;
        if (!icy_name.empty()) { s->title = fix_charset(narrow(icy_name)); s->title_changed = true; }
        s->feeder = std::thread([p = s.get()] { p->feed(); });
        log("custom-radio: stream connected through ffmpeg ('%s', metaint %d): %s", narrow(ct).c_str(), metaint, url.c_str());
        return s;
    }
    return nullptr;
}

// ------------------------------------------------------------------------------------------
// waveOut output
// ------------------------------------------------------------------------------------------
class Output {
public:
    static constexpr int kBuffers = 6;

    ~Output() { close(); }

    bool matches(unsigned ch, unsigned rate) const { return dev_ && ch == ch_ && rate == rate_; }

    bool open(unsigned ch, unsigned rate)
    {
        close();
        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = (WORD)ch;
        wf.nSamplesPerSec = rate;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = (WORD)(ch * 2);
        wf.nAvgBytesPerSec = rate * wf.nBlockAlign;
        if (waveOutOpen(&dev_, WAVE_MAPPER, &wf, (DWORD_PTR)event_, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
            dev_ = nullptr;
            return false;
        }
        ch_ = ch;
        rate_ = rate;
        frames_per_buf_ = rate / 20;   // 50 ms per buffer, ~300 ms queued
        for (auto& b : bufs_) {
            b.data.assign((size_t)frames_per_buf_ * ch, 0);
            b.hdr = WAVEHDR{};
            b.hdr.lpData = reinterpret_cast<LPSTR>(b.data.data());
            b.hdr.dwBufferLength = (DWORD)(b.data.size() * 2);
            waveOutPrepareHeader(dev_, &b.hdr, sizeof(WAVEHDR));
            b.hdr.dwFlags |= WHDR_DONE;   // free
        }
        paused_ = false;
        return true;
    }

    void close()
    {
        if (dev_) {
            waveOutReset(dev_);
            for (auto& b : bufs_) waveOutUnprepareHeader(dev_, &b.hdr, sizeof(WAVEHDR));
            waveOutClose(dev_);
            dev_ = nullptr;
        }
        if (event_) { CloseHandle(event_); event_ = nullptr; }
    }

    void pause()
    {
        if (dev_ && !paused_) { waveOutPause(dev_); paused_ = true; }
    }
    void resume()
    {
        if (dev_ && paused_) { waveOutRestart(dev_); paused_ = false; }
    }
    void flush()
    {
        if (dev_) waveOutReset(dev_);   // marks all queued buffers done
    }

    // Returns a free buffer's sample pointer, or nullptr after waiting up to wait_ms.
    int16_t* acquire(int wait_ms, size_t* frames)
    {
        for (int attempt = 0; attempt < 2; ++attempt) {
            for (auto& b : bufs_) {
                if (b.hdr.dwFlags & WHDR_DONE) {
                    cur_ = &b;
                    *frames = frames_per_buf_;
                    return b.data.data();
                }
            }
            if (attempt == 0) WaitForSingleObject(event_, (DWORD)wait_ms);
        }
        return nullptr;
    }

    void submit(size_t frames, int volume, float extra = 1.0f, const SpatialParams& sp = {})
    {
        if (!cur_) return;
        // Perceptual curve: volume 0..100 -> gain 0..1 squared; extra is ramped across the buffer.
        const float g = (volume / 100.0f) * (volume / 100.0f);
        const size_t n = frames * ch_;
        const float from = last_extra_, step = frames ? (extra - from) / (float)frames : 0.f;
        auto gain_at = [&](size_t f) { return g * (from + step * (float)f); };
        if (ch_ == 2) {
            dsp_.prepare(rate_);
            dsp_.process(cur_->data.data(), frames, sp, gain_at);
        } else {
            for (size_t f = 0; f < frames; ++f)
                for (unsigned c = 0; c < ch_; ++c) cur_->data[f * ch_ + c] = (int16_t)(cur_->data[f * ch_ + c] * gain_at(f));
        }
        last_extra_ = extra;
        cur_->hdr.dwBufferLength = (DWORD)(n * 2);
        cur_->hdr.dwFlags &= ~WHDR_DONE;
        waveOutWrite(dev_, &cur_->hdr, sizeof(WAVEHDR));
        cur_ = nullptr;
    }

private:
    float last_extra_ = 1.0f;
    SpatialDsp dsp_;
    struct Buf {
        std::vector<int16_t> data;
        WAVEHDR hdr{};
    };
    HWAVEOUT dev_ = nullptr;
    HANDLE event_ = nullptr;
    unsigned ch_ = 0, rate_ = 0;
    size_t frames_per_buf_ = 0;
    Buf bufs_[kBuffers];
    Buf* cur_ = nullptr;
    bool paused_ = false;
};

} // namespace

// ------------------------------------------------------------------------------------------
// RadioEngine
// ------------------------------------------------------------------------------------------
void RadioEngine::start(LogFn log, std::vector<Station> stations, std::vector<std::wstring> local_files,
                        bool shuffle, int volume, int start_station)
{
    log_ = log;
    stations_ = std::move(stations);
    files_ = std::move(local_files);
    shuffle_ = shuffle;
    volume_ = std::clamp(volume, 0, 100);
    if (start_station < 0 || start_station >= (int)stations_.size()) start_station = 0;
    station_ = start_station;
    {
        std::lock_guard<std::mutex> lk(yt_mu_);
        yt_.assign(stations_.size(), {});
        yt_state_.assign(stations_.size(), 0);
    }
    quit_ = false;
    thread_ = std::thread([this] { worker(); });
}

void RadioEngine::stop()
{
    quit_ = true;
    station_gen_++;
    if (thread_.joinable()) thread_.join();
}

void RadioEngine::set_playing(bool p) { playing_ = p; }

void RadioEngine::set_stream_codepage(int cp) { g_stream_codepage = cp; }

std::string text_to_utf8(const std::string& s) { return fix_charset(s); }

void RadioEngine::set_radio_level(bool on, float boost_db)
{
    g_radio_level = on;
    g_radio_boost = std::pow(10.0f, std::clamp(boost_db, -12.0f, 18.0f) / 20.0f);
}

void RadioEngine::next_station()
{
    std::shared_lock<std::shared_mutex> lk(st_mx_);
    if (stations_.empty()) return;
    station_ = (station_.load() + 1) % (int)stations_.size();
    station_gen_++;
}

void RadioEngine::select_station(int i)
{
    std::shared_lock<std::shared_mutex> lk(st_mx_);
    if (i < 0 || i >= (int)stations_.size() || i == station_.load()) return;
    station_ = i;
    station_gen_++;
}

void RadioEngine::prev_station()
{
    std::shared_lock<std::shared_mutex> lk(st_mx_);
    if (stations_.empty()) return;
    const int n = (int)stations_.size();
    station_ = (station_.load() + n - 1) % n;
    station_gen_++;
}

void RadioEngine::set_shuffle(bool on)
{
    shuffle_ = on;
    reshuffle_req_ = true;
}

// On an internet radio station, next / previous track go to the next / previous radio station
// (skipping Local Music, Spotify and YouTube). Returns false when there is no other one.
bool RadioEngine::step_radio(int dir)
{
    const int n = (int)stations_.size();
    const int cur = station_.load();
    for (int k = 1; k < n; ++k) {
        const int i = ((cur + dir * k) % n + n) % n;
        if (is_stream(i)) {
            station_ = i;
            station_gen_++;
            return true;
        }
    }
    return false;
}

void RadioEngine::next_track()
{
    std::shared_lock<std::shared_mutex> lk(st_mx_);
    if (is_stream(station_.load())) { step_radio(1); return; }
    track_cmd_ = 0;
    station_gen_++;
}

void RadioEngine::prev_track()
{
    std::shared_lock<std::shared_mutex> lk(st_mx_);
    if (is_stream(station_.load())) { step_radio(-1); return; }
    track_cmd_ = 2;
    station_gen_++;
}

void RadioEngine::heartbeat() { hb_ms_ = GetTickCount64(); }

void RadioEngine::set_tracks(int station, std::vector<YtTrack> tracks)
{
    std::lock_guard<std::mutex> lk(yt_mu_);
    if (station < 0 || station >= (int)yt_.size()) return;
    yt_state_[station] = tracks.empty() ? 2 : 1;
    yt_[station] = std::move(tracks);
    reshuffle_req_ = true;
}

void RadioEngine::seek_by(int ms)
{
    seek_ms_ += ms;
}


void RadioEngine::change_volume(int d) { volume_ = std::clamp(volume_.load() + d, 0, 100); }

std::wstring RadioEngine::station_name(int i) const
{
    std::shared_lock<std::shared_mutex> lk(st_mx_);
    return (i >= 0 && i < (int)stations_.size()) ? stations_[i].name : L"";
}

size_t RadioEngine::station_count() const
{
    std::shared_lock<std::shared_mutex> lk(st_mx_);
    return stations_.size();
}

bool RadioEngine::station_is_radio(int i) const
{
    std::shared_lock<std::shared_mutex> lk(st_mx_);
    return is_stream(i);
}

void RadioEngine::replace_radios(std::vector<Station> radios)
{
    std::lock_guard<std::mutex> lk(pending_mx_);
    pending_radios_ = std::move(radios);
    has_pending_ = true;
}

void RadioEngine::apply_radios(int& src_station, int& src_gen)
{
    std::vector<Station> radios;
    {
        std::lock_guard<std::mutex> lk(pending_mx_);
        radios = std::move(pending_radios_);
    }
    const int cur = station_.load();
    const bool cur_radio = is_stream(cur);
    const std::wstring cur_name = cur_radio ? stations_[cur].name : std::wstring();
    const std::string cur_url = cur_radio ? stations_[cur].url : std::string();
    int idx = cur;
    bool reconnect = false;
    size_t keep, total;
    {
        std::unique_lock<std::shared_mutex> lk(st_mx_);
        keep = stations_.size();
        while (keep > 0 && is_stream((int)keep - 1)) --keep;   // the radio stations are the last ones
        stations_.resize(keep);
        for (auto& r : radios) stations_.push_back(std::move(r));
        total = stations_.size();
        if (cur_radio) {
            idx = -1;
            for (size_t i = keep; i < total; ++i)
                if (stations_[i].name == cur_name) { idx = (int)i; break; }
            if (idx < 0) {
                idx = total > keep ? (int)keep : 0;   // gone: the first radio station (or the first source)
                reconnect = true;
            } else if (stations_[idx].url != cur_url) {
                reconnect = true;                       // same name, new link
            }
        } else if (idx >= (int)total) {
            idx = 0;
            reconnect = true;
        }
        station_ = idx;
        std::lock_guard<std::mutex> yl(yt_mu_);
        yt_.resize(total);
        yt_state_.resize(total, 0);
    }
    if (reconnect) {
        station_gen_++;
    } else if (src_station == cur) {
        src_station = idx;   // the same stream, now at another place in the list: keep it playing
    }
    (void)src_gen;
    log_("custom-radio: radio stations reloaded: %zu (Custom now on %s%s)", total - keep,
         total ? narrow(stations_[idx].name).c_str() : "nothing", reconnect ? ", reconnecting" : "");
}

void RadioEngine::publish_title(const std::string& text, const std::string& song, const std::string& artist)
{
    std::lock_guard<std::mutex> lk(title_mx_);
    if (text == np_.text && song == np_.title && artist == np_.artist) return;
    // Streams only send one line ("Artist - Title" usually): it becomes the title.
    np_.text = text;
    np_.title = song.empty() ? text : song;
    np_.artist = artist;
    title_seq_++;
}

NowPlaying RadioEngine::now_playing() const
{
    NowPlaying n;
    {
        std::lock_guard<std::mutex> lk(title_mx_);
        n = np_;
    }
    if (const unsigned r = np_rate_.load()) {
        // ~300 ms of audio is queued in the device ahead of what is heard.
        n.pos_s = std::max(0.0, (double)np_pos_.load() / r - 0.3);
        n.len_s = (double)np_len_.load() / r;
    }
    return n;
}

void RadioEngine::worker()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Output out;
    std::unique_ptr<Source> src;
    int src_gen = -1;
    int src_station = -1;
    unsigned cur_rate_ = 0;

    std::mt19937 rng((unsigned)GetTickCount64());
    std::vector<size_t> order;
    size_t order_pos = 0;
    size_t cur_pos = 0;          // order index of the file now playing
    uint64_t played = 0;         // frames of the current file sent to the device
    int order_station = -1;
    auto track_count = [&](int st) -> size_t {
        if (st < 0 || st >= (int)stations_.size()) return 0;
        if (!stations_[st].youtube) return files_.size();
        std::lock_guard<std::mutex> lk(yt_mu_);
        return yt_[st].size();
    };
    auto reshuffle = [&] {
        order_station = station_.load();
        order.resize(track_count(order_station));
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        if (shuffle_) std::shuffle(order.begin(), order.end(), rng);
        order_pos = 0;
    };
    reshuffle();

    auto paused_since = std::chrono::steady_clock::now();
    bool was_playing = false;
    int fail_streak = 0;
    RadioLevel level;

    while (!quit_) {
        if (has_pending_.exchange(false)) apply_radios(src_station, src_gen);
        if (stations_.empty()) { Sleep(200); continue; }

        if (!playing_ || GetTickCount64() - hb_ms_.load() > 300) {
            if (was_playing) { out.pause(); paused_since = std::chrono::steady_clock::now(); was_playing = false; }
            // Live streams can't really pause: drop the connection after 3 s and reconnect on resume.
            if (src && is_stream(src_station) &&
                std::chrono::steady_clock::now() - paused_since > std::chrono::seconds(3)) {
                src.reset();
                { out.flush(); if (WheelFeed* wf = wheel_feed_.load()) wf->flush(); }
            }
            Sleep(30);
            continue;
        }

        const int gen = station_gen_.load();
        const int st = station_.load();
        if (reshuffle_req_.exchange(false) || st != order_station) reshuffle();
        if (!src || gen != src_gen || st != src_station) {
            const bool user_change = src && (gen != src_gen || st != src_station);
            src.reset();
            if (user_change) { out.flush(); if (WheelFeed* wf = wheel_feed_.load()) wf->flush(); }
            const Station& s = stations_[st];
            if (s.youtube) {
                int state;
                {
                    std::lock_guard<std::mutex> lk(yt_mu_);
                    state = yt_state_[st];
                }
                if (state != 1) {   // still loading the playlist (or it failed): wait, don't spin
                    for (int i = 0; i < 20 && !quit_ && station_gen_.load() == gen && station_.load() == st; ++i) Sleep(50);
                    src_gen = -1;
                    continue;
                }
                if (track_cmd_.exchange(0) == 2 && st == src_station) {
                    const bool restart = cur_rate_ && played > (uint64_t)cur_rate_ * 3;
                    order_pos = restart ? cur_pos : (cur_pos > 0 ? cur_pos - 1 : 0);
                }
                for (size_t tries = 0; tries < std::min<size_t>(order.size(), 5) && !src && !quit_; ++tries) {
                    if (order_pos >= order.size()) reshuffle();
                    if (order.empty()) break;
                    cur_pos = order_pos;
                    YtTrack t, next;
                    {
                        std::lock_guard<std::mutex> lk(yt_mu_);
                        if (order[order_pos] >= yt_[st].size()) { reshuffle(); continue; }
                        t = yt_[st][order[order_pos]];
                        if (order_pos + 1 < order.size() && order[order_pos + 1] < yt_[st].size())
                            next = yt_[st][order[order_pos + 1]];
                    }
                    ++order_pos;
                    yt_prefetch({t.id, next.id});
                    src = open_youtube(t);
                    if (!src) { log_("custom-radio: skipped %s (couldn't play it)", t.title.c_str()); continue; }
                    np_len_ = src->length();
                    np_rate_ = src->rate;
                    np_pos_ = 0;
                }
            } else if (s.url.empty()) {
                // "Previous": restart the current file if it has played > 3 s, else step back one.
                if (track_cmd_.exchange(0) == 2 && st == src_station) {
                    const bool restart = cur_rate_ && played > (uint64_t)cur_rate_ * 3;
                    order_pos = restart ? cur_pos : (cur_pos > 0 ? cur_pos - 1 : 0);
                }
                // Local music: next file in the play order; skip unreadable files.
                for (size_t tries = 0; tries < files_.size() && !src; ++tries) {
                    if (order_pos >= order.size()) reshuffle();
                    cur_pos = order_pos;
                    const std::wstring& f = files_[order[order_pos++]];
                    src = open_file(f);
                    if (!src) { log_("custom-radio: skipped unreadable file %s", narrow(f).c_str()); continue; }
                    np_len_ = src->length();
                    np_rate_ = src->rate;
                    np_pos_ = 0;
                }
            } else {
                src = open_stream(s.url, log_, &station_gen_, gen);
                level.reset();
                np_len_ = 0;   // live: no length, so the progress bar stays hidden
                np_rate_ = src ? src->rate : 0;
                np_pos_ = 0;
            }
            src_gen = gen;
            src_station = st;
            if (!src) {
                ++fail_streak;
                if (fail_streak == 1 || fail_streak % 10 == 0)
                    log_("custom-radio: station '%s' unavailable, retrying", narrow(s.name).c_str());
                for (int i = 0; i < 60 && !quit_ && station_gen_.load() == gen && station_.load() == st; ++i) Sleep(50);
                src_gen = -1;
                continue;
            }
            fail_streak = 0;
            played = 0;
            cur_rate_ = src->rate;
            log_("custom-radio: [%s] %s", narrow(s.name).c_str(), src->title.c_str());
            src->title_changed = false;
            publish_title(src->title, src->song, src->artist);
            if (!out.matches(2, src->rate) && !out.open(2, src->rate)) {
                log_("custom-radio: could not open audio output (%u Hz, %u ch)", src->rate, src->channels);
                src.reset();
                Sleep(1000);
                continue;
            }
        }

        if (!was_playing) { out.resume(); was_playing = true; }

        // Scrubbing: move through the current song (local files).
        if (const int ms = seek_ms_.exchange(0); ms != 0 && !is_stream(src_station) && src->rate) {
            const int64_t step = (int64_t)ms * src->rate / 1000;
            const int64_t target = std::max<int64_t>(0, (int64_t)played + step);
            const uint64_t len = src->length();
            if (len && (uint64_t)target >= len) {
                src.reset();            // past the end: next song
                { out.flush(); if (WheelFeed* wf = wheel_feed_.load()) wf->flush(); }
                continue;
            }
            if (src->seek((uint64_t)target)) {
                { out.flush(); if (WheelFeed* wf = wheel_feed_.load()) wf->flush(); }
                played = (uint64_t)target;
                np_pos_ = played;
                const unsigned pos = (unsigned)(played / src->rate), tot = (unsigned)(len / src->rate);
                log_("custom-radio: %s to %u:%02u / %u:%02u", ms > 0 ? "forward" : "back", pos / 60, pos % 60, tot / 60,
                     tot % 60);
            }
        }

        size_t frames = 0;
        int16_t* buf = out.acquire(100, &frames);
        if (!buf) continue;
        size_t got = 0;
        while (got < frames) {
            const size_t r = src->read(buf + got * src->channels, frames - got);
            if (r == 0) break;
            got += r;
        }
        // The device is always stereo (so the sound can be placed left/right): widen a mono source.
        if (src->channels == 1)
            for (size_t f = got; f-- > 0;) buf[f * 2] = buf[f * 2 + 1] = buf[f];
        if (is_stream(src_station)) level.process(buf, got * 2);
        if (src->title_changed) {
            src->title_changed = false;
            log_("custom-radio: [%s] %s", narrow(stations_[src_station].name).c_str(), src->title.c_str());
            publish_title(src->title, src->song, src->artist);
        }
        if (got > 0) {
            if (WheelFeed* wf = wheel_feed_.load()) {
                wf->push(buf, got, src->rate);
                out.submit(got, 0, 0.0f);   // silent: the output only keeps time
            } else {
                out.submit(got, volume_.load(), gain_.load(), spatial());
            }
            played += got;
            np_pos_ = played;
        }
        if (got < frames && station_gen_.load() == src_gen) {
            // Track finished (local) or stream dropped: open the next one.
            if (is_stream(src_station)) {
                log_("custom-radio: stream ended, reconnecting");
                Sleep(500);
            }
            src.reset();
        }
    }
    src.reset();
    out.close();
    CoUninitialize();
}

} // namespace fm
