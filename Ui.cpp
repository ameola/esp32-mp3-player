#include "Ui.h"

#include "ArtFetch.h"
#include "ArtView.h"
#include "Bluetooth.h"
#include "AudioPlayer.h"
#include "CardFile.h"
#include "Catalog.h"
#include "Config.h"
#include "Lcd.h"
#include "LibFormat.h"
#include "LibStore.h"
#include "LyricStore.h"
#include "Text.h"
#include "CardSettings.h"
#include "Keyboard.h"
#include "UiFont.h"
#include "UiTheme.h"
#include "WifiSetup.h"
#include <Preferences.h>
#include <algorithm>
#include <vector>
#include <SD.h>
#include <esp_heap_caps.h>
#include "ThumbStore.h"
#include "PsramBuf.h"
#include "ReplayGain.h"
#include "SongStats.h"

// ================================================================ Navigation model
// Each tab has its own stack of levels; switching tabs returns to where you
// were. A level is one list on screen.
enum ListKind : uint8_t {
  L_SONGS,          // all songs by title
  L_ARTISTS,        // all artists
  L_ARTIST_ALBUMS,  // param: artist id. "All songs" row, then the artist's albums
  L_ARTIST_SONGS,   // param: artist id. The artist's songs (album, track order)
  L_ALBUMS,         // all albums by name
  L_ALBUM_SONGS,    // param: album id. Track order
  L_FOLDER,         // param: folder id. Subfolders, then songs
  L_SETTINGS,       // the Settings tab: its groups
  L_SETTINGS_GROUP, // param: SettingGroup. Its settings
  L_SETTING_CHOICE, // param: SettingId. Its choices
  L_SEARCH,         // search results: a few of each category
  L_SEARCH_LIST,    // param: SearchCategory. All hits of one category
  L_BLUETOOTH,      // Settings > Bluetooth: the switch, the headphones, a scan's finds
  L_FAVORITES,      // songs hearted in Now Playing, by title
  L_RECENT,         // songs played lately, newest first
  L_MOST_PLAYED,    // songs played most, most first
};

enum RowKind : uint8_t { R_NONE, R_SONG, R_ARTIST, R_ALBUM, R_ALL_SONGS, R_FOLDER, R_SETTING,
                         R_HERO,      // page header (id: 0 top half, 1 bottom half)
                         R_ACTIONS,   // Play all / Shuffle
                         R_GROUP,     // Settings group (id: SettingGroup)
                         R_CHOICE,    // one choice of a setting (id: its index)
                         R_SECTION,   // search results: a category's heading (id: category)
                         R_MORE,      // search results: "See all" (id: category)
                         R_SLIDER,    // a setting set by dragging (id: SettingId)
                         R_BT,        // Settings > Bluetooth (id: BtRow, or BT_FOUND + found index)
                         R_LIST };    // the Songs tab's first rows: favourites, recent, most played (id: 0..2)

struct Level {
  ListKind kind = L_SONGS;
  uint32_t param = 0;
  int32_t top = 0;   // first visible row
  String title;      // for the trail
};

struct Row {
  RowKind kind = R_NONE;
  uint32_t id = 0;
  String line1, line2, right;
  uint32_t art = 0;   // artist, album and song rows: thumbnail key (artArtistKey, artAlbumKey); 0 none
  uint32_t art2 = 0;  // song rows: cover to try if `art` has none (compilations)
  uint16_t icon = 0;  // placeholder / settings icon (0: by kind)
  bool chevron = false;  // settings rows that open something
  bool checked = false;  // the current choice
};

#define MAX_NAV_DEPTH 12

struct Tab {
  const char *label;
  Level stack[MAX_NAV_DEPTH];
  uint8_t depth = 1;
};

static Tab tabs[TAB_COUNT];
static uint8_t activeTab = 0;

static Level &level() {
  Tab &t = tabs[activeTab];
  return t.stack[t.depth - 1];
}

// The Albums tab is a grid of covers, three to a row. The list machinery
// (scrolling, snapping, the strip) works on its rows as on any list's: a
// grid row is one list row, taller, so two fill the list area. (A grid row
// is taller than the canvas, so it's composed in slices.)
#define GRID_COLS 3
#define GRID_ROW_H (LIST_AREA_H / 2)  // 104
static bool isGrid(const Level &l) { return l.kind == L_ALBUMS; }
static int16_t listRowH() { return isGrid(level()) ? GRID_ROW_H : uiRowH(); }
#undef ROW_H
#define ROW_H (listRowH())

static void resetTabs() {
  static const char *const labels[TAB_COUNT] = {"Songs", "Artists", "Albums", "Folders", "Settings"};
  static const ListKind roots[TAB_COUNT] = {L_SONGS, L_ARTISTS, L_ALBUMS, L_FOLDER, L_SETTINGS};
  for (int t = 0; t < TAB_COUNT; t++) {
    tabs[t].label = labels[t];
    tabs[t].depth = 1;
    tabs[t].stack[0] = Level();
    tabs[t].stack[0].kind = roots[t];
    tabs[t].stack[0].param = 0;  // folder 0 is the card root
    tabs[t].stack[0].title = labels[t];
  }
}

// ---------------------------------------------------------------- Play context
// The list a song was started from; next/previous move through it.
enum CtxKind : uint8_t {
  CTX_NONE,
  CTX_TITLE,       // positions in title.idx
  CTX_ARTIST_IDX,  // positions in artist.idx (an artist's or album's songs)
  CTX_SONG_IDS,    // consecutive song ids (a folder's songs)
  CTX_NONE_IDX,    // positions in none.idx (the Albums tab's "none")
  CTX_SEARCH,      // song hits of the last search
  CTX_VIEW,        // the favourites / recent / most played list on screen (listIds)
  CTX_PLAYLIST,    // a copy of one, taken when it started playing (playListIds)
};

struct PlayContext {
  CtxKind kind = CTX_NONE;
  uint32_t start = 0;
  uint32_t count = 0;
};

static PlayContext playCtx;
static int32_t playIndex = -1;  // index of the playing song in playCtx
static Track current;           // the playing song
static uint32_t currentKey = 0; // its SongStats key (favourite, plays, loudness)
static String currentPath;

// The last search's results by category, and the results page: each
// category's heading, its first few hits, "See all" if there are more.
enum SearchCategory : uint8_t { SC_ARTISTS, SC_ALBUMS, SC_SONGS, SC_COUNT };
static std::vector<uint32_t> searchIds[SC_COUNT];  // artist ids, album ids, song ids
struct SearchEntry {
  uint8_t type;  // 0 heading, 1 hit, 2 "See all"
  uint8_t cat;
  uint16_t idx;  // hit: index in searchIds[cat]
};
static std::vector<SearchEntry> searchPage;
static String searchShown;  // the query the results are for

// Favourites, Recently played, Most played: song ids for the list on screen
// (rebuilt when the stats change), and a copy for the one playing (the
// order of "Recently played" changes as it plays).
using IdList = std::vector<uint32_t, PsramAllocator<uint32_t>>;
static IdList listIds, playListIds;
static SongStats::KeyList listKeys;  // listIds' stats keys (play counts)

static bool ctxSong(const PlayContext &c, uint32_t i, uint32_t &id) {
  if (i >= c.count) {
    return false;
  }
  switch (c.kind) {
    case CTX_TITLE: return Catalog::titleSong(c.start + i, id);
    case CTX_ARTIST_IDX: return Catalog::artistSong(c.start + i, id);
    case CTX_SONG_IDS: id = c.start + i; return true;
    case CTX_NONE_IDX: return Catalog::noneSong(c.start + i, id);
    case CTX_SEARCH:
      if (c.start + i >= searchIds[SC_SONGS].size()) return false;
      id = searchIds[SC_SONGS][c.start + i];
      return true;
    case CTX_VIEW:
    case CTX_PLAYLIST: {
      const IdList &ids = c.kind == CTX_VIEW ? listIds : playListIds;
      if (c.start + i >= ids.size()) return false;
      id = ids[c.start + i];
      return true;
    }
    default: return false;
  }
}

// ---------------------------------------------------------------- Shuffle and repeat
// Shuffle visits every song of the play context once, in a random order that
// starts at the song chosen. The order is a keyed permutation (a 4-round
// Feistel network over the next power of 4, cycle-walked into range), so it
// costs no memory however long the list, and runs backwards for "previous".
enum RepeatMode : uint8_t { REPEAT_OFF, REPEAT_ALL, REPEAT_ONE };
static bool shuffleOn = false;
static uint8_t repeatMode = REPEAT_OFF;
static uint32_t shuffleSeed = 1, shuffleOffset = 0, shufflePos = 0;

static uint32_t mix32(uint32_t x) {
  x ^= x >> 16;
  x *= 0x7feb352d;
  x ^= x >> 15;
  x *= 0x846ca68b;
  x ^= x >> 16;
  return x;
}

static uint32_t feistel(uint32_t v, int half, bool inverse) {
  const uint32_t mask = (1u << half) - 1;
  uint32_t l = v >> half, r = v & mask;
  for (int i = 0; i < 4; i++) {
    const int round = inverse ? 3 - i : i;
    if (!inverse) {
      const uint32_t t = l ^ (mix32(r ^ shuffleSeed ^ round * 0x9e3779b9u) & mask);
      l = r;
      r = t;
    } else {
      const uint32_t t = r ^ (mix32(l ^ shuffleSeed ^ round * 0x9e3779b9u) & mask);
      r = l;
      l = t;
    }
  }
  return l << half | r;
}

// The permutation of 0..n-1 (and its inverse).
static uint32_t shuffleMap(uint32_t i, uint32_t n, bool inverse) {
  int half = 1;
  while ((1u << (2 * half)) < n) half++;
  uint32_t v = i;
  do {
    v = feistel(v, half, inverse);
  } while (v >= n);
  return v;
}

// Shuffled position p -> index in the play context.
static uint32_t shuffledIndex(uint32_t p, uint32_t n) {
  return shuffleMap((p + shuffleOffset) % n, n, false);
}

// A new order that starts at `index`.
static void reshuffle(uint32_t index, uint32_t n) {
  shuffleSeed = mix32(esp_random() | 1);
  shuffleOffset = n ? shuffleMap(index, n, true) : 0;
  shufflePos = 0;
}

static void savePlayModes() {
  Preferences p;
  if (p.begin("play", false)) {
    p.putBool("shuffle", shuffleOn);
    p.putUChar("repeat", repeatMode);
    p.end();
  }
}

static void loadPlayModes() {
  Preferences p;
  if (p.begin("play", true)) {
    shuffleOn = p.getBool("shuffle", false);
    repeatMode = min<uint8_t>(p.getUChar("repeat", REPEAT_OFF), REPEAT_ONE);
    p.end();
  }
}

static bool isPlaying(uint32_t songId) {
  return playIndex >= 0 && current.id == songId;
}

// ---------------------------------------------------------------- Settings
// A small tree on the list machinery: groups, each a list of settings; a
// setting with choices opens a list of them (the current one ticked), an
// action runs on a tap, and an information row shows a value.
enum SettingId : uint8_t {
  S_THEME, S_DENSITY, S_TEXT, S_CORNERS, S_BRIGHTNESS, S_SLEEP, S_LYRICS,  // Display
  S_BASS, S_TREBLE, S_VOLUME_MAX, S_LEVELLING, S_SLEEP_TIMER,     // Audio
  S_WIFI, S_ART, S_ART_NOW,                                       // WiFi & downloads
  S_SONGS, S_ARTISTS, S_ALBUMS, S_REBUILD,                        // Library
  S_UPDATE, S_VERSION, S_BOARD, S_MEMORY, S_CARD, S_UPTIME,       // System
  SETTING_COUNT
};
enum SettingGroup : uint8_t { G_DISPLAY, G_AUDIO, G_BLUETOOTH, G_WIFI, G_LIBRARY, G_SYSTEM, GROUP_COUNT };
// (Bluetooth has no settings of these: it's a screen of its own, L_BLUETOOTH.)
static const uint8_t kGroupFirst[GROUP_COUNT + 1] = {S_THEME, S_BASS, S_WIFI, S_WIFI, S_SONGS, S_UPDATE, SETTING_COUNT};
static const char *const kGroupNames[GROUP_COUNT] = {"Display", "Audio", "Bluetooth", "WiFi & downloads", "Library", "System"};
static const uint16_t kGroupIcons[GROUP_COUNT] = {ICON_PALETTE, ICON_EQUALIZER, ICON_BLUETOOTH, ICON_WIFI, ICON_MUSIC_NOTE, ICON_MEMORY};

// Audio settings (NVS "audio"): bass and treble as choice indexes (3 is
// flat, 2 dB a step), and the volume limit.
#define TONE_STEPS 7
static uint8_t bassIndex = 3, trebleIndex = 3, volumeMaxIndex = 0;
static bool levellingOn = true;  // volume levelling (NVS "audio" "level")
static const uint8_t kVolumeMax[] = {100, 75, 50};
static int8_t toneDb(uint8_t index) { return (static_cast<int>(index) - 3) * 2; }
static String toneName(uint8_t index) {
  const int8_t db = toneDb(index);
  return db == 0 ? String("Flat") : (db > 0 ? "+" : "") + String(db) + " dB";
}
static void applyAudioSettings() {
  audioSetTone(toneDb(bassIndex), toneDb(trebleIndex));
  audioSetVolumeLimit(kVolumeMax[volumeMaxIndex]);
}
static void loadAudioSettings() {
  Preferences p;
  if (p.begin("audio", true)) {
    bassIndex = min<uint8_t>(p.getUChar("bass", 3), TONE_STEPS - 1);
    trebleIndex = min<uint8_t>(p.getUChar("treble", 3), TONE_STEPS - 1);
    volumeMaxIndex = min<uint8_t>(p.getUChar("volMax", 0), 2);
    levellingOn = p.getBool("level", true);
    p.end();
  }
  applyAudioSettings();
}
// Audio settings are sliders on their group's page: position 0 at the left.
static bool isSlider(uint32_t id) { return id == S_BASS || id == S_TREBLE || id == S_VOLUME_MAX; }
static uint8_t sliderSteps(uint32_t id) { return id == S_VOLUME_MAX ? 3 : TONE_STEPS; }
static uint8_t sliderPos(uint32_t id) {
  return id == S_BASS ? bassIndex : id == S_TREBLE ? trebleIndex : 2 - volumeMaxIndex;  // louder to the right
}
static void setSliderPos(uint32_t id, uint8_t pos) {
  (id == S_BASS ? bassIndex : id == S_TREBLE ? trebleIndex : volumeMaxIndex) = id == S_VOLUME_MAX ? 2 - pos : pos;
}
static void saveAudioSettings() {
  Preferences p;
  if (p.begin("audio", false)) {
    p.putUChar("bass", bassIndex);
    p.putUChar("treble", trebleIndex);
    p.putUChar("volMax", volumeMaxIndex);
    p.putBool("level", levellingOn);
    p.end();
  }
}

// Sleep timer (Settings > Audio; not kept over a restart): pauses after a
// time, fading out over its last seconds, or at the end of the song.
#define SLEEP_CHOICES 7
#define SLEEP_END_OF_SONG 6
#define SLEEP_FADE_MS 12000
static const uint8_t kSleepMinutes[SLEEP_CHOICES] = {0, 15, 30, 45, 60, 90, 0};
static uint8_t sleepChoice = 0;
static uint32_t sleepAt = 0;  // millis() it pauses at (timed choices)

static uint32_t rebuildArmedAt = 0;  // first tap on "Rebuild library"; a second within 4 s starts it
static bool rebuildRequested = false;
static bool wifiSetupRequested = false;
static String wifiSsid;              // saved network, "" if none (read when the player screen is shown)

static String formatCount(uint32_t n) {
  String s = String(n);
  for (int i = s.length() - 3; i > 0; i -= 3) s = s.substring(0, i) + "," + s.substring(i);
  return s;
}

static uint8_t choiceCount(uint32_t id) {
  switch (id) {
    case S_THEME: return THEME_COUNT;
    case S_DENSITY: case S_TEXT: case S_CORNERS: case S_ART: case S_LYRICS: return 2;
    case S_BRIGHTNESS: return 4;
    case S_SLEEP: return 5;
    case S_BASS: case S_TREBLE: return TONE_STEPS;
    case S_VOLUME_MAX: return 3;
    case S_LEVELLING: return 2;
    case S_SLEEP_TIMER: return SLEEP_CHOICES;
    default: return 0;
  }
}

static String choiceName(uint32_t id, uint8_t i) {
  switch (id) {
    case S_THEME: return uiThemeName(i);
    case S_DENSITY: return i ? "Compact" : "Comfortable";
    case S_TEXT: return i ? "Large" : "Standard";
    case S_CORNERS: return i ? "Square" : "Round";
    case S_BRIGHTNESS: return uiBrightnessName(i);
    case S_SLEEP: return i == 4 ? String("Never") : String(uiSleepName(i)) + " without a touch";
    case S_ART: return i ? "On, while nothing plays" : "Off";
    case S_LYRICS: return i ? "Swipe the cover to show" : "Off";
    case S_BASS: case S_TREBLE: return toneName(i);
    case S_VOLUME_MAX: return i ? String(kVolumeMax[i]) + "%" : String("Full");
    case S_LEVELLING: return i ? "On: songs play equally loud" : "Off";
    case S_SLEEP_TIMER:
      return i == 0 ? String("Off") : i == SLEEP_END_OF_SONG ? String("At the end of the song")
                                                             : String(kSleepMinutes[i]) + " minutes";
    default: return "";
  }
}

static uint8_t choiceCurrent(uint32_t id) {
  switch (id) {
    case S_THEME: return uiStyle.theme;
    case S_DENSITY: return uiStyle.compact;
    case S_TEXT: return uiStyle.large;
    case S_CORNERS: return uiStyle.square;
    case S_BRIGHTNESS: return uiStyle.brightness;
    case S_SLEEP: return uiStyle.sleep;
    case S_LYRICS: return uiStyle.lyrics;
    case S_ART: return artFetchEnabled();
    case S_BASS: return bassIndex;
    case S_TREBLE: return trebleIndex;
    case S_VOLUME_MAX: return volumeMaxIndex;
    case S_LEVELLING: return levellingOn;
    case S_SLEEP_TIMER: return sleepChoice;
    default: return 0;
  }
}

static const char *settingLabel(uint32_t id) {
  static const char *const labels[SETTING_COUNT] = {
    "Theme", "Density", "Text size", "Corners", "Brightness", "Screen off after", "Lyrics",
    "Bass", "Treble", "Maximum volume", "Volume levelling", "Sleep timer",
    "WiFi network", "Art & lyrics downloads", "Download now",
    "Songs", "Artists", "Albums", "Rebuild library",
    "Software update", "Version", "Board", "Free memory", "SD card", "Running for"};
  return id < SETTING_COUNT ? labels[id] : "";
}

static uint16_t settingIcon(uint32_t id) {
  static const uint16_t icons[SETTING_COUNT] = {
    ICON_PALETTE, ICON_DENSITY, ICON_TEXT_SIZE, ICON_CORNER, ICON_BRIGHTNESS, ICON_BEDTIME, ICON_LYRICS,
    ICON_EQUALIZER, ICON_TUNE, ICON_VOLUME, ICON_GRAPHIC_EQ, ICON_TIMER,
    ICON_WIFI, ICON_IMAGE, ICON_DOWNLOAD,
    ICON_MUSIC_NOTE, ICON_PERSON, ICON_ALBUM, ICON_REFRESH,
    ICON_DOWNLOAD, ICON_INFO, ICON_MEMORY, ICON_MEMORY, ICON_FOLDER, ICON_INFO};
  return id < SETTING_COUNT ? icons[id] : ICON_INFO;
}

static String formatTime(uint32_t ms);
static String settingValue(uint32_t id) {
  if (id == S_SLEEP_TIMER && sleepAt) {
    const uint32_t left = (sleepAt - millis()) / 60000 + 1;
    return "Pausing in " + String(left) + " min \xC2\xB7 tap to change";
  }
  if (id == S_SLEEP_TIMER && sleepChoice == SLEEP_END_OF_SONG) return "Pausing at the end of this song";
  if (id == S_LEVELLING && levellingOn) {
    return "On \xC2\xB7 " + formatCount(SongStats::measuredCount()) + " songs measured so far";
  }
  if (choiceCount(id)) return choiceName(id, choiceCurrent(id));
  switch (id) {
    case S_WIFI: return wifiSsid.length() ? wifiSsid : String("Not set up");
    case S_ART_NOW: return artFetchRunning() ? "Downloading..." : "Find missing covers, photos, lyrics";
    case S_REBUILD: return rebuildArmedAt ? "Tap again to rebuild" : "Re-reads every song's tags";
    case S_SONGS: return formatCount(Catalog::titleCount());
    case S_ARTISTS: return formatCount(Catalog::artistCount());
    case S_ALBUMS: return formatCount(Catalog::albumIndexCount());
    case S_UPDATE:
      switch (artUpdateState()) {
        case UPD_CHECKING: return "Checking GitHub...";
        case UPD_CURRENT: return "Up to date \xC2\xB7 tap to check again";
        case UPD_AVAILABLE: return "Version " + artUpdateVersion() + " \xC2\xB7 tap to install";
        case UPD_DOWNLOADING: return "Installing " + artUpdateVersion() + ": " + String(artUpdatePercent()) + "%";
        case UPD_INSTALLED: return "Installed \xC2\xB7 tap to restart";
        case UPD_FAILED: return artUpdateError() + " \xC2\xB7 tap to retry";
        default: return "Tap to check for a newer version";
      }
    case S_VERSION: return FIRMWARE_VERSION;
    case S_BOARD:
      return String(ESP.getChipModel()) + ", " + (ESP.getFlashChipSize() >> 20) + " MB" +
             (ESP.getPsramSize() ? ", PSRAM" : "");
    case S_MEMORY: return String(heap_caps_get_free_size(MALLOC_CAP_8BIT) / 1024) + " KB";
    case S_CARD: return String(SD.cardSize() / (1024.0 * 1024 * 1024), 1) + " GB";
    case S_UPTIME: return formatTime(millis());
    default: return "";
  }
}

static bool isInfoSetting(uint32_t id) {
  return (id >= S_SONGS && id <= S_ALBUMS) || id >= S_VERSION;
}

static String groupSummary(uint8_t g) {
  switch (g) {
    case G_DISPLAY: return String(uiThemeName(uiStyle.theme)) + " \xC2\xB7 " + uiBrightnessName(uiStyle.brightness);
    case G_AUDIO:
      return bassIndex == 3 && trebleIndex == 3 ? String("Flat") : "Bass " + toneName(bassIndex) + " \xC2\xB7 treble " + toneName(trebleIndex);
    case G_BLUETOOTH:
      switch (btState()) {
        case BT_OFF: return "Off";
        case BT_RESTART: return "On after a restart";
        case BT_STREAMING: return btPeerName() + " \xC2\xB7 playing";
        case BT_CONNECTED: case BT_CONNECTING: return btPeerName() + " \xC2\xB7 connecting";
        case BT_PAUSED: return btPeerName() + " \xC2\xB7 back after a download";
        default: return btHasPeer() ? btPeerName() + " \xC2\xB7 not connected" : String("On \xC2\xB7 no headphones yet");
      }
    case G_WIFI: return (wifiSsid.length() ? wifiSsid : String("Not set up")) + " \xC2\xB7 art " + (artFetchEnabled() ? "on" : "off");
    case G_LIBRARY: return formatCount(Catalog::titleCount()) + " songs";
    case G_SYSTEM: return "Version " FIRMWARE_VERSION;
    default: return "";
  }
}

static bool settingsRow(const Level &l, uint32_t i, Row &row) {
  if (l.kind == L_SETTINGS) {
    if (i >= GROUP_COUNT) return false;
    row.kind = R_GROUP;
    row.id = i;
    row.icon = kGroupIcons[i];
    row.line1 = kGroupNames[i];
    row.line2 = groupSummary(i);
    return true;
  }
  if (l.kind == L_SETTINGS_GROUP) {
    const uint32_t id = kGroupFirst[l.param] + i;
    if (id >= kGroupFirst[l.param + 1]) return false;
    row.kind = isSlider(id) ? R_SLIDER : R_SETTING;
    row.id = id;
    row.icon = settingIcon(id);
    row.line1 = settingLabel(id);
    if (row.kind == R_SLIDER) {
      row.right = settingValue(id);
    } else if (isInfoSetting(id)) {
      row.right = settingValue(id);
    } else {
      row.line2 = settingValue(id);
      row.chevron = choiceCount(id) || id == S_WIFI;
    }
    return true;
  }
  if (i >= choiceCount(l.param)) return false;  // L_SETTING_CHOICE
  row.kind = R_CHOICE;
  row.id = i;
  row.line1 = choiceName(l.param, i);
  row.checked = i == choiceCurrent(l.param);
  return true;
}

// ---------------------------------------------------------------- Settings > Bluetooth
// The switch; then, when on, the remembered headphones (tap: connect or
// disconnect) and "Forget"; "Search for headphones"; what the search found
// (tap: pair and play there).
static String plural(uint32_t n, const char *word);
enum BtRow : uint8_t { BTR_SWITCH, BTR_DEVICE, BTR_FORGET, BTR_SCAN, BT_FOUND };
static uint32_t btForgetArmedAt = 0;  // "Forget" asks for a second tap

static uint8_t btRowCount(uint8_t *ids) {
  uint8_t n = 0;
  ids[n++] = BTR_SWITCH;
  const BtState st = btState();
  if (st == BT_OFF || st == BT_RESTART) return n;
  if (btHasPeer()) {
    ids[n++] = BTR_DEVICE;
    ids[n++] = BTR_FORGET;
  }
  ids[n++] = BTR_SCAN;
  return n;
}

static int32_t btListCount() {
  uint8_t ids[4];
  const uint8_t fixed = btRowCount(ids);
  return fixed + (fixed > 1 ? btFoundCount() : 0);
}

static bool btListRow(uint32_t i, Row &row) {
  uint8_t ids[4];
  const uint8_t fixed = btRowCount(ids);
  row.kind = R_BT;
  const BtState st = btState();
  if (i >= fixed) {
    const BtDevice *d = btFound(i - fixed);
    if (!d) return false;
    row.id = BT_FOUND + (i - fixed);
    row.icon = ICON_HEADPHONES;
    row.line1 = d->name[0] ? d->name : "Unnamed device";
    row.line2 = btPeerName() == row.line1 ? String("Paired") : String("Tap to pair and play here");
    return true;
  }
  row.id = ids[i];
  switch (row.id) {
    case BTR_SWITCH:
      row.icon = st == BT_OFF ? ICON_BLUETOOTH_OFF : ICON_BLUETOOTH;
      row.line1 = "Bluetooth";
      row.line2 = st == BT_OFF       ? String("Off \xC2\xB7 music plays through the speaker")
                  : st == BT_RESTART ? String("Tap to restart and turn it on")
                                     : String("On \xC2\xB7 tap to turn off");
      row.checked = st != BT_OFF;
      break;
    case BTR_DEVICE:
      row.icon = ICON_HEADPHONES;
      row.line1 = btPeerName();
      row.line2 = st == BT_STREAMING    ? String("Playing here \xC2\xB7 tap to disconnect")
                  : st == BT_CONNECTED  ? String("Connected, starting...")
                  : st == BT_CONNECTING ? String("Connecting...")
                  : st == BT_PAUSED     ? String("Off while a download runs \xC2\xB7 tap to stop it")
                                        : String("Not connected \xC2\xB7 tap to connect");
      break;
    case BTR_FORGET:
      row.icon = ICON_CLOSE;
      row.line1 = "Forget " + btPeerName();
      row.line2 = btForgetArmedAt ? String("Tap again to forget") : String("Pair it again to use it");
      break;
    case BTR_SCAN:
      row.icon = ICON_SEARCH;
      row.line1 = "Search for headphones";
      row.line2 = btScanning()      ? String("Searching... put them in pairing mode")
                  : btFoundCount() ? plural(btFoundCount(), "device") + " found \xC2\xB7 tap to search again"
                                    : String("Put them in pairing mode, then tap");
      break;
  }
  return true;
}

static uint32_t settingsCount(const Level &l) {
  if (l.kind == L_SETTINGS) return GROUP_COUNT;
  if (l.kind == L_SETTINGS_GROUP) return kGroupFirst[l.param + 1] - kGroupFirst[l.param];
  return choiceCount(l.param);
}

// ---------------------------------------------------------------- Favourites, recent, most played
// The stats know songs by artist and title (they outlive rebuilds); the
// lists need ids. An index of every listed song's key, by key, made the
// first time a list opens in each library generation.
#define SONGS_LIST_ROWS 3  // the Songs tab starts with a row for each list
#define LIST_LIMIT 200     // Recently / Most played show this many

struct KeyPos {
  uint32_t key;
  uint32_t pos;  // in title order
};
static std::vector<KeyPos, PsramAllocator<KeyPos>> keyIndex;
static uint32_t keyIndexGen = LIB_NONE;  // the generation keyIndex is complete for

// Made a few songs at a time while the player is idle (~3.5 s in all for
// 8,000 songs: songs.dat is read through, 2 MB), then kept on the card for
// the generation, so it loads in a moment after a restart.
#define KEYS_PATH LIB_DIR "/keys.dat"
#define KEYS_MAGIC 0x3159454Bu  // "KEY1"
#define KEYS_PER_STEP 128
static std::vector<uint32_t, PsramAllocator<uint32_t>> keyPosOf;  // while building: song id -> title pos
static uint32_t keyNextId = 0, keyBuildGen = LIB_NONE, keyBuildMs = 0;

static bool loadKeyIndex() {
  FIL *f = cardNewFil();
  bool ok = false;
  if (f && f_open(f, cardPath(KEYS_PATH).c_str(), FA_READ) == FR_OK) {
    uint32_t h[3];
    UINT got = 0;
    if (f_read(f, h, sizeof(h), &got) == FR_OK && got == sizeof(h) && h[0] == KEYS_MAGIC &&
        h[1] == Catalog::generation() && h[2] <= Catalog::titleCount()) {
      keyIndex.resize(h[2]);
      ok = f_read(f, keyIndex.data(), h[2] * sizeof(KeyPos), &got) == FR_OK && got == h[2] * sizeof(KeyPos);
    }
    f_close(f);
  }
  cardDeleteFil(f);
  if (!ok) keyIndex.clear();
  return ok;
}

static void saveKeyIndex() {
  FIL *f = cardNewFil();
  if (f && f_open(f, cardPath(KEYS_PATH).c_str(), FA_WRITE | FA_CREATE_ALWAYS) == FR_OK) {
    const uint32_t h[3] = {KEYS_MAGIC, Catalog::generation(), static_cast<uint32_t>(keyIndex.size())};
    UINT w = 0;
    bool ok = cardWrite(f, h, sizeof(h), &w) == FR_OK;
    const uint8_t *p = reinterpret_cast<const uint8_t *>(keyIndex.data());
    const uint32_t bytes = keyIndex.size() * sizeof(KeyPos);
    for (uint32_t at = 0; ok && at < bytes; at += 512) ok = cardWrite(f, p + at, min<uint32_t>(512, bytes - at), &w) == FR_OK;
    if (f_close(f) != FR_OK || !ok) Serial.println("[stats] song keys not saved");
  }
  cardDeleteFil(f);
}

// One step of the index; true once it's complete for the open generation.
static bool keyIndexStep() {
  const uint32_t gen = Catalog::generation();
  if (gen == LIB_NONE) return true;
  if (keyIndexGen == gen) return true;
  const uint32_t t0 = millis();
  if (keyBuildGen != gen) {  // start: the saved one, else from the first song
    keyBuildGen = gen;
    keyBuildMs = 0;
    if (loadKeyIndex()) {
      keyIndexGen = gen;
      Serial.printf("[stats] song keys loaded in %lu ms\n", millis() - t0);
      return true;
    }
    keyPosOf.assign(Catalog::songCount(), UINT32_MAX);
    for (uint32_t pos = 0; pos < Catalog::titleCount(); pos++) {
      uint32_t id;
      if (Catalog::titleSong(pos, id) && id < keyPosOf.size()) keyPosOf[id] = pos;
    }
    keyIndex.clear();
    keyIndex.reserve(Catalog::titleCount());
    keyNextId = 0;
  }
  Catalog::setSongReadAhead(32768);  // songs.dat in id order
  for (uint32_t n = 0; n < KEYS_PER_STEP && keyNextId < keyPosOf.size(); n++, keyNextId++) {
    Track t;
    if (keyPosOf[keyNextId] != UINT32_MAX && Catalog::song(keyNextId, t)) {
      keyIndex.push_back({SongStats::key(t.artist, t.title), keyPosOf[keyNextId]});
    }
  }
  Catalog::setSongReadAhead(0);  // the lists read single songs
  keyBuildMs += millis() - t0;
  if (keyNextId < keyPosOf.size()) return false;
  std::sort(keyIndex.begin(), keyIndex.end(), [](const KeyPos &a, const KeyPos &b) { return a.key < b.key; });
  decltype(keyPosOf)().swap(keyPosOf);
  saveKeyIndex();
  keyIndexGen = gen;
  Serial.printf("[stats] song keys indexed in %lu ms of steps (saved in %lu ms)\n", keyBuildMs, millis() - t0);
  return true;
}

static void buildKeyIndex() {
  while (!keyIndexStep()) {
  }
}

static bool titlePosForKey(uint32_t key, uint32_t &pos) {
  const auto it = std::lower_bound(keyIndex.begin(), keyIndex.end(), key,
                                   [](const KeyPos &a, uint32_t k) { return a.key < k; });
  if (it == keyIndex.end() || it->key != key) return false;
  pos = it->pos;
  return true;
}

static bool isStatsList(ListKind k) { return k == L_FAVORITES || k == L_RECENT || k == L_MOST_PLAYED; }

// listIds for a list (cached until the stats or the library change).
static void refreshListIds(ListKind kind) {
  static ListKind builtKind = L_SONGS;
  static uint32_t builtVersion = UINT32_MAX, builtGen = LIB_NONE;
  if (kind == builtKind && builtVersion == SongStats::version() && builtGen == Catalog::generation()) return;
  builtKind = kind;
  builtVersion = SongStats::version();
  builtGen = Catalog::generation();
  buildKeyIndex();
  SongStats::KeyList keys;
  if (kind == L_FAVORITES) SongStats::favorites(keys);
  else if (kind == L_RECENT) SongStats::recent(keys, LIST_LIMIT);
  else SongStats::mostPlayed(keys, LIST_LIMIT);
  std::vector<KeyPos, PsramAllocator<KeyPos>> found;  // songs no longer on the card are left out
  for (uint32_t k : keys) {
    uint32_t pos;
    if (titlePosForKey(k, pos)) found.push_back({k, pos});
  }
  if (kind == L_FAVORITES) {  // by title
    std::sort(found.begin(), found.end(), [](const KeyPos &a, const KeyPos &b) { return a.pos < b.pos; });
  }
  listIds.clear();
  listKeys.clear();
  for (const KeyPos &kp : found) {
    uint32_t id;
    if (!Catalog::titleSong(kp.pos, id)) continue;
    listIds.push_back(id);
    listKeys.push_back(kp.key);
  }
}

// A play context from a list on screen: its own copy, so the list can
// change while it plays.
static PlayContext playableContext(PlayContext c) {
  if (c.kind == CTX_VIEW) {
    playListIds = listIds;
    c.kind = CTX_PLAYLIST;
  }
  return c;
}

static bool statsListRow(uint32_t i, Row &row) {
  static const char *const names[SONGS_LIST_ROWS] = {"Favourites", "Recently played", "Most played"};
  static const uint16_t icons[SONGS_LIST_ROWS] = {ICON_FAVORITE, ICON_HISTORY, ICON_TRENDING};
  if (i >= SONGS_LIST_ROWS) return false;
  row.kind = R_LIST;
  row.id = i;
  row.icon = icons[i];
  row.line1 = names[i];
  row.chevron = true;
  if (i == 0) {
    const uint32_t n = SongStats::favoriteCount();
    row.line2 = n ? formatCount(n) + (n == 1 ? " song" : " songs") : String("Tap the heart in Now Playing");
  } else {
    const uint32_t n = min<uint32_t>(SongStats::playedCount(), LIST_LIMIT);
    row.line2 = n ? formatCount(n) + (n == 1 ? " song" : " songs") : String("Nothing played yet");
  }
  return true;
}

// ---------------------------------------------------------------- Level contents
static PlayContext levelContext(const Level &l) {
  PlayContext c;
  ArtistRecord a;
  AlbumRecord al;
  FolderRecord f;
  switch (l.kind) {
    case L_SONGS:
      c = {CTX_TITLE, 0, Catalog::titleCount()};
      break;
    case L_ARTIST_SONGS:
      if (Catalog::artist(l.param, a)) c = {CTX_ARTIST_IDX, a.firstSongPos, a.songCount};
      break;
    case L_ALBUM_SONGS:
      if (Catalog::album(l.param, al)) {
        c = {al.flags & ALBUM_NONE_ALL ? CTX_NONE_IDX : CTX_ARTIST_IDX, al.firstSongPos, al.songCount};
      }
      break;
    case L_FOLDER:
      if (Catalog::folder(l.param, f)) c = {CTX_SONG_IDS, f.firstSong, f.songCount};
      break;
    case L_SEARCH:
    case L_SEARCH_LIST:  // songs play through all the song hits
      c = {CTX_SEARCH, 0, static_cast<uint32_t>(searchIds[SC_SONGS].size())};
      break;
    case L_FAVORITES:
    case L_RECENT:
    case L_MOST_PLAYED:
      refreshListIds(l.kind);
      c = {CTX_VIEW, 0, static_cast<uint32_t>(listIds.size())};
      break;
    default:
      break;
  }
  return c;
}

// Rows before the first song row (a folder lists its subfolders first).
// Artist and album pages start with a header: two rows of photo and names,
// then a row of Play all / Shuffle buttons.
#define HERO_ROWS 3
static bool hasHero(const Level &l) {
  return l.kind == L_ARTIST_ALBUMS || l.kind == L_ALBUM_SONGS;
}

static uint32_t songRowOffset(const Level &l) {
  FolderRecord f;
  if (l.kind == L_ALBUM_SONGS) return HERO_ROWS;
  if (l.kind == L_SONGS) return SONGS_LIST_ROWS;
  return (l.kind == L_FOLDER && Catalog::folder(l.param, f)) ? f.childCount : 0;
}

static int32_t levelCount(const Level &l) {
  ArtistRecord a;
  AlbumRecord al;
  FolderRecord f;
  switch (l.kind) {
    case L_SONGS: return SONGS_LIST_ROWS + Catalog::titleCount();
    case L_ARTISTS: return Catalog::artistCount();
    case L_ARTIST_ALBUMS: return Catalog::artist(l.param, a) ? HERO_ROWS + a.albumCount + 1 : 0;
    case L_ARTIST_SONGS: return Catalog::artist(l.param, a) ? a.songCount : 0;
    case L_ALBUMS: return Catalog::albumIndexCount();
    case L_ALBUM_SONGS: return Catalog::album(l.param, al) ? HERO_ROWS + al.songCount : 0;
    case L_FOLDER: return Catalog::folder(l.param, f) ? f.childCount + f.songCount : 0;
    case L_SETTINGS:
    case L_SETTINGS_GROUP:
    case L_SETTING_CHOICE: return settingsCount(l);
    case L_BLUETOOTH: return btListCount();
    case L_SEARCH: return searchPage.size();
    case L_SEARCH_LIST: return l.param < SC_COUNT ? searchIds[l.param].size() : 0;
    case L_FAVORITES:
    case L_RECENT:
    case L_MOST_PLAYED: return levelContext(l).count;
  }
  return 0;
}

// Rows above a jump table's first entry (the Songs tab's list rows).
static uint32_t jumpOffset(const Level &l) { return l.kind == L_SONGS ? SONGS_LIST_ROWS : 0; }

// Rows on screen: a grid's rows hold GRID_COLS entries.
static int32_t listRowCount(const Level &l) {
  const int32_t n = levelCount(l);
  return isGrid(l) ? (n + GRID_COLS - 1) / GRID_COLS : n;
}

static const JumpTable *levelJump(const Level &l) {
  switch (l.kind) {
    case L_SONGS: return Catalog::jump(JUMP_TITLES);
    case L_ARTISTS: return Catalog::jump(JUMP_ARTISTS);
    case L_ALBUMS: return Catalog::jump(JUMP_ALBUMS);
    default: return nullptr;
  }
}

static String plural(uint32_t n, const char *word) {
  return String(n) + " " + word + (n == 1 ? "" : "s");
}

static String formatTime(uint32_t ms) {
  const uint32_t s = ms / 1000;
  char text[12];
  if (s >= 3600) {
    snprintf(text, sizeof(text), "%lu:%02lu:%02lu", s / 3600, (s / 60) % 60, s % 60);
  } else {
    snprintf(text, sizeof(text), "%lu:%02lu", s / 60, s % 60);
  }
  return text;
}

static bool songRow(uint32_t id, bool showTrackNumbers, Row &row) {
  Track t;
  if (!Catalog::song(id, t)) {
    return false;
  }
  row.kind = R_SONG;
  row.id = id;
  row.line1 = t.title;
  row.line2 = t.artist.isEmpty() ? String("Unknown artist") : t.artist;
  if (showTrackNumbers && t.track > 0) {
    row.line2 = String(t.track) + ". " + row.line2;
  }
  row.right = t.durationMs ? formatTime(t.durationMs) : String("");
  // The album's cover key as the indexer names the album: album artist, else
  // track artist, and the album name cut to AlbumRecord's size. A compilation
  // (no album artist, several track artists) is filed under "Various
  // Artists", which a song can't tell on its own, so that's the fallback.
  if (t.album.length()) {
    const String album = t.album.substring(0, sizeof(AlbumRecord::name) - 1);
    const String &artist = t.albumArtist.length() ? t.albumArtist : t.artist;
    row.art = artAlbumKey(artist.length() ? artist.c_str() : "Unknown Artist", album.c_str());
    if (t.albumArtist.isEmpty()) row.art2 = artAlbumKey("Various Artists", album.c_str());
  }
  return true;
}

static bool levelRow(const Level &l, uint32_t i, Row &row);

// One search hit as a row.
static bool searchItemRow(uint32_t cat, uint32_t idx, Row &row) {
  if (cat >= SC_COUNT || idx >= searchIds[cat].size()) return false;
  const uint32_t id = searchIds[cat][idx];
  if (cat == SC_SONGS) return songRow(id, false, row);
  if (cat == SC_ARTISTS) {
    Level artists;
    artists.kind = L_ARTISTS;
    return levelRow(artists, id, row);
  }
  AlbumRecord al;
  ArtistRecord a;
  if (!Catalog::album(id, al)) return false;
  row.kind = R_ALBUM;
  row.id = id;
  row.line1 = al.name;
  row.line2 = Catalog::artist(al.artistId, a) ? String(a.name) : String("");
  row.art = artAlbumKey(row.line2.c_str(), al.name);
  if (al.year) row.line2 += ", " + String(al.year);
  return true;
}

static bool levelRow(const Level &l, uint32_t i, Row &row) {
  ArtistRecord a;
  AlbumRecord al;
  FolderRecord f, child;
  uint32_t id;
  switch (l.kind) {
    case L_ARTISTS:
      if (!Catalog::artist(i, a)) return false;
      row.kind = R_ARTIST;
      row.id = i;
      row.line1 = a.name;
      row.line2 = plural(a.albumCount, "album") + ", " + plural(a.songCount, "song");
      row.art = artArtistKey(a.name);
      return true;
    case L_ARTIST_ALBUMS:
      if (!Catalog::artist(l.param, a)) return false;
      if (i < HERO_ROWS) {
        row.kind = i < 2 ? R_HERO : R_ACTIONS;
        row.id = i;
        return true;
      }
      i -= HERO_ROWS;
      if (i == a.albumCount) {
        row.kind = R_ALL_SONGS;
        row.id = l.param;
        row.line1 = "All songs";
        row.line2 = plural(a.songCount, "song");
        row.icon = ICON_MUSIC_NOTE;
        return true;
      }
      if (!Catalog::album(a.firstAlbum + i, al)) return false;
      row.kind = R_ALBUM;
      row.id = a.firstAlbum + i;
      row.line1 = al.name;
      row.line2 = (al.year ? String(al.year) + ", " : String("")) + plural(al.songCount, "song");
      if (al.flags & ALBUM_NONE) row.icon = ICON_STACK;
      else row.art = artAlbumKey(a.name, al.name);
      return true;
    case L_ALBUMS:
      if (!Catalog::albumByName(i, id) || !Catalog::album(id, al)) return false;
      row.kind = R_ALBUM;
      row.id = id;
      row.line1 = al.name;
      if (al.flags & ALBUM_NONE_ALL) {  // every artist's loose songs
        row.icon = ICON_STACK;
        row.line2 = plural(al.songCount, "song") + ", every artist";
        return true;
      }
      row.line2 = Catalog::artist(al.artistId, a) ? String(a.name) : String("");
      row.art = artAlbumKey(row.line2.c_str(), al.name);
      if (al.year) row.line2 += ", " + String(al.year);
      return true;
    case L_FOLDER:
      if (!Catalog::folder(l.param, f)) return false;
      if (i < f.childCount) {
        if (!Catalog::folder(f.firstChild + i, child)) return false;
        row.kind = R_FOLDER;
        row.id = f.firstChild + i;
        row.line1 = child.name;
        row.line2 = child.childCount || child.songCount
                      ? (child.childCount ? plural(child.childCount, "folder") + ", " : String("")) +
                          plural(child.songCount, "song")
                      : String("Empty");
        return true;
      }
      return songRow(f.firstSong + (i - f.childCount), false, row);
    case L_SETTINGS:
    case L_SETTINGS_GROUP:
    case L_SETTING_CHOICE:
      return settingsRow(l, i, row);
    case L_BLUETOOTH:
      return btListRow(i, row);
    case L_SEARCH: {
      if (i >= searchPage.size()) return false;
      const SearchEntry &e = searchPage[i];
      static const char *const names[SC_COUNT] = {"Artists", "Albums", "Songs"};
      if (e.type == 0) {
        row.kind = R_SECTION;
        row.id = e.cat;
        row.line1 = names[e.cat];
        row.right = formatCount(searchIds[e.cat].size());
        return true;
      }
      if (e.type == 2) {
        row.kind = R_MORE;
        row.id = e.cat;
        String what = names[e.cat];
        what.toLowerCase();
        row.line1 = "See all " + formatCount(searchIds[e.cat].size()) + " " + what;
        return true;
      }
      return searchItemRow(e.cat, e.idx, row);
    }
    case L_SEARCH_LIST:
      return searchItemRow(l.param, i, row);
    default: {  // song lists
      uint32_t songId;
      // Track numbers in an album, not in a "none" album (by title).
      if (hasHero(l) && i < HERO_ROWS) {
        row.kind = i < 2 ? R_HERO : R_ACTIONS;
        row.id = i;
        return true;
      }
      if (l.kind == L_SONGS && i < SONGS_LIST_ROWS) return statsListRow(i, row);
      if (l.kind == L_MOST_PLAYED) {
        if (!ctxSong(levelContext(l), i, songId) || !songRow(songId, false, row)) return false;
        const uint16_t n = i < listKeys.size() ? SongStats::plays(listKeys[i]) : 0;
        row.line2 += " \xC2\xB7 " + plural(n, "play");
        return true;
      }
      const bool tracks = l.kind == L_ALBUM_SONGS && Catalog::album(l.param, al) &&
                          !(al.flags & (ALBUM_NONE | ALBUM_NONE_ALL));
      return ctxSong(levelContext(l), i - songRowOffset(l), songId) && songRow(songId, tracks, row);
    }
  }
}

// ================================================================ Scrolling text
// A one-line text strip that scrolls horizontally when the text is wider than
// the strip: pause, scroll through to the start of a repeated copy, repeat.
struct Marquee {
  bool active = false;  // true while the text is too wide and on screen
  String text;
  int16_t x = 0, y = 0, w = 0, h = 0;  // strip position on screen
  const UiFont *font = &FONT_BODY;
  uint16_t fg = 0, bg = 0;
  int16_t textW = 0;
  int16_t offset = 0;
  uint32_t nextStep = 0;
};

#define MARQUEE_GAP 40       // pixels between the end of the text and its repeat
#define MARQUEE_STEP_PX 2
#define MARQUEE_STEP_MS 60
#define MARQUEE_PAUSE_MS 2000

static Marquee listMarquee;   // playing row's title in the list
static Marquee titleMarquee;  // Now Playing title

// y: top of the strip on screen (its height is the font's line).
static void marqueeSet(Marquee &m, const String &text, int16_t x, int16_t y, int16_t w, const UiFont &font,
                       uint16_t fg, uint16_t bg) {
  m.text = text;
  m.x = x;
  m.y = y;
  m.w = w;
  m.font = &font;
  m.h = font.ascent + font.descent;
  m.fg = fg;
  m.bg = bg;
  m.textW = uiTextWidth(font, text.c_str());
  m.offset = 0;
  m.nextStep = millis() + MARQUEE_PAUSE_MS;
  m.active = m.textW > w;
}

// Draws the strip into the canvas with its top-left at (ox, oy), clipped to
// the strip.
static void marqueeCompose(const Marquee &m, int16_t ox, int16_t oy) {
  canvas->fillRect(ox, oy, m.w, m.h, m.bg);
  const int16_t base = oy + m.font->ascent;
  uiDrawText(*m.font, m.text.c_str(), ox - m.offset, base, m.fg, ox, ox + m.w);
  if (m.offset > 0) uiDrawText(*m.font, m.text.c_str(), ox - m.offset + m.textW + MARQUEE_GAP, base, m.fg, ox, ox + m.w);
}

static void listBlitMarquee(const Marquee &m);

static void marqueeTick(Marquee &m) {
  if (!m.active || static_cast<int32_t>(millis() - m.nextStep) < 0) {
    return;
  }
  m.offset += MARQUEE_STEP_PX;
  if (m.offset >= m.textW + MARQUEE_GAP) {
    m.offset = 0;
    m.nextStep = millis() + MARQUEE_PAUSE_MS;
  } else {
    m.nextStep = millis() + MARQUEE_STEP_MS;
  }
  marqueeCompose(m, 0, 0);
  if (m.y >= LIST_Y && m.y < LIST_END) {
    if (m.y + m.h <= LIST_END) listBlitMarquee(m);
  } else {
    lcdBlit(m.x, m.y, m.w, m.h);
  }
}

// ================================================================ List window
// The list area scrolls in hardware: screen line LIST_Y+i shows frame memory
// line LIST_Y + (i + listOffset) % LIST_H. Everything drawn into the list
// area (rows, letter strip, the playing row's marquee) goes through these.
#define LIST_H (LIST_END - LIST_Y)
static int16_t listOffset = 0;
static bool scrollAreaSet = false;

static void setListOffset(int16_t offset) {
  offset = ((offset % LIST_H) + LIST_H) % LIST_H;
  if (offset != listOffset) {
    listOffset = offset;
    lcdScrollOffset(offset);
  }
}

// Blits canvas lines fromY.. (h lines) to the list area at screen line y.
static void listBlit(int16_t x, int16_t y, int16_t w, int16_t h, int16_t fromY = 0) {
  const int16_t mem = (y - LIST_Y + listOffset) % LIST_H;
  const int16_t first = min<int16_t>(h, LIST_H - mem);
  lcdBlitFrom(fromY, x, LIST_Y + mem, w, first);
  if (first < h) {
    lcdBlitFrom(fromY + first, x, LIST_Y, w, h - first);
  }
}

static void listFill(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) {
  const int16_t mem = (y - LIST_Y + listOffset) % LIST_H;
  const int16_t first = min<int16_t>(h, LIST_H - mem);
  lcdFillRect(x, LIST_Y + mem, w, first, color);
  if (first < h) {
    lcdFillRect(x, LIST_Y, w, h - first, color);
  }
}

static void listBlitMarquee(const Marquee &m) {
  listBlit(m.x, m.y, m.w, m.h);
}

// Full-screen layouts other than the player expect an unscrolled screen.
static void resetListScroll() {
  setListOffset(0);
}

static void dropNow();

// ================================================================ Drawing
// Each draw function composes its region at (0,0) of the canvas, then blits.
static String libraryStatus;
static int lastProgressPx = -1;
static int32_t lastTimeShown = -1;  // elapsed seconds currently on screen
static uint8_t wifiShown = 0xFF;    // WiFi state in the header (see wifiState())
static uint8_t btShown = 0xFF;      // Bluetooth state in the header
static int16_t searchIconX = -1;  // the header's search icon, -1 when not shown

// Centred text with its top near y: size 2 is a title, size 1 small text.
static void drawCenteredText(const String &text, int16_t cx, int16_t y, uint8_t size, uint16_t color) {
  const UiFont &f = size >= 2 ? FONT_TITLE : FONT_SMALL;
  const String fitted = uiFitText(f, text, SCREEN_W - 16);
  uiDrawText(f, fitted.c_str(), cx - uiTextWidth(f, fitted.c_str()) / 2, y + (size >= 2 ? 13 : 9), color);
}

static void drawCentered(const UiFont &f, const String &text, int16_t cx, int16_t baseline, uint16_t color) {
  uiDrawText(f, text.c_str(), cx - uiTextWidth(f, text.c_str()) / 2, baseline, color);
}

// Anti-aliased rounded corners on a square already in the canvas: blends
// the corners toward bg (r = size / 2 makes a circle).
static void roundCorners(int16_t x, int16_t y, int16_t size, int16_t r, uint16_t bg) {
  if (r <= 0) return;
  uint16_t *buf = canvas->getBuffer();
  const int16_t cw = canvas->width(), ch = canvas->height();
  auto blend = [&](int16_t px, int16_t py, uint8_t a) {
    if (px >= 0 && px < cw && py >= 0 && py < ch) buf[py * cw + px] = uiBlend(buf[py * cw + px], bg, a);
  };
  for (int16_t j = 0; j < r; j++) {
    for (int16_t i = 0; i < r; i++) {
      const float dx = r - i - 0.5f, dy = r - j - 0.5f;
      const float inside = constrain(r - sqrtf(dx * dx + dy * dy) + 0.5f, 0.0f, 1.0f);
      if (inside >= 1) continue;
      const uint8_t a = lroundf((1 - inside) * 15);
      blend(x + i, y + j, a);
      blend(x + size - 1 - i, y + j, a);
      blend(x + i, y + size - 1 - j, a);
      blend(x + size - 1 - i, y + size - 1 - j, a);
    }
  }
}

// A filled anti-aliased circle centred at (cx, cy).
static void drawDot(int16_t cx, int16_t cy, int16_t r, uint16_t color, uint16_t bg) {
  canvas->fillRect(cx - r, cy - r, 2 * r, 2 * r, color);
  roundCorners(cx - r, cy - r, 2 * r, r, bg);
}

// WiFi in the header: 0 not set up or downloads off, 1 idle (connects to
// download), 2 connected (a download pass is running).
static uint8_t wifiState() {
  if (artFetchRunning()) return 2;
  return wifiSsid.length() && artFetchEnabled() ? 1 : 0;
}

// Status at the right end of the header: library status text, WiFi icon.
// Returns its left edge.
static int16_t composeStatus() {
  int16_t x = SCREEN_W - 8;
  const uint8_t wifi = wifiState();
  wifiShown = wifi;
  uiDrawIcon(ICONS_14, wifi ? ICON_WIFI : ICON_WIFI_OFF, x - 14, 9, wifi == 2 ? pal.accent : pal.faint);
  x -= 20;
  btShown = btState();
  if (btShown >= BT_IDLE) {  // Bluetooth on: lit while the music goes to the headphones
    uiDrawIcon(ICONS_14, ICON_BLUETOOTH, x - 12, 9, btShown == BT_STREAMING ? pal.accent : pal.faint);
    x -= 16;
  }
  if (libraryStatus.length()) {
    String text = libraryStatus;
    text.replace("\n", " ");
    const int16_t w = uiTextWidth(FONT_LABEL, text.c_str());
    uiDrawText(FONT_LABEL, text.c_str(), x - w, 20, pal.accent);
    x -= w + 6;
  }
  return x;
}

// Back button (below a tab's top) or the tab's name with its count, then
// the status.
static void drawHeader() {
  canvas->fillRect(0, 0, SCREEN_W, HEADER_H, pal.bg);
  const Tab &tab = tabs[activeTab];
  const Level &l = level();
  const int16_t statusX = composeStatus();
  int16_t x = 10;
  if (tab.depth > 1) {
    uiDrawIcon(ICONS_24, ICON_BACK, 4, 4, pal.text);
    x = 32;
  }
  const bool counted = l.kind == L_SONGS || l.kind == L_ARTISTS || l.kind == L_ALBUMS;
  const String count = tab.depth == 1 && counted ? formatCount(levelCount(l)) : String();
  int16_t room = statusX - 6 - x;
  searchIconX = -1;
  if (tab.depth == 1 && counted) {  // search
    searchIconX = statusX - 22;
    uiDrawIcon(ICONS_18, ICON_SEARCH, searchIconX, 7, pal.text);
    room -= 26;
  }
  if (count.length()) room -= uiTextWidth(FONT_SMALL, count.c_str()) + 5;
  if (tab.depth > 1 && hasHero(l)) {  // the page's own name is in its header: show where it came from
    const String &parent = tab.stack[tab.depth - 2].title;
    uiDrawText(FONT_BODY, uiFitText(FONT_BODY, parent, room).c_str(), x, 21, pal.dim);
    lcdBlit(0, 0, SCREEN_W, HEADER_H);
    return;
  }
  const int16_t after = uiDrawText(FONT_TITLE, uiFitText(FONT_TITLE, l.title, room).c_str(), x, 22, pal.text);
  if (count.length()) uiDrawText(FONT_SMALL, count.c_str(), after + 5, 22, pal.dim);
  lcdBlit(0, 0, SCREEN_W, HEADER_H);
}

static const uint16_t kTabIcons[TAB_COUNT] = {ICON_MUSIC_NOTE, ICON_PERSON, ICON_ALBUM, ICON_FOLDER, ICON_TUNE};

static void drawTabs() {
  canvas->fillRect(0, 0, SCREEN_W, TABBAR_H, pal.bg);
  canvas->drawFastHLine(0, 0, SCREEN_W, pal.line);
  for (int t = 0; t < TAB_COUNT; t++) {
    const uint16_t color = t == activeTab ? pal.accent : pal.faint;
    uiDrawIcon(ICONS_18, kTabIcons[t], t * TAB_W + (TAB_W - 18) / 2, 4, color);
    drawCentered(FONT_TAB, tabs[t].label, t * TAB_W + TAB_W / 2, 33, color);
  }
  lcdBlit(0, TABBAR_Y, SCREEN_W, TABBAR_H);
}

// ================================================================ Thumbnails
// Artist, album and song rows show a 30 px thumbnail from the ThumbStore
// (one open file: a seek and a 2 KB read, a few ms). The last few are kept
// in RAM so moving the list doesn't read the card for every frame, and keys
// with none are remembered until the next tab switch. The download pass
// makes the thumbnails; the list only reads them.
#define THUMB_SLOTS 8
struct ThumbSlot {
  uint32_t key = 0;  // 0 = free
  uint32_t used = 0;
  uint8_t flags = 0;  // THUMB_STAND_IN
};
static ThumbSlot thumbSlots[THUMB_SLOTS];
static uint16_t *thumbPixels = nullptr;  // thumbSlotCount x ART_THUMB_BYTES, while needed
// While a download pass runs, one slot (1.8 KB, not 14.4): its TLS
// handshakes need the memory (archive.org's certificate check failed
// without it).
static uint8_t thumbSlotCount = 0;
// (With PSRAM the cache is there, so it needn't shrink.)
static uint8_t thumbSlotsWanted() { return artFetchRunning() && !ESP.getPsramSize() ? 1 : THUMB_SLOTS; }
static void dropThumbPixels() {
  free(thumbPixels);
  thumbPixels = nullptr;
  thumbSlotCount = 0;
  for (ThumbSlot &t : thumbSlots) t = ThumbSlot();
}
static uint32_t thumbClock = 0;
static bool thumbPending = false;  // a row shows a placeholder it may not need
static ThumbStore thumbStore;
// Store reads left for this frame of a moving list; rows past it show the
// placeholder until the list stops.
#define THUMB_LOOKUPS_PER_FRAME 2
static int thumbLookups = THUMB_LOOKUPS_PER_FRAME;
// Keys known to have no thumbnail, so their rows don't look again.
#define THUMB_MISSING 64
static uint32_t thumbMissing[THUMB_MISSING];
static uint8_t thumbMissingNext = 0;

static void gridPicsForget();
static void releaseThumbs() {
  dropThumbPixels();
  gridPicsForget();
  memset(thumbMissing, 0, sizeof(thumbMissing));  // pictures may have arrived meanwhile
  thumbStore.retry();                             // and the store been created
}

// The thumbnail for a key, nullptr for none (or not yet, see thumbPending).
// *missing is set when it's known not to exist; *flags gets its store flags.
static const uint16_t *thumbFor(uint32_t key, bool atRest, bool *missing, uint8_t *flags = nullptr) {
  *missing = false;
  if (thumbPixels && thumbSlotCount != thumbSlotsWanted()) dropThumbPixels();
  if (!thumbPixels) {
    thumbPixels = static_cast<uint16_t *>(malloc(thumbSlotsWanted() * ART_THUMB_BYTES));
    if (!thumbPixels) return nullptr;
    thumbSlotCount = thumbSlotsWanted();
  }
  int slot = -1;
  for (int i = 0; i < thumbSlotCount; i++) {
    if (thumbSlots[i].key == key) slot = i;
  }
  if (slot < 0) {
    for (uint32_t m : thumbMissing) {
      if (m == key) {
        *missing = true;
        return nullptr;
      }
    }
    if (!atRest && thumbLookups <= 0) {
      thumbPending = true;
      return nullptr;
    }
    thumbLookups--;
    slot = 0;  // least recently used
    for (int i = 1; i < thumbSlotCount; i++) {
      if (thumbSlots[i].used < thumbSlots[slot].used) slot = i;
    }
    if (!thumbStore.read(key, thumbPixels + slot * (ART_THUMB * ART_THUMB), &thumbSlots[slot].flags)) {
      thumbSlots[slot] = ThumbSlot();
      thumbMissing[thumbMissingNext] = key;
      thumbMissingNext = (thumbMissingNext + 1) % THUMB_MISSING;
      *missing = true;
      return nullptr;
    }
    thumbSlots[slot].key = key;
  }
  thumbSlots[slot].used = ++thumbClock;
  if (flags) *flags = thumbSlots[slot].flags;
  return thumbPixels + slot * (ART_THUMB * ART_THUMB);
}

// ---------------------------------------------------------------- Page header
// Artist and album pages: a 60 px photo or cover, the name and a details
// line over two rows, then Play all / Shuffle. The picture is decoded once
// per page (artist photo or album cover JPEG at 1/4; else the 30 px
// thumbnail enlarged) into a 7 KB buffer, freed when the page is left.
#define HERO_PHOTO 60
struct HeroInfo {
  ListKind kind = L_SONGS;
  uint32_t param = LIB_NONE;
  String name, sub;
  bool round = false;
  uint16_t icon = ICON_MUSIC_NOTE;
  uint16_t *photo = nullptr;
  String jpg;        // JPEG still to decode (heroTick), "" for none
  uint32_t key = 0;  // its picture key (heroCache)
};
static HeroInfo hero;

static void heroFree() {
  free(hero.photo);
  hero = HeroInfo();
}

// 30 px thumbnail to size x size (60: page header, 64: album grid), bilinear.
static void enlargeThumb(const uint16_t *src, uint16_t *dst, int size = HERO_PHOTO) {
  const float k = static_cast<float>(ART_THUMB) / size;
  for (int y = 0; y < size; y++) {
    const float fy = max(0.0f, (y + 0.5f) * k - 0.5f);
    const int y0 = min<int>(fy, ART_THUMB - 1), y1 = min<int>(y0 + 1, ART_THUMB - 1);
    const uint8_t ty = (fy - y0) * 15;
    for (int x = 0; x < size; x++) {
      const float fx = max(0.0f, (x + 0.5f) * k - 0.5f);
      const int x0 = min<int>(fx, ART_THUMB - 1), x1 = min<int>(x0 + 1, ART_THUMB - 1);
      const uint8_t tx = (fx - x0) * 15;
      const uint16_t top = uiBlend(src[y0 * ART_THUMB + x0], src[y0 * ART_THUMB + x1], tx);
      const uint16_t bottom = uiBlend(src[y1 * ART_THUMB + x0], src[y1 * ART_THUMB + x1], tx);
      dst[y * size + x] = uiBlend(top, bottom, ty);
    }
  }
}

// Recently decoded page pictures, in PSRAM (7.2 KB each), so going back to
// an artist or album doesn't decode its JPEG again. Only JPEG results are
// kept: an enlarged thumbnail is cheap and may be replaced by a download.
// Keyed by the picture key and the background colour it was decoded over.
#define HERO_BYTES (HERO_PHOTO * HERO_PHOTO * 2)
#define HERO_CACHE 48
struct HeroCacheEntry {
  uint32_t key = 0, used = 0;
  uint16_t bg = 0;
  uint16_t *px = nullptr;
};
static HeroCacheEntry heroCache[HERO_CACHE];
static uint32_t heroCacheClock = 0;

static const uint16_t *heroCacheFind(uint32_t key, uint16_t bg) {
  for (HeroCacheEntry &e : heroCache) {
    if (e.px && e.key == key && e.bg == bg) {
      e.used = ++heroCacheClock;
      return e.px;
    }
  }
  return nullptr;
}

static void heroCacheAdd(uint32_t key, uint16_t bg, const uint16_t *px) {
  HeroCacheEntry *slot = &heroCache[0];
  for (HeroCacheEntry &e : heroCache) {
    if (!e.px || e.key == key) { slot = &e; break; }
    if (e.used < slot->used) slot = &e;
  }
  if (!slot->px) {
    slot->px = static_cast<uint16_t *>(heap_caps_malloc(HERO_BYTES, MALLOC_CAP_SPIRAM));
    if (!slot->px) return;  // no PSRAM: just don't cache
  }
  memcpy(slot->px, px, HERO_BYTES);
  slot->key = key;
  slot->bg = bg;
  slot->used = ++heroCacheClock;
}

static void loadHero(const Level &l) {
  if (hero.kind == l.kind && hero.param == l.param) return;
  heroFree();
  hero.kind = l.kind;
  hero.param = l.param;
  ArtistRecord a;
  AlbumRecord al;
  String jpg;
  uint32_t key = 0;
  if (l.kind == L_ARTIST_ALBUMS && Catalog::artist(l.param, a)) {
    hero.name = a.name;
    hero.sub = plural(a.albumCount, "album") + " \xC2\xB7 " + plural(a.songCount, "song");
    hero.round = true;
    hero.icon = ICON_PERSON;
    jpg = artArtistPhotoPath(a.name);
    key = artArtistKey(a.name);
  } else if (l.kind == L_ALBUM_SONGS && Catalog::album(l.param, al)) {
    hero.name = al.name;
    if (al.flags & ALBUM_NONE_ALL) {
      hero.sub = formatCount(al.songCount) + " songs \xC2\xB7 every artist, A\xE2\x80\x93Z";
      hero.icon = ICON_STACK;
    } else if (Catalog::artist(al.artistId, a)) {
      if (al.flags & ALBUM_NONE) {
        hero.sub = String(a.name) + " \xC2\xB7 " + plural(al.songCount, "song") + ", A\xE2\x80\x93Z";
        hero.icon = ICON_STACK;
      } else {
        hero.sub = String(a.name) + (al.year ? " \xC2\xB7 " + String(al.year) : String("")) + " \xC2\xB7 " +
                   plural(al.songCount, "song");
        hero.icon = ICON_ALBUM;
        jpg = artCoverPath(a.name, al.name);
        key = artAlbumKey(a.name, al.name);
      }
    }
  }
  if (!key) return;
  // A photo or cover decoded recently: no card access at all.
  if (const uint16_t *px = heroCacheFind(key, pal.surface2)) {
    if ((hero.photo = static_cast<uint16_t *>(malloc(HERO_BYTES)))) memcpy(hero.photo, px, HERO_BYTES);
    return;
  }
  // For now the thumbnail, enlarged (one read from the open store, a few
  // ms); the JPEG is decoded once the page is up (heroTick): finding it
  // takes 30-40 ms and decoding 50-100 ms. A stand-in thumbnail means the
  // artist has no photo, so there's nothing to look for. With no thumbnail
  // at all the JPEG is still tried (it may have been copied on since the
  // last scan).
  bool missing;
  uint8_t flags = 0;
  const uint16_t *thumb = thumbFor(key, true, &missing, &flags);
  if (thumb && (hero.photo = static_cast<uint16_t *>(malloc(HERO_BYTES)))) enlargeThumb(thumb, hero.photo);
  if (!(thumb && (flags & THUMB_STAND_IN))) {
    hero.jpg = jpg;
    hero.key = key;
  }
}

// Rounded corners on a rectangle (r <= half its smaller side).
static void roundRect(int16_t x, int16_t y, int16_t w, int16_t h, int16_t r, uint16_t bg) {
  if (r <= 0) return;
  uint16_t *buf = canvas->getBuffer();
  const int16_t cw = canvas->width(), ch = canvas->height();
  auto blend = [&](int16_t px, int16_t py, uint8_t a) {
    if (px >= 0 && px < cw && py >= 0 && py < ch) buf[py * cw + px] = uiBlend(buf[py * cw + px], bg, a);
  };
  for (int16_t j = 0; j < r; j++) {
    for (int16_t i = 0; i < r; i++) {
      const float dx = r - i - 0.5f, dy = r - j - 0.5f;
      const float inside = constrain(r - sqrtf(dx * dx + dy * dy) + 0.5f, 0.0f, 1.0f);
      if (inside >= 1) continue;
      const uint8_t a = lroundf((1 - inside) * 15);
      blend(x + i, y + j, a);
      blend(x + w - 1 - i, y + j, a);
      blend(x + i, y + h - 1 - j, a);
      blend(x + w - 1 - i, y + h - 1 - j, a);
    }
  }
}

// Half `part` (0 top, 1 bottom) of the two-row header.
static void composeHero(uint8_t part, uint16_t bg) {
  const int16_t h = 2 * ROW_H, oy = -part * ROW_H;
  const int16_t px = 10, py = oy + (h - HERO_PHOTO) / 2;
  if (hero.photo) {
    uint16_t *buf = canvas->getBuffer();
    const int16_t cw = canvas->width(), ch = canvas->height();
    for (int j = 0; j < HERO_PHOTO; j++) {
      const int y = py + j;
      if (y >= 0 && y < ch) memcpy(buf + y * cw + px, hero.photo + j * HERO_PHOTO, HERO_PHOTO * 2);
    }
  } else {
    canvas->fillRect(px, py, HERO_PHOTO, HERO_PHOTO, pal.surface2);
    uiDrawIcon(ICONS_24, hero.icon, px + 18, py + 18, hero.icon == ICON_STACK ? pal.accent : pal.faint);
  }
  roundCorners(px, py, HERO_PHOTO, hero.round ? (uiStyle.square ? 0 : HERO_PHOTO / 2) : uiRadiusCard(), bg);
  const int16_t tx = px + HERO_PHOTO + 12, tw = LIST_W - tx - 8;
  uiDrawText(FONT_HEADLINE, uiFitText(FONT_HEADLINE, hero.name, tw).c_str(), tx, oy + h / 2 + 2, pal.text);
  uiDrawText(FONT_SMALL, uiFitText(FONT_SMALL, hero.sub, tw).c_str(), tx, oy + h / 2 + 18, pal.dim);
}

// Play all | Shuffle.
#define ACTIONS_GAP 10
static void composeActions(const Level &l) {
  const int16_t h = 28, y = (ROW_H - h) / 2, w = (LIST_W - 2 * 10 - ACTIONS_GAP) / 2;
  const struct {
    uint16_t icon;
    const char *label;
    uint16_t fill, ink;
  } buttons[2] = {{ICON_PLAY, l.kind == L_ARTIST_ALBUMS ? "Play all" : "Play", pal.accent, pal.onAccent},
                  {ICON_SHUFFLE, "Shuffle", pal.surface2, pal.text}};
  for (int b = 0; b < 2; b++) {
    const int16_t x = 10 + b * (w + ACTIONS_GAP);
    canvas->fillRect(x, y, w, h, buttons[b].fill);
    roundRect(x, y, w, h, uiRadiusPill(h), pal.bg);
    const int16_t tw = uiTextWidth(FONT_LABEL, buttons[b].label), cx = x + (w - 18 - 4 - tw) / 2;
    uiDrawIcon(ICONS_18, buttons[b].icon, cx, y + 5, buttons[b].ink);
    uiDrawText(FONT_LABEL, buttons[b].label, cx + 22, y + 18, buttons[b].ink);
  }
}

// The thumbnail slot: a cover, a photo or a placeholder icon, 30 px at
// (x, y), corners rounded per the Corners setting (artists: round).
static void composeArt(const Row *row, int16_t x, int16_t y, bool atRest, uint16_t bg) {
  const bool person = row->kind == R_ARTIST || row->kind == R_ALL_SONGS;
  const int16_t radius = person ? (uiStyle.square ? 0 : ART_THUMB / 2) : uiRadiusArt();
  const uint16_t *px = nullptr;
  bool missing = true;
  if (row->art) px = thumbFor(row->art, atRest, &missing);
  if (!px && missing && row->art2) px = thumbFor(row->art2, atRest, &missing);
  if (px) {
    canvas->drawRGBBitmap(x, y, px, ART_THUMB, ART_THUMB);
  } else {
    uint16_t icon = row->icon;
    if (!icon) {
      icon = person ? ICON_PERSON : row->kind == R_ALBUM ? ICON_ALBUM : row->kind == R_FOLDER ? ICON_FOLDER : ICON_MUSIC_NOTE;
    }
    const bool accentIcon = row->kind == R_SETTING || row->kind == R_GROUP || row->kind == R_BT || icon == ICON_STACK;
    canvas->fillRect(x, y, ART_THUMB, ART_THUMB, pal.surface2);
    uiDrawIcon(ICONS_18, icon, x + (ART_THUMB - 18) / 2, y + (ART_THUMB - 18) / 2, accentIcon ? pal.accent : pal.faint);
  }
  roundCorners(x, y, ART_THUMB, row->kind == R_SETTING || row->kind == R_GROUP || row->kind == R_BT ? (uiStyle.square ? 0 : 6) : radius, bg);
}

// Composes list row `index` (data `row`, or nullptr for an empty row) into the
// canvas at (0,0). When rowTop >= 0 the row is at rest with its top at that
// screen line and a playing row's title scrolls; while the list moves it's
// drawn trimmed instead.
// A slider row: icon, name and value on top, the track below (a dot per
// step, filled from Flat for the tone, from the left for the volume).
#define SLIDER_X0 (8 + ART_THUMB + 9)
#define SLIDER_X1 (LIST_W - 14)
static int16_t sliderX(uint8_t pos, uint8_t steps) {
  return SLIDER_X0 + (SLIDER_X1 - SLIDER_X0) * pos / (steps - 1);
}
static void composeSlider(const Row &row, uint16_t bg) {
  const int16_t h = ROW_H;
  const UiFont &body = uiFontBody(), &small = uiFontSmall();
  uiDrawIcon(ICONS_24, row.icon, 8 + (ART_THUMB - 24) / 2, (h - 24) / 2, pal.dim);
  const int16_t base = h / 2 - 3;
  const int16_t vw = uiTextWidth(small, row.right.c_str());
  uiDrawText(small, row.right.c_str(), SLIDER_X1 + 6 - vw, base, pal.accent);
  uiDrawText(body, uiFitText(body, row.line1, SLIDER_X1 - SLIDER_X0 - vw - 8).c_str(), SLIDER_X0, base, pal.text);
  const uint8_t steps = sliderSteps(row.id), pos = sliderPos(row.id);
  const int16_t ty = h - 11;  // track centre
  canvas->fillRoundRect(SLIDER_X0, ty - 2, SLIDER_X1 - SLIDER_X0, 4, 2, pal.line);
  const int16_t from = row.id == S_VOLUME_MAX ? SLIDER_X0 : sliderX(steps / 2, steps), at = sliderX(pos, steps);
  canvas->fillRoundRect(min(from, at), ty - 2, abs(at - from) + 1, 4, 2, pal.accent);
  for (uint8_t i = 0; i < steps; i++) {
    const int16_t x = sliderX(i, steps);
    const bool lit = (x >= min(from, at) && x <= max(from, at));
    canvas->fillCircle(x, ty, 2, lit ? pal.accent : pal.faint);
  }
  canvas->fillCircle(at, ty, uiStyle.compact ? 6 : 7, pal.accent);  // compact rows: clear of the name's descenders
  canvas->fillCircle(at, ty, 3, bg);
}

static void composeRow(int32_t index, const Row *row, int16_t rowTop) {
  const int16_t h = ROW_H;
  const bool playing = row && row->kind == R_SONG && isPlaying(row->id);
  const uint16_t bg = playing ? pal.playing : pal.bg;
  canvas->fillRect(0, 0, LIST_W, h, bg);
  if (!row) {
    return;
  }
  if (row->kind == R_HERO) {
    loadHero(level());
    composeHero(row->id, bg);
    return;
  }
  if (row->kind == R_ACTIONS) {
    composeActions(level());
    return;
  }
  if (row->kind == R_SECTION) {  // a category heading, set low over its rows
    String label = row->line1;
    label.toUpperCase();
    uiDrawText(FONT_LABEL, label.c_str(), 12, h - 10, pal.dim);
    uiDrawText(FONT_LABEL, row->right.c_str(), 16 + uiTextWidth(FONT_LABEL, label.c_str()), h - 10, pal.faint);
    canvas->drawFastHLine(12, h - 4, LIST_W - 24, pal.line);
    return;
  }
  if (row->kind == R_MORE) {
    uiDrawText(FONT_BODY, row->line1.c_str(), 12, h / 2 + 5, pal.accent);
    uiDrawIcon(ICONS_14, ICON_CHEVRON, LIST_W - 18, (h - 14) / 2, pal.accent);
    return;
  }
  if (row->kind == R_SLIDER) {
    composeSlider(*row, bg);
    return;
  }
  const UiFont &body = uiFontBody(), &small = uiFontSmall();
  const bool drill = row->kind == R_SETTING ? row->chevron : row->kind != R_SONG && row->kind != R_CHOICE && row->kind != R_BT;
  const int16_t slotX = 8;
  int16_t textX = slotX + ART_THUMB + 9;
  int16_t right = LIST_W - 6;
  const int16_t slotY = (h - ART_THUMB) / 2;
  if (row->kind == R_CHOICE) {
    if (level().param == S_THEME) {  // a swatch of the theme
      const UiPalette &p = uiThemePalette(row->id);
      canvas->fillRect(slotX, slotY, ART_THUMB, ART_THUMB, p.bg);
      canvas->fillRect(slotX + 5, slotY + 18, 20, 3, p.text);
      canvas->fillRect(slotX + 5, slotY + 23, 13, 2, p.dim);
      drawDot(slotX + 20, slotY + 10, 5, p.accent, p.bg);
      canvas->drawRect(slotX, slotY, ART_THUMB, ART_THUMB, pal.line);
      roundCorners(slotX, slotY, ART_THUMB, uiStyle.square ? 0 : 6, bg);
    } else {
      textX = 14;
    }
    if (row->checked) {
      uiDrawIcon(ICONS_18, ICON_CHECK, LIST_W - 26, (h - 18) / 2, pal.accent);
      right = LIST_W - 30;
    }
  } else {
    composeArt(row, slotX, slotY, rowTop >= 0, bg);
  }
  if (drill) {
    uiDrawIcon(ICONS_14, ICON_CHEVRON, LIST_W - 18, (h - 14) / 2, pal.faint);
    right = LIST_W - 22;
  }
  const bool twoLines = row->line2.length() > 0;
  const int16_t base1 = twoLines ? h / 2 - 3 : h / 2 + body.ascent / 3;
  const int16_t base2 = base1 + small.ascent + 2;
  if (row->right.length()) {
    const int16_t w = uiTextWidth(small, row->right.c_str());
    uiDrawText(small, row->right.c_str(), right - w, h / 2 + small.ascent / 3, playing ? pal.accent : pal.dim);
    right -= w + 8;
  }
  const int16_t textW = right - textX;
  const bool wholeRow = rowTop >= 0 && rowTop + h <= LIST_END;
  if (playing && wholeRow) {
    marqueeSet(listMarquee, row->line1, textX, rowTop + base1 - body.ascent, textW, body, pal.accent, bg);
    marqueeCompose(listMarquee, textX, base1 - body.ascent);
  } else {
    uiDrawText(body, uiFitText(body, row->line1, textW).c_str(), textX, base1, playing ? pal.accent : pal.text);
  }
  if (twoLines) {
    uiDrawText(small, uiFitText(small, row->line2, textW).c_str(), textX, base2, pal.dim);
  }
  if (row->kind == R_SETTING && row->id == S_UPDATE && artUpdateState() == UPD_DOWNLOADING) {
    const int16_t w = LIST_W - textX - 12;
    canvas->fillRect(textX, h - 4, w, 2, pal.line);
    canvas->fillRect(textX, h - 4, w * artUpdatePercent() / 100, 2, pal.accent);
  }
}

// ---------------------------------------------------------------- Album grid
// Three 64 px covers to a row, each with the album's name and artist below.
// Entries come from a small cache by index, names already fitted. Covers
// show the 30 px thumbnail enlarged at once; while the grid is at rest
// gridTick() decodes the real JPEGs (visible rows first, then one row each
// way), a cover per tick. Results are kept in PSRAM (8 KB each).
#define GRID_PIC 64
#define GRID_GAP 8
#define GRID_PITCH (GRID_PIC + GRID_GAP)
#define GRID_X0 ((LIST_W - GRID_COLS * GRID_PIC - (GRID_COLS - 1) * GRID_GAP) / 2)
#define GRID_TOP 4
#define GRID_PIC_BYTES (GRID_PIC * GRID_PIC * 2)

struct GridItem {
  int32_t index = -1;  // album.idx position, -1 free
  uint32_t id = 0, key = 0;  // album id; cover key (0: none, e.g. "none")
  uint16_t icon = ICON_ALBUM;  // placeholder
  String name, artist;  // in full
  String title, sub;    // fitted to the tile
};
#define GRID_ITEMS 18
static GridItem gridItems[GRID_ITEMS];

static const UiFont &gridTitleFont() { return uiStyle.large ? FONT_BODY : FONT_LABEL; }
static const UiFont &gridSubFont() { return uiStyle.large ? FONT_SMALL : FONT_TAB; }

static const GridItem *gridItem(int32_t i) {
  if (i < 0 || i >= levelCount(level())) return nullptr;
  GridItem &it = gridItems[i % GRID_ITEMS];
  if (it.index == i) return &it;
  it = GridItem();
  uint32_t id;
  AlbumRecord al;
  ArtistRecord a;
  if (!Catalog::albumByName(i, id) || !Catalog::album(id, al)) return nullptr;
  it.index = i;
  it.id = id;
  it.name = al.name;
  if (al.flags & (ALBUM_NONE | ALBUM_NONE_ALL)) {  // loose songs
    it.icon = ICON_STACK;
    it.sub = plural(al.songCount, "song");
  } else {
    it.artist = Catalog::artist(al.artistId, a) ? String(a.name) : String("");
    it.key = artAlbumKey(it.artist.c_str(), al.name);
    it.sub = it.artist.length() ? it.artist : plural(al.songCount, "song");
  }
  it.title = uiFitText(gridTitleFont(), it.name, GRID_PIC);
  it.sub = uiFitText(gridSubFont(), it.sub, GRID_PIC);
  return &it;
}

enum GridPicState : uint8_t {
  GP_THUMB,       // enlarged thumbnail; the JPEG not tried yet
  GP_THUMB_ONLY,  // enlarged thumbnail; no JPEG to decode
  GP_JPEG,        // the cover itself
  GP_NONE,        // nothing at all (placeholder)
};
struct GridPic {
  uint32_t key = 0, used = 0;
  uint16_t bg = 0;
  uint8_t state = GP_NONE;
  uint16_t *px = nullptr;  // GRID_PIC_BYTES in PSRAM, kept when the entry is reused
};
#define GRID_PICS 96
static GridPic gridPics[GRID_PICS];
static uint32_t gridPicClock = 0;
static uint16_t *gridScratch = nullptr;  // no PSRAM: one picture at a time

static GridPic *gridPicFind(uint32_t key) {
  for (GridPic &p : gridPics) {
    if (p.key == key && p.bg == pal.surface2) {
      p.used = ++gridPicClock;
      return &p;
    }
  }
  return nullptr;
}

// An entry for `key` (its own, else a free or the least recently used one).
static GridPic *gridPicSlot(uint32_t key) {
  GridPic *slot = &gridPics[0];
  for (GridPic &p : gridPics) {
    if (p.key == key || !p.key) { slot = &p; break; }
    if (p.used < slot->used) slot = &p;
  }
  if (!slot->px) slot->px = static_cast<uint16_t *>(heap_caps_malloc(GRID_PIC_BYTES, MALLOC_CAP_SPIRAM));
  if (!slot->px) return nullptr;
  slot->key = key;
  slot->bg = pal.surface2;
  slot->used = ++gridPicClock;
  return slot;
}

// Pictures that may be replaced by a download: looked at again.
static void gridPicsForget() {
  for (GridPic &p : gridPics) {
    if (p.state != GP_JPEG) p.key = 0;
  }
}

// The tile's picture, nullptr for the placeholder.
static const uint16_t *gridPicture(const GridItem &it, bool atRest) {
  if (!it.key) return nullptr;
  if (GridPic *p = gridPicFind(it.key)) return p->state == GP_NONE ? nullptr : p->px;
  bool missing;
  const uint16_t *thumb = thumbFor(it.key, atRest, &missing);
  if (!thumb) return nullptr;  // none (gridTick tries the JPEG), or not this frame
  if (GridPic *p = gridPicSlot(it.key)) {
    enlargeThumb(thumb, p->px, GRID_PIC);
    p->state = GP_THUMB;
    return p->px;
  }
  if (!gridScratch && !(gridScratch = static_cast<uint16_t *>(malloc(GRID_PIC_BYTES)))) return nullptr;
  enlargeThumb(thumb, gridScratch, GRID_PIC);
  return gridScratch;
}

// The playing song's album, as cover keys (0: none).
static void playingAlbumKeys(uint32_t &key, uint32_t &key2) {
  key = key2 = 0;
  if (playIndex < 0 || current.album.isEmpty()) return;
  const String album = current.album.substring(0, sizeof(AlbumRecord::name) - 1);
  const String &artist = current.albumArtist.length() ? current.albumArtist : current.artist;
  key = artAlbumKey(artist.length() ? artist.c_str() : "Unknown Artist", album.c_str());
  if (current.albumArtist.isEmpty()) key2 = artAlbumKey("Various Artists", album.c_str());
}

// Lines from.. (h of them, h <= CANVAS_H) of grid row `index`, into the
// canvas from its top.
static void composeGridSlice(int32_t index, int16_t from, int16_t h, bool atRest) {
  canvas->fillRect(0, 0, LIST_W, h, pal.bg);
  const UiFont &tf = gridTitleFont(), &sf = gridSubFont();
  const int16_t py = GRID_TOP - from;
  const int16_t b1 = py + GRID_PIC + 5 + tf.ascent, b2 = b1 + tf.descent + sf.ascent;
  const int16_t radius = uiStyle.square ? 0 : 6;
  uint32_t playKey, playKey2;
  playingAlbumKeys(playKey, playKey2);
  for (int c = 0; c < GRID_COLS; c++) {
    const GridItem *it = gridItem(index * GRID_COLS + c);
    if (!it) continue;
    const int16_t x = GRID_X0 + c * GRID_PITCH;
    if (py < h && py + GRID_PIC > 0) {
      const uint16_t *px = gridPicture(*it, atRest);
      if (px) {
        uint16_t *buf = canvas->getBuffer();
        const int16_t cw = canvas->width();
        for (int16_t j = max<int16_t>(0, -py); j < GRID_PIC && py + j < h; j++) {
          memcpy(buf + (py + j) * cw + x, px + j * GRID_PIC, GRID_PIC * 2);
        }
      } else {
        canvas->fillRect(x, py, GRID_PIC, GRID_PIC, pal.surface2);
        uiDrawIcon(ICONS_24, it->icon, x + (GRID_PIC - 24) / 2, py + (GRID_PIC - 24) / 2,
                   it->icon == ICON_STACK ? pal.accent : pal.faint);
      }
      roundCorners(x, py, GRID_PIC, radius, pal.bg);
    }
    const bool playing = it->key && (it->key == playKey || it->key == playKey2);
    if (b1 - tf.ascent < h && b1 + tf.descent > 0) {
      uiDrawText(tf, it->title.c_str(), x, b1, playing ? pal.accent : pal.text, x, x + GRID_PIC);
    }
    if (b2 - sf.ascent < h && b2 + sf.descent > 0) {
      uiDrawText(sf, it->sub.c_str(), x, b2, pal.dim, x, x + GRID_PIC);
    }
  }
}

// Grid row r on screen (at rest).
static void drawGridRow(int r) {
  const int16_t rowY = LIST_Y + r * GRID_ROW_H;
  if (rowY >= LIST_END) return;
  const int32_t index = level().top + r;
  const int16_t rowH = min<int16_t>(GRID_ROW_H, LIST_END - rowY);
  for (int16_t s = 0; s < rowH; s += CANVAS_H) {
    const int16_t n = min<int16_t>(CANVAS_H, rowH - s);
    composeGridSlice(index, s, n, true);
    if (r == 0 && s == 0 && levelCount(level()) == 0) {
      uiDrawText(FONT_SMALL, Catalog::songCount() ? "Nothing here" : "No MP3 files found", 10, 24, pal.dim);
    }
    listBlit(0, rowY + s, LIST_W, n);
  }
}

static void drawRow(int r) {
  if (isGrid(level())) {
    drawGridRow(r);
    return;
  }
  const Level &l = level();
  const int32_t index = l.top + r;
  const int16_t rowY = LIST_Y + r * ROW_H;
  if (rowY >= LIST_END) {
    return;
  }
  const int32_t count = levelCount(l);
  Row row;
  const bool have = index < count && levelRow(l, index, row);
  const bool playing = have && row.kind == R_SONG && isPlaying(row.id);
  if (!playing && listMarquee.y >= rowY && listMarquee.y < rowY + ROW_H) {
    listMarquee.active = false;  // this row no longer shows the playing song
  }
  composeRow(index, have ? &row : nullptr, rowY);
  if (!have && r == 0 && count == 0) {
    uiDrawText(FONT_SMALL, Catalog::songCount() ? "Nothing here" : "No MP3 files found", 10, 24, pal.dim);
  }
  listBlit(0, rowY, LIST_W, min<int16_t>(ROW_H, LIST_END - rowY));
}

// Letter strip: '#', A..Z; letters with no entries dimmed, the current one
// (the first visible row's) highlighted. Blank for lists without a jump table.
static int stripLetter(const Level &l, const JumpTable *j) {
  int current = -1;
  if (j) {
    const int32_t first = isGrid(l) ? l.top * GRID_COLS : l.top - static_cast<int32_t>(jumpOffset(l));  // first entry on screen
    if (first < 0) return -1;  // the list rows above the songs
    for (int b = 0; b < 27; b++) {
      if (static_cast<uint32_t>(first) >= j->start[b] && static_cast<uint32_t>(first) < j->start[b + 1]) {
        current = b;
      }
    }
  }
  return current;
}

static int stripShown = -2;  // letter highlighted on screen (-1: none, -2: hidden)

// The panel's hardware scroll shifts whole rows, the strip's column with
// them, so while the list moves the strip is hidden (its column blank: a
// blank column shifts invisibly) and drawn again when the list settles.
// Re-sending it each frame still showed the letters jump for the moment
// between the shift and the re-send. Kept composed here (5.8 KB), rebuilt
// only when its letters change.
static bool nowOpen = false;  // Now Playing is up (its code is further down)
static uint16_t *stripBuf = nullptr;              // in PSRAM: only sent, a few times a second at most
static int stripBuiltFor = -3;                 // highlighted letter it was built with
static const JumpTable *stripBuiltTable = nullptr;
static bool stripStale = true;                 // theme changed


// Sends `px` (w x h) to the list area at screen line y, wrapping like listBlit.
static void listPush(int16_t x, int16_t y, int16_t w, int16_t h, const uint16_t *px) {
  if (nowOpen) return;  // lcdPushPixels ignores the mute
  const int16_t mem = (y - LIST_Y + listOffset) % LIST_H;
  const int16_t first = min<int16_t>(h, LIST_H - mem);
  lcdPushPixels(x, LIST_Y + mem, w, first, px);
  if (first < h) lcdPushPixels(x, LIST_Y, w, h - first, px + first * w);
}

static void buildStrip(const JumpTable *j, int current) {
  if (!stripBuf) stripBuf = psramArray<uint16_t>(STRIP_W * LIST_AREA_H);
  for (uint32_t i = 0; i < STRIP_W * LIST_AREA_H; i++) stripBuf[i] = pal.bg;
  if (j) {
    const int perChunk = 6;  // 6 letters x 7 px = 42 px, fits the canvas
    for (int first = 0; first < 27; first += perChunk) {
      const int n = min(perChunk, 27 - first);
      canvas->fillRect(0, 0, STRIP_W, n * STRIP_PITCH, pal.bg);
      for (int k = 0; k < n; k++) {
        const int b = first + k;
        const char c = b == 0 ? '#' : static_cast<char>('A' + b - 1);
        const uint16_t color = b == current ? pal.accent : j->start[b] < j->start[b + 1] ? pal.faint : pal.line;
        canvas->drawChar(4, k * STRIP_PITCH, c, color, color, 1);
      }
      const uint16_t *src = canvas->getBuffer();
      for (int line = 0; line < n * STRIP_PITCH; line++) {
        memcpy(stripBuf + (STRIP_TOP + first * STRIP_PITCH + line) * STRIP_W, src + line * canvas->width(),
               STRIP_W * sizeof(uint16_t));
      }
    }
  }
  stripBuiltFor = current;
  stripBuiltTable = j;
  stripStale = false;
}

static void hideStrip() {
  if (stripShown == -2) return;
  lcdFillRect(LIST_W, LIST_Y, STRIP_W, LIST_H, pal.bg);  // the whole column, wherever the offset is
  stripShown = -2;
}

static void drawStrip() {
  const Level &l = level();
  const JumpTable *j = levelJump(l);
  const int current = stripLetter(l, j);
  stripShown = current;
  if (stripStale || current != stripBuiltFor || j != stripBuiltTable) buildStrip(j, current);
  listPush(LIST_W, LIST_Y, STRIP_W, LIST_AREA_H, stripBuf);
}

// Redraws the strip only when the highlighted letter changed.
static void updateStrip() {
  const Level &l = level();
  if (stripLetter(l, levelJump(l)) != stripShown) {
    drawStrip();
  }
}

static void drawRows() {
  for (int r = 0; r < VISIBLE_ROWS; r++) {
    drawRow(r);
  }
}

static void drawList() {
  if (!hasHero(level())) heroFree();
  drawRows();
  drawStrip();
}

// ================================================================ Swipe scrolling
// The list follows the finger pixel by pixel; a flick keeps it coasting with
// friction. It always comes to rest on a row boundary, so taps, the letter
// strip, page buttons and the playing row's marquee work in whole rows.
enum Motion : uint8_t {
  M_IDLE,   // at rest
  M_PRESS,  // finger down in the list, not moved far enough to be a drag
  M_DRAG,   // list follows the finger
  M_FLING,  // coasting after a flick
  M_SNAP,   // settling onto the nearest row
};

#define DRAG_SLOP_PX 8        // finger travel before a press becomes a drag
#define FLING_MIN_V 0.25f     // px/ms at release to start a flick
#define FLING_STOP_V 0.06f    // px/ms where coasting ends and the list snaps
#define FLING_MAX_V 30.0f     // px/ms (about one row per ms)
#define FLING_DECAY 0.998f    // speed kept per ms of coasting
#define FLING_STACK_MS 600    // a flick this soon after catching one adds its speed
#define VELOCITY_WINDOW_MS 120
#define FRAME_MS 15

static Motion motion = M_IDLE;
static int32_t scrollPx = 0;     // first visible pixel line of the list content
static int32_t scrollMaxPx = 0;
static int32_t scrollCount = 0;  // rows in the list being scrolled
static int32_t snapTarget = 0;
static bool scrollDirty = false;
static int16_t pressY = 0, dragLastY = 0;
static bool pressTaps = false;   // false when the press caught a moving list
static float flingV = 0;         // px/ms; positive moves toward later rows
static float caughtV = 0;        // speed of the flick the press caught
static uint32_t pressAt = 0, lastFrame = 0;

struct TouchSample {
  uint32_t t;
  int16_t y;
};
#define SAMPLES 6
static TouchSample samples[SAMPLES];
static uint8_t sampleCount = 0, sampleNext = 0;

static void addSample(int16_t y) {
  samples[sampleNext] = {millis(), y};
  sampleNext = (sampleNext + 1) % SAMPLES;
  if (sampleCount < SAMPLES) sampleCount++;
}

// Finger speed over the last moments before release, in content px/ms.
static float releaseVelocity() {
  if (sampleCount < 2) return 0;
  const TouchSample &last = samples[(sampleNext + SAMPLES - 1) % SAMPLES];
  // A poll after the last move saw the finger resting: it stopped, then lifted.
  // (Slow frames can delay polls; without such a poll it was still moving.)
  if (static_cast<int32_t>(touchLastStillPoll() - last.t) > 0) return 0;
  const TouchSample *first = nullptr;
  for (int k = sampleCount - 1; k >= 1; k--) {  // oldest sample inside the window
    const TouchSample &s = samples[(sampleNext + SAMPLES - 1 - k) % SAMPLES];
    if (last.t - s.t <= VELOCITY_WINDOW_MS) {
      first = &s;
      break;
    }
  }
  if (!first) {  // slow frames spaced the samples out: use the previous one
    first = &samples[(sampleNext + SAMPLES - 2) % SAMPLES];
  }
  if (last.t == first->t) return 0;
  return static_cast<float>(first->y - last.y) / static_cast<float>(last.t - first->t);
}

// Rows fetched while the list moves (each frame shows mostly the same rows).
#define ROW_CACHE 16
static Row rowCache[ROW_CACHE];
static int32_t rowCacheIndex[ROW_CACHE];

static void clearRowCache() {
  for (int i = 0; i < ROW_CACHE; i++) {
    rowCacheIndex[i] = -1;
    rowCache[i] = Row();
  }
  for (GridItem &it : gridItems) it = GridItem();
}

static const Row *cachedRow(int32_t index) {
  if (index < 0 || index >= scrollCount) return nullptr;
  const int slot = index % ROW_CACHE;
  if (rowCacheIndex[slot] != index) {
    rowCache[slot] = Row();
    rowCacheIndex[slot] = levelRow(level(), index, rowCache[slot]) ? index : -1;
  }
  return rowCacheIndex[slot] == index ? &rowCache[slot] : nullptr;
}

// True while the list may be off a row boundary (including a press that
// caught a moving list).
static bool listMoving() {
  return motion != M_IDLE && !(motion == M_PRESS && pressTaps);
}

static int32_t shownPx = 0;  // scroll position currently on screen
static uint32_t movingFrames = 0, movingFrameMs = 0;  // for the Serial log

// Draws list lines from .. from+n-1 (0 = top of the list area) for the
// content at scroll position px, cutting rows where the band starts and ends.
static void drawListBand(int32_t px, int16_t from, int16_t n) {
  int32_t line = px + from;  // content line
  const int32_t end = line + n;
  while (line < end) {
    const int32_t index = line / ROW_H;
    const int16_t inRow = line % ROW_H;
    if (isGrid(level())) {  // in canvas-sized slices
      const int16_t h = min<int32_t>(min<int32_t>(ROW_H - inRow, end - line), CANVAS_H);
      composeGridSlice(index, inRow, h, false);
      listBlit(0, LIST_Y + (line - px), LIST_W, h);
      line += h;
      continue;
    }
    const int16_t h = min<int32_t>(ROW_H - inRow, end - line);
    composeRow(index, cachedRow(index), -1);
    listBlit(0, LIST_Y + (line - px), LIST_W, h, inRow);
    line += h;
  }
}

// Shows the list at scrollPx: the panel shifts the list area and only the
// lines that came into view are drawn (all of it after a big jump).
static uint32_t firstFrameAt = 0;

static void drawMovingList() {
  const uint32_t t0 = millis();
  thumbLookups = THUMB_LOOKUPS_PER_FRAME;
  if (movingFrames == 0) firstFrameAt = t0;
  const int32_t delta = scrollPx - shownPx;
  if (delta >= LIST_H || delta <= -LIST_H) {
    drawListBand(scrollPx, 0, LIST_H);
  } else if (delta != 0) {
    hideStrip();  // before the shift: see stripShown
    setListOffset(listOffset + delta);
    if (delta > 0) {
      drawListBand(scrollPx, LIST_H - delta, delta);
    } else {
      drawListBand(scrollPx, 0, -delta);
    }
  }
  shownPx = scrollPx;
  level().top = scrollPx / ROW_H;
  movingFrames++;
  movingFrameMs += millis() - t0;
}

// Takes the list's rest position as the scroll origin.
static void beginScroll() {
  scrollCount = listRowCount(level());
  scrollPx = shownPx = level().top * ROW_H;
  // Normally the last page ends at the last row; page down can leave the
  // list further on, so allow staying there.
  scrollMaxPx = max<int32_t>(max<int32_t>(0, scrollCount - FULL_ROWS) * ROW_H, scrollPx);
  clearRowCache();
}

// Moves the list; returns false if it hit an end.
static bool setScroll(int32_t px) {
  const int32_t clamped = constrain(px, 0, scrollMaxPx);
  if (clamped != scrollPx) {
    scrollPx = clamped;
    scrollDirty = true;
  }
  return clamped == px;
}

static void startSnap() {
  snapTarget = constrain((scrollPx + ROW_H / 2) / ROW_H * ROW_H, 0, scrollMaxPx / ROW_H * ROW_H);
  motion = M_SNAP;
  lastFrame = millis();
}

// At rest on a row: normal drawing (marquee for the playing row).
static void settleList() {
  motion = M_IDLE;
  scrollDirty = false;
  level().top = scrollPx / ROW_H;
  if (shownPx != scrollPx) {
    drawRows();  // not drawn at this position yet
  } else {
    for (int r = 0; r < VISIBLE_ROWS; r++) {  // the screen is right; restart the
      const Row *row = cachedRow(level().top + r);  // playing row's marquee
      if (row && row->kind == R_SONG && isPlaying(row->id)) {
        drawRow(r);
      }
    }
  }
  shownPx = scrollPx;
  if (thumbPending) {  // rows drawn while moving left placeholders
    thumbPending = false;
    drawRows();
  }
  updateStrip();
  if (movingFrames) {
    const uint32_t total = millis() - firstFrameAt;
    Serial.printf("[scroll] rest at row %ld: %lu frames in %lu ms (%lu ms per frame, %lu drawing), "
                  "audio underruns %lu\n",
                  level().top, movingFrames, total, total / movingFrames,
                  movingFrameMs / movingFrames, audioUnderruns());
    movingFrames = movingFrameMs = 0;
  }
}

// Ends any movement at once on the nearest row (before navigation, buttons...).
static void stopList() {
  if (listMoving()) {
    scrollPx = constrain((scrollPx + ROW_H / 2) / ROW_H * ROW_H, 0, scrollMaxPx);
    settleList();
  } else {
    motion = M_IDLE;
  }
}

// Rows' content changed (e.g. the playing highlight moved).
static void refreshRows() {
  if (listMoving()) {
    shownPx = scrollPx + 2 * LIST_H;  // next frame redraws the whole list
    scrollDirty = true;
  } else {
    drawRows();
  }
}

static void tickList() {
  if (motion == M_IDLE || motion == M_PRESS) return;
  const uint32_t now = millis();
  if (motion == M_FLING || motion == M_SNAP) {
    const uint32_t dt = now - lastFrame;
    if (dt < FRAME_MS) return;
    lastFrame = now;
    if (motion == M_FLING) {
      // Exact distance under exponential friction over dt (frames vary).
      const uint32_t step = min<uint32_t>(dt, 200);
      const float keep = powf(FLING_DECAY, static_cast<float>(step));
      const float dist = flingV * (1.0f - keep) / -logf(FLING_DECAY);
      flingV *= keep;
      if (!setScroll(scrollPx + lroundf(dist))) {
        flingV = 0;  // hit an end
      }
      if (fabsf(flingV) < FLING_STOP_V) {
        startSnap();
      }
    } else {
      const int32_t d = snapTarget - scrollPx;
      int32_t move = d / 2;
      if (abs(move) < 3) move = constrain(d, -3, 3);
      setScroll(scrollPx + move);
      if (scrollPx == snapTarget) {
        settleList();
        return;
      }
    }
  }
  if (scrollDirty) {
    scrollDirty = false;
    drawMovingList();
  }
}

static void tapRow(int r);

static int16_t pressX = 0;

static void listTouchDown(int16_t x, int16_t y) {
  pressX = x;
  const bool moving = motion == M_FLING || motion == M_SNAP;
  caughtV = motion == M_FLING ? flingV : 0;
  if (!moving) {
    beginScroll();
  }
  motion = M_PRESS;
  pressTaps = !moving;  // touching a moving list just stops it
  pressY = dragLastY = y;
  pressAt = millis();
  sampleCount = sampleNext = 0;
  addSample(y);
}

static void listTouchMove(int16_t y) {
  if (motion == M_PRESS && abs(y - pressY) > DRAG_SLOP_PX) {
    motion = M_DRAG;
    listMarquee.active = false;
  }
  if (motion == M_DRAG) {
    setScroll(scrollPx + (dragLastY - y));
    dragLastY = y;
    addSample(y);
  }
}

static void listTouchUp() {
  if (motion == M_PRESS) {
    if (pressTaps) {
      motion = M_IDLE;
      tapRow((pressY - LIST_Y) / ROW_H);
    } else {
      startSnap();  // caught mid-flick: settle where it stopped
    }
    return;
  }
  if (motion != M_DRAG) return;
  float v = releaseVelocity();
  if (fabsf(v) < FLING_MIN_V) {
    startSnap();
    return;
  }
  // Quick repeated flicks the same way build up speed.
  if (caughtV != 0 && (caughtV > 0) == (v > 0) && millis() - pressAt < FLING_STACK_MS) {
    v += caughtV;
  }
  flingV = constrain(v, -FLING_MAX_V, FLING_MAX_V);
  motion = M_FLING;
  lastFrame = millis();
}

// Elapsed time estimated from the decoder's position within the audio bytes.
static uint32_t elapsedMs() {
  if (playIndex < 0) {
    return 0;
  }
  const uint32_t pos = audioFilePos();
  if (current.durationMs == 0 || current.audioEnd <= current.audioStart ||
      pos <= current.audioStart) {
    return 0;
  }
  const uint64_t done = min(pos, current.audioEnd) - current.audioStart;
  return done * current.durationMs / (current.audioEnd - current.audioStart);
}

// Position in the file as a fraction of `width` pixels.
static int progressPx(int width) {
  const uint32_t size = audioFileSize();
  if (playIndex < 0 || size == 0) return 0;
  return constrain(static_cast<int>(static_cast<uint64_t>(audioFilePos()) * width / size), 0, width);
}

// The playing song's cover thumbnail (nullptr: none).
static const uint16_t *currentThumb() {
  if (playIndex < 0 || current.album.isEmpty()) return nullptr;
  const String artist = current.albumArtist.length() ? current.albumArtist
                        : current.artist.length()    ? current.artist
                                                     : String("Unknown Artist");
  bool missing = true;
  const uint16_t *px = thumbFor(artAlbumKey(artist.c_str(), current.album.c_str()), true, &missing);
  if (!px && missing && current.albumArtist.isEmpty()) {
    px = thumbFor(artAlbumKey("Various Artists", current.album.c_str()), true, &missing);
  }
  return px;
}

// ---------------------------------------------------------------- Mini player
// Above the tabs: a progress line, the cover, title and artist, play/pause
// and next. Tapping the rest opens Now Playing.
#define MINI_PLAY_X 176
#define MINI_NEXT_X 206

static void drawMini() {
  canvas->fillRect(0, 0, SCREEN_W, MINI_H, pal.surface);
  const int px = progressPx(SCREEN_W);
  canvas->fillRect(0, 0, SCREEN_W, 2, pal.line);
  canvas->fillRect(0, 0, px, 2, pal.accent);
  lastProgressPx = px;
  if (playIndex < 0) {
    uiDrawText(FONT_SMALL, Catalog::songCount() ? "Tap a song to play" : "No MP3 files found", 10, 26, pal.dim);
  } else {
    const uint16_t *art = currentThumb();
    if (art) {
      canvas->drawRGBBitmap(8, 7, art, ART_THUMB, ART_THUMB);
    } else {
      canvas->fillRect(8, 7, ART_THUMB, ART_THUMB, pal.surface2);
      uiDrawIcon(ICONS_18, ICON_MUSIC_NOTE, 14, 13, pal.faint);
    }
    roundCorners(8, 7, ART_THUMB, uiRadiusArt(), pal.surface);
    const int16_t textW = MINI_PLAY_X - 4 - 46;
    uiDrawText(FONT_BODY, uiFitText(FONT_BODY, current.title, textW).c_str(), 46, 21, pal.text);
    const String artist = current.artist.isEmpty() ? "Unknown artist" : current.artist;
    uiDrawText(FONT_SMALL, uiFitText(FONT_SMALL, artist, textW).c_str(), 46, 34, pal.dim);
    uiDrawIcon(ICONS_24, audioState() == PLAYING ? ICON_PAUSE : ICON_PLAY, MINI_PLAY_X + 2, 10, pal.text);
    uiDrawIcon(ICONS_24, ICON_NEXT, MINI_NEXT_X + 4, 10, pal.text);
  }
  lcdBlit(0, MINI_Y, SCREEN_W, MINI_H);
}

// Moves the mini player's progress line (drawn straight to the screen).
static void drawMiniProgress(bool force) {
  const int px = progressPx(SCREEN_W);
  if (!force && px == lastProgressPx) return;
  if (force || px < lastProgressPx) {
    lcdFillRect(px, MINI_Y, SCREEN_W - px, 2, pal.line);
    lcdFillRect(0, MINI_Y, px, 2, pal.accent);
  } else {
    lcdFillRect(lastProgressPx, MINI_Y, px - lastProgressPx, 2, pal.accent);
  }
  lastProgressPx = px;
}

void uiShowStatus(const char *line1, const char *line2) {
  dropNow();
  resetListScroll();
  canvas->fillRect(0, 0, SCREEN_W, CANVAS_H, C_BG);
  drawCenteredText(line1, SCREEN_W / 2, 6, 2, C_TEXT);
  drawCenteredText(line2, SCREEN_W / 2, 30, 1, C_DIM);
  lcdBlit(0, 130, SCREEN_W, CANVAS_H);
}

// Clears the screen under a plain "MP3 Player" header.
static void drawPlainScreen() {
  dropNow();
  resetListScroll();
  lcdFillRect(0, HEADER_H, SCREEN_W, SCREEN_H - HEADER_H, C_BG);
  canvas->fillRect(0, 0, SCREEN_W, HEADER_H, C_HEADER);
  uiDrawText(FONT_TITLE, "MP3 Player", 10, 22, pal.text);
  lcdBlit(0, 0, SCREEN_W, HEADER_H);
}

void uiShowMessage(const char *line1, const char *line2) {
  drawPlainScreen();
  uiShowStatus(line1, line2);
}

#define PROGRESS_TITLE_Y 62
#define PROGRESS_SCREEN_Y 104
#define FOLDER_Y 160
#define BAR_X 20
#define BAR_W (SCREEN_W - 2 * BAR_X)

void uiShowProgress(bool redraw, const char *title, const char *phase, float fraction,
                    const String &counts, const char *folder, const char *hint) {
  if (redraw) {
    drawPlainScreen();
    canvas->fillRect(0, 0, SCREEN_W, CANVAS_H, C_BG);
    drawCenteredText(title, SCREEN_W / 2, 6, 2, C_TEXT);
    lcdBlit(0, PROGRESS_TITLE_Y, SCREEN_W, CANVAS_H);
    canvas->fillRect(0, 0, SCREEN_W, CANVAS_H, C_BG);
    canvas->setTextSize(1);
    canvas->setTextColor(C_DIM);
    // Hint: up to two lines, split at '\n'.
    const String h = hint;
    const int nl = h.indexOf('\n');
    drawCenteredText(nl < 0 ? h : h.substring(0, nl), SCREEN_W / 2, 10, 1, C_DIM);
    if (nl >= 0) {
      drawCenteredText(h.substring(nl + 1), SCREEN_W / 2, 22, 1, C_DIM);
    }
    lcdBlit(0, SCREEN_H - CANVAS_H, SCREEN_W, CANVAS_H);
  }
  // Phase, bar, counts.
  fraction = constrain(fraction, 0.0f, 1.0f);
  canvas->fillRect(0, 0, SCREEN_W, CANVAS_H, C_BG);
  drawCenteredText(phase, SCREEN_W / 2, 0, 1, C_TEXT);
  canvas->fillRect(BAR_X, 15, BAR_W, 6, pal.line);
  canvas->fillRect(BAR_X, 15, static_cast<int16_t>(BAR_W * fraction), 6, pal.accent);
  roundRect(BAR_X, 15, BAR_W, 6, uiStyle.square ? 0 : 3, pal.bg);
  drawCenteredText(counts + (counts.isEmpty() ? "" : "   ") + String(static_cast<int>(fraction * 100)) + "%",
                   SCREEN_W / 2, 32, 1, C_DIM);
  lcdBlit(0, PROGRESS_SCREEN_Y, SCREEN_W, CANVAS_H);
  // Folder being worked on: two lines, trimmed from the left.
  canvas->fillRect(0, 0, SCREEN_W, CANVAS_H, C_BG);
  if (folder && folder[0]) {
    const String converted = decodeUtf8(reinterpret_cast<const uint8_t *>(folder), strlen(folder));
    // Two lines of the path, its end kept: the first line takes what fits.
    const int16_t room = SCREEN_W - 20;
    String rest = converted;
    while (uiTextWidth(FONT_SMALL, rest.c_str()) > 2 * room && rest.length() > 1) rest.remove(0, 1);
    size_t cut = rest.length();
    while (cut > 0 && uiTextWidth(FONT_SMALL, rest.substring(0, cut).c_str()) > room) cut--;
    uiDrawText(FONT_LABEL, "FOLDER", 10, 10, pal.dim);
    uiDrawText(FONT_SMALL, rest.substring(0, cut).c_str(), 10, 25, pal.text);
    uiDrawText(FONT_SMALL, rest.substring(cut).c_str(), 10, 39, pal.text);
  }
  lcdBlit(0, FOLDER_Y, SCREEN_W, CANVAS_H);
}

void uiShowPlayer() {
  dropNow();
  static bool initialized = false;
  if (!initialized) {
    resetTabs();
    loadPlayModes();
    loadAudioSettings();
    initialized = true;
  }
  if (!scrollAreaSet) {
    lcdScrollArea(LIST_Y, LIST_H);
    listOffset = 0;
    scrollAreaSet = true;
  }
  String pass;
  if (!wifiSavedCredentials(wifiSsid, pass)) wifiSsid = "";
  motion = M_IDLE;
  drawHeader();
  drawList();
  drawMini();
  drawTabs();
}

// ================================================================ Now Playing
// Full screen: cover, title, seek bar, controls, volume. The browse screen's
// own updates keep running underneath; the LCD is muted for them while this
// is up and unmuted only for this screen's drawing.
static uint32_t nowSongId = LIB_NONE;
static bool volumeDrag = false;
static String playFromTitle;  // the list playback started from

#define NP_HEADER_H 30
#define NP_COVER 125  // a 250 px cover at 1/2
#define NP_COVER_Y 31
#define NP_DOTS_Y 159  // page dots: cover / lyrics
#define NP_TEXT_Y 165
#define NP_TEXT_H 38
#define NP_BAR_Y 203
#define NP_BAR_H 28
#define NP_BAR_X 16
#define NP_BAR_W (SCREEN_W - 2 * NP_BAR_X)
#define NP_CTRL_Y 231
#define NP_CTRL_H 48  // every band must fit the canvas (CANVAS_H)
#define NP_VOL_Y (NP_CTRL_Y + NP_CTRL_H)  // 279
#define NP_VOL_H (SCREEN_H - NP_VOL_Y)    // 41
#define NP_VOL_X 40
#define NP_VOL_W 150

static_assert(NP_HEADER_H <= CANVAS_H && NP_TEXT_H <= CANVAS_H && NP_BAR_H <= CANVAS_H && NP_CTRL_H <= CANVAS_H &&
                NP_VOL_H <= CANVAS_H && MINI_H <= CANVAS_H && TABBAR_H <= CANVAS_H && HEADER_H <= CANVAS_H,
              "every band is composed in the canvas");

struct NowDraw {  // unmutes the LCD for this screen's drawing
  NowDraw() { lcdSetMuted(false); }
  ~NowDraw() { lcdSetMuted(nowOpen); }
};

// The playing song's cover file ("" if none).
static String currentCoverPath() {
  if (current.album.isEmpty()) return "";
  const String artist = current.albumArtist.length() ? current.albumArtist
                        : current.artist.length()    ? current.artist
                                                     : String("Unknown Artist");
  FILINFO fi;
  String jpg = artCoverPath(artist.c_str(), current.album.c_str());
  if (f_stat(cardPath(jpg).c_str(), &fi) == FR_OK) return jpg;
  if (current.albumArtist.isEmpty()) {
    jpg = artCoverPath("Various Artists", current.album.c_str());
    if (f_stat(cardPath(jpg).c_str(), &fi) == FR_OK) return jpg;
  }
  return "";
}

static void drawNowText() {
  canvas->fillRect(0, 0, SCREEN_W, NP_TEXT_H, pal.bg);
  const UiFont &tf = FONT_HEADLINE;
  const int16_t base = 19, room = SCREEN_W - 32;
  if (uiTextWidth(tf, current.title.c_str()) <= room) {
    titleMarquee.active = false;
    drawCentered(tf, current.title, SCREEN_W / 2, base, pal.text);
  } else {
    marqueeSet(titleMarquee, current.title, 16, NP_TEXT_Y + base - tf.ascent, room, tf, pal.text, pal.bg);
    marqueeCompose(titleMarquee, 16, base - tf.ascent);
  }
  const String artist = current.artist.isEmpty() ? "Unknown artist" : current.artist;
  drawCentered(FONT_SMALL, uiFitText(FONT_SMALL, artist, room), SCREEN_W / 2, 35, pal.dim);
  lcdBlit(0, NP_TEXT_Y, SCREEN_W, NP_TEXT_H);
}

static void drawNowBar() {
  canvas->fillRect(0, 0, SCREEN_W, NP_BAR_H, pal.bg);
  const int px = progressPx(NP_BAR_W);
  canvas->fillRect(NP_BAR_X, 6, NP_BAR_W, 3, pal.line);
  canvas->fillRect(NP_BAR_X, 6, px, 3, pal.accent);
  drawDot(NP_BAR_X + px, 7, 5, pal.text, pal.bg);
  const String at = formatTime(elapsedMs());
  uiDrawText(FONT_SMALL, at.c_str(), NP_BAR_X, 25, pal.dim);
  if (current.durationMs) {
    const String total = formatTime(current.durationMs);
    uiDrawText(FONT_SMALL, total.c_str(), NP_BAR_X + NP_BAR_W - uiTextWidth(FONT_SMALL, total.c_str()), 25, pal.dim);
  }
  lastTimeShown = elapsedMs() / 1000;
  lcdBlit(0, NP_BAR_Y, SCREEN_W, NP_BAR_H);
}

static void drawNowControls() {
  canvas->fillRect(0, 0, SCREEN_W, NP_CTRL_H, pal.bg);
  const int16_t cy = NP_CTRL_H / 2;
  uiDrawIcon(ICONS_24, ICON_PREVIOUS, 54, cy - 12, pal.text);
  drawDot(SCREEN_W / 2, cy, 23, pal.accent, pal.bg);
  uiDrawIcon(ICONS_24, audioState() == PLAYING ? ICON_PAUSE : ICON_PLAY, SCREEN_W / 2 - 12, cy - 12, pal.onAccent);
  uiDrawIcon(ICONS_24, ICON_NEXT, SCREEN_W - 54 - 24, cy - 12, pal.text);
  uiDrawIcon(ICONS_18, ICON_SHUFFLE, 14, cy - 9, shuffleOn ? pal.accent : pal.faint);
  uiDrawIcon(ICONS_18, ICON_REPEAT, SCREEN_W - 14 - 18, cy - 9, repeatMode ? pal.accent : pal.faint);
  if (repeatMode == REPEAT_ONE) uiDrawText(FONT_LABEL, "1", SCREEN_W - 14 - 2, cy + 12, pal.accent);
  lcdBlit(0, NP_CTRL_Y, SCREEN_W, NP_CTRL_H);
}

static void drawNowVolume() {
  canvas->fillRect(0, 0, SCREEN_W, NP_VOL_H, pal.bg);
  const int16_t cy = 20;
  uiDrawIcon(ICONS_18, ICON_VOLUME, 12, cy - 9, pal.dim);
  const int16_t px = audioVolume() * NP_VOL_W / VOLUME_STEPS;
  canvas->fillRect(NP_VOL_X, cy - 1, NP_VOL_W, 3, pal.line);
  canvas->fillRect(NP_VOL_X, cy - 1, px, 3, pal.text);
  drawDot(NP_VOL_X + px, cy, 6, pal.text, pal.bg);
  const String level = String(audioVolume());
  uiDrawText(FONT_SMALL, level.c_str(), NP_VOL_X + NP_VOL_W + 16, cy + 4, pal.dim);
  lcdBlit(0, NP_VOL_Y, SCREEN_W, NP_VOL_H);
}

// ---------------------------------------------------------------- Lyrics
// From an .lrc file next to the song ("Song.mp3" -> "Song.lrc"): timed
// lines "[mm:ss.xx]text" (several stamps per line, [offset:ms] honoured),
// or plain text, which scrolls with the song's progress. Lines are wrapped
// to the screen once, when the song starts. Shown in Now Playing's upper
// part instead of the cover; a tap on a timed line jumps there.
#define LYRICS_MAX_FILE 12288
#define LYRICS_MAX_LINES 400
#define LYRIC_H 22
#define LYRICS_Y NP_HEADER_H
#define LYRICS_H 158                       // 7 lines; the dots below
#define NP_LYRIC_DOTS_Y (LYRICS_Y + LYRICS_H + 2)
#define LYRICS_W (SCREEN_W - 32)
struct LyricLine {
  uint32_t ms;
  uint16_t text;   // offset in lyricText
  uint16_t entry;  // the lyric line it's part of (a long one wraps to several)
};
// The playing line is drawn larger and wrapped again in its own font.
static const UiFont &lyricFont() { return uiStyle.large ? FONT_LARGE_BODY : FONT_BODY; }
static const UiFont &lyricFontNow() { return uiStyle.large ? FONT_HEADLINE : FONT_TITLE; }
static int16_t lyricRowH(bool now) { return now ? (uiStyle.large ? 28 : 26) : (uiStyle.large ? 24 : LYRIC_H); }
static int16_t lyricBaseline(bool now) { return now ? (uiStyle.large ? 21 : 19) : (uiStyle.large ? 17 : 16); }

// Splits text into lines that fit LYRICS_W in font f (at spaces when it can).
static void wrapLyric(const UiFont &f, String rest, std::vector<String> &out) {
  rest.trim();
  do {
    size_t cut = rest.length();
    while (cut > 0 && uiTextWidth(f, rest.substring(0, cut).c_str()) > LYRICS_W) {
      const int space = rest.lastIndexOf(' ', cut - 1);
      cut = space > 0 ? space : cut - 1;
    }
    if (cut == 0) cut = rest.length();
    out.push_back(rest.substring(0, cut));
    rest = rest.substring(cut);
    rest.trim();
  } while (rest.length());
}
static char *lyricText = nullptr;
static LyricLine *lyricLines = nullptr;
static uint16_t lyricCount = 0;
static bool lyricSynced = false;
static uint32_t lyricSongId = LIB_NONE;
static bool nowLyrics = false;  // Now Playing shows the lyrics
static int lyricShown = -2, lyricFirst = 0;

static void lyricsFree() {
  free(lyricText);
  free(lyricLines);
  lyricText = nullptr;
  lyricLines = nullptr;
  lyricCount = 0;
}

static bool validUtf8(const char *s, size_t n) {
  for (size_t i = 0; i < n;) {
    const uint8_t c = s[i];
    const int extra = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
    if (extra < 0 || i + extra >= n + (extra ? 0 : 1)) return false;
    for (int k = 1; k <= extra; k++) {
      if ((static_cast<uint8_t>(s[i + k]) & 0xC0) != 0x80) return false;
    }
    i += 1 + extra;
  }
  return true;
}

// "mm:ss", "mm:ss.xx" or "mm:ss:xx" -> ms; false if not a time.
static bool parseStamp(const char *s, size_t n, uint32_t &ms) {
  uint32_t min = 0, sec = 0, frac = 0, fracDigits = 0;
  size_t i = 0;
  while (i < n && isdigit(static_cast<unsigned char>(s[i]))) min = min * 10 + (s[i++] - '0');
  if (i == 0 || i >= n || s[i++] != ':') return false;
  const size_t secStart = i;
  while (i < n && isdigit(static_cast<unsigned char>(s[i]))) sec = sec * 10 + (s[i++] - '0');
  if (i == secStart) return false;
  if (i < n && (s[i] == '.' || s[i] == ':')) {
    i++;
    while (i < n && isdigit(static_cast<unsigned char>(s[i])) && fracDigits < 3) frac = frac * 10 + (s[i++] - '0'), fracDigits++;
  }
  if (i != n) return false;
  while (fracDigits < 3) frac *= 10, fracDigits++;
  ms = (min * 60 + sec) * 1000 + frac;
  return true;
}

static LyricKind lyricKind = LYR_NOT_LOOKED;  // what's known of the playing song's
static uint16_t lyricDay = 0;                 // when it was looked up (days since 1970)
static uint32_t lyricsSavedSeen = 0;          // artLyricsSaved() when it was loaded

// The download key: track artist (else album artist) and title, as the pass
// looks songs up.
static uint32_t lyricsKeyOf(const Track &t) {
  return LyricStore::key(t.artist.length() ? t.artist : t.albumArtist, t.title);
}

static void lyricsParse(const String &text);

// A song just started: if it has no lyrics yet (no .lrc file, never looked
// up), the next download pass looks it up first.
// Looking for an .lrc file scans the song's folder with the card held (2 s
// in a folder of thousands of songs): after a song starts, that waits until
// its read-ahead ring has filled (audioReadAheadSettled), so it can't run dry.
static bool lyricsCheckDue = false;  // wantLyricsIfMissing() once the ring is full
static bool lyricsWaiting = false;   // Now Playing's lyrics: loaded once the ring is full

static void wantLyricsIfMissing() {
  if (!uiStyle.lyrics || !artFetchEnabled()) return;
  const int dot = currentPath.lastIndexOf('.');
  FILINFO info;  // FatFs matches names ignoring case: ".lrc" finds ".LRC" too
  if (dot > 0 && f_stat(cardPath(currentPath.substring(0, dot) + ".lrc").c_str(), &info) == FR_OK) return;
  if (LyricStore::find(lyricsKeyOf(current), nullptr) == LYR_NOT_LOOKED) artLyricsWant(current.id);
}

// Loads and wraps the playing song's lyrics (none: lyricCount 0): an .lrc
// file next to the song first, else downloaded ones.
static void lyricsLoad() {
  lyricKind = LYR_NOT_LOOKED;
  lyricsSavedSeen = artLyricsSaved();
  lyricsFree();
  lyricSongId = current.id;
  lyricShown = -2;
  if (playIndex < 0) return;
  const int dot = currentPath.lastIndexOf('.');
  if (dot < 0) return;
  FIL *fil = cardNewFil();
  if (!fil) return;
  // FatFs matches names ignoring case: ".lrc" finds ".LRC" too.
  const bool open = f_open(fil, cardPath(currentPath.substring(0, dot) + ".lrc").c_str(), FA_READ) == FR_OK;
  String text;
  if (!open) {  // downloaded ones (LyricStore), else ask the next idle pass for them
    cardDeleteFil(fil);
    lyricKind = LyricStore::find(lyricsKeyOf(current), &text, &lyricDay);
    if (lyricKind == LYR_NOT_LOOKED && uiStyle.lyrics) artLyricsWant(current.id);
    // Known but not read (no memory during a download's TLS handshake):
    // tried again when the pass saves its next song.
    if ((lyricKind == LYR_SYNCED || lyricKind == LYR_PLAIN) && !text.length()) lyricKind = LYR_NOT_LOOKED;
    if (text.length()) lyricsParse(text);
    return;
  }
  lyricKind = LYR_SYNCED;  // a file of ours: what it holds decides
  const UINT size = min<UINT>(f_size(fil), LYRICS_MAX_FILE);
  char *raw = static_cast<char *>(malloc(size + 1));
  UINT got = 0;
  if (raw && f_read(fil, raw, size, &got) == FR_OK) raw[got] = 0;
  else got = 0;
  f_close(fil);
  cardDeleteFil(fil);
  if (!got) {
    free(raw);
    return;
  }
  // Text as UTF-8: Latin-1 files converted.
  if (validUtf8(raw, got)) {
    text = raw;
  } else {
    text.reserve(got + got / 8);
    for (UINT i = 0; i < got; i++) {
      const uint8_t c = raw[i];
      if (c < 0x80) text += static_cast<char>(c);
      else text += static_cast<char>(0xC0 | (c >> 6)), text += static_cast<char>(0x80 | (c & 0x3F));
    }
  }
  free(raw);
  if (text.startsWith("\xEF\xBB\xBF")) text.remove(0, 3);  // byte order mark
  lyricsParse(text);
}

// Timed or plain lyrics text (UTF-8) into wrapped lines.
static void lyricsParse(const String &text) {

  // Pass 1: entries (time, text) in file order.
  struct Entry {
    uint32_t ms;
    String text;
  };
  std::vector<Entry> entries;
  int32_t offsetMs = 0;
  bool timed = false;
  int start = 0;
  while (start <= static_cast<int>(text.length()) && entries.size() < LYRICS_MAX_LINES) {
    int end = text.indexOf('\n', start);
    if (end < 0) end = text.length();
    String line = text.substring(start, end);
    start = end + 1;
    line.trim();
    std::vector<uint32_t> stamps;
    bool tag = false;
    while (line.startsWith("[")) {
      const int close = line.indexOf(']');
      if (close < 0) break;
      const String inside = line.substring(1, close);
      uint32_t ms;
      if (parseStamp(inside.c_str(), inside.length(), ms)) {
        stamps.push_back(ms);
      } else {
        if (inside.startsWith("offset:")) offsetMs = inside.substring(7).toInt();
        tag = true;
      }
      line = line.substring(close + 1);
      line.trim();
    }
    if (!stamps.empty()) {
      timed = true;
      for (uint32_t ms : stamps) entries.push_back({ms, line});
    } else if (!tag && line.length()) {
      entries.push_back({0, line});
    }
  }
  if (entries.empty()) return;
  lyricSynced = timed;
  if (timed) {  // stamps can appear in any order (a chorus listed once with several stamps)
    std::stable_sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) { return a.ms < b.ms; });
    for (Entry &e : entries) e.ms = static_cast<uint32_t>(max<int32_t>(0, static_cast<int32_t>(e.ms) - offsetMs));
  }
  // Pass 2: wrap to the screen into one buffer.
  String wrapped;
  std::vector<LyricLine> lines;
  std::vector<String> parts;
  for (size_t n = 0; n < entries.size() && lines.size() < LYRICS_MAX_LINES; n++) {
    parts.clear();
    wrapLyric(lyricFont(), entries[n].text, parts);
    for (const String &part : parts) {
      if (lines.size() >= LYRICS_MAX_LINES) break;
      lines.push_back({entries[n].ms, static_cast<uint16_t>(wrapped.length()), static_cast<uint16_t>(n)});
      wrapped += part;
      wrapped += '\0';
    }
  }
  lyricText = static_cast<char *>(malloc(wrapped.length() + 1));
  lyricLines = static_cast<LyricLine *>(malloc(lines.size() * sizeof(LyricLine)));
  if (!lyricText || !lyricLines) {
    lyricsFree();
    return;
  }
  memcpy(lyricText, wrapped.c_str(), wrapped.length() + 1);
  for (size_t i = 0; i < wrapped.length(); i++) {
    if (wrapped[i] == 0) lyricText[i] = 0;  // String keeps the embedded NULs
  }
  memcpy(lyricLines, lines.data(), lines.size() * sizeof(LyricLine));
  lyricCount = lines.size();
  Serial.printf("[lyrics] %u lines (%s), %u bytes\n", lyricCount, lyricSynced ? "timed" : "plain", wrapped.length());
}

// The line playing now.
static int currentLyric() {
  if (!lyricCount) return -1;
  const uint32_t at = elapsedMs();
  if (!lyricSynced) {
    return current.durationMs ? min<int>(lyricCount - 1, static_cast<uint64_t>(at) * lyricCount / current.durationMs) : 0;
  }
  int cur = -1;
  for (int i = 0; i < lyricCount && lyricLines[i].ms <= at; i++) cur = i;
  return cur;
}

// Rows on screen, for taps: y range in the lyrics area and the lyric line
// (its first wrapped part's index).
struct LyricRow {
  int16_t y, h;
  uint16_t first;
};
static LyricRow lyricRows[16];
static uint8_t lyricRowCount = 0;

static void drawLyrics(bool force) {
  const int curLine = currentLyric();
  const int cur = curLine >= 0 ? lyricLines[curLine].entry : -1;  // the playing lyric line
  if (!force && cur == lyricShown) return;
  lyricShown = cur;
  // Layout: the playing line (all its parts, larger) two rows from the top,
  // or higher near the start; earlier lines above it, later ones below.
  struct Row {
    int16_t y, h, base;
    const UiFont *font;
    uint16_t color;
    String text;
    uint16_t first;
  };
  std::vector<Row> rows;
  int start = 0;  // first wrapped part of the playing line
  if (cur >= 0) {
    start = curLine;
    while (start > 0 && lyricLines[start - 1].entry == cur) start--;
  }
  int end = start;  // past its last part
  while (end < lyricCount && cur >= 0 && lyricLines[end].entry == cur) end++;
  int16_t above = 0;
  for (int i = start - 1; i >= 0 && above < 2 * LYRIC_H; i--) above += lyricRowH(false);
  int16_t y = min<int16_t>(above, 2 * LYRIC_H) - above;  // rows above may start off the top
  int first = start;
  for (int16_t h = 0; first > 0 && h < above; first--) h += lyricRowH(false);
  auto addPlain = [&](int i) {
    rows.push_back({y, lyricRowH(false), lyricBaseline(false), &lyricFont(), i < start ? pal.faint : pal.dim,
                    String(lyricText + lyricLines[i].text), static_cast<uint16_t>(i)});
    y += lyricRowH(false);
  };
  for (int i = first; i < start; i++) addPlain(i);
  if (cur >= 0) {
    String text;
    for (int i = start; i < end; i++) {
      if (text.length()) text += ' ';
      text += lyricText + lyricLines[i].text;
    }
    std::vector<String> parts;
    wrapLyric(lyricFontNow(), text, parts);
    for (const String &part : parts) {
      rows.push_back({y, lyricRowH(true), lyricBaseline(true), &lyricFontNow(), pal.accent, part, static_cast<uint16_t>(start)});
      y += lyricRowH(true);
    }
  }
  for (int i = end; i < lyricCount && y < LYRICS_H; i++) addPlain(i);
  lyricRowCount = 0;
  for (const Row &r : rows) {
    if (r.y + r.h > 0 && r.y < LYRICS_H && lyricRowCount < 16) lyricRows[lyricRowCount++] = {r.y, r.h, r.first};
  }
  // Drawn in bands the canvas holds.
  for (int16_t band = 0; band < LYRICS_H; band += 2 * LYRIC_H) {
    const int16_t h = min<int16_t>(2 * LYRIC_H, LYRICS_H - band);
    canvas->fillRect(0, 0, SCREEN_W, h, pal.bg);
    if (!lyricCount) {
      if (band == 2 * LYRIC_H && !lyricsWaiting) {  // why there are none
        // Looked up and not found, versus not looked up yet (and why).
        String a, b, c;
        if (lyricKind == LYR_INSTRUMENTAL) {
          a = "Instrumental", b = "No words to show";
        } else if (lyricKind == LYR_NONE || lyricKind == LYR_SYNCED || lyricKind == LYR_PLAIN) {
          a = "Lyrics not found online";
          if (lyricDay) {
            auto date = [](uint32_t day) {  // days since 1970 -> "25 Nov" (civil-from-days)
              static const char *const months[] = {"Mar", "Apr", "May", "Jun", "Jul", "Aug",
                                                   "Sep", "Oct", "Nov", "Dec", "Jan", "Feb"};
              const uint32_t z = day + 719468, doe = z % 146097;
              const uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
              const uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
              return String(doy - (153 * mp + 2) / 5 + 1) + " " + months[mp];
            };
            b = "Looked up " + date(lyricDay) + ", again after " + date(lyricDay + 30);
          }
          c = "An .lrc file next to the song shows here";
        } else {
          a = "Lyrics not downloaded yet";
          b = !artFetchEnabled() ? "Downloads are off (Settings: WiFi)"
              : !wifiSsid.length() ? "No WiFi network set up"
                                   : "They download while nothing plays";
        }
        drawCentered(FONT_BODY, a.c_str(), SCREEN_W / 2, c.length() ? 13 : 16, lyricKind == LYR_INSTRUMENTAL ? pal.text : pal.dim);
        if (b.length()) drawCentered(FONT_SMALL, b.c_str(), SCREEN_W / 2, c.length() ? 27 : 34, pal.faint);
        if (c.length()) drawCentered(FONT_SMALL, c.c_str(), SCREEN_W / 2, 40, pal.faint);
      }
    } else {
      for (const Row &r : rows) {
        if (r.y + r.h <= band || r.y >= band + h) continue;
        uiDrawText(*r.font, r.text.c_str(), 16, r.y - band + r.base, r.color);
      }
    }
    lcdBlit(0, LYRICS_Y + band, SCREEN_W, h);
  }
}

// Jumps to ms in the playing song (byte position estimated from the length).
static void seekTo(uint32_t ms) {
  if (playIndex < 0 || !current.durationMs || current.audioEnd <= current.audioStart) return;
  ms = min(ms, current.durationMs - 1000);
  const uint32_t pos = current.audioStart +
                       static_cast<uint64_t>(current.audioEnd - current.audioStart) * ms / current.durationMs;
  audioPlay(currentPath.c_str(), pos, current.startCluster, current.fileSize);
  lyricShown = -2;
}

// Two dots for the two pages (cover, lyrics), shown when the song has lyrics.
static void drawNowDots(int16_t y) {
  canvas->fillRect(0, 0, SCREEN_W, 8, pal.bg);
  if (uiStyle.lyrics) {  // the lyrics page is there even without lyrics: it says why
    drawDot(SCREEN_W / 2 - 6, 4, 3, nowLyrics ? pal.faint : pal.accent, pal.bg);
    drawDot(SCREEN_W / 2 + 6, 4, 3, nowLyrics ? pal.accent : pal.faint, pal.bg);
  }
  lcdBlit(0, y, SCREEN_W, 8);
}

// "Swipe the cover for lyrics" in the top bar, the first few times.
static uint8_t lyricHintsShown = 0xFF;
static bool takeLyricHint() {
  if (lyricHintsShown == 0xFF) {
    Preferences p;
    lyricHintsShown = p.begin("ui", true) ? p.getUChar("lyrHint", 0) : 0;
    p.end();
  }
  if (lyricHintsShown >= 3) return false;
  lyricHintsShown++;
  Preferences p;
  if (p.begin("ui", false)) {
    p.putUChar("lyrHint", lyricHintsShown);
    p.end();
  }
  return true;
}

// The heart (top right): the playing song is a favourite.
#define NP_HEART_X (SCREEN_W - 30)
// Composed at canvas x `at`: NP_HEART_X within the whole header, 0 when it's
// sent alone (lcdBlit sends the canvas's top-left corner).
static void composeNowHeart(int16_t at) {
  canvas->fillRect(at, 0, 30, NP_HEADER_H, pal.bg);
  const bool fav = playIndex >= 0 && SongStats::isFavorite(currentKey);
  uiDrawIcon(ICONS_24, ICON_FAVORITE, at, 3, fav ? pal.accent : pal.faint);
}

static void toggleFavorite() {
  if (playIndex < 0 || !currentKey) return;
  const bool on = !SongStats::isFavorite(currentKey);
  SongStats::setFavorite(currentKey, on);
  Serial.printf("[stats] %s %s\n", on ? "favourite:" : "not a favourite:", current.title.c_str());
  NowDraw unmute;
  composeNowHeart(0);
  lcdBlit(NP_HEART_X, 0, 30, NP_HEADER_H);
}

static void drawNow() {
  NowDraw unmute;
  nowSongId = current.id;
  setListOffset(0);  // this screen covers the hardware-scrolled list area
  // Header: collapse, where playback came from.
  canvas->fillRect(0, 0, SCREEN_W, NP_HEADER_H, pal.bg);
  uiDrawIcon(ICONS_24, ICON_EXPAND, 6, 3, pal.text);
  const bool newSong = lyricSongId != current.id;
  if (newSong) {
    if (uiStyle.lyrics && audioReadAheadSettled()) {
      lyricsWaiting = false;
      lyricsLoad();
    } else if (uiStyle.lyrics) {
      lyricsFree();  // uiTick loads them when the ring is full
      lyricSongId = current.id;
      lyricKind = LYR_NOT_LOOKED;
      lyricsWaiting = true;
    } else {
      lyricsFree();
      lyricSongId = current.id;
    }
  }
  if (!uiStyle.lyrics) nowLyrics = false;
  if (lyricCount && !nowLyrics && newSong && takeLyricHint()) {
    drawCentered(FONT_LABEL, "Swipe the cover for lyrics", SCREEN_W / 2, 19, pal.accent);
  } else {
    drawCentered(FONT_TAB, "Playing from", SCREEN_W / 2, 12, pal.dim);
    drawCentered(FONT_LABEL, uiFitText(FONT_LABEL, playFromTitle, SCREEN_W - 112), SCREEN_W / 2, 25, pal.text);
  }
  if (sleepChoice) uiDrawIcon(ICONS_14, ICON_TIMER, 34, 8, pal.accent);  // the sleep timer is set
  composeNowHeart(NP_HEART_X);
  lcdBlit(0, 0, SCREEN_W, NP_HEADER_H);
  if (nowLyrics) {
    titleMarquee.active = false;
    drawLyrics(true);
    lcdFillRect(0, LYRICS_Y + LYRICS_H, SCREEN_W, NP_BAR_Y - LYRICS_Y - LYRICS_H, pal.bg);
    drawNowDots(NP_LYRIC_DOTS_Y);
    drawNowBar();
    drawNowControls();
    drawNowVolume();
    return;
  }
  // Cover.
  lcdFillRect(0, NP_HEADER_H, SCREEN_W, NP_TEXT_Y - NP_HEADER_H, pal.bg);
  const int16_t coverX = (SCREEN_W - NP_COVER) / 2;
  const String jpg = currentCoverPath();
  ArtDrawResult art;
  if (jpg.length()) art = artDrawJpeg(cardPath(jpg), coverX, NP_COVER_Y, NP_COVER, NP_COVER);
  if (!art.ok) {
    lcdFillRect(coverX, NP_COVER_Y, NP_COVER, NP_COVER, pal.surface2);
    canvas->fillRect(0, 0, NP_COVER, 24, pal.surface2);
    uiDrawIcon(ICONS_24, ICON_MUSIC_NOTE, (NP_COVER - 24) / 2, 0, pal.faint);
    lcdBlit(coverX, NP_COVER_Y + (NP_COVER - 24) / 2, NP_COVER, 24);
  }
  drawNowDots(NP_DOTS_Y);
  drawNowText();
  drawNowBar();
  drawNowControls();
  drawNowVolume();
}

static void openNow() {
  stopList();
  listMarquee.active = false;
  nowOpen = true;
  drawNow();
}

// Ends Now Playing without drawing (another screen takes over).
static void dropSearch();
static void dropNow() {
  dropSearch();
  if (nowOpen) {
    nowOpen = false;
    titleMarquee.active = false;
    lcdSetMuted(false);
    lcdScrollOffset(listOffset);  // may have moved while muted
  }
}

static void closeNow() {
  dropNow();
  uiShowPlayer();
}

static void setVolumeAt(int16_t x) {
  const int level = constrain((x - NP_VOL_X + NP_VOL_W / VOLUME_STEPS / 2) * VOLUME_STEPS / NP_VOL_W, 0, VOLUME_STEPS);
  if (level != audioVolume()) {
    audioSetVolume(level);
    NowDraw unmute;
    drawNowVolume();
  }
}

// The play state or the song changed: the mini player and Now Playing.
static void refreshPlaying() {
  drawMini();
  if (nowOpen) {
    if (current.id != nowSongId) {
      drawNow();
    } else {
      NowDraw unmute;
      drawNowControls();
    }
  }
}

// ================================================================ Actions
// A short note in the status corner for a few seconds (when it's free).
static String flashText;
static uint32_t flashUntil = 0;
static void drawHeader();
static void flashStatus(const char *text) {
  if (libraryStatus.length() && libraryStatus != flashText) return;  // the library's news first
  flashText = libraryStatus = text;
  flashUntil = millis() + 4000;
  if (!nowOpen) drawHeader();
}
static bool stepForward(bool wrap);

// ---------------------------------------------------------------- Plays and loudness
// A play counts once 30 s of the song have played (half of a shorter one).
// Volume levelling learns a song's loudness while it plays (saved once 30 s
// are measured, and again when it ends or another starts) and plays every
// song at LEVEL_TARGET: what it measured, else its ReplayGain tags, else the
// library's typical loudness. Boosts stop short of the song's peak.
#define LEVEL_TARGET -12.0f  // LUFS: about what loud modern masters lose 2-4 dB to
#define LEVEL_MIN_DB -12.0f
#define LEVEL_MAX_DB 9.0f
#define LEVEL_MEASURE_S 30
static bool playCounted = false, loudSaved = false;

static void saveLoudness() {
  float lufs, peak;
  uint32_t seconds;
  if (playIndex >= 0 && currentKey && audioLoudness(lufs, peak, seconds) && seconds >= LEVEL_MEASURE_S) {
    SongStats::setLoudness(currentKey, lufs, peak);
    loudSaved = true;
  }
}

static void applyLevelling() {
  float gainDb = 0;
  const char *from = "off";
  if (levellingOn && playIndex >= 0) {
    float lufs = LEVEL_TARGET, peak = 0;
    ReplayGain rg;
    if (SongStats::loudness(currentKey, lufs, peak)) {
      from = "measured";
    } else if (readReplayGain(currentPath, current.startCluster, current.fileSize, current.audioStart, rg) &&
               rg.hasTrack) {
      lufs = -18.0f - rg.trackDb;  // ReplayGain's reference is about -18 LUFS
      peak = rg.trackPeak;
      from = "tags";
    } else if (SongStats::medianLoudness(lufs)) {
      from = "typical";
    } else {
      from = "none yet";
    }
    gainDb = constrain(LEVEL_TARGET - lufs, LEVEL_MIN_DB, LEVEL_MAX_DB);
    if (peak > 0) gainDb = min(gainDb, -20.0f * log10f(peak) - 0.3f);  // no clipping from a boost
  }
  audioSetTrackGain(powf(10.0f, gainDb / 20.0f));
  if (levellingOn) Serial.printf("[level] %+.1f dB (%s)\n", gainDb, from);
}

// Every half second: count the play, save a first measurement.
static void playsTick() {
  if (playIndex < 0 || audioState() != PLAYING) return;
  if (!playCounted) {
    const uint32_t need = current.durationMs ? min<uint32_t>(30000, current.durationMs / 2) : 30000;
    if (elapsedMs() >= need) {
      playCounted = true;
      SongStats::notePlayed(currentKey);
    }
  }
  if (!loudSaved) saveLoudness();
}

// Sleep timer: the fade over its last seconds, then a pause.
static void flashStatus(const char *text);
static void refreshPlaying();
static void setSleepTimer(uint8_t choice) {
  sleepChoice = choice;
  sleepAt = choice > 0 && choice < SLEEP_END_OF_SONG ? (millis() + kSleepMinutes[choice] * 60000UL) | 1 : 0;
  audioSetFade(1.0f);
  Serial.printf("[sleep] %s\n", choiceName(S_SLEEP_TIMER, choice).c_str());
}

static void sleepTick() {
  if (!sleepAt) return;
  static float fade = 1.0f;
  const int32_t left = static_cast<int32_t>(sleepAt - millis());
  if (left <= 0) {
    if (audioState() == PLAYING) audioPause();
    setSleepTimer(0);
    fade = 1.0f;
    refreshPlaying();
    flashStatus("Sleep\npaused");
    return;
  }
  const float want = left < SLEEP_FADE_MS ? static_cast<float>(left) / SLEEP_FADE_MS : 1.0f;
  if (fabsf(want - fade) > 0.01f || (want == 1.0f && fade != 1.0f)) {
    fade = want;
    audioSetFade(fade * fade);  // squared: sounds even
  }
}

static void startPlayback() {
  uint32_t id;
  saveLoudness();  // the song that was playing
  if (!ctxSong(playCtx, playIndex, id) || !Catalog::song(id, current)) {
    playIndex = -1;
    refreshPlaying();
    return;
  }
  audioStop();
  currentPath = Catalog::songPath(id);
  currentKey = SongStats::key(current.artist, current.title);
  playCounted = loudSaved = false;
  audioLoudnessReset();
  applyLevelling();
  Serial.println("Playing " + currentPath);
  static uint32_t refusedInARow = 0;
  if (!audioPlay(currentPath.c_str(), current.audioStart, current.startCluster, current.fileSize)) {
    const char *why = audioPlayError();
    Serial.printf("  could not start playback%s%s\n", *why ? ": " : "", why);
    // Not an MP3 after all: on to the next song (once round the list at most).
    if (*why && ++refusedInARow < playCtx.count && stepForward(true)) {
      flashStatus("Skipped:\nnot an MP3");
      startPlayback();
      return;
    }
  }
  refusedInARow = 0;
  lyricsCheckDue = true;
  lastProgressPx = -1;
  refreshRows();  // move the playing highlight
  refreshPlaying();
}

static void playFromLevel(const Level &l, uint32_t songIndex) {
  playCtx = playableContext(levelContext(l));
  playFromTitle = l.title;
  playIndex = songIndex;
  reshuffle(songIndex, playCtx.count);
  startPlayback();
}

static void togglePlayPause() {
  const PlayerState state = audioState();
  if (state == PLAYING) {
    audioPause();
  } else if (state == PAUSED) {
    audioResume();
  } else if (playIndex >= 0) {
    startPlayback();
    return;
  } else {
    // Nothing chosen yet: play this list from its first visible song.
    const Level &l = level();
    const PlayContext c = levelContext(l);
    if (c.count > 0) {
      const int32_t first = max<int32_t>(0, l.top - static_cast<int32_t>(songRowOffset(l)));
      playFromLevel(l, min<uint32_t>(first, c.count - 1));
    }
    return;
  }
  refreshPlaying();
}

// Moves playIndex to the next song (shuffled order if on). At the end of
// the list: wraps if `wrap`, else returns false.
static bool stepForward(bool wrap) {
  const uint32_t n = playCtx.count;
  if (playIndex < 0 || n == 0) return false;
  if (shuffleOn) {
    if (shufflePos + 1 >= n) {
      if (!wrap) return false;
      // A fresh order for the next round, not starting with the song that just played.
      const int32_t last = playIndex;
      reshuffle(esp_random() % n, n);
      if (n > 1 && static_cast<int32_t>(shuffledIndex(0, n)) == last) shufflePos = 1;
      playIndex = shuffledIndex(shufflePos, n);
      return true;
    }
    playIndex = shuffledIndex(++shufflePos, n);
    return true;
  }
  if (static_cast<uint32_t>(playIndex) + 1 >= n) {
    if (!wrap) return false;
    playIndex = 0;
    return true;
  }
  playIndex++;
  return true;
}

static void stepBack() {
  const uint32_t n = playCtx.count;
  if (shuffleOn) {
    shufflePos = shufflePos == 0 ? n - 1 : shufflePos - 1;
    playIndex = shuffledIndex(shufflePos, n);
  } else {
    playIndex = playIndex == 0 ? n - 1 : playIndex - 1;
  }
}

static void nextTrack() {
  if (stepForward(true)) {
    startPlayback();
  }
}

static void previousTrack() {
  if (playIndex < 0 || playCtx.count == 0) {
    return;
  }
  // Restart the current song if we're more than a few seconds in.
  if (!(audioState() != STOPPED && audioFilePos() > 64 * 1024)) {
    stepBack();
  }
  startPlayback();
}

void uiTestCommand(const String &line) {
  if (line == "fav") toggleFavorite();
  else if (line.startsWith("sleep ")) setSleepTimer(constrain(line.substring(6).toInt(), 0, SLEEP_CHOICES - 1));
  else if (line.startsWith("sleepsec ")) {  // a timed choice that ends in N seconds
    setSleepTimer(1);
    sleepAt = (millis() + line.substring(9).toInt() * 1000UL) | 1;
  }
}

void uiBtKey(BtKey key) {
  switch (key) {
    case BT_KEY_PLAY_PAUSE: togglePlayPause(); break;
    case BT_KEY_STOP:
      if (audioState() == PLAYING) togglePlayPause();  // a pause: the place is kept
      break;
    case BT_KEY_NEXT: nextTrack(); break;
    case BT_KEY_PREV: previousTrack(); break;
  }
}

static void handleTrackEnded() {
  Serial.println("Track finished");
  saveLoudness();
  if (sleepChoice == SLEEP_END_OF_SONG) {  // the sleep timer: this song was the last
    setSleepTimer(0);
    stepForward(repeatMode == REPEAT_ALL);  // play then goes on with the next
    refreshPlaying();
    flashStatus("Sleep\npaused");
    return;
  }
  if (repeatMode == REPEAT_ONE && playIndex >= 0) {
    startPlayback();
  } else if (stepForward(repeatMode == REPEAT_ALL)) {
    startPlayback();
  } else {
    refreshPlaying();
  }
}

static void toggleShuffle() {
  shuffleOn = !shuffleOn;
  if (shuffleOn && playIndex >= 0) reshuffle(playIndex, playCtx.count);  // continue from this song
  savePlayModes();
}

static void cycleRepeat() {
  repeatMode = (repeatMode + 1) % 3;
  savePlayModes();
}

static void scrollTo(int32_t top) {
  const int32_t count = listRowCount(level());
  top = constrain(top, 0, max<int32_t>(0, count - 1));
  if (top != level().top) {
    level().top = top;
    drawList();
  }
}

static int lastStripBucket = -1;

static void stripJump(int16_t y) {
  const JumpTable *j = levelJump(level());
  if (!j) {
    return;
  }
  int b = constrain((y - LIST_Y - STRIP_TOP) / STRIP_PITCH, 0, 26);
  if (b == lastStripBucket) {
    return;
  }
  lastStripBucket = b;
  while (b < 26 && j->start[b] == j->start[b + 1]) {
    b++;  // empty letter: go to the next one that has entries
  }
  scrollTo(isGrid(level()) ? j->start[b] / GRID_COLS : j->start[b] + jumpOffset(level()));
}

static void pushLevel(ListKind kind, uint32_t param, const String &title) {
  Tab &tab = tabs[activeTab];
  if (tab.depth >= MAX_NAV_DEPTH) {
    return;
  }
  Level &l = tab.stack[tab.depth++];
  l = Level();
  l.kind = kind;
  l.param = param;
  l.title = title;
  drawHeader();
  drawList();
}

static void goBack() {
  Tab &tab = tabs[activeTab];
  if (tab.depth > 1) {
    tab.depth--;
    drawHeader();
    drawList();
  }
}

static void selectTab(int t) {
  if (t == activeTab) {
    if (tabs[t].depth == 1) {
      return;
    }
    tabs[t].depth = 1;  // tapping the current tab goes back to its top
  }
  activeTab = t;
  releaseThumbs();  // forget "missing": pictures may have arrived meanwhile
  drawTabs();
  drawHeader();
  drawList();
}

// A tap on a Settings row changes it.
static void logSetting(uint32_t id) {
  Serial.printf("[ui] %s: %s\n", settingLabel(id), settingValue(id).c_str());
}

// A choice picked: applied at once; the list stays, so others can be tried.
static void pickChoice(uint32_t id, uint8_t i) {
  UiStyle style = uiStyle;
  switch (id) {
    case S_THEME: style.theme = i; break;
    case S_DENSITY: style.compact = i; break;
    case S_TEXT: style.large = i; lyricSongId = LIB_NONE; break;  // lyrics wrap again
    case S_CORNERS: style.square = i; break;
    case S_BRIGHTNESS: style.brightness = i; break;
    case S_SLEEP: style.sleep = i; break;
    case S_LYRICS: style.lyrics = i; break;
    case S_BASS: case S_TREBLE: case S_VOLUME_MAX:
      (id == S_BASS ? bassIndex : id == S_TREBLE ? trebleIndex : volumeMaxIndex) = i;
      applyAudioSettings();
      saveAudioSettings();
      logSetting(id);
      drawRows();
      return;
    case S_LEVELLING:
      levellingOn = i;
      saveAudioSettings();
      applyLevelling();  // the playing song too
      logSetting(id);
      drawRows();
      return;
    case S_SLEEP_TIMER:
      setSleepTimer(i);
      drawRows();
      return;
    case S_ART: {
      CardSettings cs;
      cardSettingsLoad(cs);
      cs.artDownload = i;
      cardSettingsSave(cs);
      artFetchSetEnabled(cs.artDownload);
      if (!cs.artDownload) artFetchStop();
      logSetting(id);
      drawHeader();
      drawRows();
      return;
    }
    default: return;
  }
  uiStyleSet(style);
  logSetting(id);
  if (id == S_BRIGHTNESS || id == S_SLEEP || id == S_LYRICS) {
    if (id == S_LYRICS && !style.lyrics) nowLyrics = false;
    drawRows();
    return;
  }
  stripStale = true;
  if (style.theme == THEME_COVER) uiThemeCover(currentThumb());
  clearRowCache();
  listMarquee.active = false;
  uiShowPlayer();  // new colours or row heights: redraw everything
}

// A setting tapped: open its choices, or run it.
static void tapSetting(uint32_t id) {
  if (choiceCount(id)) {
    pushLevel(L_SETTING_CHOICE, id, settingLabel(id));
    return;
  }
  switch (id) {
    case S_WIFI: wifiSetupRequested = true; break;
    case S_ART_NOW:
      artFetchNow();
      drawRows();
      break;
    case S_UPDATE:
      switch (artUpdateState()) {
        case UPD_CHECKING:
        case UPD_DOWNLOADING: return;
        case UPD_INSTALLED:
          Serial.println("[update] restarting into the new version");
          audioStop();
          delay(100);
          ESP.restart();
          return;
        case UPD_AVAILABLE:
          if (audioState() == PLAYING) audioPause();  // flash writes would stall the decoder (and Bluetooth steps aside)
          artUpdateInstall();
          break;
        default:  // not checked, up to date, failed: check (again)
          if (btHeadphonesConnected() && audioState() == PLAYING) audioPause();  // WiFi needs Bluetooth's memory
          artUpdateCheck();
          break;
      }
      drawRows();
      break;
    case S_REBUILD:
      if (rebuildArmedAt && millis() - rebuildArmedAt < 4000) {
        rebuildArmedAt = 0;
        rebuildRequested = true;
      } else {
        rebuildArmedAt = millis() | 1;
      }
      drawRows();
      break;
    default: break;  // information
  }
}

static void tapBluetooth(uint32_t id) {
  const BtState st = btState();
  if (id != BTR_FORGET) btForgetArmedAt = 0;
  switch (id) {
    case BTR_SWITCH:
      btSetEnabled(st == BT_OFF);
      if (btState() == BT_RESTART) {  // off at boot: its memory is only kept from a start
        Serial.println("[bt] restarting to turn Bluetooth on");
        uiShowMessage("Turning Bluetooth on", "Restarting...");
        audioStop();
        delay(600);
        ESP.restart();
      }
      break;
    case BTR_DEVICE:
      if (st == BT_PAUSED) {
        artFetchStop();  // its end brings Bluetooth back
        break;
      }
      if (st == BT_STREAMING || st == BT_CONNECTED || st == BT_CONNECTING) btDisconnect();
      else btConnect();
      break;
    case BTR_FORGET:
      if (btForgetArmedAt && millis() - btForgetArmedAt < 4000) {
        btForgetArmedAt = 0;
        btForget();
      } else {
        btForgetArmedAt = millis() | 1;
      }
      break;
    case BTR_SCAN: btScan(); break;
    default: btPair(id - BT_FOUND); break;
  }
  drawRows();
}

// Play all (in order) or Shuffle on an artist or album page.
static void playAll(const Level &l, bool shuffle) {
  PlayContext c;
  ArtistRecord a;
  if (l.kind == L_ARTIST_ALBUMS) {
    if (!Catalog::artist(l.param, a)) return;
    c = {CTX_ARTIST_IDX, a.firstSongPos, a.songCount};
  } else {
    c = levelContext(l);
  }
  if (!c.count) return;
  c = playableContext(c);
  shuffleOn = shuffle;
  savePlayModes();
  playCtx = c;
  playFromTitle = l.title;
  playIndex = shuffle ? esp_random() % c.count : 0;
  reshuffle(playIndex, c.count);
  startPlayback();
}

static void tapRow(int r) {
  const Level l = level();  // copy: pushLevel changes level()
  const int32_t index = l.top + r;
  if (isGrid(l)) {  // the tile under the finger (a gap: the nearer one)
    const int col = constrain((pressX - GRID_X0 + GRID_GAP / 2) / GRID_PITCH, 0, GRID_COLS - 1);
    if (const GridItem *it = gridItem(index * GRID_COLS + col)) pushLevel(L_ALBUM_SONGS, it->id, it->name);
    return;
  }
  Row row;
  if (index >= levelCount(l) || !levelRow(l, index, row)) {
    return;
  }
  if (l.kind == L_SEARCH) {  // the results page: song hits by their place among all song hits
    const SearchEntry &e = searchPage[index];
    if (row.kind == R_MORE) {
      static const char *const names[SC_COUNT] = {"Artists", "Albums", "Songs"};
      pushLevel(L_SEARCH_LIST, e.cat, String(names[e.cat]) + " \xE2\x80\x9C" + searchShown + "\xE2\x80\x9D");
      return;
    }
    if (row.kind == R_SONG) {
      playFromLevel(l, e.idx);
      return;
    }
  }
  switch (row.kind) {
    case R_SONG: playFromLevel(l, index - songRowOffset(l)); break;
    case R_ARTIST: pushLevel(L_ARTIST_ALBUMS, row.id, row.line1); break;
    case R_ALL_SONGS: pushLevel(L_ARTIST_SONGS, row.id, "All songs"); break;
    case R_ALBUM: pushLevel(L_ALBUM_SONGS, row.id, row.line1); break;
    case R_FOLDER: pushLevel(L_FOLDER, row.id, row.line1); break;
    case R_SETTING: tapSetting(row.id); break;
    case R_GROUP:
      if (row.id == G_BLUETOOTH) pushLevel(L_BLUETOOTH, 0, kGroupNames[row.id]);
      else pushLevel(L_SETTINGS_GROUP, row.id, kGroupNames[row.id]);
      break;
    case R_BT: tapBluetooth(row.id); break;
    case R_LIST: pushLevel(row.id == 0 ? L_FAVORITES : row.id == 1 ? L_RECENT : L_MOST_PLAYED, 0, row.line1); break;
    case R_CHOICE: pickChoice(l.param, row.id); break;
    case R_ACTIONS: playAll(l, pressX >= 10 + (LIST_W - 2 * 10 - ACTIONS_GAP) / 2 + ACTIONS_GAP / 2); break;
    default: break;
  }
}

static bool stripDrag = false;
static uint32_t statusHoldStart = 0;  // nonzero while the header's status is held
#define REBUILD_HOLD_MS 2000

bool uiTakeRebuildRequest() {
  const bool requested = rebuildRequested;
  rebuildRequested = false;
  return requested;
}

bool uiTakeWifiSetupRequest() {
  const bool requested = wifiSetupRequested;
  wifiSetupRequested = false;
  return requested;
}

// ---------------------------------------------------------------- Search
// The header's search icon (Songs, Artists, Albums) opens a field with the
// keyboard; "Search" finds the text anywhere in artist and album names and
// in songs' titles, artists and albums, and shows the hits as a list
// (artists, albums, then songs A-Z; songs play in that order).
#define SEARCH_KB_Y (SCREEN_H - KB_H)
#define SEARCH_MAX_HITS 200
static bool searchOpen = false;
static String searchQuery;

struct SearchDraw {  // unmutes the LCD for the search screen's drawing
  SearchDraw() { lcdSetMuted(false); }
  ~SearchDraw() { lcdSetMuted(searchOpen || nowOpen); }
};

static void drawSearchField() {
  canvas->fillRect(0, 0, SCREEN_W, HEADER_H, pal.bg);
  uiDrawIcon(ICONS_24, ICON_BACK, 4, 4, pal.text);
  const int16_t fx = 32, fw = SCREEN_W - 40;
  canvas->fillRect(fx, 4, fw, 24, pal.surface);
  roundRect(fx, 4, fw, 24, uiRadiusPill(24), pal.bg);
  uiDrawIcon(ICONS_18, ICON_SEARCH, fx + 6, 7, pal.faint);
  if (searchQuery.isEmpty()) {
    uiDrawText(FONT_SMALL, "Songs, artists, albums", fx + 28, 20, pal.faint);
  } else {
    String shown = searchQuery + "_";
    while (shown.length() > 1 && uiTextWidth(FONT_BODY, shown.c_str()) > fw - 36) shown.remove(0, 1);
    uiDrawText(FONT_BODY, shown.c_str(), fx + 28, 21, pal.text);
  }
  lcdBlit(0, 0, SCREEN_W, HEADER_H);
}

static void drawSearchHint(const String &a, const String &b) {
  lcdFillRect(0, HEADER_H, SCREEN_W, SEARCH_KB_Y - HEADER_H, pal.bg);
  canvas->fillRect(0, 0, SCREEN_W, 40, pal.bg);
  drawCentered(FONT_BODY, uiFitText(FONT_BODY, a, SCREEN_W - 20), SCREEN_W / 2, 16, pal.dim);
  drawCentered(FONT_SMALL, uiFitText(FONT_SMALL, b, SCREEN_W - 20), SCREEN_W / 2, 33, pal.faint);
  lcdBlit(0, HEADER_H + 40, SCREEN_W, 40);
}

static void openSearch() {
  stopList();
  listMarquee.active = false;
  searchOpen = true;
  searchQuery = "";
  SearchDraw unmute;
  setListOffset(0);  // this screen covers the hardware-scrolled list area
  drawSearchField();
  drawSearchHint("Search your library", "Type part of a name, then Search");
  keyboardShow(SEARCH_KB_Y, "Search");
}

static void dropSearch() {
  if (searchOpen) {
    searchOpen = false;
    lcdSetMuted(nowOpen);
    lcdScrollOffset(listOffset);
  }
}

// Case- and accent-insensitive: "beyonce" finds "Beyoncé". `needle` is folded.
static bool containsNoCase(const char *hay, const String &needle) {
  bool ascii = true;
  for (const char *p = hay; *p && ascii; p++) ascii = static_cast<uint8_t>(*p) < 0x80;
  String folded;
  if (!ascii) {
    folded = foldAscii(hay);
    hay = folded.c_str();
  }
  const size_t n = needle.length();
  for (; *hay; hay++) {
    if (strncasecmp(hay, needle.c_str(), n) == 0) return true;
  }
  return false;
}

// Runs the search; true if anything was found (searchIds, searchPage).
static bool runSearch(const String &q) {
  for (auto &v : searchIds) v.clear();
  searchPage.clear();
  const uint32_t t0 = millis();
  ArtistRecord a;
  for (uint32_t i = 0; i < Catalog::artistCount() && searchIds[SC_ARTISTS].size() < SEARCH_MAX_HITS; i++) {
    if (Catalog::artist(i, a) && containsNoCase(a.name, q)) searchIds[SC_ARTISTS].push_back(i);
  }
  AlbumRecord al;
  uint32_t id;
  for (uint32_t p = 0; p < Catalog::albumIndexCount() && searchIds[SC_ALBUMS].size() < SEARCH_MAX_HITS; p++) {
    if (Catalog::albumByName(p, id) && Catalog::album(id, al) && !(al.flags & ALBUM_NONE_ALL) &&
        containsNoCase(al.name, q)) {
      searchIds[SC_ALBUMS].push_back(id);
    }
  }
  // Songs: one pass over songs.dat. Copies of a song (hidden from the lists)
  // are told apart only by their folder, so equal title + artist is shown once.
  struct Found {
    uint32_t id, same;
    String title;
  };
  std::vector<Found> found;
  LibReader songs;
  if (songs.open(Catalog::generation(), LF_SONGS, sizeof(SongRecord))) {
    songs.setReadAhead(8192);
    SongRecord r;
    for (uint32_t i = 0; i < songs.count() && found.size() < SEARCH_MAX_HITS; i++) {
      if (!songs.read(i, &r)) break;
      if (!containsNoCase(r.title, q) && !containsNoCase(r.artist, q) && !containsNoCase(r.album, q)) continue;
      String key = String(r.title) + "\x1f" + r.artist;
      key.toLowerCase();
      uint32_t h = 2166136261u;
      for (size_t k = 0; k < key.length(); k++) h = (h ^ static_cast<uint8_t>(key[k])) * 16777619u;
      bool dup = false;
      for (const Found &f : found) dup = dup || f.same == h;
      if (!dup) found.push_back({i, h, String(r.title)});
    }
  }
  std::sort(found.begin(), found.end(),
            [](const Found &x, const Found &y) { return strcasecmp(x.title.c_str(), y.title.c_str()) < 0; });
  for (const Found &f : found) searchIds[SC_SONGS].push_back(f.id);
  // The results page: heading, a few hits, "See all" when there are more.
  static const uint8_t preview[SC_COUNT] = {3, 3, 5};
  for (uint8_t c = 0; c < SC_COUNT; c++) {
    const size_t n = searchIds[c].size();
    if (!n) continue;
    searchPage.push_back({0, c, 0});
    for (size_t i = 0; i < n && i < preview[c]; i++) searchPage.push_back({1, c, static_cast<uint16_t>(i)});
    if (n > preview[c]) searchPage.push_back({2, c, 0});
  }
  Serial.printf("[search] \"%s\": %u artists, %u albums, %u songs in %lu ms\n", q.c_str(), searchIds[SC_ARTISTS].size(),
                searchIds[SC_ALBUMS].size(), searchIds[SC_SONGS].size(), millis() - t0);
  return !searchPage.empty();
}

static void searchTouch(TouchPhase phase, int16_t x, int16_t y) {
  SearchDraw unmute;
  if (phase == TOUCH_DOWN && y < HEADER_H && x < 36) {
    dropSearch();
    uiShowPlayer();
    return;
  }
  if (y < SEARCH_KB_Y && phase == TOUCH_DOWN) return;
  const KeyPress k = keyboardTouch(phase, x, y);
  switch (k.action) {
    case KEY_CHAR:
      if (searchQuery.length() < 40) searchQuery += k.c;
      drawSearchField();
      break;
    case KEY_DELETE:
      if (searchQuery.length()) searchQuery.remove(searchQuery.length() - 1);
      drawSearchField();
      break;
    case KEY_BACK:
      dropSearch();
      uiShowPlayer();
      break;
    case KEY_ENTER: {
      String q = searchQuery;
      q.trim();
      if (q.length() < 2) {
        drawSearchHint("Type at least 2 letters", "");
        break;
      }
      drawSearchHint("Searching...", q);
      searchShown = q;
      if (!runSearch(foldAscii(q.c_str()))) {
        drawSearchHint("Nothing found", q);
        break;
      }
      dropSearch();
      Tab &tab = tabs[activeTab];
      if (tab.depth < MAX_NAV_DEPTH) {
        Level &l = tab.stack[tab.depth++];
        l = Level();
        l.kind = L_SEARCH;
        l.title = "\xE2\x80\x9C" + q + "\xE2\x80\x9D";
      }
      clearRowCache();
      uiShowPlayer();
      break;
    }
    default: break;
  }
}

static int16_t swipeX0 = 0, swipeY0 = 0;
static bool inPages = false;  // a touch that began on the cover / lyrics

static void nowTouch(TouchPhase phase, int16_t x, int16_t y) {
  if (phase == TOUCH_UP) {
    volumeDrag = false;
    if (inPages) {  // no swipe: a tap
      inPages = false;
      if (nowLyrics && lyricSynced && swipeY0 < LYRICS_Y + LYRICS_H) {
        const int16_t ty = swipeY0 - LYRICS_Y;
        int i = -1;
        for (int k = 0; k < lyricRowCount; k++) {
          if (ty >= lyricRows[k].y && ty < lyricRows[k].y + lyricRows[k].h) i = lyricRows[k].first;
        }
        if (i >= 0 && i < lyricCount) {
          seekTo(lyricLines[i].ms);
          NowDraw unmute;
          drawLyrics(true);
        }
      }
    }
    return;
  }
  if (phase == TOUCH_MOVE) {
    if (volumeDrag) setVolumeAt(x);
    if (inPages && abs(x - swipeX0) > 36 && abs(x - swipeX0) > 2 * abs(y - swipeY0)) {
      inPages = false;  // one page turn per swipe
      const bool lyrics = x < swipeX0;  // left: lyrics; right: the cover
      if (lyrics != nowLyrics && (!lyrics || uiStyle.lyrics)) {
        nowLyrics = lyrics;
        drawNow();
      }
    }
    return;
  }
  if (y < NP_HEADER_H + 6) {
    if (x < 48) closeNow();
    else if (x >= NP_HEART_X - 12) toggleFavorite();
  } else if (y >= NP_BAR_Y && y < NP_BAR_Y + NP_BAR_H) {  // seek bar
    if (current.durationMs) {
      seekTo(static_cast<uint64_t>(constrain(x - NP_BAR_X, 0, NP_BAR_W)) * current.durationMs / NP_BAR_W);
      NowDraw unmute;
      drawNowBar();
    }
  } else if (y < NP_BAR_Y) {  // cover or lyrics: a swipe turns the page, a tap (on release) a lyric line
    swipeX0 = x;
    swipeY0 = y;
    inPages = true;
  } else if (y >= NP_CTRL_Y && y < NP_CTRL_Y + NP_CTRL_H) {
    if (x < 40) toggleShuffle();
    else if (x < 92) previousTrack();
    else if (x < 148) togglePlayPause();
    else if (x < 200) nextTrack();
    else cycleRepeat();
    NowDraw unmute;
    drawNowControls();
  } else if (y >= NP_VOL_Y - 4) {
    volumeDrag = true;
    setVolumeAt(x);
  }
}

// A finger on a slider row moves its knob to the nearest step (applied at
// once, so it can be heard); saved when it lifts. False if the touch isn't
// on a slider.
static int sliderRow = -1;  // screen row being dragged
static uint32_t sliderId = 0;
static bool sliderTouch(TouchPhase phase, int16_t x, int16_t y) {
  if (phase == TOUCH_DOWN) {
    stopList();
    const Level &l = level();
    const int r = (y - LIST_Y) / ROW_H;
    Row row;
    if (l.kind != L_SETTINGS_GROUP || !levelRow(l, l.top + r, row) || row.kind != R_SLIDER) return false;
    sliderRow = r;
    sliderId = row.id;
  }
  if (phase == TOUCH_UP) {
    sliderRow = -1;
    saveAudioSettings();
    logSetting(sliderId);
    return true;
  }
  const uint8_t steps = sliderSteps(sliderId);
  const int span = SLIDER_X1 - SLIDER_X0;
  const uint8_t pos = constrain((x - SLIDER_X0) * (steps - 1) * 2 / span + 1, 0, 2 * (steps - 1)) / 2;
  if (pos != sliderPos(sliderId)) {
    setSliderPos(sliderId, pos);
    applyAudioSettings();
    drawRow(sliderRow);
  }
  return true;
}

// Screen off after the chosen time without a touch; the touch that wakes
// it does nothing else.
static uint32_t lastTouchAt = 0;
static bool screenAsleep = false, swallowTouch = false;
static bool touchDown = false;  // a finger is on the screen

void uiHandleTouch(TouchPhase phase, int16_t x, int16_t y) {
  lastTouchAt = millis();
  touchDown = phase != TOUCH_UP;
  if (screenAsleep) {
    if (phase == TOUCH_DOWN) {
      screenAsleep = false;
      lcdSetBacklight(uiBrightnessPercent(uiStyle.brightness));
      Serial.println("[ui] screen on (the waking touch is ignored)");
      swallowTouch = true;
    }
    return;
  }
  if (swallowTouch) {
    if (phase == TOUCH_UP) swallowTouch = false;
    return;
  }
  if (searchOpen) {
    searchTouch(phase, x, y);
    return;
  }
  if (nowOpen) {
    nowTouch(phase, x, y);
    return;
  }
  if (sliderRow >= 0) {  // a slider has the finger until it lifts
    sliderTouch(phase, x, y);
    return;
  }
  if (phase == TOUCH_UP) {
    if (motion == M_PRESS || motion == M_DRAG) {
      listTouchUp();
    }
    stripDrag = false;
    lastStripBucket = -1;
    if (statusHoldStart) {
      statusHoldStart = 0;
      uiSetLibraryStatus("");  // released early: clear the "Hold" hint
    }
    return;
  }
  if (phase == TOUCH_MOVE) {
    if (stripDrag) {
      stripJump(y);
    } else if (motion == M_PRESS || motion == M_DRAG) {
      listTouchMove(y);
    }
    return;
  }
  // TOUCH_DOWN
  if (y >= LIST_Y && y < LIST_END && x < LIST_W) {
    if (sliderTouch(TOUCH_DOWN, x, y)) return;
    listTouchDown(x, y);  // a tap fires on release if the finger didn't move
    return;
  }
  stopList();  // anything else first ends list movement
  if (y < HEADER_H) {
    if (x < 40 && tabs[activeTab].depth > 1) {
      goBack();
    } else if (searchIconX >= 0 && x >= searchIconX - 6 && x < searchIconX + 24) {
      openSearch();
    } else if (x >= SCREEN_W - 60 && libraryStatus.isEmpty()) {  // hold the status to rebuild
      statusHoldStart = millis() | 1;
      uiSetLibraryStatus("Hold to rebuild");
    }
    return;
  }
  if (y < LIST_END) {
    if (levelJump(level())) {  // letter strip (list touches were handled above)
      stripDrag = true;
      stripJump(y);
    }
    return;
  }
  if (y < TABBAR_Y) {  // mini player
    if (x >= MINI_PLAY_X && x < MINI_NEXT_X) {
      togglePlayPause();
    } else if (x >= MINI_NEXT_X) {
      nextTrack();
    } else if (playIndex >= 0) {
      openNow();
    }
    return;
  }
  selectTab(min<int>(x / TAB_W, TAB_COUNT - 1));
}

void uiSetLibraryStatus(const String &text) {
  if (text == libraryStatus) {
    return;
  }
  libraryStatus = text;
  if (!nowOpen) drawHeader();
}

void uiLibraryChanged() {
  // Ids changed. Find the playing song again by its path; it continues in
  // the "all songs" order. Navigation goes back to each tab's top.
  if (playIndex >= 0) {
    uint32_t pos;
    if (Catalog::findTitlePos(currentPath, current.title, pos)) {
      playCtx = {CTX_TITLE, 0, Catalog::titleCount()};
      playIndex = pos;
      reshuffle(pos, playCtx.count);
      uint32_t id;
      if (Catalog::titleSong(pos, id)) {
        Catalog::song(id, current);
      }
    } else {
      playIndex = -1;  // removed from the card; it plays on until it ends
      playCtx = PlayContext();
    }
  }
  const int32_t songsTop = tabs[0].stack[0].top;
  resetTabs();
  tabs[0].stack[0].top = min<int32_t>(songsTop, max<int32_t>(0, Catalog::songCount() - 1));
  listMarquee.active = false;
  clearRowCache();
  uiShowPlayer();
}

// The page's JPEG, after the page is drawn: replaces the enlarged thumbnail
// (or the icon) and redraws the picture if it's on screen.
static void heroTick() {
  if (!hero.jpg.length() || listMoving() || nowOpen || !hasHero(level()) || hero.kind != level().kind ||
      hero.param != level().param) {
    return;
  }
  const String jpg = hero.jpg;
  hero.jpg = "";
  uint16_t *px = static_cast<uint16_t *>(malloc(HERO_BYTES));
  if (!px) return;
  if (!artDecodeJpeg(cardPath(jpg), px, HERO_PHOTO, pal.surface2)) {
    free(px);
    return;
  }
  heroCacheAdd(hero.key, pal.surface2, px);
  free(hero.photo);
  hero.photo = px;
  for (int r = 0; r < 2; r++) {  // the picture spans the first two rows
    if (level().top + r < 2) drawRow(r);
  }
}

// The album grid's covers, at rest: one JPEG per call, the visible rows
// first, then a row below and one above (so a short scroll finds them).
static void gridTick() {
  if (!isGrid(level()) || listMoving() || nowOpen || searchOpen) return;
  static uint16_t *decoded = nullptr;
  const int32_t rows = listRowCount(level()), top = level().top;
  static const int8_t kOrder[] = {0, 1, 2, -1};
  for (int8_t dr : kOrder) {
    const int32_t row = top + dr;
    if (row < 0 || row >= rows) continue;
    for (int c = 0; c < GRID_COLS; c++) {
      const GridItem *it = gridItem(row * GRID_COLS + c);
      if (!it || !it->key) continue;
      GridPic *p = gridPicFind(it->key);
      if (!p) {  // not drawn yet (a row off screen), or no thumbnail
        gridPicture(*it, true);
        p = gridPicFind(it->key);
      }
      if (p && p->state != GP_THUMB) continue;  // done
      if (!decoded) decoded = static_cast<uint16_t *>(heap_caps_malloc(GRID_PIC_BYTES, MALLOC_CAP_SPIRAM));
      if (!decoded) return;  // no PSRAM: thumbnails only
      const uint32_t t0 = millis();
      const bool ok = artDecodeJpeg(cardPath(artCoverPath(it->artist.c_str(), it->name.c_str())), decoded,
                                    GRID_PIC, pal.surface2);
      const bool hadThumb = p != nullptr;
      if (!p && !(p = gridPicSlot(it->key))) return;
      if (ok) {
        memcpy(p->px, decoded, GRID_PIC_BYTES);
        p->state = GP_JPEG;
      } else {
        p->state = hadThumb ? GP_THUMB_ONLY : GP_NONE;
      }
      Serial.printf("[grid] cover %ld %s in %lu ms\n", row * GRID_COLS + c, ok ? "decoded" : "none", millis() - t0);
      if (ok && dr >= 0 && dr < 2) drawRow(dr);
      return;
    }
  }
}

void uiTick() {
  const uint32_t sleepMs = uiSleepMs(uiStyle.sleep);
  if (!lastTouchAt) lastTouchAt = millis();
  if (sleepMs && !screenAsleep && millis() - lastTouchAt > sleepMs) {
    screenAsleep = true;
    lcdSetBacklight(0);
    Serial.println("[ui] screen off");
  }
  if (audioTakeTrackEnded()) {
    handleTrackEnded();
  }
  // A download pass started: give its TLS the thumbnail cache's memory now.
  if (thumbPixels && thumbSlotCount > thumbSlotsWanted() && !listMoving()) dropThumbPixels();
  if (flashUntil && static_cast<int32_t>(millis() - flashUntil) >= 0) {
    flashUntil = 0;
    if (libraryStatus == flashText) uiSetLibraryStatus("");
  }
  if (statusHoldStart && millis() - statusHoldStart >= REBUILD_HOLD_MS) {
    statusHoldStart = 0;
    rebuildRequested = true;
  }
  if (rebuildArmedAt && millis() - rebuildArmedAt >= 4000) {  // "Tap again" expired
    rebuildArmedAt = 0;
    if (!nowOpen && level().kind == L_SETTINGS_GROUP && !listMoving()) drawRows();
  }

  // "Cover colour" theme: follow the playing album.
  static uint32_t themedSong = LIB_NONE;
  const uint32_t song = playIndex >= 0 ? current.id : LIB_NONE;
  if (uiStyle.theme == THEME_COVER && song != themedSong && !listMoving()) {
    themedSong = song;
    if (uiThemeCover(currentThumb())) {
      clearRowCache();
      stripStale = true;
      if (nowOpen) drawNow();
      else uiShowPlayer();
    }
  }

  if (nowOpen && playIndex >= 0 && current.id != nowSongId) {
    drawNow();  // the next song started
  }

  tickList();
  // The library into PSRAM, a file at a time while nobody is touching.
  if (!listMoving() && !touchDown && millis() - lastTouchAt > 300 && Catalog::warmStep()) keyIndexStep();
  if (!listMoving() && !nowOpen) {
    heroTick();
    if (!touchDown && millis() - lastTouchAt > 300) gridTick();
    marqueeTick(listMarquee);
  }
  if (nowOpen) {
    NowDraw unmute;
    marqueeTick(titleMarquee);
  } else if (lyricCount && current.id != lyricSongId) {
    lyricsFree();  // another song: load its lyrics when Now Playing opens
    lyricSongId = LIB_NONE;
  }

  if ((lyricsCheckDue || lyricsWaiting) && audioReadAheadSettled()) {
    if (lyricsCheckDue) {
      lyricsCheckDue = false;
      wantLyricsIfMissing();
    }
    if (lyricsWaiting) {
      lyricsWaiting = false;
      if (lyricSongId == current.id) {
        lyricsLoad();
        if (nowOpen && nowLyrics) {
          NowDraw unmute;
          drawLyrics(true);
        }
      }
    }
  }

  sleepTick();
  static uint32_t lastSlow = 0;
  if (millis() - lastSlow > 500) {
    lastSlow = millis();
    playsTick();
    if (audioState() == PLAYING) {
      if (nowOpen) {
        NowDraw unmute;
        if (nowLyrics) drawLyrics(false);
        drawNowBar();
      } else {
        drawMiniProgress(false);
      }
    }
    if (!nowOpen && (wifiState() != wifiShown || btState() != btShown) && !listMoving()) drawHeader();
    if (btForgetArmedAt && millis() - btForgetArmedAt >= 4000) btForgetArmedAt = 0;
    static String btSeen;
    if (!nowOpen && !searchOpen && (level().kind == L_BLUETOOTH || level().kind == L_SETTINGS) && !listMoving()) {
      String now = String(btState()) + btScanning() + btFoundCount() + btPeerName() + (btForgetArmedAt != 0);
      if (now != btSeen) {
        btSeen = now;
        if (levelCount(level()) <= level().top) level().top = 0;
        drawRows();
      }
    }
    static String updateShown;
    const Level &l = level();
    if (!nowOpen && !searchOpen && l.kind == L_SETTINGS_GROUP && l.param == G_SYSTEM && !listMoving()) {
      const String now = settingValue(S_UPDATE);
      if (now != updateShown) {
        updateShown = now;
        drawRows();
      }
    }
    // The playing song's lyrics just downloaded: load them.
    if (!lyricCount && lyricKind == LYR_NOT_LOOKED && lyricSongId == current.id &&
        artLyricsSaved() != lyricsSavedSeen) {
      lyricSongId = LIB_NONE;
      if (nowOpen) drawNow();
    }
  }
}
