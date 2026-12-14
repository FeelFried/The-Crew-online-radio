# The Crew online radio

Internet radio streams as radio stations in The Crew (2014), through an ASI plugin: the stream's
sound, and the song playing on it as the station's track and artist.

## How it works

The Crew reads a TuneinCrew station's music straight out of the station's `.dat` while it plays
(the FMOD sound bank is stored there uncompressed). When the game reads the sound of a station whose
bank is plain 16-bit PCM, the plugin writes its own sound over what was read. Nothing in the game or
in FMOD is patched.

The station's one track has marks instead of a title and artist. The game keeps those texts in its
memory; the plugin finds them and writes the stream's current song there whenever it changes.

## The stations

### Making one (TuneinCrew https://github.com/Telonof/TuneinCrew)

1. In TuneinCrew's `Assets\template.fdp`, in the `<soundbank>` block named `Radio_` (near the end of
   the file), change two lines (keep a copy of the original file for your usual stations):

       <_PC_banktype>DecompressedSample</_PC_banktype>   ->   <_PC_banktype>Stream</_PC_banktype>
       <_PC_format>VORBIS</_PC_format>                     ->   <_PC_format>PCM</_PC_format>

2. Give TuneinCrew a project like `tools\station_template.xml`, one `<radio>` per online station:
   - `<id>`: 4 letters or digits of your choice; it is the station's name in
     `TheCrewOnlineRadio.ini` (case doesn't matter) and the end of its mod folder's name
     (`data_win32\mods\TuneinCrewABCD`).
   - `<name>`, `<logo>`: what the game shows for the station.
   - one `<song>`, whose `<file>` is `tools\empty.wav` (30 seconds of very quiet noise,
     48 kHz stereo). It has to be a track that doesn't pack: TuneinCrew compresses the sound bank
     when it can, and the game then loads it whole into memory instead of reading it as it plays (the
     log says so if it happened).
   - the song's `<name>` and `<artist>`: the marks `@TCR:ABCD:T` and `@TCR:ABCD:A` (with the
     station's id), filled up with dots. The plugin writes the stream's title and artist over them;
     a mark's length is the room the text gets (16 to 400 characters; 100 in the template). Without
     them the station still plays, with whatever was written there.
3. Install the .zip with PitCrew as usual.

### Their streams (TheCrewOnlineRadio.ini)

Next to the plugin; made on the first start. One line per station, as many as you like:

Example:

    abcd=https://ice2.somafm.com/groovesalad-128-mp3
    efgh=https://tavr.tvstitch.com/KissFM

MP3 streams play right away; AAC, OGG/Opus and HLS need ffmpeg, which is downloaded once into the
`tools` folder next to the plugin. A station of this kind without a line plays a test tone.

Every station's stream plays from the start of the game to its end, so the game finds its sound
ready whenever it reads it (each stream costs its bit rate in network traffic all the time, they loaded all in once on game start and active until you quit).

Settings, in the `[settings]` section:

| setting | default | |
|---|---|---|
| `auto_download` | 1 | download ffmpeg when a station needs it |
| `level` | 1 | bring every station to the same, normal music level |
| `boost` | 0 | extra loudness in dB on top of that |
| `codepage` | 0 | code page of song titles a station doesn't send as UTF-8: 0 = guess, or e.g. 1251, 1252 |
| `titles` | 1 | show the stream's song as the track and artist (0 = leave the marks' texts alone) |
| `log` | 1 | write `TheCrewOnlineRadio.log` (0 = no log) |

Song titles come from the stream itself (its ICY metadata): a station that only sends its own name
shows that. "Artist - Title" is split in two; file names (`Some_Band_-_Some_Song.mp3`) are tidied up.

## Build (Visual Studio 2022, x64)

    cmake -B build -A x64
    cmake --build build --config Release

The plugin is `build\Release\TheCrewOnlineRadio.asi`.

## Install

1. Ultimate ASI Loader https://github.com/ThirteenAG/Ultimate-ASI-Loader, x64: its `dinput8.dll` goes in the game folder renamed to `version.dll` (the
   game folder's `dinput8.dll` is The Crew Unlimited's: leave it).
2. `TheCrewOnlineRadio.asi` in the game folder.
3. Log: `TheCrewOnlineRadio.log` next to it (`log=0` in the ini turns it off).

## Licences

MinHook (third_party/minhook): BSD 2-clause, by Tsuda Kageyu. dr_mp3 / dr_flac / dr_wav, stb_vorbis:
public domain / MIT-0. The radio engine comes from GTA6 Custom Radio.

#PS

100% Made by our god and saviour Claude AI 
