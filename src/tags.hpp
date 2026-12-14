// tags.hpp  --  read song title / artist from music file tags (no game code, no Windows code).
//
// Supported: MP3 (ID3v2.2/2.3/2.4, ID3v1), FLAC (Vorbis comment block), OGG Vorbis (comment
// header), WAV (RIFF LIST/INFO and an embedded "id3 " chunk). Text comes back as UTF-8.
#pragma once

#include <cstdio>
#include <string>

namespace fm {

struct TrackTags {
    std::string title;
    std::string artist;
};

// Reads tags from an open file (any position; the file position is changed). Returns true if a
// title or an artist was found. Never throws; a damaged or truncated tag just yields nothing.
bool read_tags(FILE* f, TrackTags& out);

// "Artist - Title", "Title", or fallback (usually the file name) when the tags are empty.
std::string format_track(const TrackTags& t, const std::string& fallback);

} // namespace fm
