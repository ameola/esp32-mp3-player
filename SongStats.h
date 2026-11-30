#pragma once
// What the player knows about songs from playing them: favourites, play
// counts, when each last played (Recently / Most played), and each song's
// measured loudness (volume levelling). Keyed by artist and title
// (LyricStore::key), so it outlives library rebuilds, which renumber songs.
//
// /.mp3player/plays.dat: a header, then 16-byte records in the order songs
// were first seen; all of it in PSRAM, one record written back per change.
#include <Arduino.h>
#include <vector>

#include "PsramBuf.h"

namespace SongStats {

using KeyList = std::vector<uint32_t, PsramAllocator<uint32_t>>;

void begin();  // after the card is mounted
uint32_t key(const String &artist, const String &title);

bool isFavorite(uint32_t key);
void setFavorite(uint32_t key, bool on);
void notePlayed(uint32_t key);  // a play counted (after 30 s, or half a short song)
uint16_t plays(uint32_t key);

// Measured loudness (LUFS) and peak (1.0 full scale). False if not measured.
bool loudness(uint32_t key, float &lufs, float &peak);
void setLoudness(uint32_t key, float lufs, float peak);
uint32_t measuredCount();
// The median of the measured songs' loudness (for songs not measured yet);
// false with fewer than 5 measured.
bool medianLoudness(float &lufs);

// Keys for the lists: favourites (any order), recently played (newest
// first), most played (most first, then newest). At most `limit`.
void favorites(KeyList &out);
void recent(KeyList &out, size_t limit);
void mostPlayed(KeyList &out, size_t limit);
uint32_t favoriteCount();
uint32_t playedCount();

uint32_t version();  // changes with every change (list caches)

}  // namespace SongStats
