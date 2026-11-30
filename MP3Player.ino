// Simple touchscreen MP3 player for the ELEGOO ESP32-WROOM-32.
// Display: ILI9341V 240x320 (portrait). Touch: FT6336U (polled over I2C).
// Storage: microSD on the LCD board (shared SPI). Audio: MAX98357A over I2S.
//
// Modules:
//   Config.h       pins, tuning, layout, colors
//   Lcd            raw-SPI display driver + off-screen canvas
//   Touch          FT6336U polling
//   AudioPlayer    MP3 decoding and always-on I2S output
//   Text           character conversion for the ASCII font
//   Tags           ID3 tag reader
//   Library        song list (to be replaced by the on-card database)
//   Ui             screen drawing and touch handling
//   Bench          SD / indexing benchmarks (build with -DRUN_BENCH)
//
// Requires: Adafruit GFX Library, Adafruit ILI9341, ESP8266Audio (2.x).

#include <esp_heap_caps.h>

#include "ArtScan.h"
#include "ArtFetch.h"
#include "Bluetooth.h"
#include "ReplayGain.h"
#include "SongStats.h"
#include "CardFile.h"
#include "AudioPlayer.h"
#include "Catalog.h"
#include "Config.h"
#include "Lcd.h"
#include "LibStore.h"
#include "Library.h"
#include "Touch.h"
#include "Ui.h"
#include "UiTheme.h"
#include "CardSettings.h"
#include "WifiSetup.h"

#ifdef RUN_BENCH
#include "Bench.h"
#endif

// The library code nests folder walks and file objects; 8 KB (the default)
// is tight. Peak use measured ~6.1 KB (Serial "mem": browsing, covers,
// Now Playing, WiFi setup); the indexer has its own task.
SET_LOOP_TASK_STACK_SIZE(10 * 1024);

enum AppState {
  NO_CARD,        // waiting for a card (tap to retry)
  WIFI_SETUP,     // card not set up yet: asking for WiFi details (album art)
  FIRST_INDEX,    // no library yet: progress screen until it's built
  REBUILD,        // full rebuild progress screen (tap to return to the player)
  PLAYER,         // library open; the card may be re-checked in the background
};
static AppState appState = NO_CARD;


// Free heap after each startup step, kept for the "mem" command (the serial
// monitor usually attaches after boot).
static String memLog;
static void memStep(const char *step, bool keep = true) {
  char line[100];
  snprintf(line, sizeof(line), "[mem] %-14s free %6u, byte-addressable %6u, largest %6u\n", step,
           ESP.getFreeHeap(), heap_caps_get_free_size(MALLOC_CAP_8BIT), ESP.getMaxAllocHeap());
  if (keep) memLog += line;
  Serial.print(line);
}
static uint32_t librarySongsBefore = 0;  // to estimate folder-scan progress

static String withCommas(uint32_t n) {
  String digits(n);
  String out;
  for (int i = 0; i < static_cast<int>(digits.length()); i++) {
    if (i > 0 && (digits.length() - i) % 3 == 0) {
      out += ',';
    }
    out += digits[i];
  }
  return out;
}

// Overall progress of a build across its phases (rough weights by time).
static float overallFraction(const LibraryProgress &p) {
  const float part = p.total ? static_cast<float>(p.done) / p.total : 0.0f;
  if (strcmp(p.phase, "Checking card") == 0) {
    return 0.0f;
  }
  if (strcmp(p.phase, "Scanning folders") == 0) {
    // Song count unknown until the scan ends: estimate from the old library.
    const float est = librarySongsBefore ? static_cast<float>(p.done) / librarySongsBefore : 0.0f;
    return 0.08f * min(est, 1.0f);
  }
  if (strcmp(p.phase, "Reading tags") == 0) return 0.08f + 0.77f * part;
  if (strcmp(p.phase, "Sorting") == 0) return 0.85f + 0.12f * part;
  if (strcmp(p.phase, "Writing indexes") == 0) return 0.97f;
  if (strcmp(p.phase, "Saving") == 0) return 0.98f;
  return 0.0f;
}

static void showBuildProgress(bool redraw) {
  LibraryProgress p;
  libraryProgress(p);
  String counts;
  if (strcmp(p.phase, "Scanning folders") == 0 || strcmp(p.phase, "Checking card") == 0) {
    counts = withCommas(p.done) + " songs found";
  } else if (strcmp(p.phase, "Reading tags") == 0) {
    counts = withCommas(p.done) + " / " + withCommas(p.total) + " songs";
  }
  const bool first = appState == FIRST_INDEX;
  Serial.printf("[progress] %s %d%% %s | %s\n", p.phase, static_cast<int>(overallFraction(p) * 100),
                counts.c_str(), p.detail);
  uiShowProgress(redraw, first ? "Building library" : "Rebuilding library", p.phase,
                 overallFraction(p), counts, p.detail,
                 first ? "This happens once. Later updates\nrun in the background."
                       : "Music keeps playing.\nTap anywhere to return to the player.");
}

// Two short lines for the tab bar corner, e.g. "Tags\n45%".
static String compactProgress() {
  LibraryProgress p;
  libraryProgress(p);
  static const char *const names[][2] = {
    {"Checking card", "Check"}, {"Scanning folders", "Scan"}, {"Reading tags", "Tags"},
    {"Sorting", "Sort"},        {"Writing indexes", "Index"}, {"Saving", "Save"},
  };
  String text = "Update";
  for (const auto &n : names) {
    if (strcmp(p.phase, n[0]) == 0) {
      text = n[1];
    }
  }
  if (libraryFullRebuild()) {
    text = String(static_cast<int>(overallFraction(p) * 100)) + "%";
    return "Rebuild\n" + text;
  }
  if (p.total > 0) {
    text += "\n" + String(p.done * 100 / p.total) + "%";
  } else if (p.done > 0) {
    text += "\n" + String(p.done);
  }
  return text;
}

// Opens the live library, if there is one, and shows the player right away;
// then checks the card for changes in the background.
static void startLibrary() {
  if (!libraryMountCard()) {
    appState = NO_CARD;
    uiShowMessage("No SD card", "Insert a card and tap the screen");
    return;
  }
  memStep("card mounted");
  CardSettings settings;
  if (!cardSettingsLoad(settings)) {  // a card the player hasn't set up yet
    appState = WIFI_SETUP;
    wifiSetupBegin();
    return;
  }
  artFetchSetEnabled(settings.artDownload);
  artFetchStop();  // the library update needs the memory (and may replace the files)
  const uint32_t live = LibStore::findCurrent();
  if (live != LIB_NONE && Catalog::open(live)) {
    memStep("catalog open");
    appState = PLAYER;
    uiShowPlayer();
    uiSetLibraryStatus("Check");
  } else {
    appState = FIRST_INDEX;
    librarySongsBefore = 0;
    showBuildProgress(true);
  }
  libraryStartIndexing();
}

static void startFullRebuild() {
  if (libraryIndexing()) {
    return;  // an update is already running; it shows in the corner
  }
  librarySongsBefore = Catalog::songCount();
  artFetchStop();
  libraryStartIndexing(true);
  appState = REBUILD;
  showBuildProgress(true);
}

// Progress display and switching to a newly built library.
static void serviceLibrary() {
  static uint32_t lastDraw = 0;
  if (libraryIndexing() && millis() - lastDraw > 500) {
    lastDraw = millis();
    if (appState == FIRST_INDEX || appState == REBUILD) {
      showBuildProgress(false);
    } else if (appState == PLAYER) {
      uiSetLibraryStatus(compactProgress());
    }
  }

  IndexStats stats;
  if (!libraryTakeResult(stats)) {
    return;
  }
  if (!stats.ok) {
    if (appState == FIRST_INDEX) {
      uiShowMessage("Library error", stats.error.c_str());
      return;
    }
    if (appState == REBUILD) {
      appState = PLAYER;
      uiShowPlayer();
    }
    uiSetLibraryStatus("Update\nfailed");
    return;
  }
  const bool switched = stats.gen != Catalog::generation() && Catalog::open(stats.gen);
  if (switched) {
    LibStore::removeAllExcept(stats.gen);  // safe now: nothing reads the old one
  }
  uiSetLibraryStatus("");
  if (appState == FIRST_INDEX) {
    appState = PLAYER;
    uiShowPlayer();
  } else if (appState == REBUILD) {
    appState = PLAYER;
    uiLibraryChanged();  // redraws the player
  } else if (switched) {
    uiLibraryChanged();
  }
}

static void handleTouch(TouchPhase phase, int16_t x, int16_t y) {
  switch (appState) {
    case NO_CARD:
      if (phase == TOUCH_DOWN) {
        uiShowMessage("Reading card...", "");
        startLibrary();
      }
      break;
    case REBUILD:
      if (phase == TOUCH_DOWN) {  // back to the player; the rebuild continues
        appState = PLAYER;
        uiShowPlayer();
        uiSetLibraryStatus(compactProgress());
      }
      break;
    case PLAYER:
      uiHandleTouch(phase, x, y);
      break;
    case WIFI_SETUP:
      wifiSetupTouch(phase, x, y);
      break;
    default:
      break;
  }
}

// Debug aid: inject touches over Serial: "tap x y", "drag x y1 y2 [ms]", "swipe y x1 x2",
// "audiocpu" (time spent decoding over 3 s), "artscan" (album art survey),
// "wifisetup" (WiFi setup screen), "artfetch" / "artstop" (album art pass), "artartists" (its artist steps only), "artpictures" (from the covers, past the lyrics), "libdump" (every song's cleaned tags and path), "uistyle" (set or reset the UI style),
// "mem" (free memory after each startup step, and now), "audiostat" (output health since the last one,
// without pausing the UI: DMA queue low point, longest decode step, lock wait, write gap, decode errors),
// "hold x y ms". Prints the time taken and free heap afterwards.

static void serviceSerialCommands() {
  static String line;
  while (Serial.available()) {
    const char c = Serial.read();
    if (c != '\n' && c != '\r') {
      line += c;
      continue;
    }
    int x = 0, y = 0, a = 0;
    const uint32_t t0 = millis();
    bool done = true;
    if (sscanf(line.c_str(), "tap %d %d", &x, &y) == 2) {
      handleTouch(TOUCH_DOWN, x, y);
      handleTouch(TOUCH_UP, x, y);
    } else if (sscanf(line.c_str(), "drag %d %d %d", &x, &y, &a) == 3) {
      // Optional 4th value: duration in ms (moves every 25 ms like the touch
      // controller, with the UI running in between; short = a flick).
      int ms = 0;
      sscanf(line.c_str(), "drag %*d %*d %*d %d", &ms);
      handleTouch(TOUCH_DOWN, x, y);
      if (ms <= 0) {
        for (int step = 1; step <= 8; step++) {
          handleTouch(TOUCH_MOVE, x, y + (a - y) * step / 8);
        }
      } else {
        // The finger moves at constant speed; samples every 25 ms or as
        // often as the UI allows, like the real touch controller.
        // The finger lifts at `ms` while still moving.
        const uint32_t start = millis();
        for (;;) {
          const uint32_t next = millis() + 25;
          while (static_cast<int32_t>(millis() - next) < 0) {
            if (appState == PLAYER) uiTick();
          }
          const uint32_t elapsed = millis() - start;
          if (elapsed >= static_cast<uint32_t>(ms)) break;
          handleTouch(TOUCH_MOVE, x, y + (a - y) * static_cast<int32_t>(elapsed) / ms);
        }
      }
      handleTouch(TOUCH_UP, x, a);
    } else if (sscanf(line.c_str(), "swipe %d %d %d", &y, &x, &a) == 3) {  // sideways: y, x from, x to
      handleTouch(TOUCH_DOWN, x, y);
      for (int step = 1; step <= 8; step++) {
        handleTouch(TOUCH_MOVE, x + (a - x) * step / 8, y);
      }
      handleTouch(TOUCH_UP, a, y);
    } else if (sscanf(line.c_str(), "hold %d %d %d", &x, &y, &a) == 3) {
      handleTouch(TOUCH_DOWN, x, y);
      while (millis() - t0 < static_cast<uint32_t>(a)) {
        if (appState == PLAYER) {
          uiTick();
        }
        delay(10);
      }
      handleTouch(TOUCH_UP, x, y);
    } else if (line == "libdump") {  // every song: id, tags, path (tab-separated)
      Track t;
      const uint32_t n = Catalog::songCount();
      Serial.printf("[dump] begin %lu\n", n);
      for (uint32_t id = 0; id < n; id++) {
        if (!Catalog::song(id, t)) continue;
        Serial.printf("[dump]\t%lu\t%s\t%s\t%s\t%s\t%u\t%u\t%u\t%lu\t%s\n", id, t.title.c_str(), t.artist.c_str(),
                      t.album.c_str(), t.albumArtist.c_str(), t.track, t.disc, t.year, t.durationMs,
                      Catalog::songPath(id).c_str());
        if (id % 50 == 0) delay(1);
      }
      Serial.println("[dump] end");
    } else if (line.startsWith("uistyle")) {  // "uistyle reset" or "uistyle theme compact large square bright sleep"
      UiStyle st;
      if (line != "uistyle reset") {
        int v[6] = {st.theme, st.compact, st.large, st.square, st.brightness, st.sleep};
        sscanf(line.c_str() + 7, "%d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]);
        st.theme = v[0]; st.compact = v[1]; st.large = v[2]; st.square = v[3]; st.brightness = v[4]; st.sleep = v[5];
      }
      uiStyleSet(st);
      if (appState == PLAYER) uiShowPlayer();
      Serial.printf("[ui] style: theme %u, compact %u, large %u, square %u, brightness %u, sleep %u\n", st.theme,
                    st.compact, st.large, st.square, st.brightness, st.sleep);
    } else if (line == "mem") {
      Serial.print(memLog);
      memStep("now", false);
      Serial.printf("[mem] internal: free %u, lowest %u, largest %u\n", heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                    heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                    heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
      // Every task's stack: the least it has had left since it started.
      TaskStatus_t *tasks = static_cast<TaskStatus_t *>(malloc(32 * sizeof(TaskStatus_t)));
      const UBaseType_t n = tasks ? uxTaskGetSystemState(tasks, 32, nullptr) : 0;
      String out = "[mem] stack left:";
      for (UBaseType_t i = 0; i < n; i++) {
        out += String(" ") + tasks[i].pcTaskName + " " + tasks[i].usStackHighWaterMark;
      }
      free(tasks);
      Serial.println(out);
    } else if (line == "wifisetup") {  // show the setup screen again
      artFetchStop();
      appState = WIFI_SETUP;
      wifiSetupBegin();
    } else if (line == "artpictures") {  // test: a pass from the album covers (past the lyrics)
      artFetchPicturesNow();
    } else if (line == "artartists") {  // test: a pass of the artist steps only
      artFetchArtistsNow();
    } else if (line == "artfetch") {  // start an album art pass now
      artFetchNow();
    } else if (line == "bt on" || line == "bt off") {  // the setting (on: after a restart)
      btSetEnabled(line == "bt on");
      Serial.println(btStatusLine());
    } else if (line.startsWith("btkey ")) {  // test: a headphone button (play, stop, next, prev)
      const String k = line.substring(6);
      uiBtKey(k == "stop" ? BT_KEY_STOP : k == "next" ? BT_KEY_NEXT : k == "prev" ? BT_KEY_PREV : BT_KEY_PLAY_PAUSE);
    } else if (line == "stats") {  // favourites, plays, measured loudness
      float median = 0;
      const bool haveMedian = SongStats::medianLoudness(median);
      Serial.printf("[stats] %u favourites, %u played, %u measured, median %s%.1f LUFS\n", SongStats::favoriteCount(),
                    SongStats::playedCount(), SongStats::measuredCount(), haveMedian ? "" : "(too few) ", median);
      float lufs, peak;
      uint32_t secs;
      if (audioLoudness(lufs, peak, secs)) Serial.printf("[stats] now playing: %.1f LUFS, peak %.3f, %u s measured\n", lufs, peak, secs);
    } else if (line.startsWith("sleep") || line == "fav") {  // test: the sleep timer's choice (0-6), the heart
      uiTestCommand(line);
    } else if (line.startsWith("rgscan")) {  // volume levelling: what N songs across the library carry
      const int n = max<int>(1, line.length() > 7 ? line.substring(7).toInt() : 200);
      const uint32_t total = Catalog::titleCount();
      uint32_t counts[4] = {}, withAlbum = 0, shown = 0;
      float sum = 0, lo = 99, hi = -99;
      const uint32_t t0 = millis();
      for (int i = 0; i < n && total; i++) {
        uint32_t id;
        Track t;
        if (!Catalog::titleSong(static_cast<uint64_t>(i) * total / n, id) || !Catalog::song(id, t)) continue;
        ReplayGain rg;
        readReplayGain(Catalog::songPath(id), t.startCluster, t.fileSize, t.audioStart, rg);
        counts[rg.source == 'I' ? 1 : rg.source == 'A' ? 2 : rg.source == 'L' ? 3 : 0]++;
        if (rg.hasAlbum) withAlbum++;
        if (rg.hasTrack) {
          sum += rg.trackDb;
          lo = min(lo, rg.trackDb);
          hi = max(hi, rg.trackDb);
        }
        if (rg.source && shown < 12) {
          shown++;
          Serial.printf("[rg] %c track %+.2f dB peak %.3f, album %s%+.2f | %s - %s\n", rg.source, rg.trackDb, rg.trackPeak,
                        rg.hasAlbum ? "" : "(none) ", rg.albumDb, t.artist.c_str(), t.title.c_str());
        }
      }
      const uint32_t tagged = counts[1] + counts[2] + counts[3];
      Serial.printf("[rg] %d songs in %lu ms: ID3v2 %u, APEv2 %u, LAME header %u, none %u; album gain %u; "
                    "track gain avg %.1f dB (%.1f to %.1f)\n", n, millis() - t0, counts[1], counts[2], counts[3],
                    counts[0], withAlbum, tagged ? sum / tagged : 0.0f, lo, hi);
    } else if (line == "btscan") {  // ~10 s; "btstat" lists what it found
      btScan();
    } else if (line.startsWith("btpair ")) {  // "btpair 0": connect to found device 0
      btPair(line.substring(7).toInt());
    } else if (line == "btconnect") {
      btConnect();
    } else if (line == "btdisc") {
      btDisconnect();
    } else if (line == "btforget") {
      btForget();
    } else if (line == "updcheck") {  // Settings > System > Software update's check
      artUpdateCheck();
    } else if (line == "btstat") {
      Serial.println(btStatusLine());
    } else if (line == "artstop") {
      artFetchStop();
    } else if (line == "artscan") {
      artScanStart();
    } else if (line == "audiostat") {  // since the last "audiostat", without stopping the UI
      extern uint32_t statQueuedLow, statLoopMaxUs, statLockWaitMaxUs, statGapMaxUs, audioDecodeUs;
      extern uint32_t statDecodeErrors, statFrames;
      extern uint32_t audioRingFrames();
      static uint32_t lastAt = 0, under0 = 0;
      const uint32_t span = millis() - lastAt;
      Serial.printf("[audiostat] %lu ms: decode %lu%%, DMA queue low %ld of %lu frames, longest step %lu us, "
                    "lock wait %lu us, write gap %lu us, underruns %lu, frames %lu, decode errors %lu\n",
                    span, lastAt ? audioDecodeUs / 10 / max<uint32_t>(span, 1) : 0,
                    statQueuedLow == UINT32_MAX ? -1L : static_cast<long>(statQueuedLow), audioRingFrames(),
                    statLoopMaxUs, statLockWaitMaxUs, statGapMaxUs, audioUnderruns() - under0, statFrames,
                    statDecodeErrors);
      statFrames = statDecodeErrors = 0;
      statQueuedLow = UINT32_MAX;
      statLoopMaxUs = statLockWaitMaxUs = statGapMaxUs = audioDecodeUs = 0;
      under0 = audioUnderruns();
      lastAt = millis();
    } else if (line == "audiocpu") {
      extern uint32_t audioDecodeUs;
      audioDecodeUs = 0;
      const uint32_t under0 = audioUnderruns();
      const uint32_t start = millis();
      while (millis() - start < 3000) {
        if (appState == PLAYER) uiTick();
        delay(1);
      }
      extern void audioReadStats(uint32_t &, uint32_t &);
      uint32_t lowWater, starved;
      audioReadStats(lowWater, starved);
      Serial.printf("[cmd] audio decode: %lu ms of 3000 ms, underruns %lu, read-ahead low %lu bytes, "
                    "waits for card %lu\n",
                    audioDecodeUs / 1000, audioUnderruns() - under0, lowWater, starved);
    } else {
      done = false;
    }
    if (done) {
      Serial.printf("[cmd] %s: %lu ms, heap %u (min %u), underruns %lu\n", line.c_str(),
                    millis() - t0, ESP.getFreeHeap(), ESP.getMinFreeHeap(), audioUnderruns());
    }
    line = "";
  }
}



void setup() {
  const uint32_t heapAtStart = ESP.getFreeHeap();
  audioInit();  // first, so the amp's inputs are driven before anything else
  Serial.begin(115200);
  memLog = "[mem] setup start    free " + String(heapAtStart) + "\n";
  memLog += "[mem] PSRAM " + String(ESP.getPsramSize()) + " bytes, flash " + String(ESP.getFlashChipSize()) + " bytes\n";
  memStep("audio");
  uiStyleLoad();  // theme and layout settings, before anything is drawn
  lcdInit();
  memStep("lcd");
  touchInit();
  memStep("touch");

#ifdef RUN_BENCH
  runBench();
  return;
#endif

  const uint32_t t0 = millis();
  artFetchInit();
  audioSetBeforeRestore([] {  // play pressed during an art download: say why it waits
    if (artFetchRunning()) {
      uiSetLibraryStatus("Art\nstop");
      artFetchStop();
      uiSetLibraryStatus("");
    }
  });
  audioSetBeforePlay([] {  // a download has Bluetooth off: stop it and wait for the headphones
    if (!btPausedForDownload()) return;
    uiSetLibraryStatus("Bluetooth");
    artFetchStop();  // its end brings Bluetooth back
    btWaitForHeadphones(6000);
    uiSetLibraryStatus("");
  });
  startLibrary();
  SongStats::begin();  // favourites, plays, loudness
  memStep("library open");
  btSetKeyHandler(uiBtKey);  // headphone buttons
  btBegin();  // headphones, if Bluetooth is on
  memStep("bluetooth");
  Serial.printf("Ready (library shown %lu ms after display init)\n", millis() - t0);
}

void loop() {
#ifdef RUN_BENCH
  delay(1000);
  return;
#endif

  serviceLibrary();
  serviceSerialCommands();
  btTick();

  if (appState == WIFI_SETUP) {
    const WifiSetupResult r = wifiSetupTick();
    if (r != WS_RUNNING) {
      CardSettings settings;
      settings.artDownload = r == WS_CONNECTED;
      cardSettingsSave(settings);
      Serial.printf("[wifi] setup %s; album art downloads %s\n", r == WS_CONNECTED ? "connected" : "skipped",
                    settings.artDownload ? "on" : "off");
      uiShowMessage("Reading card...", "");
      startLibrary();
    }
  }

  int16_t x, y;
  TouchPhase phase;
  if (touchPoll(x, y, phase)) {
    handleTouch(phase, x, y);
  }

  if (appState == PLAYER) {
    artFetchTick();
    static String artShown;
    const String art = artFetchStatus();
    if (art != artShown && !libraryIndexing()) {
      artShown = art;
      uiSetLibraryStatus(art);
    }
    uiTick();
    if (uiTakeRebuildRequest()) {
      startFullRebuild();
    }
    if (uiTakeWifiSetupRequest()) {
      artFetchStop();
      appState = WIFI_SETUP;
      wifiSetupBegin();
    }
  }
}
