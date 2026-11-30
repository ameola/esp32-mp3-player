#include "ReplayGain.h"

#include <stdlib.h>
#include <strings.h>

#include "CardFile.h"

namespace {

// Reads exactly `len` bytes at `pos`.
bool readAt(FIL *f, uint32_t pos, void *buf, UINT len) {
  UINT got = 0;
  return f_lseek(f, pos) == FR_OK && f_read(f, buf, len, &got) == FR_OK && got == len;
}

uint32_t be32(const uint8_t *b) { return uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3]; }
uint32_t le32(const uint8_t *b) { return uint32_t(b[3]) << 24 | uint32_t(b[2]) << 16 | uint32_t(b[1]) << 8 | b[0]; }
uint32_t syncsafe(const uint8_t *b) { return (b[0] & 0x7F) << 21 | (b[1] & 0x7F) << 14 | (b[2] & 0x7F) << 7 | (b[3] & 0x7F); }

// "REPLAYGAIN_TRACK_GAIN" = "-6.54 dB" and friends.
void takeField(const char *key, const char *value, ReplayGain &rg) {
  const float v = atof(value);  // skips spaces and a '+'; stops at " dB"
  if (!strcasecmp(key, "REPLAYGAIN_TRACK_GAIN")) {
    rg.trackDb = v;
    rg.hasTrack = true;
  } else if (!strcasecmp(key, "REPLAYGAIN_ALBUM_GAIN")) {
    rg.albumDb = v;
    rg.hasAlbum = true;
  } else if (!strcasecmp(key, "REPLAYGAIN_TRACK_PEAK")) {
    rg.trackPeak = v;
  } else if (!strcasecmp(key, "REPLAYGAIN_ALBUM_PEAK")) {
    rg.albumPeak = v;
  }
}

// One string of an ID3v2 text frame as ASCII (UTF-16: the low bytes); returns
// where the next one starts.
size_t id3String(const uint8_t *d, size_t len, size_t at, uint8_t enc, char *out, size_t room) {
  size_t n = 0;
  if (enc == 1 || enc == 2) {
    bool littleEndian = enc == 1;  // enc 1 has a BOM; enc 2 is big-endian
    if (enc == 1 && at + 1 < len && ((d[at] == 0xFF && d[at + 1] == 0xFE) || (d[at] == 0xFE && d[at + 1] == 0xFF))) {
      littleEndian = d[at] == 0xFF;
      at += 2;
    }
    for (; at + 1 < len; at += 2) {
      const uint8_t lo = littleEndian ? d[at] : d[at + 1], hi = littleEndian ? d[at + 1] : d[at];
      if (!lo && !hi) return at + 2;
      if (n + 1 < room) out[n++] = hi ? '?' : lo;
    }
  } else {
    for (; at < len; at++) {
      if (!d[at]) {
        at++;
        break;
      }
      if (n + 1 < room) out[n++] = d[at];
    }
  }
  out[n] = 0;
  return at;
}

bool fromId3v2(FIL *f, ReplayGain &rg) {
  uint8_t h[10];
  if (!readAt(f, 0, h, 10) || memcmp(h, "ID3", 3) || h[3] < 2 || h[3] > 4) return false;
  const uint8_t ver = h[3];
  const uint32_t end = 10 + syncsafe(h + 6);
  uint32_t pos = 10;
  if (h[5] & 0x40 && ver >= 3) {  // extended header
    uint8_t e[4];
    if (!readAt(f, pos, e, 4)) return false;
    pos += ver == 4 ? syncsafe(e) : 4 + be32(e);
  }
  const uint32_t hdr = ver == 2 ? 6 : 10;
  for (int frames = 0; pos + hdr <= end && frames < 200; frames++) {
    uint8_t fh[10];
    if (!readAt(f, pos, fh, hdr) || !fh[0]) break;  // padding
    const uint32_t size = ver == 2 ? (uint32_t(fh[3]) << 16 | fh[4] << 8 | fh[5]) : ver == 4 ? syncsafe(fh + 4) : be32(fh + 4);
    const bool txxx = ver == 2 ? !memcmp(fh, "TXX", 3) : !memcmp(fh, "TXXX", 4);
    if (txxx && size > 1 && size <= 512) {
      uint8_t d[512];
      if (!readAt(f, pos + hdr, d, size)) break;
      char key[40], value[40];
      const size_t at = id3String(d, size, 1, d[0], key, sizeof(key));
      id3String(d, size, at, d[0], value, sizeof(value));
      takeField(key, value, rg);
    }
    pos += hdr + size;
  }
  return rg.hasTrack || rg.hasAlbum;
}

bool fromApe(FIL *f, uint32_t size, ReplayGain &rg) {
  if (size < 64) return false;
  uint8_t foot[32];
  uint32_t footAt = size - 32;
  if (!readAt(f, footAt, foot, 32)) return false;
  if (memcmp(foot, "APETAGEX", 8)) {  // maybe before an ID3v1 tag
    if (size < 160) return false;
    footAt = size - 128 - 32;
    if (!readAt(f, footAt, foot, 32) || memcmp(foot, "APETAGEX", 8)) return false;
  }
  const uint32_t tagSize = le32(foot + 12), count = le32(foot + 16);
  if (tagSize < 32 || tagSize > footAt + 32) return false;
  uint32_t pos = footAt + 32 - tagSize;
  for (uint32_t i = 0; i < count && i < 64 && pos + 8 < footAt; i++) {
    uint8_t ih[8 + 64];
    const UINT want = min<uint32_t>(sizeof(ih), footAt - pos);
    if (!readAt(f, pos, ih, want)) return false;
    const uint32_t valueLen = le32(ih);
    const char *key = reinterpret_cast<const char *>(ih + 8);
    const size_t keyLen = strnlen(key, want - 8);
    if (keyLen >= want - 8) return false;  // a key longer than we read: give up
    const uint32_t valueAt = pos + 8 + keyLen + 1;
    if (!strncasecmp(key, "REPLAYGAIN_", 11) && valueLen < 40) {
      char value[40];
      if (!readAt(f, valueAt, value, valueLen)) return false;
      value[valueLen] = 0;
      takeField(key, value, rg);
    }
    pos = valueAt + valueLen;
  }
  return rg.hasTrack || rg.hasAlbum;
}

// The LAME tag's "radio" (track) gain: in the Info/Xing frame, 9 bits of
// tenths of a dB with a sign, valid when its originator isn't 0.
bool fromLame(FIL *f, uint32_t audioStart, ReplayGain &rg) {
  uint8_t fr[200];
  if (!readAt(f, audioStart, fr, sizeof(fr)) || fr[0] != 0xFF || (fr[1] & 0xE0) != 0xE0) return false;
  const bool mpeg1 = ((fr[1] >> 3) & 3) == 3, mono = (fr[3] >> 6) == 3;
  const int side = mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17);
  const int x = 4 + side;
  if (memcmp(fr + x, "Xing", 4) && memcmp(fr + x, "Info", 4)) return false;
  const uint32_t flags = be32(fr + x + 4);
  int at = x + 8 + (flags & 1 ? 4 : 0) + (flags & 2 ? 4 : 0) + (flags & 4 ? 100 : 0) + (flags & 8 ? 4 : 0);
  if (at + 17 > static_cast<int>(sizeof(fr)) || memcmp(fr + at, "LAME", 4)) return false;
  const uint16_t radio = fr[at + 15] << 8 | fr[at + 16];
  const uint8_t name = radio >> 13, origin = (radio >> 10) & 7;
  if (name != 1 || origin == 0) return false;
  const float db = (radio & 0x1FF) / 10.0f;
  rg.trackDb = radio & 0x200 ? -db : db;
  rg.hasTrack = true;
  return true;
}

}  // namespace

bool readReplayGain(const String &path, uint32_t startCluster, uint32_t fileSize, uint32_t audioStart,
                    ReplayGain &out) {
  out = ReplayGain();
  FIL *f = cardNewFil();
  if (!f) return false;
  const bool open = (startCluster && cardOpenCluster(f, startCluster, fileSize)) ||
                    f_open(f, cardPath(path).c_str(), FA_READ) == FR_OK;
  if (open) {
    if (fromId3v2(f, out)) out.source = 'I';
    else if (fromApe(f, f_size(f), out)) out.source = 'A';
    else if (fromLame(f, audioStart, out)) out.source = 'L';
    f_close(f);
  }
  cardDeleteFil(f);
  return out.source != 0;
}
