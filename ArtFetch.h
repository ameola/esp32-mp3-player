#pragma once
// Album art downloads (MusicBrainz search, Cover Art Archive 250 px front
// cover), artist photos (Deezer search, 250 px) and, with Lyrics on,
// songs' lyrics (LRCLIB, into LyricStore). Pictures go into
// LIB_DIR "/art/xx/<key>.jpg"; albums and artists without one get a
// "<key>.no" marker, retried after 30 days. <key> is a hash of album artist
// and album name, so the cache survives library rebuilds.
//
// Runs in a background task on core 0. With PSRAM it also runs while music
// plays (TLS's big buffers go to PSRAM). Without (WROOM-32), only while no
// music plays: WiFi and TLS need about 90 KB, which the player only has with
// the audio engine released (audioReleaseEngine); pressing play then stops a
// download within a few seconds and rebuilds the engine
// (audioSetBeforeRestore hook).
#include <Arduino.h>

void artFetchInit();                  // once, in setup()
void artFetchSetEnabled(bool on);     // per-card setting (CardSettings)
bool artFetchEnabled();
// Call every loop while the player screen is up: starts a pass when the
// player has been idle for a while and the library isn't being updated.
void artFetchTick();
void artFetchNow();                   // start a pass without waiting (Serial "artfetch")
// Test (Serial "artartists"): a pass that starts at the artist steps; the
// albums skipped are looked at by the next pass.
void artFetchArtistsNow();
// Test (Serial "artpictures"): a pass that starts at the picture steps
// (album covers), past the lyrics.
void artFetchPicturesNow();
void artFetchStop();                  // blocks until WiFi is off again
bool artFetchRunning();
// Asks for a song's lyrics first in the next pass (the playing song, when
// it has none yet). Passes still only run while no music plays.
void artLyricsWant(uint32_t songId);
// Goes up each time a pass saves lyrics (the player reloads the playing
// song's).
uint32_t artLyricsSaved();
// Progress for the status corner ("Art\n12%"), "" when not running.
String artFetchStatus();
// Thumbnail keys (ThumbStore) of an album's cover and an artist's photo; 0
// for none (no album name, "Unknown Artist").
uint32_t artAlbumKey(const char *albumArtist, const char *album);
uint32_t artArtistKey(const char *artist);
// Cache path of an artist's photo ("" for "Unknown Artist"; it may not exist).
String artArtistPhotoPath(const char *artist);
// Cache path of an album's cover ("" if the name is empty).
String artCoverPath(const char *albumArtist, const char *album);

// Firmware update from the GitHub releases of UPDATE_REPO (Config.h), over
// the saved WiFi. Check first; install downloads the newer release into the
// other app slot (pause the music first: flash writes stall the decoder).
// UPD_INSTALLED: it boots on the next restart.
enum UpdateState : uint8_t { UPD_IDLE, UPD_CHECKING, UPD_CURRENT, UPD_AVAILABLE, UPD_DOWNLOADING, UPD_INSTALLED, UPD_FAILED };
void artUpdateCheck();
void artUpdateInstall();
UpdateState artUpdateState();
uint8_t artUpdatePercent();     // while downloading
String artUpdateVersion();      // the latest release's tag, once checked
String artUpdateError();        // UPD_FAILED: why
