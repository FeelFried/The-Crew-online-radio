// The Crew online radio - step 0: a scout.
//
// Loaded into The Crew by the Ultimate ASI Loader. It changes nothing in the game: it only writes to
// TheCrewOnlineRadio.log which files of the radio stations the game opens and how it reads them, so
// we can see where to put the live stream.
//
//  * At start: the entries of every mod .fat file in data_win32\mods (where each file sits in its .dat).
//  * Files opened whose path names a radio station (Radio_*, *.fsb, *.fev) or a mods\*.dat.
//  * Every read of those files (offset, size, thread), through ntdll!NtReadFile: whichever way the
//    game reads (ReadFile, overlapped, ReadFileEx), it ends there.

#include <windows.h>
#include <winternl.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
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

HMODULE self_module()
{
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&self_module), &m);
    return m;
}

// ---- the mods' .fat files -------------------------------------------------------------------
// FAT2 version 5 (Gibbed.Dunia2): per entry {u32 size<<2|scheme, u32, u64 name hash, u32 csize|off_lo<<30, u32 off>>2}.
void dump_fat(const std::wstring& path)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return;
    std::vector<uint8_t> d;
    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n);
    fclose(f);
    auto u32 = [&](size_t at) { uint32_t v = 0; if (at + 4 <= d.size()) memcpy(&v, &d[at], 4); return v; };
    if (d.size() < 16 || u32(0) != 0x46415432u) {   // "2TAF"
        logf("fat %s: not a FAT2 file", narrow(path).c_str());
        return;
    }
    const uint32_t version = u32(4);
    if (version != 5) {
        logf("fat %s: version %u (only 5 is read)", narrow(path).c_str(), version);
        return;
    }
    const uint32_t count = u32(12);
    logf("fat %s: %u entries", narrow(path).c_str(), count);
    size_t at = 16;
    for (uint32_t i = 0; i < count && at + 24 <= d.size(); ++i, at += 24) {
        const uint32_t a = u32(at), c = u32(at + 16), o = u32(at + 20);
        uint64_t hash = 0;
        memcpy(&hash, &d[at + 8], 8);
        const uint64_t offset = (uint64_t(o) << 2) | ((c & 0xC0000000u) >> 30);
        logf("  entry %2u hash %016llx scheme %u size %u packed %u at %llu..%llu", i, (unsigned long long)hash, a & 3,
             (a & 0xFFFFFFFCu) >> 2, c & 0x3FFFFFFFu, (unsigned long long)offset,
             (unsigned long long)(offset + (c & 0x3FFFFFFFu)));
    }
}

void dump_mod_fats(const std::wstring& game_dir)
{
    const std::wstring mods = game_dir + L"\\data_win32\\mods";
    WIN32_FIND_DATAW fd;
    HANDLE dirs = FindFirstFileW((mods + L"\\*").c_str(), &fd);
    if (dirs == INVALID_HANDLE_VALUE) {
        logf("no mods folder at %s", narrow(mods).c_str());
        return;
    }
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        const std::wstring dir = mods + L"\\" + fd.cFileName;
        WIN32_FIND_DATAW ff;
        HANDLE files = FindFirstFileW((dir + L"\\*.fat").c_str(), &ff);
        if (files == INVALID_HANDLE_VALUE) continue;
        do dump_fat(dir + L"\\" + ff.cFileName);
        while (FindNextFileW(files, &ff));
        FindClose(files);
    } while (FindNextFileW(dirs, &fd));
    FindClose(dirs);
}

// ---- watched files --------------------------------------------------------------------------
struct Watched {
    std::string path;
    uint64_t reads = 0, bytes = 0, lo = ~0ull, hi = 0;
    unsigned long long summary_ms = 0;
};
std::mutex g_mx;
std::unordered_map<HANDLE, Watched> g_files;
std::atomic<int> g_read_lines{0};
constexpr int kReadLinesMax = 3000;   // full detail for this many reads, then summaries only

bool interesting(const std::wstring& path)
{
    const std::wstring p = lower(path);
    if (p.find(L"radio_") != std::wstring::npos) return true;
    if (p.size() > 4 && (p.compare(p.size() - 4, 4, L".fsb") == 0 || p.compare(p.size() - 4, 4, L".fev") == 0)) return true;
    return p.find(L"\\mods\\") != std::wstring::npos && p.size() > 4 && p.compare(p.size() - 4, 4, L".dat") == 0;
}

void watch(HANDLE h, const std::wstring& path, const char* how)
{
    if (h == INVALID_HANDLE_VALUE || !h || !interesting(path)) return;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        g_files[h] = Watched{narrow(path)};
    }
    logf("open (%s) %p tid %lu: %s", how, h, GetCurrentThreadId(), narrow(path).c_str());
}

// ---- hooks ------------------------------------------------------------------------------------
using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileA_t = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFile2_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, DWORD, LPCREATEFILE2_EXTENDED_PARAMETERS);
using CloseHandle_t = BOOL(WINAPI*)(HANDLE);
using NtReadFile_t = NTSTATUS(NTAPI*)(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG,
                                      PLARGE_INTEGER, PULONG);
CreateFileW_t o_CreateFileW = nullptr;
CreateFileA_t o_CreateFileA = nullptr;
CreateFile2_t o_CreateFile2 = nullptr;
CloseHandle_t o_CloseHandle = nullptr;
NtReadFile_t o_NtReadFile = nullptr;

HANDLE WINAPI my_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags,
                             HANDLE tmpl)
{
    const HANDLE h = o_CreateFileW(name, access, share, sa, disp, flags, tmpl);
    if (name) {
        char how[64];
        snprintf(how, sizeof how, "CreateFileW flags %08lx", flags);
        watch(h, name, how);
    }
    return h;
}

HANDLE WINAPI my_CreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags,
                             HANDLE tmpl)
{
    const HANDLE h = o_CreateFileA(name, access, share, sa, disp, flags, tmpl);
    if (name) {
        wchar_t w[MAX_PATH * 2] = {};
        MultiByteToWideChar(CP_ACP, 0, name, -1, w, MAX_PATH * 2);
        char how[64];
        snprintf(how, sizeof how, "CreateFileA flags %08lx", flags);
        watch(h, w, how);
    }
    return h;
}

HANDLE WINAPI my_CreateFile2(LPCWSTR name, DWORD access, DWORD share, DWORD disp, LPCREATEFILE2_EXTENDED_PARAMETERS ext)
{
    const HANDLE h = o_CreateFile2(name, access, share, disp, ext);
    if (name) watch(h, name, "CreateFile2");
    return h;
}

BOOL WINAPI my_CloseHandle(HANDLE h)
{
    bool was = false;
    Watched w;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        const auto it = g_files.find(h);
        if (it != g_files.end()) {
            was = true;
            w = it->second;
            g_files.erase(it);
        }
    }
    if (was)
        logf("close %p: %s (%llu reads, %llu bytes, offsets %llu..%llu)", h, w.path.c_str(), (unsigned long long)w.reads,
             (unsigned long long)w.bytes, (unsigned long long)(w.reads ? w.lo : 0), (unsigned long long)w.hi);
    return o_CloseHandle(h);
}

NTSTATUS NTAPI my_NtReadFile(HANDLE h, HANDLE ev, PIO_APC_ROUTINE apc, PVOID ctx, PIO_STATUS_BLOCK iosb, PVOID buf,
                             ULONG len, PLARGE_INTEGER off, PULONG key)
{
    bool watched = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        watched = g_files.count(h) != 0;
    }
    if (!watched) return o_NtReadFile(h, ev, apc, ctx, iosb, buf, len, off, key);

    // Where the read starts: the offset given, or (a synchronous read without one) the file pointer.
    int64_t at = -1;
    if (off && off->QuadPart >= 0) {
        at = off->QuadPart;
    } else {
        LARGE_INTEGER zero{}, pos{};
        if (SetFilePointerEx(h, zero, &pos, FILE_CURRENT)) at = pos.QuadPart;
    }
    const NTSTATUS st = o_NtReadFile(h, ev, apc, ctx, iosb, buf, len, off, key);

    const unsigned long long now = GetTickCount64();
    Watched snap;
    std::string path;
    bool summary = false;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        auto it = g_files.find(h);
        if (it == g_files.end()) return st;
        Watched& w = it->second;
        path = w.path;
        ++w.reads;
        w.bytes += len;
        if (at >= 0) {
            w.lo = std::min<uint64_t>(w.lo, (uint64_t)at);
            w.hi = std::max<uint64_t>(w.hi, (uint64_t)at + len);
        }
        if (now - w.summary_ms > 10000) {
            w.summary_ms = now;
            summary = true;
            snap = w;
        }
    }
    if (g_read_lines.fetch_add(1) < kReadLinesMax)
        logf("read %p tid %lu at %lld len %lu (%s%s) status %08lx: %s", h, GetCurrentThreadId(), (long long)at, len,
             off ? "offset given" : "file pointer", ev || apc ? ", async" : "", (unsigned long)st, path.c_str());
    if (summary)
        logf("so far %p %s: %llu reads, %llu bytes, offsets %llu..%llu", h, snap.path.c_str(), (unsigned long long)snap.reads,
             (unsigned long long)snap.bytes, (unsigned long long)snap.lo, (unsigned long long)snap.hi);
    return st;
}

template <class T> bool hook(const wchar_t* module, const char* name, void* detour, T* original)
{
    HMODULE m = GetModuleHandleW(module);
    void* target = m ? reinterpret_cast<void*>(GetProcAddress(m, name)) : nullptr;
    if (!target) {
        logf("hook %s: not found in %s", name, narrow(module).c_str());
        return false;
    }
    if (MH_CreateHook(target, detour, reinterpret_cast<void**>(original)) != MH_OK || MH_EnableHook(target) != MH_OK) {
        logf("hook %s: failed", name);
        return false;
    }
    logf("hook %s!%s at %p", narrow(module).c_str(), name, target);
    return true;
}

DWORD WINAPI start(void*)
{
    const std::wstring game_dir = module_dir(nullptr);
    logf("The Crew online radio scout: game folder %s", narrow(game_dir).c_str());
    if (MH_Initialize() != MH_OK) {
        logf("MinHook did not start");
        return 0;
    }
    hook(L"kernelbase.dll", "CreateFileW", reinterpret_cast<void*>(&my_CreateFileW), &o_CreateFileW);
    hook(L"kernelbase.dll", "CreateFileA", reinterpret_cast<void*>(&my_CreateFileA), &o_CreateFileA);
    hook(L"kernelbase.dll", "CreateFile2", reinterpret_cast<void*>(&my_CreateFile2), &o_CreateFile2);
    hook(L"kernelbase.dll", "CloseHandle", reinterpret_cast<void*>(&my_CloseHandle), &o_CloseHandle);
    hook(L"ntdll.dll", "NtReadFile", reinterpret_cast<void*>(&my_NtReadFile), &o_NtReadFile);
    dump_mod_fats(game_dir);
    logf("watching; turn on one of your radio stations in the game");
    return 0;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        g_log = _wfopen((module_dir(module) + L"\\TheCrewOnlineRadio.log").c_str(), L"w");
        // Right away: the game may open its files early.
        start(nullptr);
    }
    return TRUE;
}
