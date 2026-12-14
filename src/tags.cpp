// tags.cpp  --  minimal, bounds-checked tag readers for the formats Custom can play.
//
// Only TITLE and ARTIST are read. Every length read from a file is checked against what is left,
// so a damaged tag gives an empty result instead of a crash. Big frames/blocks we don't need
// (cover art) are skipped with fseek rather than read.

#include "tags.hpp"

#include <cstdint>
#include <cstring>
#include <vector>

namespace fm {
namespace {

constexpr size_t kMaxText = 256;            // longest title/artist we keep (bytes of UTF-8)
constexpr uint32_t kMaxFrame = 64 * 1024;   // biggest text frame/comment we read
constexpr uint32_t kMaxBlock = 1024 * 1024; // biggest comment block we read (some embed art)

// ---- file helpers --------------------------------------------------------------------------
bool seek(FILE* f, long long off)
{
    if (off < 0 || off > 0x7FFFFFFFll) return false;
    return fseek(f, (long)off, SEEK_SET) == 0;
}

bool read_at(FILE* f, long long off, void* buf, size_t n)
{
    return seek(f, off) && fread(buf, 1, n, f) == n;
}

long long file_size(FILE* f)
{
    if (fseek(f, 0, SEEK_END) != 0) return -1;
    return ftell(f);
}

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint32_t le32(const uint8_t* p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }
uint32_t syncsafe(const uint8_t* p) { return (uint32_t)(p[0] & 0x7F) << 21 | (uint32_t)(p[1] & 0x7F) << 14 | (uint32_t)(p[2] & 0x7F) << 7 | (p[3] & 0x7F); }

// ---- text helpers --------------------------------------------------------------------------
void put_utf8(std::string& s, uint32_t c)
{
    if (c < 0x80) s += (char)c;
    else if (c < 0x800) { s += (char)(0xC0 | c >> 6); s += (char)(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { s += (char)(0xE0 | c >> 12); s += (char)(0x80 | (c >> 6 & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
    else { s += (char)(0xF0 | c >> 18); s += (char)(0x80 | (c >> 12 & 0x3F)); s += (char)(0x80 | (c >> 6 & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
}

bool valid_utf8(const uint8_t* p, size_t n)
{
    size_t i = 0;
    while (i < n) {
        const uint8_t c = p[i];
        size_t k;   // continuation bytes
        if (c < 0x80) k = 0;
        else if ((c & 0xE0) == 0xC0 && c >= 0xC2) k = 1;
        else if ((c & 0xF0) == 0xE0) k = 2;
        else if ((c & 0xF8) == 0xF0 && c <= 0xF4) k = 3;
        else return false;
        if (k > n - i - 1) return false;
        for (size_t j = 1; j <= k; ++j)
            if ((p[i + j] & 0xC0) != 0x80) return false;
        i += k + 1;
    }
    return true;
}

// Bytes that are either UTF-8 or Latin-1 (taggers disagree): keep valid UTF-8, convert the rest.
std::string from_8bit(const uint8_t* p, size_t n)
{
    if (valid_utf8(p, n)) return std::string(reinterpret_cast<const char*>(p), n);
    std::string s;
    for (size_t i = 0; i < n; ++i) put_utf8(s, p[i]);
    return s;
}

std::string from_utf16(const uint8_t* p, size_t n, bool big_endian)
{
    std::string s;
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t c = big_endian ? (uint32_t)(p[i] << 8 | p[i + 1]) : (uint32_t)(p[i + 1] << 8 | p[i]);
        if (c >= 0xD800 && c < 0xDC00 && i + 3 < n) {
            const uint32_t lo = big_endian ? (uint32_t)(p[i + 2] << 8 | p[i + 3]) : (uint32_t)(p[i + 3] << 8 | p[i + 2]);
            if (lo >= 0xDC00 && lo < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); i += 2; }
            else c = 0xFFFD;
        } else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        put_utf8(s, c);
    }
    return s;
}

// Control characters become spaces, ends are trimmed, length is capped on a character boundary.
std::string clean(std::string s)
{
    for (auto& ch : s)
        if ((unsigned char)ch < 0x20) ch = ' ';
    const size_t a = s.find_first_not_of(' ');
    if (a == std::string::npos) return {};
    s = s.substr(a, s.find_last_not_of(' ') - a + 1);
    if (s.size() > kMaxText) {
        size_t n = kMaxText;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) --n;
        s.resize(n);
    }
    return s;
}

void add_value(std::string& dst, const std::string& v)
{
    const std::string c = clean(v);
    if (c.empty()) return;
    if (!dst.empty()) {
        if (dst == c) return;
        dst += ", ";
    }
    dst += c;
    dst = clean(dst);
}

// ---- ID3v2 ---------------------------------------------------------------------------------
// Text frame body: encoding byte + one or more terminated strings (v2.4 allows several values).
std::string id3_text(const uint8_t* p, size_t n)
{
    if (n < 1) return {};
    const uint8_t enc = p[0];
    ++p; --n;
    std::string out;
    if (enc == 0 || enc == 3) {
        size_t start = 0;
        for (size_t i = 0; i <= n; ++i) {
            if (i == n || p[i] == 0) {
                add_value(out, from_8bit(p + start, i - start));
                start = i + 1;
            }
        }
    } else if (enc == 1 || enc == 2) {
        size_t start = 0;
        for (size_t i = 0; i <= n; i += 2) {
            if (i + 1 >= n || (p[i] == 0 && p[i + 1] == 0)) {
                const uint8_t* s = p + start;
                size_t len = (i + 1 >= n ? n : i) - start;
                bool be = enc == 2;
                if (enc == 1 && len >= 2) {
                    if (s[0] == 0xFF && s[1] == 0xFE) { be = false; s += 2; len -= 2; }
                    else if (s[0] == 0xFE && s[1] == 0xFF) { be = true; s += 2; len -= 2; }
                }
                add_value(out, from_utf16(s, len, be));
                start = i + 2;
                if (i + 1 >= n) break;
            }
        }
    }
    return out;
}

void id3_unsync(std::vector<uint8_t>& b)
{
    size_t w = 0;
    for (size_t r = 0; r < b.size(); ++r) {
        b[w++] = b[r];
        if (b[r] == 0xFF && r + 1 < b.size() && b[r + 1] == 0x00) ++r;
    }
    b.resize(w);
}

// The tag body is read either straight from the file or, for whole-tag unsynchronisation,
// from a de-unsynchronised copy in memory.
struct Body {
    FILE* f = nullptr;
    long long base = 0;
    std::vector<uint8_t> mem;
    bool in_mem = false;
    uint32_t size = 0;
    bool read(uint32_t pos, void* out, uint32_t n) const
    {
        if (pos > size || n > size - pos) return false;
        if (in_mem) { memcpy(out, mem.data() + pos, n); return true; }
        return read_at(f, base + pos, out, n);
    }
};

// Parses an ID3v2 tag that starts at file offset `at`. Returns the full tag length (0 = none).
uint32_t parse_id3v2(FILE* f, long long at, TrackTags& t)
{
    uint8_t h[10];
    if (!read_at(f, at, h, 10) || memcmp(h, "ID3", 3) != 0) return 0;
    const uint8_t ver = h[3], flags = h[5];
    if (ver < 2 || ver > 4 || (h[6] | h[7] | h[8] | h[9]) & 0x80) return 0;
    const uint32_t size = syncsafe(h + 6);
    const uint32_t total = size + 10 + ((ver == 4 && (flags & 0x10)) ? 10 : 0);
    if (ver == 2 && (flags & 0x40)) return total;   // v2.2 compression: no known scheme

    Body b;
    b.f = f;
    b.base = at + 10;
    b.size = size;
    if ((flags & 0x80) && ver < 4) {
        if (size > 8u * 1024 * 1024) return total;
        b.mem.resize(size);
        if (!read_at(f, b.base, b.mem.data(), size)) return total;
        id3_unsync(b.mem);
        b.size = (uint32_t)b.mem.size();
        b.in_mem = true;
    }

    uint32_t pos = 0;
    if (ver >= 3 && (flags & 0x40)) {   // extended header
        uint8_t e[4];
        if (!b.read(0, e, 4)) return total;
        pos = ver == 3 ? be32(e) + 4 : syncsafe(e);
    }

    std::string artist2;   // TPE2 (album artist), used only when TPE1 is missing
    const uint32_t hlen = ver == 2 ? 6 : 10;
    while (pos + hlen <= b.size) {
        uint8_t fh[10];
        if (!b.read(pos, fh, hlen) || fh[0] == 0) break;   // padding
        uint32_t fsize;
        uint16_t fflags = 0;
        if (ver == 2) fsize = (uint32_t)fh[3] << 16 | (uint32_t)fh[4] << 8 | fh[5];
        else {
            const bool plain = ver == 3 || (fh[4] | fh[5] | fh[6] | fh[7]) & 0x80;   // iTunes wrote plain sizes in v2.4
            fsize = plain ? be32(fh + 4) : syncsafe(fh + 4);
            fflags = (uint16_t)(fh[8] << 8 | fh[9]);
        }
        pos += hlen;
        if (fsize > b.size - pos) break;
        const uint32_t data = pos;
        pos += fsize;

        const char* want = nullptr;
        if (ver == 2) {
            if (!memcmp(fh, "TT2", 3)) want = "T";
            else if (!memcmp(fh, "TP1", 3)) want = "A";
            else if (!memcmp(fh, "TP2", 3)) want = "B";
        } else {
            if (!memcmp(fh, "TIT2", 4)) want = "T";
            else if (!memcmp(fh, "TPE1", 4)) want = "A";
            else if (!memcmp(fh, "TPE2", 4)) want = "B";
        }
        if (!want || fsize == 0 || fsize > kMaxFrame) continue;

        uint32_t skip = 0;
        bool frame_unsync = false;
        if (ver == 3) {
            if (fflags & 0x00C0) continue;   // compressed / encrypted
            if (fflags & 0x0020) skip += 1;  // grouping id
        } else if (ver == 4) {
            if (fflags & 0x000C) continue;   // compressed / encrypted
            if (fflags & 0x0040) skip += 1;  // grouping id
            if (fflags & 0x0001) skip += 4;  // data length indicator
            frame_unsync = (fflags & 0x0002) || (flags & 0x80);
        }
        if (skip >= fsize) continue;
        std::vector<uint8_t> buf(fsize - skip);
        if (!b.read(data + skip, buf.data(), (uint32_t)buf.size())) continue;
        if (frame_unsync) id3_unsync(buf);
        const std::string v = id3_text(buf.data(), buf.size());
        if (want[0] == 'T' && t.title.empty()) t.title = v;
        else if (want[0] == 'A' && t.artist.empty()) t.artist = v;
        else if (want[0] == 'B' && artist2.empty()) artist2 = v;
    }
    if (t.artist.empty()) t.artist = artist2;
    return total;
}

// ---- ID3v1 (last 128 bytes) ----------------------------------------------------------------
void parse_id3v1(FILE* f, long long fsize, TrackTags& t)
{
    if (fsize < 128) return;
    uint8_t b[128];
    if (!read_at(f, fsize - 128, b, 128) || memcmp(b, "TAG", 3) != 0) return;
    auto field = [&](size_t off) {
        size_t n = 0;
        while (n < 30 && b[off + n]) ++n;
        return clean(from_8bit(b + off, n));
    };
    if (t.title.empty()) t.title = field(3);
    if (t.artist.empty()) t.artist = field(33);
}

// ---- Vorbis comments (FLAC, OGG) -----------------------------------------------------------
bool key_is(const uint8_t* p, size_t eq, const char* key)
{
    const size_t n = strlen(key);
    if (eq != n) return false;
    for (size_t i = 0; i < n; ++i) {
        char c = (char)p[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (c != key[i]) return false;
    }
    return true;
}

void parse_vorbis_comments(const uint8_t* p, size_t n, TrackTags& t)
{
    std::string title, artist, album_artist;
    if (n < 4) return;
    const uint32_t vendor = le32(p);
    if (vendor > n - 4) return;
    size_t pos = 4 + vendor;
    if (n - pos < 4) return;
    uint32_t count = le32(p + pos);
    pos += 4;
    while (count-- > 0 && n - pos >= 4) {
        const uint32_t len = le32(p + pos);
        pos += 4;
        if (len > n - pos) break;   // truncated (e.g. we stopped reading inside cover art)
        const uint8_t* c = p + pos;
        pos += len;
        size_t eq = 0;
        while (eq < len && c[eq] != '=') ++eq;
        if (eq == len || len - eq - 1 > kMaxFrame) continue;
        const std::string v = from_8bit(c + eq + 1, len - eq - 1);
        if (key_is(c, eq, "TITLE")) add_value(title, v);
        else if (key_is(c, eq, "ARTIST")) add_value(artist, v);
        else if (key_is(c, eq, "ALBUMARTIST") || key_is(c, eq, "ALBUM ARTIST")) add_value(album_artist, v);
    }
    if (t.title.empty()) t.title = title;
    if (t.artist.empty()) t.artist = artist.empty() ? album_artist : artist;
}

// ---- FLAC ----------------------------------------------------------------------------------
void parse_flac(FILE* f, long long at, long long fsize, TrackTags& t)
{
    uint8_t m[4];
    if (!read_at(f, at, m, 4) || memcmp(m, "fLaC", 4) != 0) return;
    long long pos = at + 4;
    for (int blocks = 0; blocks < 128 && pos + 4 <= fsize; ++blocks) {
        uint8_t h[4];
        if (!read_at(f, pos, h, 4)) return;
        const bool last = h[0] & 0x80;
        const uint32_t len = (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
        pos += 4;
        if ((h[0] & 0x7F) == 4) {   // VORBIS_COMMENT
            const uint32_t n = len < kMaxBlock ? len : kMaxBlock;
            if (pos + n > fsize) return;
            std::vector<uint8_t> b(n);
            if (n && !read_at(f, pos, b.data(), n)) return;
            parse_vorbis_comments(b.data(), n, t);
            return;
        }
        pos += len;
        if (last) return;
    }
}

// ---- OGG: reassemble the second packet (comment header) of the first stream -----------------
void parse_ogg(FILE* f, long long fsize, TrackTags& t)
{
    std::vector<uint8_t> packet;
    int packet_no = 0;
    uint32_t serial = 0;
    bool have_serial = false;
    long long pos = 0;
    for (int pages = 0; pages < 512 && pos + 27 <= fsize; ++pages) {
        uint8_t h[27];
        if (!read_at(f, pos, h, 27) || memcmp(h, "OggS", 4) != 0) return;
        const uint32_t s = le32(h + 14);
        const uint8_t nseg = h[26];
        uint8_t lace[255];
        if (nseg && !read_at(f, pos + 27, lace, nseg)) return;
        long long data = pos + 27 + nseg;
        uint32_t page_len = 0;
        for (int i = 0; i < nseg; ++i) page_len += lace[i];
        pos = data + page_len;
        if (!have_serial) { serial = s; have_serial = true; }
        if (s != serial) continue;   // another logical stream

        for (int i = 0; i < nseg; ++i) {
            const uint32_t n = lace[i];
            if (packet_no == 1 && packet.size() < kMaxBlock && n) {
                const size_t old = packet.size();
                packet.resize(old + n);
                if (!read_at(f, data, packet.data() + old, n)) return;
            }
            data += n;
            if (n < 255) {   // packet ends here
                if (packet_no == 1) {
                    if (packet.size() > 7 && packet[0] == 3 && !memcmp(packet.data() + 1, "vorbis", 6))
                        parse_vorbis_comments(packet.data() + 7, packet.size() - 7, t);
                    else if (packet.size() > 8 && !memcmp(packet.data(), "OpusTags", 8))
                        parse_vorbis_comments(packet.data() + 8, packet.size() - 8, t);
                    return;
                }
                ++packet_no;
            }
        }
        if (packet_no == 1 && packet.size() >= kMaxBlock) {   // huge comment (art): use what we have
            if (packet.size() > 7 && packet[0] == 3 && !memcmp(packet.data() + 1, "vorbis", 6))
                parse_vorbis_comments(packet.data() + 7, packet.size() - 7, t);
            return;
        }
    }
}

// ---- WAV: LIST/INFO and an embedded ID3v2 chunk ---------------------------------------------
void parse_wav(FILE* f, long long fsize, TrackTags& t)
{
    std::string title, artist;
    long long pos = 12;
    for (int chunks = 0; chunks < 256 && pos + 8 <= fsize; ++chunks) {
        uint8_t h[8];
        if (!read_at(f, pos, h, 8)) break;
        const uint32_t len = le32(h + 4);
        const long long data = pos + 8;
        pos = data + len + (len & 1);
        if (data + len > fsize) break;
        if (!memcmp(h, "LIST", 4) && len >= 4 && len <= kMaxBlock) {
            std::vector<uint8_t> b(len);
            if (!read_at(f, data, b.data(), len) || memcmp(b.data(), "INFO", 4) != 0) continue;
            size_t p = 4;
            while (p + 8 <= b.size()) {
                const uint32_t n = le32(b.data() + p + 4);
                if (n > b.size() - p - 8) break;
                size_t vn = n;
                while (vn > 0 && b[p + 8 + vn - 1] == 0) --vn;
                const std::string v = from_8bit(b.data() + p + 8, vn);
                if (!memcmp(b.data() + p, "INAM", 4)) add_value(title, v);
                else if (!memcmp(b.data() + p, "IART", 4)) add_value(artist, v);
                p += 8 + n + (n & 1);
            }
        } else if (!memcmp(h, "id3 ", 4) || !memcmp(h, "ID3 ", 4)) {
            parse_id3v2(f, data, t);
        }
    }
    if (t.title.empty()) t.title = title;
    if (t.artist.empty()) t.artist = artist;
}

} // namespace

bool read_tags(FILE* f, TrackTags& out)
{
    out = {};
    if (!f) return false;
    const long long fsize = file_size(f);
    if (fsize < 12) return false;
    uint8_t m[12];
    if (!read_at(f, 0, m, 12)) return false;

    if (!memcmp(m, "fLaC", 4)) parse_flac(f, 0, fsize, out);
    else if (!memcmp(m, "OggS", 4)) parse_ogg(f, fsize, out);
    else if (!memcmp(m, "RIFF", 4) && !memcmp(m + 8, "WAVE", 4)) parse_wav(f, fsize, out);
    else {
        // MP3 (or a FLAC with an ID3v2 tag in front of it).
        const uint32_t len = parse_id3v2(f, 0, out);
        if (len) parse_flac(f, len, fsize, out);
        parse_id3v1(f, fsize, out);
    }
    out.title = clean(out.title);
    out.artist = clean(out.artist);
    return !out.title.empty() || !out.artist.empty();
}

std::string format_track(const TrackTags& t, const std::string& fallback)
{
    if (!t.title.empty() && !t.artist.empty()) return t.artist + " - " + t.title;
    if (!t.title.empty()) return t.title;
    return fallback;
}

} // namespace fm
