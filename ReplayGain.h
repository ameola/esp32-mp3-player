#pragma once
// Volume levelling: a song's ReplayGain, read when it starts (no library
// rebuild). From, in order of trust: ID3v2 TXXX frames
// (REPLAYGAIN_TRACK_GAIN, foobar2000, MusicBee, Picard...), an APEv2 tag at
// the end (mp3gain's default), or the LAME header's "radio" gain, which the
// encoder computes itself.
#include <Arduino.h>

struct ReplayGain {
  bool hasTrack = false, hasAlbum = false;
  float trackDb = 0, albumDb = 0;
  float trackPeak = 0, albumPeak = 0;  // 1.0 full scale; 0 unknown
  char source = 0;                     // 'I' ID3v2, 'A' APEv2, 'L' LAME header; 0 none
};

// startCluster/fileSize open the file without a name lookup (0: by path).
// audioStart: the first MPEG frame (the LAME header is in it).
bool readReplayGain(const String &path, uint32_t startCluster, uint32_t fileSize, uint32_t audioStart,
                    ReplayGain &out);
