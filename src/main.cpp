// The Crew online radio: internet radio streams on TuneinCrew stations.
//
// The Crew reads a TuneinCrew station's music straight out of its .dat (the FMOD sound bank, FSB5,
// is stored there uncompressed) through its FMOD file thread, as the music plays. So: when the game
// reads the sample data of a station whose bank holds plain 16-bit PCM, the plugin writes its own
// sound over what was read. The game, FMOD and their protection stay untouched.
//
// Each station's stream plays all the time into a buffer of its own (radio_engine.cpp, from GTA6
// Custom Radio), so whatever the game reads is there at once. Stations and links: TheCrewOnlineRadio.ini.
//
// A station of this kind is made with TuneinCrew from one short track, with the sound bank set to
// PCM and streamed (see README.md). Its .dat is found by itself: any TuneinCrew* mod folder whose
// *_data.dat holds a PCM16 bank.

// The engine first: windows.h defines `far` and `near`, which spatial_dsp.hpp uses as names.
#include "radio_engine.hpp"
#include "wheel_feed.hpp"
#include "youtube.hpp"

#include <windows.h>
#include <winternl.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// ---- log ------------------------------------------------------------------------------------
std::mutex g_log_mx;
FILE* g_log = nullptr;

void logf(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard<std::mutex> lk(g_log_mx);
    if (!g_log) return;
    fprintf(g_log, "[%02d:%02d:%02d.%03d] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, buf);
    fflush(g_log);
}

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring lower(std::wstring s)
{
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

std::wstring module_dir(HMODULE m)
{
    wchar_t buf[MAX_PATH * 2] = {};
    GetModuleFileNameW(m, buf, MAX_PATH * 2);
    std::wstring p = buf;
    const size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"." : p.substr(0, s);
}

// ---- hooks' originals -----------------------------------------------------------------------
using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CloseHandle_t = BOOL(WINAPI*)(HANDLE);
using NtReadFile_t = NTSTATUS(NTAPI*)(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG,
                                      PLARGE_INTEGER, PULONG);
CreateFileW_t o_CreateFileW = nullptr;
CloseHandle_t o_CloseHandle = nullptr;
NtReadFile_t o_NtReadFile = nullptr;

// ---- the streams ----------------------------------------------------------------------------
// One per station in TheCrewOnlineRadio.ini, playing from the start to the end of the game.
struct Online {
    std::string id;             // TuneinCrew's id of the station, lower case
    std::string url;
    fm::RadioEngine engine;
    fm::WheelFeed feed;
    unsigned rate = 0;          // the rate its bank was found at (0 = not opened yet)
};
std::map<std::string, std::unique_ptr<Online>> g_online;   // by id
HMODULE g_self = nullptr;
constexpr double kKeepSeconds = 4.0;   // sound kept ready: the game reads about 2.5 s at once when it starts

struct Settings {
    bool auto_download = true;
    bool level = true;
    float boost = 0.0f;
    int codepage = 0;
    bool titles = true;
    bool log = true;
};

std::string trim(std::string s)
{
    while (!s.empty() && (unsigned char)s.back() <= ' ') s.pop_back();
    size_t i = 0;
    while (i < s.size() && (unsigned char)s[i] <= ' ') ++i;
    return s.substr(i);
}

std::string lower_a(std::string s)
{
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

const char kDefaultIni[] =
    "; The Crew online radio\n"
    ";\n"
    "; One line per station: the station's TuneinCrew id (the 4 letters in its mod folder's name, e.g.\n"
    "; TuneinCrewABCD -> abcd; the log lists them) = its stream link (Icecast / Shoutcast, http or\n"
    "; https, or a .m3u / .pls link). MP3 plays right away; AAC, OGG/Opus and HLS need ffmpeg, which is\n"
    "; downloaded once into the tools folder (see auto_download below).\n"
    ";\n"
    "; The station itself is made with TuneinCrew from tools\\online_station_track.wav (see README.md).\n"
    "; A station of that kind without a line here plays a test tone.\n"
    ";\n"
    ";abcd=https://ice2.somafm.com/groovesalad-128-mp3\n"
    "\n"
    "[settings]\n"
    "; 1 = download ffmpeg when a station needs it\n"
    "auto_download=1\n"
    "; 1 = bring every station to the same, normal music level\n"
    "level=1\n"
    "; extra loudness in dB on top of that\n"
    "boost=0\n"
    "; code page of song titles a station doesn't send as UTF-8: 0 = guess, or e.g. 1251, 1252\n"
    "codepage=0\n"
    "; 1 = show the song playing on the stream as the station's track and artist (see README.md)\n"
    "titles=1\n"
    "; 1 = write TheCrewOnlineRadio.log next to the plugin (what it found, what it plays), 0 = no log\n"
    "log=1\n";

Settings load_ini(const std::wstring& path, std::vector<std::pair<std::string, std::string>>& stations)
{
    Settings st;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) {
        if ((f = _wfopen(path.c_str(), L"wb"))) {
            fwrite(kDefaultIni, 1, sizeof kDefaultIni - 1, f);
            fclose(f);
        }
        return st;
    }
    char line[2048];
    bool settings = false;
    while (fgets(line, sizeof line, f)) {
        std::string l = trim(line);
        if (l.size() >= 3 && (unsigned char)l[0] == 0xEF && (unsigned char)l[1] == 0xBB && (unsigned char)l[2] == 0xBF) l = l.substr(3);
        if (l.empty() || l[0] == ';' || l[0] == '#') continue;
        if (l.front() == '[') { settings = lower_a(l) == "[settings]"; continue; }
        const size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = lower_a(trim(l.substr(0, eq))), v = trim(l.substr(eq + 1));
        if (!settings) { if (!k.empty() && !v.empty()) stations.push_back({k, v}); continue; }
        if (k == "auto_download") st.auto_download = atoi(v.c_str()) != 0;
        else if (k == "level") st.level = atoi(v.c_str()) != 0;
        else if (k == "boost") st.boost = (float)atof(v.c_str());
        else if (k == "codepage") st.codepage = atoi(v.c_str());
        else if (k == "titles") st.titles = atoi(v.c_str()) != 0;
        else if (k == "log") st.log = atoi(v.c_str()) != 0;
    }
    fclose(f);
    return st;
}

// ---- a station's .dat -----------------------------------------------------------------------
struct Station {
    std::string name;           // TuneinCrew's id, e.g. "ffxz"
    uint64_t data_lo = 0, data_hi = 0;   // the bank's sample data in the .dat
    unsigned rate = 48000, channels = 2;
    struct Online* online = nullptr;   // its stream (null: no link for it in the .ini: test tone)
    double phase = 0.0;         // test tone
    uint64_t frames = 0;        // frames written so far
    // What was written where: FMOD reads some of the bank twice (around the loop point, and when it
    // fills its buffer again); a second read of a place gets the same sound, not new sound, or the
    // stream would run ahead of the game and its buffer would run dry.
    std::vector<int16_t> shadow;   // the sample data's frames, as written
    uint64_t frontier = 0;         // frames written in all (counting every loop): the next new one
    // reads per second (to see how the game reads: steadily or in bursts)
    unsigned long long second_ms = 0;
    uint64_t second_bytes = 0, second_reads = 0;
};

std::mutex g_mx;
std::unordered_map<HANDLE, Station> g_stations;   // by the game's handle of the .dat

bool read_at(HANDLE h, uint64_t at, void* out, size_t size)
{
    OVERLAPPED ov{};
    ov.Offset = (DWORD)at;
    ov.OffsetHigh = (DWORD)(at >> 32);
    DWORD got = 0;
    return ReadFile(h, out, (DWORD)size, &got, &ov) && got == size;
}

// The .fat beside the .dat: FAT2 version 5 (Gibbed.Dunia2). Every entry stored uncompressed (scheme 0)
// is a candidate for the sound bank.
std::vector<std::pair<uint64_t, uint64_t>> stored_entries(const std::wstring& fat_path, std::vector<uint64_t>* packed)
{
    std::vector<std::pair<uint64_t, uint64_t>> out;
    FILE* f = _wfopen(fat_path.c_str(), L"rb");
    if (!f) return out;
    std::vector<uint8_t> d;
    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
    fclose(f);
    auto u32 = [&](size_t at) { uint32_t v = 0; if (at + 4 <= d.size()) memcpy(&v, &d[at], 4); return v; };
    if (d.size() < 16 || u32(0) != 0x46415432u || u32(4) != 5) return out;
    const uint32_t count = u32(12);
    for (size_t i = 0, at = 16; i < count && at + 24 <= d.size(); ++i, at += 24) {
        const uint32_t a = u32(at), c = u32(at + 16), o = u32(at + 20);
        const uint64_t offset = (uint64_t(o) << 2) | ((c & 0xC0000000u) >> 30);
        if ((a & 3) != 0) {
            packed->push_back(offset);
            continue;
        }
        out.push_back({offset, c & 0x3FFFFFFFu});
    }
    return out;
}

// FSB5 bank at `at`: is it 16-bit PCM? Fills the sample data range and format.
bool pcm_bank(HANDLE h, uint64_t at, uint64_t size, Station& st)
{
    uint8_t hdr[0x48] = {};
    if (!read_at(h, at, hdr, sizeof hdr) || memcmp(hdr, "FSB5", 4) != 0) return false;
    uint32_t version, samples, sample_headers, names, data, mode;
    memcpy(&version, hdr + 4, 4);
    memcpy(&samples, hdr + 8, 4);
    memcpy(&sample_headers, hdr + 12, 4);
    memcpy(&names, hdr + 16, 4);
    memcpy(&data, hdr + 20, 4);
    memcpy(&mode, hdr + 24, 4);
    const uint32_t header = version == 0 ? 0x40 : 0x3C;
    logf("  bank at %llu: FSB5 v%u, %u sample(s), codec %u, %u bytes of sample data", (unsigned long long)at, version,
         samples, mode, data);
    if (mode != 2) return false;   // 2 = PCM16
    uint64_t first = 0;
    memcpy(&first, hdr + header, 8);
    static const unsigned kRates[] = {4000, 8000, 11000, 11025, 16000, 22050, 24000, 32000, 44100, 48000, 96000};
    const unsigned rate_code = (unsigned)((first >> 1) & 0xF);
    st.rate = rate_code < 11 ? kRates[rate_code] : 48000;
    st.channels = (unsigned)((first >> 5) & 3) + 1;
    st.data_lo = at + header + sample_headers + names;
    st.data_hi = std::min<uint64_t>(st.data_lo + data, at + size);
    return st.data_hi > st.data_lo;
}

// A TuneinCrew station's .dat being opened: is its bank one of ours (PCM16)?
void consider(HANDLE h, const std::wstring& path)
{
    if (h == INVALID_HANDLE_VALUE || !h) return;
    const std::wstring p = lower(path);
    if (p.find(L"\\mods\\tuneincrew") == std::wstring::npos || p.size() < 9 || p.compare(p.size() - 9, 9, L"_data.dat") != 0)
        return;
    const std::wstring fat = path.substr(0, path.size() - 4) + L".fat";
    std::string name = narrow(path.substr(path.find_last_of(L"\\/") + 1));
    if (name.rfind("Radio_", 0) == 0 || name.rfind("radio_", 0) == 0) name = name.substr(6);
    name = name.substr(0, name.find('_'));
    // A handle of our own for the checks: the game's one keeps its file pointer.
    HANDLE mine = o_CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (mine == INVALID_HANDLE_VALUE) return;
    logf("station %s: %s", name.c_str(), narrow(path).c_str());
    Station st;
    st.name = name;
    bool ours = false;
    std::vector<uint64_t> packed;
    for (const auto& [at, size] : stored_entries(fat, &packed))
        if (pcm_bank(mine, at, size, st)) { ours = true; break; }
    // A bank that was packed (LZO) is read whole into memory at once: nothing to stream into.
    bool packed_bank = false;
    for (uint64_t at : packed) {
        char head[64] = {};
        if (read_at(mine, at, head, sizeof head))
            for (size_t i = 0; i + 4 <= sizeof head; ++i)
                if (memcmp(head + i, "FSB5", 4) == 0) packed_bank = true;
    }
    o_CloseHandle(mine);
    if (!ours) {
        if (packed_bank)
            logf("  its sound bank is packed (the track compressed well), so the game loads it whole: make the "
                 "station from a track that does not pack, such as tools\\online_station_track.wav");
        else
            logf("  not a PCM bank: left alone");
        return;
    }
    logf("  ours: %u Hz, %u channel(s), sample data at %llu..%llu (%.1f s)", st.rate, st.channels,
         (unsigned long long)st.data_lo, (unsigned long long)st.data_hi,
         double(st.data_hi - st.data_lo) / (2.0 * st.channels * st.rate));
    Online* found = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        const auto on = g_online.find(lower_a(name));
        if (on != g_online.end()) found = on->second.get();
    }
    if (!found) {
        logf("  no link for %s in TheCrewOnlineRadio.ini: it plays a test tone", lower_a(name).c_str());
    } else {
        st.online = found;
        if (st.online->rate != st.rate) {
            st.online->rate = st.rate;
            st.online->feed.configure(st.rate, kKeepSeconds);
        }
        logf("  plays %s", st.online->url.c_str());
    }
    std::lock_guard<std::mutex> lk(g_mx);
    g_stations[h] = st;
}

// The station's sound: its stream, or (no link for it) beeps, 440 Hz, half a second on, half off.
void make_sound(Station& st, int16_t* out, size_t frames)
{
    if (st.online) {
        if (st.channels == 2) {
            st.online->feed.read(out, frames * 2);
        } else {
            std::vector<int16_t> two(frames * 2);
            st.online->feed.read(two.data(), two.size());
            for (size_t f = 0; f < frames; ++f)
                for (unsigned c = 0; c < st.channels; ++c) out[f * st.channels + c] = (int16_t)((two[f * 2] + two[f * 2 + 1]) / 2);
        }
        st.frames += frames;
        return;
    }
    const double step = 2.0 * 3.14159265358979 * 440.0 / st.rate;
    for (size_t f = 0; f < frames; ++f, ++st.frames) {
        const bool on = (st.frames / (st.rate / 2)) % 2 == 0;
        const int16_t v = on ? (int16_t)(std::sin(st.phase) * 8000.0) : 0;
        st.phase += step;
        if (st.phase > 6.28318530717959) st.phase -= 6.28318530717959;
        for (unsigned c = 0; c < st.channels; ++c) out[f * st.channels + c] = v;
    }
}

// Sound for `frames` frames read at frame `pos` of the sample data (the bank loops over it): the part
// read before within the last few seconds again, the rest new.
void place_sound(Station& st, uint64_t pos, int16_t* out, size_t frames)
{
    const uint64_t loop = (st.data_hi - st.data_lo) / (2ull * st.channels);
    if (!loop) return;
    const size_t ch = st.channels;
    if (st.shadow.size() != loop * ch) st.shadow.assign(loop * ch, 0);
    // The frame count `a` this read starts at: pos plus whole loops, nearest to the frontier.
    const uint64_t here = st.frontier % loop;
    uint64_t a = st.frontier - here + pos;   // same loop as the frontier
    if (a > st.frontier) a = a >= loop ? a - loop : a;   // just before it, in the loop before
    if (a > st.frontier || st.frontier - a > (uint64_t)st.rate * 3) {
        // Not a read of the last 3 seconds again: a fresh start here (the station was just turned on,
        // or FMOD jumped): new sound from this place on.
        a = st.frontier + (pos + loop - here) % loop;
        st.frontier = a;
    }
    size_t done = 0;
    if (a < st.frontier) {   // already written: the same again
        const size_t again = (size_t)std::min<uint64_t>(frames, st.frontier - a);
        for (size_t f = 0; f < again; ++f) {
            const uint64_t p = (a + f) % loop;
            memcpy(out + f * ch, &st.shadow[p * ch], ch * sizeof(int16_t));
        }
        done = again;
    }
    if (done < frames) {
        const size_t fresh = frames - done;
        make_sound(st, out + done * ch, fresh);
        for (size_t f = 0; f < fresh; ++f) {
            const uint64_t p = (st.frontier + f) % loop;
            memcpy(&st.shadow[p * ch], out + (done + f) * ch, ch * sizeof(int16_t));
        }
        st.frontier += fresh;
    }
}

// ---- hooks ------------------------------------------------------------------------------------
HANDLE WINAPI my_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags,
                             HANDLE tmpl)
{
    const HANDLE h = o_CreateFileW(name, access, share, sa, disp, flags, tmpl);
    if (name) consider(h, name);
    return h;
}

BOOL WINAPI my_CloseHandle(HANDLE h)
{
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_stations.erase(h);
    }
    return o_CloseHandle(h);
}

NTSTATUS NTAPI my_NtReadFile(HANDLE h, HANDLE ev, PIO_APC_ROUTINE apc, PVOID ctx, PIO_STATUS_BLOCK iosb, PVOID buf,
                             ULONG len, PLARGE_INTEGER off, PULONG key)
{
    bool ours = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        ours = g_stations.count(h) != 0;
    }
    if (!ours) return o_NtReadFile(h, ev, apc, ctx, iosb, buf, len, off, key);

    int64_t at = -1;
    if (off && off->QuadPart >= 0) {
        at = off->QuadPart;
    } else {
        LARGE_INTEGER zero{}, pos{};
        if (SetFilePointerEx(h, zero, &pos, FILE_CURRENT)) at = pos.QuadPart;
    }
    const NTSTATUS st = o_NtReadFile(h, ev, apc, ctx, iosb, buf, len, off, key);
    if (st != 0 || !iosb || at < 0) return st;   // only reads done at once (the game's are)
    const uint64_t got = iosb->Information;

    std::lock_guard<std::mutex> lk(g_mx);
    const auto it = g_stations.find(h);
    if (it == g_stations.end()) return st;
    Station& s = it->second;
    const uint64_t lo = std::max<uint64_t>((uint64_t)at, s.data_lo), hi = std::min<uint64_t>((uint64_t)at + got, s.data_hi);
    if (lo < hi) {
        // Whole frames from the start of the sample data on.
        const uint64_t frame = 2ull * s.channels;
        uint64_t first = lo + (frame - (lo - s.data_lo) % frame) % frame;
        const uint64_t frames = first < hi ? (hi - first) / frame : 0;
        if (frames) place_sound(s, (first - s.data_lo) / frame,
                                reinterpret_cast<int16_t*>(static_cast<uint8_t*>(buf) + (first - (uint64_t)at)), frames);
        s.second_bytes += hi - lo;
        ++s.second_reads;
    }
    const unsigned long long now = GetTickCount64();
    if (now - s.second_ms >= 10000) {
        if (s.second_reads)
            logf("station %s: %llu read(s), %llu bytes of sound in the last %.1f s%s%s", s.name.c_str(),
                 (unsigned long long)s.second_reads, (unsigned long long)s.second_bytes,
                 s.second_ms ? (now - s.second_ms) / 1000.0 : 0.0, s.online ? ", ready now: " : "",
                 s.online ? (std::to_string(s.online->feed.queued() * 1000 / std::max(1u, s.rate)) + " ms").c_str() : "");
        s.second_ms = now;
        s.second_reads = s.second_bytes = 0;
    }
    return st;
}

template <class T> bool hook(const wchar_t* module, const char* name, void* detour, T* original)
{
    HMODULE m = GetModuleHandleW(module);
    void* target = m ? reinterpret_cast<void*>(GetProcAddress(m, name)) : nullptr;
    if (!target || MH_CreateHook(target, detour, reinterpret_cast<void**>(original)) != MH_OK ||
        MH_EnableHook(target) != MH_OK) {
        logf("hook %s: failed", name);
        return false;
    }
    return true;
}

// ---- song titles ----------------------------------------------------------------------------
// The station's one track carries marks for a name instead of its title and artist:
// "@TCR:<id>:T....." and "@TCR:<id>:A....." (100 characters, see README.md). The game keeps the texts
// somewhere in its memory once it has read the station; the plugin looks for the marks now and then,
// and writes the stream's song over every copy it finds, in the room the mark had.
//
// Memory is read and written under SEH, and a copy is written again only if it still holds exactly
// what was last written there (the game may have freed and reused the place).

bool guarded_copy(void* dst, const void* src, size_t n)
{
#ifdef _MSC_VER
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
#else
    memcpy(dst, src, n);
    return true;
#endif
}

// Where '@' starts "@TCR:" (bytes) or the same in UTF-16 in [p, p+n): up to `max` places into `out`.
size_t find_marks_raw(const uint8_t* p, size_t n, uintptr_t* out, uint8_t* wide, size_t max)
{
    size_t found = 0;
#ifdef _MSC_VER
    __try {
#endif
        const uint8_t* end = p + n;
        const uint8_t* q = p;
        while (found < max && q + 10 <= end) {
            q = static_cast<const uint8_t*>(memchr(q, '@', (size_t)(end - 10 - q) + 1));
            if (!q) break;
            if (q[1] == 'T' && q[2] == 'C' && q[3] == 'R' && q[4] == ':') { out[found] = (uintptr_t)q; wide[found++] = 0; }
            else if (q[1] == 0 && q[2] == 'T' && q[3] == 0 && q[4] == 'C' && q[5] == 0 && q[6] == 'R' && q[7] == 0 &&
                     q[8] == ':' && q[9] == 0) { out[found] = (uintptr_t)q; wide[found++] = 1; }
            ++q;
        }
#ifdef _MSC_VER
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
#endif
    return found;
}

uint64_t fnv(const uint8_t* p, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

struct Spot {
    uintptr_t addr = 0;
    bool wide = false;
    std::string id;     // station, lower case
    char kind = 0;      // 'T' title, 'A' artist
    size_t cap = 0;     // characters of room (the mark's length, without its end)
    uint64_t hash = 0;  // of the bytes that should be there now (the mark, then what was written)
    unsigned seq = ~0u; // the song written (now_playing_seq), ~0 = none yet
};

constexpr size_t kMaxMark = 400;

bool writable(DWORD protect)
{
    return (protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) && !(protect & PAGE_GUARD);
}

bool readable(DWORD protect)
{
    return (protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                       PAGE_EXECUTE_WRITECOPY)) && !(protect & (PAGE_GUARD | PAGE_NOACCESS));
}

// A mark found at `addr`: its station, kind and room. false = not one of ours after all.
bool read_mark(uintptr_t addr, bool wide, Spot& sp)
{
    const size_t unit = wide ? 2 : 1;
    uint8_t buf[(kMaxMark + 1) * 2];
    if (!guarded_copy(buf, reinterpret_cast<const void*>(addr), sizeof buf)) {
        // near the region's end: a smaller piece
        if (!guarded_copy(buf, reinterpret_cast<const void*>(addr), 64 * unit)) return false;
        memset(buf + 64 * unit, 0, sizeof buf - 64 * unit);
    }
    auto at = [&](size_t i) -> unsigned { return wide ? (unsigned)(buf[2 * i] | (buf[2 * i + 1] << 8)) : buf[i]; };
    size_t i = 5;
    std::string id;
    while (i < 16 && at(i) && at(i) != ':') id += (char)tolower((int)at(i)), ++i;
    bool ok = at(i) == ':' && !id.empty() && (at(i + 1) == 'T' || at(i + 1) == 'A');
    char kind = ok ? (char)at(i + 1) : 0;
    size_t len = 0;
    while (ok && len <= kMaxMark && at(len)) ++len;
    ok = ok && len <= kMaxMark && len >= 16;
    if (ok) {
        sp.addr = addr; sp.wide = wide; sp.id = id; sp.kind = kind; sp.cap = len;
        sp.hash = fnv(buf, len * unit);
    }
    SecureZeroMemory(buf, sizeof buf);   // no copy of a mark left behind for the next search to find
    return ok;
}

std::vector<Spot> g_spots;          // the titles thread's own: copies it writes to
std::vector<uintptr_t> g_told;      // copies it can't write to, already in the log

void describe(const Spot& sp, const MEMORY_BASIC_INFORMATION& mi)
{
    uint8_t before[32] = {};
    guarded_copy(before, reinterpret_cast<const void*>(sp.addr - sizeof before), sizeof before);
    char hex[3 * sizeof before + 1] = {};
    for (size_t i = 0; i < sizeof before; ++i) snprintf(hex + 3 * i, 4, "%02X ", before[i]);
    std::string lenfield;
    for (size_t off = 4; off <= sizeof before; off += 4) {   // a length kept beside the text?
        uint32_t v;
        memcpy(&v, before + sizeof before - off, 4);
        if (v == sp.cap || v == sp.cap + 1) lenfield += " len=" + std::to_string(v) + "@-" + std::to_string(off);
    }
    const char* type = mi.Type == MEM_IMAGE ? "image" : mi.Type == MEM_MAPPED ? "mapped" : "private";
    logf("titles: %s of %s at %p (%s, protect %lX, %zu chars %s)%s, before: %s", sp.kind == 'T' ? "title" : "artist",
         sp.id.c_str(), reinterpret_cast<void*>(sp.addr), type, mi.Protect, sp.cap, sp.wide ? "UTF-16" : "8-bit",
         lenfield.c_str(), hex);
}

void scan_marks(HMODULE self)
{
    // Our own module is no place to look (and holds no marks: the search is spelled out by letters).
    MEMORY_BASIC_INFORMATION own{};
    VirtualQuery(self, &own, sizeof own);
    const uintptr_t own_base = (uintptr_t)own.AllocationBase;
    const uint32_t t0 = GetTickCount();
    constexpr size_t kMax = 256;
    uintptr_t at[kMax];
    uint8_t wide[kMax];
    uint64_t bytes = 0;
    size_t found = 0, fresh = 0;
    MEMORY_BASIC_INFORMATION mi{};
    for (uintptr_t a = 0x10000; a < 0x7FFFFFFF0000ull && VirtualQuery(reinterpret_cast<void*>(a), &mi, sizeof mi);
         a = (uintptr_t)mi.BaseAddress + mi.RegionSize) {
        if (mi.State != MEM_COMMIT || !readable(mi.Protect) || (uintptr_t)mi.AllocationBase == own_base) continue;
        bytes += mi.RegionSize;
        const size_t n = find_marks_raw(static_cast<const uint8_t*>(mi.BaseAddress), mi.RegionSize, at, wide, kMax);
        for (size_t i = 0; i < n; ++i) {
            ++found;
            if (std::any_of(g_spots.begin(), g_spots.end(), [&](const Spot& s) { return s.addr == at[i]; }) ||
                std::find(g_told.begin(), g_told.end(), at[i]) != g_told.end())
                continue;
            Spot sp;
            if (!read_mark(at[i], wide[i] != 0, sp)) continue;
            describe(sp, mi);
            // Only the game's own memory (not a file mapped in for writing, which would change the file).
            if (!writable(mi.Protect) || mi.Type == MEM_MAPPED) {
                if (g_told.size() < 4096) g_told.push_back(at[i]);
                continue;
            }
            g_spots.push_back(sp);
            ++fresh;
        }
    }
    static unsigned scans = 0;
    if (fresh || ++scans <= 3)
        logf("titles: looked through %llu MB in %u ms: %zu mark(s), %zu new", (unsigned long long)(bytes >> 20),
             GetTickCount() - t0, found, fresh);
}

// The bytes for `text` in the room of `sp`: as much as fits, the rest zero.
std::vector<uint8_t> fill(const Spot& sp, const std::string& text)
{
    const size_t unit = sp.wide ? 2 : 1;
    std::vector<uint8_t> out(sp.cap * unit, 0);
    if (sp.wide) {
        std::wstring w(text.size() + 1, L'\0');
        const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), w.data(), (int)w.size());
        w.resize(n > 0 ? (size_t)n : 0);
        if (w.size() > sp.cap) w.resize(sp.cap);
        memcpy(out.data(), w.data(), w.size() * 2);
    } else {
        size_t n = std::min(text.size(), sp.cap);
        while (n < text.size() && n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) --n;   // whole UTF-8 letters
        memcpy(out.data(), text.data(), n);
    }
    return out;
}

// A song name that is really a file name: "Some_Band_-_Some_Song.mp3" -> "Some Band - Some Song".
std::string tidy(std::string t)
{
    static const char* const kExt[] = {".mp3", ".flac", ".ogg", ".opus", ".m4a", ".aac", ".wav"};
    for (const char* e : kExt) {
        const size_t n = strlen(e);
        if (t.size() > n && lower_a(t.substr(t.size() - n)) == e) { t.resize(t.size() - n); break; }
    }
    if (t.find(' ') == std::string::npos && t.find('_') != std::string::npos)
        std::replace(t.begin(), t.end(), '_', ' ');
    return trim(t);
}

// Returns false when a copy went away (the game may make another: worth a look soon).
bool write_titles()
{
    bool all_there = true;
    for (auto it = g_spots.begin(); it != g_spots.end();) {
        Spot& sp = *it;
        const auto on = g_online.find(sp.id);
        if (on == g_online.end()) { ++it; continue; }
        fm::RadioEngine& e = on->second->engine;
        const unsigned seq = e.now_playing_seq();
        if (seq == sp.seq) { ++it; continue; }
        const fm::NowPlaying np = e.now_playing();
        std::string artist = tidy(np.artist), title = tidy(np.title.empty() ? np.text : np.title);
        if (artist.empty()) {
            const size_t dash = title.find(" - ");
            if (dash != std::string::npos) { artist = title.substr(0, dash); title = title.substr(dash + 3); }
        }
        if (title.empty()) title = "...";
        const std::vector<uint8_t> bytes = fill(sp, sp.kind == 'T' ? title : artist);
        // Still ours? (the same bytes as last time)
        std::vector<uint8_t> now(bytes.size());
        const bool same = guarded_copy(now.data(), reinterpret_cast<const void*>(sp.addr), now.size()) &&
                          fnv(now.data(), now.size()) == sp.hash;
        SecureZeroMemory(now.data(), now.size());
        if (!same || !guarded_copy(reinterpret_cast<void*>(sp.addr), bytes.data(), bytes.size())) {
            logf("titles: the %s of %s at %p is gone", sp.kind == 'T' ? "title" : "artist", sp.id.c_str(),
                 reinterpret_cast<void*>(sp.addr));
            it = g_spots.erase(it);
            all_there = false;
            continue;
        }
        sp.hash = fnv(bytes.data(), bytes.size());
        if (sp.seq == ~0u || sp.kind == 'T')
            logf("titles: %s at %p: %s", sp.id.c_str(), reinterpret_cast<void*>(sp.addr),
                 (sp.kind == 'T' ? title : artist).c_str());
        sp.seq = seq;
        ++it;
    }
    return all_there;
}

DWORD WINAPI titles(void* self)
{
    Sleep(15000);
    uint32_t last_scan = 0;
    for (;;) {
        // Every 15 s until the station's texts are found, then once a minute (the game keeps them).
        const uint32_t every = g_spots.empty() ? 15000 : 60000;
        if (!last_scan || GetTickCount() - last_scan > every) {
            scan_marks(static_cast<HMODULE>(self));
            last_scan = GetTickCount();
            if (!last_scan) last_scan = 1;
        }
        if (!write_titles()) last_scan = 0;   // one went away: look again now
        Sleep(250);
    }
}

// The streams: started in a thread of their own (not under the loader lock), kept alive by it.
DWORD WINAPI streams(void* dir_ptr)
{
    const std::wstring dir = *static_cast<std::wstring*>(dir_ptr);
    delete static_cast<std::wstring*>(dir_ptr);
    std::vector<std::pair<std::string, std::string>> stations;
    const Settings set = load_ini(dir + L"\\TheCrewOnlineRadio.ini", stations);
    fm::RadioEngine::set_radio_level(set.level, set.boost);
    fm::RadioEngine::set_stream_codepage(set.codepage);
    fm::ff_init(&logf, dir, set.auto_download);   // ffmpeg only if a station needs it
    for (const auto& [id, url] : stations) {
        Online* o = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_mx);
            auto& slot = g_online[id];
            if (slot) continue;
            slot = std::make_unique<Online>();
            o = slot.get();
            o->id = id;
            o->url = url;
            o->feed.configure(48000, kKeepSeconds);
        }
        fm::Station st;
        st.name = std::wstring(id.begin(), id.end());
        st.url = url;
        o->engine.set_wheel_feed(&o->feed);
        o->engine.start(&logf, {st}, {}, false, 100, 0);
        o->engine.set_playing(true);
        logf("stream %s: %s", id.c_str(), url.c_str());
    }
    if (stations.empty()) logf("no stations in TheCrewOnlineRadio.ini yet: the stations play a test tone");
    else if (set.titles) {
        if (HANDLE t = CreateThread(nullptr, 0, &titles, g_self, 0, nullptr)) {
            SetThreadPriority(t, THREAD_PRIORITY_BELOW_NORMAL);
            CloseHandle(t);
        }
    }
    for (;;) {   // the engines pause when nobody calls this (they were made for a game tick)
        for (auto& [id, o] : g_online) o->engine.heartbeat();
        Sleep(100);
    }
}

void start(HMODULE self)
{
    g_self = self;
    logf("The Crew online radio, game folder %s", narrow(module_dir(nullptr)).c_str());
    if (MH_Initialize() != MH_OK) {
        logf("MinHook did not start");
        return;
    }
    const bool ok = hook(L"kernelbase.dll", "CreateFileW", reinterpret_cast<void*>(&my_CreateFileW), &o_CreateFileW) &&
                    hook(L"kernelbase.dll", "CloseHandle", reinterpret_cast<void*>(&my_CloseHandle), &o_CloseHandle) &&
                    hook(L"ntdll.dll", "NtReadFile", reinterpret_cast<void*>(&my_NtReadFile), &o_NtReadFile);
    logf(ok ? "ready: waiting for the game to open the stations" : "not all hooks in: off");
    if (!ok) return;
    // The streams before the game opens its stations: g_online is filled in the thread, the game opens
    // the .dat files a few seconds after the start.
    if (HANDLE t = CreateThread(nullptr, 0, &streams, new std::wstring(module_dir(self)), 0, nullptr)) CloseHandle(t);
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        const std::wstring dir = module_dir(module);
        std::vector<std::pair<std::string, std::string>> unused;
        const std::wstring log = dir + L"\\TheCrewOnlineRadio.log";
        if (load_ini(dir + L"\\TheCrewOnlineRadio.ini", unused).log) g_log = _wfopen(log.c_str(), L"w");
        else _wremove(log.c_str());   // no old log left lying about as if it were this run's
        start(module);   // right away: the game opens its files early
    }
    return TRUE;
}
