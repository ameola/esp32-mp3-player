#include "SongStats.h"

#include <algorithm>

#include "CardFile.h"
#include "LibFormat.h"
#include "LyricStore.h"

namespace {

#define STATS_PATH LIB_DIR "/plays.dat"
#define STATS_MAGIC 0x31534C50u  // "PLS1"
#define STATS_MAX 16384           // 2x the songs of a large library
#define INDEX_SIZE 32768          // open addressing, power of 2

struct __attribute__((packed)) Header {
  uint32_t magic;
  uint32_t count;    // records
  uint32_t seq;      // the last play's number (Recently played order)
  uint32_t reserved[5];
};
static_assert(sizeof(Header) == 32, "Header size");

enum : uint8_t { F_FAVORITE = 1, F_LOUDNESS = 2 };

struct __attribute__((packed)) Record {
  uint32_t key;
  uint32_t lastSeq;  // 0: never counted as played
  uint16_t plays;
  uint8_t flags;
  uint8_t peak;      // quarter dB below full scale (F_LOUDNESS)
  int16_t lufs;      // hundredths (F_LOUDNESS)
  uint16_t reserved;
};
static_assert(sizeof(Record) == 16, "Record size");

Header header = {STATS_MAGIC, 0, 0, {}};
Record *records = nullptr;  // PSRAM, STATS_MAX
int16_t *slots = nullptr;   // PSRAM, INDEX_SIZE: record number + 1, 0 empty
uint32_t changes = 0;
bool loaded = false;

uint32_t slotOf(uint32_t key, uint32_t i) { return (key * 2654435761u + i) & (INDEX_SIZE - 1); }

int find(uint32_t key) {
  if (!loaded) return -1;
  for (uint32_t i = 0; i < INDEX_SIZE; i++) {
    const int16_t v = slots[slotOf(key, i)];
    if (!v) return -1;
    if (records[v - 1].key == key) return v - 1;
  }
  return -1;
}

void indexAdd(uint32_t n) {
  for (uint32_t i = 0; i < INDEX_SIZE; i++) {
    int16_t &v = slots[slotOf(records[n].key, i)];
    if (!v) {
      v = n + 1;
      return;
    }
  }
}

// Writes record n (and the header, which holds the count and play number).
void save(int n) {
  FIL *f = cardNewFil();
  if (!f) return;
  FRESULT r = f_open(f, cardPath(STATS_PATH).c_str(), FA_READ | FA_WRITE | FA_OPEN_ALWAYS);
  UINT w = 0;
  if (r == FR_OK) r = f_lseek(f, 0);
  if (r == FR_OK) r = cardWrite(f, &header, sizeof(header), &w);
  if (r == FR_OK && n >= 0) r = f_lseek(f, sizeof(Header) + static_cast<FSIZE_t>(n) * sizeof(Record));
  if (r == FR_OK && n >= 0) r = cardWrite(f, &records[n], sizeof(Record), &w);
  if (f_close(f) != FR_OK || r != FR_OK) Serial.printf("[stats] not saved (%d)\n", r);
  cardDeleteFil(f);
}

// The record for `key`, made if it's new (-1 if full).
int need(uint32_t key) {
  int n = find(key);
  if (n >= 0 || !loaded || header.count >= STATS_MAX) return n;
  n = header.count++;
  records[n] = Record();
  records[n].key = key;
  indexAdd(n);
  return n;
}

}  // namespace

namespace SongStats {

void begin() {
  if (!records) records = psramArray<Record>(STATS_MAX);
  if (!slots) slots = psramArray<int16_t>(INDEX_SIZE);
  memset(slots, 0, INDEX_SIZE * sizeof(int16_t));
  header = {STATS_MAGIC, 0, 0, {}};
  const uint32_t t0 = millis();
  FIL *f = cardNewFil();
  if (f && f_open(f, cardPath(STATS_PATH).c_str(), FA_READ) == FR_OK) {
    Header h;
    UINT got = 0;
    if (f_read(f, &h, sizeof(h), &got) == FR_OK && got == sizeof(h) && h.magic == STATS_MAGIC && h.count <= STATS_MAX) {
      if (f_read(f, records, h.count * sizeof(Record), &got) == FR_OK && got == h.count * sizeof(Record)) {
        header = h;
      }
    }
    f_close(f);
  }
  cardDeleteFil(f);
  for (uint32_t i = 0; i < header.count; i++) indexAdd(i);
  loaded = true;
  changes++;
  Serial.printf("[stats] %u songs (%u favourites, %u measured) in %lu ms\n", header.count, favoriteCount(),
                measuredCount(), millis() - t0);
}

uint32_t key(const String &artist, const String &title) {
  return LyricStore::key(artist, title);
}

bool isFavorite(uint32_t k) {
  const int n = find(k);
  return n >= 0 && (records[n].flags & F_FAVORITE);
}

void setFavorite(uint32_t k, bool on) {
  const int n = on ? need(k) : find(k);
  if (n < 0 || ((records[n].flags & F_FAVORITE) != 0) == on) return;
  records[n].flags ^= F_FAVORITE;
  changes++;
  save(n);
}

void notePlayed(uint32_t k) {
  const int n = need(k);
  if (n < 0) return;
  if (records[n].plays < 0xFFFF) records[n].plays++;
  records[n].lastSeq = ++header.seq;
  changes++;
  save(n);
}

uint16_t plays(uint32_t k) {
  const int n = find(k);
  return n >= 0 ? records[n].plays : 0;
}

bool loudness(uint32_t k, float &lufs, float &peak) {
  const int n = find(k);
  if (n < 0 || !(records[n].flags & F_LOUDNESS)) return false;
  lufs = records[n].lufs / 100.0f;
  peak = powf(10.0f, -records[n].peak / 80.0f);  // quarter dB
  return true;
}

void setLoudness(uint32_t k, float lufs, float peak) {
  const int n = need(k);
  if (n < 0) return;
  const int16_t l = static_cast<int16_t>(constrain(lufs, -70.0f, 0.0f) * 100.0f);
  const float peakDb = peak > 0 ? -20.0f * log10f(peak) : 63.75f;
  const uint8_t p = static_cast<uint8_t>(constrain(peakDb * 4.0f, 0.0f, 255.0f));
  Record &r = records[n];
  if ((r.flags & F_LOUDNESS) && abs(r.lufs - l) < 10 && r.peak == p) return;  // within 0.1 LU: no write
  r.lufs = l;
  r.peak = p;
  r.flags |= F_LOUDNESS;
  changes++;
  save(n);
}

uint32_t measuredCount() {
  uint32_t c = 0;
  for (uint32_t i = 0; i < header.count; i++) c += (records[i].flags & F_LOUDNESS) != 0;
  return c;
}

bool medianLoudness(float &lufs) {
  static uint32_t cachedAt = UINT32_MAX;
  static float cached = 0;
  static bool have = false;
  if (cachedAt != changes) {
    cachedAt = changes;
    std::vector<int16_t, PsramAllocator<int16_t>> v;
    for (uint32_t i = 0; i < header.count; i++) {
      if (records[i].flags & F_LOUDNESS) v.push_back(records[i].lufs);
    }
    have = v.size() >= 5;
    if (have) {
      std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
      cached = v[v.size() / 2] / 100.0f;
    }
  }
  if (have) lufs = cached;
  return have;
}

void favorites(KeyList &out) {
  out.clear();
  for (uint32_t i = 0; i < header.count; i++) {
    if (records[i].flags & F_FAVORITE) out.push_back(records[i].key);
  }
}

// Played records by an order, the first `limit`.
template <typename Before>
static void played(KeyList &out, size_t limit, Before before) {
  std::vector<uint16_t, PsramAllocator<uint16_t>> order;
  for (uint32_t i = 0; i < header.count; i++) {
    if (records[i].plays) order.push_back(i);
  }
  const size_t n = std::min(limit, order.size());
  std::partial_sort(order.begin(), order.begin() + n, order.end(),
                    [&](uint16_t a, uint16_t b) { return before(records[a], records[b]); });
  out.clear();
  for (size_t i = 0; i < n; i++) out.push_back(records[order[i]].key);
}

void recent(KeyList &out, size_t limit) {
  played(out, limit, [](const Record &a, const Record &b) { return a.lastSeq > b.lastSeq; });
}

void mostPlayed(KeyList &out, size_t limit) {
  played(out, limit, [](const Record &a, const Record &b) {
    return a.plays != b.plays ? a.plays > b.plays : a.lastSeq > b.lastSeq;
  });
}

uint32_t favoriteCount() {
  uint32_t c = 0;
  for (uint32_t i = 0; i < header.count; i++) c += (records[i].flags & F_FAVORITE) != 0;
  return c;
}

uint32_t playedCount() {
  uint32_t c = 0;
  for (uint32_t i = 0; i < header.count; i++) c += records[i].plays != 0;
  return c;
}

uint32_t version() { return changes; }

}  // namespace SongStats
