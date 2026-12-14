// youtube.cpp  --  YouTube / YouTube Music playlists for the Custom station (see youtube.hpp).
#include "youtube.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace fm {
namespace {

LogFn g_log = nullptr;
YtConfig g_cfg;
std::wstring g_tools, g_cache;
std::atomic<bool> g_ready{false};
std::atomic<bool> g_quit{false};
std::thread g_setup, g_cacher;
std::mutex g_mu;
std::condition_variable g_cv;
std::deque<std::string> g_queue;              // songs waiting to be cached
std::map<std::string, std::pair<std::string, ULONGLONG>> g_urls;   // id -> (audio URL, when)

#define L(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
std::wstring q(const std::wstring& s) { return L"\"" + s + L"\""; }

// ---- processes ------------------------------------------------------------------------------
// Starts cmd hidden with stdout on a pipe; returns the process and the pipe's read end.
// With in_write, the process's stdin is a pipe too and its write end comes back there.
bool spawn(const std::wstring& cmd, HANDLE& proc, HANDLE& out_read, HANDLE* in_write = nullptr)
{
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 20)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE in_rd = nullptr, in_wr = nullptr;
    if (in_write) {
        if (!CreatePipe(&in_rd, &in_wr, &sa, 1 << 16)) { CloseHandle(rd); CloseHandle(wr); return false; }
        SetHandleInformation(in_wr, HANDLE_FLAG_INHERIT, 0);
    }
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_rd;
    si.hStdOutput = wr;
    si.hStdError = nul;
    PROCESS_INFORMATION pi{};
    std::wstring c = cmd;
    const BOOL ok = CreateProcessW(nullptr, c.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                                   nullptr, g_tools.c_str(), &si, &pi);
    CloseHandle(wr);
    if (in_rd) CloseHandle(in_rd);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); if (in_wr) CloseHandle(in_wr); return false; }
    CloseHandle(pi.hThread);
    proc = pi.hProcess;
    out_read = rd;
    if (in_write) *in_write = in_wr;
    return true;
}

// Runs cmd and returns its stdout (and exit code). Gives up after timeout_ms.
bool run(const std::wstring& cmd, std::string& out, DWORD timeout_ms, DWORD* code = nullptr)
{
    HANDLE proc, rd;
    out.clear();
    if (!spawn(cmd, proc, rd)) return false;
    const ULONGLONG t0 = GetTickCount64();
    char buf[65536];
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;   // writer closed
        if (avail) {
            DWORD n = 0;
            if (!ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr) || !n) break;
            out.append(buf, n);
            continue;
        }
        if (WaitForSingleObject(proc, 20) == WAIT_OBJECT_0) {
            // Drain what is left.
            DWORD n = 0;
            while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
                   ReadFile(rd, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr) && n)
                out.append(buf, n);
            break;
        }
        if (GetTickCount64() - t0 > timeout_ms || g_quit) { TerminateProcess(proc, 1); break; }
    }
    DWORD c = 1;
    WaitForSingleObject(proc, 2000);
    GetExitCodeProcess(proc, &c);
    if (code) *code = c;
    CloseHandle(rd);
    CloseHandle(proc);
    return true;
}

std::wstring ytdlp_cmd(const std::wstring& args)
{
    return q(g_tools + L"\\yt-dlp.exe") + L" --no-config --no-warnings --js-runtimes " +
           q(L"deno:" + g_tools + L"\\deno.exe") + L" --ffmpeg-location " + q(g_tools) + L" " + args;
}

// ---- downloads ------------------------------------------------------------------------------
bool download(const std::wstring& url, const std::wstring& file)
{
    URL_COMPONENTS uc{sizeof uc};
    wchar_t host[256], path[4096];
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path; uc.dwUrlPathLength = 4096;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;
    HINTERNET ses = WinHttpOpen(L"GTA6CustomRadio/1.2", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    if (!ses) ses = WinHttpOpen(L"GTA6CustomRadio/1.2", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
    if (!ses) return false;
    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, nullptr, nullptr, nullptr,
                                             uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    bool ok = false;
    if (req && WinHttpSendRequest(req, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
        DWORD status = 0, sz = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
        if (status == 200) {
            const std::wstring tmp = file + L".download";
            if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
                std::vector<char> buf(1 << 16);
                unsigned long long total = 0, next_log = 20ull << 20;
                ok = true;
                for (;;) {
                    DWORD got = 0;
                    if (!WinHttpReadData(req, buf.data(), (DWORD)buf.size(), &got)) { ok = false; break; }
                    if (!got) break;
                    fwrite(buf.data(), 1, got, f);
                    total += got;
                    if (total >= next_log) { L("youtube: ... %llu MB", total >> 20); next_log += 20ull << 20; }
                    if (g_quit) { ok = false; break; }
                }
                fclose(f);
                if (ok) ok = MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
                if (!ok) DeleteFileW(tmp.c_str());
            }
        } else {
            L("youtube: download failed (HTTP %lu)", status);
        }
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}

bool find_file(const std::wstring& dir, const std::wstring& name, std::wstring& found, int depth = 0)
{
    if (depth > 4) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    do {
        const std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        const std::wstring full = dir + L"\\" + n;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ok = find_file(full, name, found, depth + 1);
        else if (_wcsicmp(n.c_str(), name.c_str()) == 0) { found = full; ok = true; }
    } while (!ok && FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

void remove_tree(const std::wstring& dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            const std::wstring full = dir + L"\\" + n;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(full);
            else DeleteFileW(full.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

// Downloads a zip and takes one exe out of it (Windows' own tar.exe unpacks zips).
bool fetch_from_zip(const std::wstring& url, const std::wstring& exe, const char* what)
{
    const std::wstring zip = g_tools + L"\\" + exe + L".zip";
    const std::wstring tmp = g_tools + L"\\unpack-" + exe;
    L("youtube: downloading %s ...", what);
    if (!download(url, zip)) { L("youtube: could not download %s", what); return false; }
    remove_tree(tmp);
    CreateDirectoryW(tmp.c_str(), nullptr);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::string out;
    DWORD code = 1;
    run(q(std::wstring(sys) + L"\\tar.exe") + L" -xf " + q(zip) + L" -C " + q(tmp), out, 600000, &code);
    std::wstring found;
    bool ok = find_file(tmp, exe, found) &&
              MoveFileExW(found.c_str(), (g_tools + L"\\" + exe).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
    remove_tree(tmp);
    DeleteFileW(zip.c_str());
    L(ok ? "youtube: %s ready" : "youtube: could not unpack %s", what);
    return ok;
}

// ffmpeg is needed by both YouTube and the internet radio: one download at a time.
std::mutex g_ff_mu;
bool g_ff_auto = true;
std::atomic<bool> g_ff_busy{false};
std::thread g_ff_thread;

bool fetch_ffmpeg()
{
    std::lock_guard<std::mutex> lk(g_ff_mu);
    if (exists(g_tools + L"\\ffmpeg.exe")) return true;
    return fetch_from_zip(L"https://github.com/yt-dlp/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl.zip",
                          L"ffmpeg.exe", "ffmpeg");
}

bool ensure_tools()
{
    CreateDirectoryW(g_tools.c_str(), nullptr);
    const bool had_ytdlp = exists(g_tools + L"\\yt-dlp.exe");
    bool ok = true;
    if (!had_ytdlp || !exists(g_tools + L"\\deno.exe") || !exists(g_tools + L"\\ffmpeg.exe")) {
        if (!g_cfg.auto_download) {
            L("youtube: yt-dlp.exe, deno.exe and ffmpeg.exe are needed in %s (auto download is off)",
              narrow(g_tools).c_str());
            return false;
        }
        L("youtube: first use: downloading the tools YouTube needs (about 150 MB, once)");
    }
    if (!had_ytdlp) {
        L("youtube: downloading yt-dlp ...");
        ok &= download(L"https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp.exe", g_tools + L"\\yt-dlp.exe");
        L(ok ? "youtube: yt-dlp ready" : "youtube: could not download yt-dlp");
    }
    if (ok && !exists(g_tools + L"\\deno.exe"))
        ok &= fetch_from_zip(L"https://github.com/denoland/deno/releases/latest/download/deno-x86_64-pc-windows-msvc.zip",
                             L"deno.exe", "deno");
    if (ok && !exists(g_tools + L"\\ffmpeg.exe"))
        ok &= fetch_ffmpeg();
    if (ok && had_ytdlp && g_cfg.auto_update) {
        std::string out;
        run(q(g_tools + L"\\yt-dlp.exe") + L" -U", out, 120000);
        if (out.find("Updated yt-dlp") != std::string::npos) L("youtube: yt-dlp updated");
    }
    return ok;
}

// ---- a small JSON reader (enough for yt-dlp's output) ---------------------------------------
struct Json {
    enum Kind { Null, Bool, Num, Str, Arr, Obj } kind = Null;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;
    const Json* get(const char* k) const
    {
        for (auto& [key, v] : obj) if (key == k) return &v;
        return nullptr;
    }
    std::string s(const char* k) const { const Json* v = get(k); return v && v->kind == Str ? v->str : std::string(); }
    double n(const char* k) const { const Json* v = get(k); return v && v->kind == Num ? v->num : 0; }
};

struct JsonParser {
    const char* p;
    const char* e;
    int depth = 0;
    void ws() { while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) ++p; }
    bool str(std::string& out)
    {
        if (p >= e || *p != '"') return false;
        ++p;
        while (p < e && *p != '"') {
            if (*p == '\\' && p + 1 < e) {
                ++p;
                switch (*p) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': case 'b': case 'f': break;
                case 'u': {
                    if (e - p < 5) return false;
                    unsigned cp = strtoul(std::string(p + 1, 4).c_str(), nullptr, 16);
                    p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && e - p >= 7 && p[1] == '\\' && p[2] == 'u') {
                        const unsigned lo = strtoul(std::string(p + 3, 4).c_str(), nullptr, 16);
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 63)); }
                    else if (cp < 0x10000) { out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | (cp >> 6 & 63)); out += (char)(0x80 | (cp & 63)); }
                    else { out += (char)(0xF0 | cp >> 18); out += (char)(0x80 | (cp >> 12 & 63)); out += (char)(0x80 | (cp >> 6 & 63)); out += (char)(0x80 | (cp & 63)); }
                    break;
                }
                default: out += *p;
                }
                ++p;
            } else {
                out += *p++;
            }
        }
        if (p >= e) return false;
        ++p;
        return true;
    }
    bool value(Json& v)
    {
        if (++depth > 64) return false;
        ws();
        if (p >= e) return false;
        bool ok = true;
        if (*p == '{') {
            v.kind = Json::Obj;
            ++p; ws();
            if (p < e && *p == '}') { ++p; }
            else for (;;) {
                std::string k;
                ws();
                if (!str(k)) { ok = false; break; }
                ws();
                if (p >= e || *p != ':') { ok = false; break; }
                ++p;
                v.obj.emplace_back(std::move(k), Json{});
                if (!value(v.obj.back().second)) { ok = false; break; }
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == '}') { ++p; break; }
                ok = false; break;
            }
        } else if (*p == '[') {
            v.kind = Json::Arr;
            ++p; ws();
            if (p < e && *p == ']') { ++p; }
            else for (;;) {
                v.arr.emplace_back();
                if (!value(v.arr.back())) { ok = false; break; }
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == ']') { ++p; break; }
                ok = false; break;
            }
        } else if (*p == '"') {
            v.kind = Json::Str;
            ok = str(v.str);
        } else if (!strncmp(p, "true", std::min<size_t>(4, e - p)) && e - p >= 4) { v.kind = Json::Bool; v.num = 1; p += 4; }
        else if (e - p >= 5 && !strncmp(p, "false", 5)) { v.kind = Json::Bool; p += 5; }
        else if (e - p >= 4 && !strncmp(p, "null", 4)) { p += 4; }
        else {
            char* end = nullptr;
            v.num = strtod(p, &end);
            if (end == p) ok = false;
            else { v.kind = Json::Num; p = end; }
        }
        --depth;
        return ok;
    }
};

YtTrack track_from(const Json& j)
{
    YtTrack t;
    t.id = j.s("id");
    t.title = j.s("title");
    t.duration = j.n("duration");
    std::string a = j.s("artist");
    if (a.empty()) a = j.s("channel");
    if (a.empty()) a = j.s("uploader");
    const std::string topic = " - Topic";
    if (a.size() > topic.size() && a.compare(a.size() - topic.size(), topic.size(), topic) == 0) a.resize(a.size() - topic.size());
    t.artist = a;
    // "Artist - Title" in the title of a normal upload: split it when the channel isn't the artist.
    const size_t sep = t.title.find(" - ");
    if (sep != std::string::npos && j.s("artist").empty() && j.s("channel").find(" - Topic") == std::string::npos) {
        t.artist = t.title.substr(0, sep);
        t.title = t.title.substr(sep + 3);
    }
    for (auto* s : {&t.title, &t.artist})
        for (auto& c : *s)
            if (c == '~') c = '-';
    return t;
}

std::vector<YtTrack> list(const std::string& url)
{
    std::vector<YtTrack> out;
    std::string json;
    DWORD code = 1;
    run(ytdlp_cmd(L"--flat-playlist -J " + q(widen(url))), json, 180000, &code);
    Json root;
    JsonParser ps{json.data(), json.data() + json.size()};
    if (json.empty() || !ps.value(root) || root.kind != Json::Obj) return out;
    if (const Json* entries = root.get("entries"); entries && entries->kind == Json::Arr) {
        for (const Json& e : entries->arr) {
            if (e.kind != Json::Obj) continue;
            YtTrack t = track_from(e);
            // Skip deleted / private videos in playlists.
            if (t.id.size() == 11 && t.title != "[Deleted video]" && t.title != "[Private video]") out.push_back(std::move(t));
        }
    } else {
        YtTrack t = track_from(root);
        if (!t.id.empty()) out.push_back(std::move(t));
    }
    return out;
}

// ---- disk cache -----------------------------------------------------------------------------
void prune_cache()
{
    struct F { std::wstring path; unsigned long long size; FILETIME used; };
    std::vector<F> files;
    unsigned long long total = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_cache + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const unsigned long long sz = (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        files.push_back({g_cache + L"\\" + fd.cFileName, sz, fd.ftLastWriteTime});
        total += sz;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    const unsigned long long limit = (unsigned long long)std::max(0, g_cfg.cache_mb) << 20;
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return CompareFileTime(&a.used, &b.used) < 0; });
    for (const F& f : files) {
        if (total <= limit) break;
        if (DeleteFileW(f.path.c_str())) total -= f.size;
    }
}

void cacher()
{
    for (;;) {
        std::string id;
        {
            std::unique_lock<std::mutex> lk(g_mu);
            g_cv.wait(lk, [] { return g_quit || !g_queue.empty(); });
            if (g_quit) return;
            id = g_queue.front();
            g_queue.pop_front();
        }
        std::wstring have;
        if (yt_cached(id, have)) continue;
        std::string out;
        DWORD code = 1;
        run(ytdlp_cmd(L"-f bestaudio/best --no-playlist --no-mtime -o " + q(g_cache + L"\\%(id)s.%(ext)s") + L" " +
                      q(L"https://www.youtube.com/watch?v=" + widen(id))),
            out, 600000, &code);
        if (yt_cached(id, have)) prune_cache();
    }
}

void setup(std::vector<std::string> urls, std::function<void(int, std::vector<YtTrack>)> on_list)
{
    if (!ensure_tools()) {
        L("youtube: the tools aren't available, so the YouTube playlists can't play (see the lines above)");
        for (size_t i = 0; i < urls.size(); ++i) on_list((int)i, {});
        return;
    }
    g_ready = true;
    if (g_cfg.cache_mb > 0) g_cacher = std::thread(cacher);
    for (size_t i = 0; i < urls.size() && !g_quit; ++i) {
        L("youtube: reading %s", urls[i].c_str());
        auto tracks = list(urls[i]);
        L("youtube: %zu song(s) in %s", tracks.size(), urls[i].c_str());
        on_list((int)i, std::move(tracks));
    }
}

} // namespace

void yt_start(LogFn log, const YtConfig& cfg, std::vector<std::string> urls,
              std::function<void(int, std::vector<YtTrack>)> on_list)
{
    g_log = log;
    g_cfg = cfg;
    g_tools = cfg.dir + L"\\tools";
    g_cache = cfg.dir + L"\\cache";
    CreateDirectoryW(g_cache.c_str(), nullptr);
    g_quit = false;
    g_setup = std::thread(setup, std::move(urls), std::move(on_list));
}

void yt_stop()
{
    g_quit = true;
    g_cv.notify_all();
    if (g_setup.joinable()) g_setup.join();
    if (g_cacher.joinable()) g_cacher.join();
}

bool yt_tools_ready() { return g_ready; }

void ff_init(LogFn log, const std::wstring& dir, bool auto_download)
{
    if (!g_log) g_log = log;
    if (g_tools.empty()) g_tools = dir + L"\\tools";
    g_ff_auto = auto_download;
}

bool ff_ready()
{
    if (g_tools.empty() || g_quit) return false;
    if (exists(g_tools + L"\\ffmpeg.exe")) return true;
    if (!g_ff_auto) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true))
            L("radio: this station needs ffmpeg.exe in %s (radio_auto_download is off)", narrow(g_tools).c_str());
        return false;
    }
    if (!g_ff_busy.exchange(true)) {
        if (g_ff_thread.joinable()) g_ff_thread.join();   // an earlier attempt that failed
        L("radio: this station isn't MP3: downloading ffmpeg to play it (about 100 MB, once)");
        g_ff_thread = std::thread([] {
            CreateDirectoryW(g_tools.c_str(), nullptr);
            if (!fetch_ffmpeg()) L("radio: could not get ffmpeg; only MP3 stations can play");
            // Allow another try a minute later, not on every reconnect.
            for (int i = 0; i < 600 && !g_quit && !exists(g_tools + L"\\ffmpeg.exe"); ++i) Sleep(100);
            g_ff_busy = false;
        });
    }
    return false;
}

void ff_stop()
{
    g_quit = true;
    if (g_ff_thread.joinable()) g_ff_thread.join();
}

bool yt_cached(const std::string& id, std::wstring& path)
{
    if (id.empty() || g_cache.empty()) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_cache + L"\\" + widen(id) + L".*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    do {
        const std::wstring n = fd.cFileName;
        const size_t dot = n.find_last_of(L'.');
        const std::wstring ext = dot == std::wstring::npos ? L"" : n.substr(dot);
        if (ext == L".part" || ext == L".ytdl" || ext == L".temp" || n.find(L".part-") != std::wstring::npos) continue;
        if (fd.nFileSizeLow == 0 && fd.nFileSizeHigh == 0) continue;
        path = g_cache + L"\\" + n;
        ok = true;
    } while (!ok && FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

std::string yt_resolve(const std::string& id)
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_urls.find(id);
        if (it != g_urls.end() && GetTickCount64() - it->second.second < 60ull * 60 * 1000) return it->second.first;
    }
    if (!g_ready) return {};
    std::string out;
    DWORD code = 1;
    run(ytdlp_cmd(L"-f bestaudio/best -g --no-playlist " + q(L"https://www.youtube.com/watch?v=" + widen(id))), out, 60000,
        &code);
    const size_t nl = out.find_first_of("\r\n");
    std::string url = out.substr(0, nl);
    if (url.rfind("http", 0) != 0) {
        L("youtube: could not get the audio for %s", id.c_str());
        return {};
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_urls[id] = {url, GetTickCount64()};
    return url;
}

void yt_prefetch(const std::vector<std::string>& ids)
{
    if (g_cfg.cache_mb <= 0 || !g_ready) return;
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& id : ids)
        if (!id.empty() && std::find(g_queue.begin(), g_queue.end(), id) == g_queue.end()) g_queue.push_back(id);
    while (g_queue.size() > 4) g_queue.pop_front();
    g_cv.notify_all();
}

bool PcmProcess::start(const std::string& input, double start_seconds, bool is_url)
{
    stop();
    std::wstring cmd = q(g_tools + L"\\ffmpeg.exe") + L" -hide_banner -loglevel error -nostdin";
    if (is_url) cmd += L" -reconnect 1 -reconnect_streamed 1 -reconnect_delay_max 5";
    if (start_seconds > 0.05) {
        wchar_t ss[32];
        swprintf(ss, 32, L" -ss %.3f", start_seconds);
        cmd += ss;
    }
    cmd += L" -i " + q(widen(input)) + L" -vn -f s16le -ac 2 -ar 48000 pipe:1";
    HANDLE proc, rd;
    if (!spawn(cmd, proc, rd)) return false;
    proc_ = proc;
    pipe_ = rd;
    return true;
}

bool PcmProcess::start_fed()
{
    stop();
    const std::wstring cmd = q(g_tools + L"\\ffmpeg.exe") +
                             L" -hide_banner -loglevel error -fflags +discardcorrupt -i pipe:0 -vn -f s16le -ac 2 -ar 48000 pipe:1";
    HANDLE proc, rd, in;
    if (!spawn(cmd, proc, rd, &in)) return false;
    proc_ = proc;
    pipe_ = rd;
    in_ = in;
    return true;
}

bool PcmProcess::write(const void* data, size_t bytes)
{
    const char* p = static_cast<const char*>(data);
    while (in_ && bytes) {
        DWORD n = 0;
        if (!WriteFile((HANDLE)in_, p, (DWORD)std::min<size_t>(bytes, 1 << 16), &n, nullptr) || !n) return false;
        p += n;
        bytes -= n;
    }
    return in_ != nullptr;
}

long long PcmProcess::available()
{
    if (!pipe_) return -1;
    DWORD avail = 0;
    if (!PeekNamedPipe((HANDLE)pipe_, nullptr, 0, nullptr, &avail, nullptr)) return -1;
    return avail;
}

size_t PcmProcess::read_bytes(void* out, size_t bytes)
{
    DWORD n = 0;
    if (!pipe_ || !bytes || !ReadFile((HANDLE)pipe_, out, (DWORD)bytes, &n, nullptr)) return 0;
    return n;
}

void PcmProcess::kill()
{
    if (proc_) TerminateProcess((HANDLE)proc_, 0);
}

size_t PcmProcess::read(int16_t* out, size_t frames)
{
    if (!pipe_) return 0;
    char* p = reinterpret_cast<char*>(out);
    size_t want = frames * 4, got = 0;
    while (got < want) {
        DWORD n = 0;
        if (!ReadFile((HANDLE)pipe_, p + got, (DWORD)(want - got), &n, nullptr) || n == 0) break;
        got += n;
    }
    return got / 4;
}

void PcmProcess::stop()
{
    if (proc_) {
        TerminateProcess((HANDLE)proc_, 0);
        WaitForSingleObject((HANDLE)proc_, 2000);
        CloseHandle((HANDLE)proc_);
        proc_ = nullptr;
    }
    if (pipe_) { CloseHandle((HANDLE)pipe_); pipe_ = nullptr; }
    if (in_) { CloseHandle((HANDLE)in_); in_ = nullptr; }
}

} // namespace fm
