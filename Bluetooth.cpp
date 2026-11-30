#include "Bluetooth.h"

#include <atomic>
#include <esp_a2dp_api.h>
#include <esp_avrc_api.h>
#include <esp_bt.h>
#include <esp_bt_main.h>
#include <esp_gap_bt_api.h>
#include <esp_heap_caps.h>
#include <nvs.h>
#include <Preferences.h>

#include "AudioPlayer.h"

#define BT_DEVICE_NAME "MP3 Player"
#define BT_RECONNECT_MS 15000  // how often the remembered device is tried while it isn't there
#define BT_SCAN_UNITS 8        // inquiry length in 1.28 s units (~10 s)
#define BT_MAX_FOUND 10

namespace {

bool enabled = false;      // the setting
bool stackUp = false;      // controller + Bluedroid + A2DP running
std::atomic<uint8_t> state{BT_OFF};
uint8_t peer[6] = {};
bool hasPeer = false;
String peerName;
bool autoConnect = true;   // false after "Disconnect", until a connect is asked for
bool memKept = false;      // booted with Bluetooth on: the controller's block is ours, the stack can (re)start
// Downloads: the stack is shut down for a WiFi pass (its ~49 KB), and
// started again after. Asked from the download task, done in btTick().
std::atomic<bool> wantPause{false}, wantResume{false}, paused{false}, pauseRefused{false};
uint32_t disconnectAskedAt = 0;  // pausing: waiting for the headphones to let go
uint32_t lastAttempt = 0;

// Set by the stack's callbacks (its task), acted on in btTick().
std::atomic<bool> evConnected{false}, evDisconnected{false}, evSrcReady{false}, evStarted{false},
  evStartFailed{false}, evScanDone{false};
std::atomic<bool> scanning{false};
uint8_t connectingTo[6] = {};
String connectingName;

// Headphone buttons (AVRCP: the player is the target, the headphones the
// controller). Presses queue here from the stack's task; btTick() hands
// them to the key handler. (The play state can't be reported back: this
// Bluedroid's target allows only the volume notification.)
constexpr int KEY_QUEUE = 8;
uint8_t keyQueue[KEY_QUEUE];
std::atomic<uint8_t> keyHead{0}, keyTail{0};
void (*keyHandler)(BtKey) = nullptr;
std::atomic<bool> evAvrcConnected{false};

portMUX_TYPE foundLock = portMUX_INITIALIZER_UNLOCKED;
BtDevice found[BT_MAX_FOUND];
int foundCount = 0;

String addrText(const uint8_t *a) {
  char s[18];
  snprintf(s, sizeof(s), "%02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
  return s;
}

void loadSettings() {
  Preferences p;
  if (!p.begin("bt", true)) return;
  enabled = p.getBool("on", false);
  hasPeer = p.getBytes("peer", peer, 6) == 6;
  peerName = p.getString("name", "");
  p.end();
}

void savePeer() {
  Preferences p;
  if (!p.begin("bt", false)) return;
  if (hasPeer) {
    p.putBytes("peer", peer, 6);
    p.putString("name", peerName);
  } else {
    p.remove("peer");
    p.remove("name");
  }
  p.end();
}

// ---------------------------------------------------------------- callbacks (Bluedroid's task)
int32_t onData(uint8_t *buf, int32_t len) {
  return audioBtRead(buf, len);
}

void onA2d(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *p) {
  switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
      if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        memcpy(connectingTo, p->conn_stat.remote_bda, 6);
        evConnected = true;
      } else if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        evDisconnected = true;
      }
      break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
      if (p->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
        if (p->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) evSrcReady = true;
        else evStartFailed = true;
      } else if (p->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_START) {
        if (p->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) evStarted = true;
        else evStartFailed = true;
      }
      break;
    case ESP_A2D_AUDIO_STATE_EVT:
      if (p->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) evStarted = true;
      break;
    default:
      break;
  }
}

void onAvrcCt(esp_avrc_ct_cb_event_t, esp_avrc_ct_cb_param_t *) {}  // needed for the profile; unused

// The keys the player takes. Once the target is up: it starts in the
// stack's own time.
std::atomic<int8_t> avrcKeysSet{-1};  // -1 not yet, 0 failed, 1 done; logged in avrcTick()
void setAvrcKeys() {
  esp_avrc_psth_bit_mask_t keys = {};
  for (esp_avrc_pt_cmd_t k : {ESP_AVRC_PT_CMD_PLAY, ESP_AVRC_PT_CMD_PAUSE, ESP_AVRC_PT_CMD_STOP,
                              ESP_AVRC_PT_CMD_FORWARD, ESP_AVRC_PT_CMD_BACKWARD}) {
    esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &keys, k);
  }
  avrcKeysSet = esp_avrc_tg_set_psth_cmd_filter(ESP_AVRC_PSTH_FILTER_SUPPORTED_CMD, &keys) == ESP_OK;
}

void onAvrcTg(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *p) {
  switch (event) {
    case ESP_AVRC_TG_PROF_STATE_EVT:
      if (p->avrc_tg_init_stat.state == ESP_AVRC_INIT_SUCCESS) setAvrcKeys();
      break;
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
      if (p->conn_stat.connected) evAvrcConnected = true;
      break;
    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT: {
      if (p->psth_cmd.key_state != ESP_AVRC_PT_CMD_STATE_PRESSED) break;
      const uint8_t head = keyHead;
      if (static_cast<uint8_t>(head - keyTail) >= KEY_QUEUE) break;  // full: drop
      keyQueue[head % KEY_QUEUE] = p->psth_cmd.key_code;
      keyHead = head + 1;
      break;
    }
    default:
      break;
  }
}

// The headphones' keys to the player.
void avrcTick() {
  if (evAvrcConnected.exchange(false)) Serial.println("[bt] remote control connected");
  const int8_t keysSet = avrcKeysSet.exchange(-1);
  if (keysSet == 0) Serial.println("[bt] remote control: couldn't set its keys");
  else if (keysSet == 1) Serial.println("[bt] remote control ready");
  while (keyTail != keyHead) {
    const uint8_t code = keyQueue[keyTail % KEY_QUEUE];
    keyTail = keyTail + 1;
    BtKey key;
    switch (code) {
      // Play and pause both toggle. The headphones can't be told the play
      // state (and the stream runs on, silent, while paused), so what they
      // send follows their own guess; a press means "the other one" from
      // what the player is doing.
      case ESP_AVRC_PT_CMD_PLAY:
      case ESP_AVRC_PT_CMD_PAUSE: key = BT_KEY_PLAY_PAUSE; break;
      case ESP_AVRC_PT_CMD_STOP: key = BT_KEY_STOP; break;
      case ESP_AVRC_PT_CMD_FORWARD: key = BT_KEY_NEXT; break;
      case ESP_AVRC_PT_CMD_BACKWARD: key = BT_KEY_PREV; break;
      default:
        Serial.printf("[bt] key 0x%02x ignored\n", code);
        continue;
    }
    static const char *const names[] = {"play/pause", "stop", "next", "previous"};
    Serial.printf("[bt] key: %s\n", names[key]);
    if (keyHandler) keyHandler(key);
  }
}

// A found device's name: from its extended inquiry response.
bool eirName(uint8_t *eir, char *out, size_t size) {
  if (!eir) return false;
  uint8_t len = 0;
  uint8_t *n = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
  if (!n) n = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
  if (!n || !len) return false;
  len = min<size_t>(len, size - 1);
  memcpy(out, n, len);
  out[len] = 0;
  return true;
}

void onGap(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *p) {
  switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
      uint32_t cod = 0;
      int8_t rssi = -127;
      char name[32] = "";
      bool named = false;
      for (int i = 0; i < p->disc_res.num_prop; i++) {
        esp_bt_gap_dev_prop_t &prop = p->disc_res.prop[i];
        if (prop.type == ESP_BT_GAP_DEV_PROP_COD) cod = *static_cast<uint32_t *>(prop.val);
        else if (prop.type == ESP_BT_GAP_DEV_PROP_RSSI) rssi = *static_cast<int8_t *>(prop.val);
        else if (prop.type == ESP_BT_GAP_DEV_PROP_BDNAME && prop.len) {
          const int n = min<int>(prop.len, sizeof(name) - 1);
          memcpy(name, prop.val, n);
          name[n] = 0;
          named = true;
        } else if (prop.type == ESP_BT_GAP_DEV_PROP_EIR && !named) {
          named = eirName(static_cast<uint8_t *>(prop.val), name, sizeof(name));
        }
      }
      // Audio devices only: headphones, speakers (major class audio/video,
      // or the "rendering" service).
      if (cod && esp_bt_gap_get_cod_major_dev(cod) != ESP_BT_COD_MAJOR_DEV_AV &&
          !(esp_bt_gap_get_cod_srvc(cod) & ESP_BT_COD_SRVC_RENDERING)) {
        break;
      }
      portENTER_CRITICAL(&foundLock);
      int at = -1;
      for (int i = 0; i < foundCount; i++) {
        if (!memcmp(found[i].addr, p->disc_res.bda, 6)) at = i;
      }
      if (at < 0 && foundCount < BT_MAX_FOUND) {
        at = foundCount++;
        memcpy(found[at].addr, p->disc_res.bda, 6);
        found[at].name[0] = 0;
      }
      if (at >= 0) {
        if (named) strlcpy(found[at].name, name, sizeof(found[at].name));
        found[at].rssi = rssi;
      }
      portEXIT_CRITICAL(&foundLock);
      break;
    }
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
      if (p->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
        scanning = false;
        evScanDone = true;
      }
      break;
    case ESP_BT_GAP_PIN_REQ_EVT: {  // legacy pairing: headphones use 0000
      esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
      esp_bt_gap_pin_reply(p->pin_req.bda, true, 4, pin);
      break;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:  // simple pairing, no display to compare numbers on
      esp_bt_gap_ssp_confirm_reply(p->cfm_req.bda, true);
      break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
      Serial.printf("[bt] pairing with %s: %s\n", reinterpret_cast<const char *>(p->auth_cmpl.device_name),
                    p->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS ? "done" : "failed");
      break;
    default:
      break;
  }
}

bool startStack() {
  const uint32_t t0 = millis();
  const uint32_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  cfg.mode = ESP_BT_MODE_CLASSIC_BT;  // BLE's memory went at boot
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE &&
      esp_bt_controller_init(&cfg) != ESP_OK) {
    Serial.println("[bt] controller init failed (its memory was released at boot?)");
    return false;
  }
  if (esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT) != ESP_OK) {
    Serial.println("[bt] controller enable failed");
    return false;
  }
  // Bluedroid allocates with plain malloc: its tables (tens of KB) go to
  // PSRAM while this threshold is low (it's 4 KB otherwise).
  heap_caps_malloc_extmem_enable(64);
  const bool hostUp = esp_bluedroid_init() == ESP_OK && esp_bluedroid_enable() == ESP_OK;
  heap_caps_malloc_extmem_enable(4096);
  if (!hostUp) {
    Serial.println("[bt] Bluedroid failed to start");
    return false;
  }
  esp_bt_gap_register_callback(onGap);
  esp_bt_gap_set_device_name(BT_DEVICE_NAME);
  esp_bt_sp_param_t param = ESP_BT_SP_IOCAP_MODE;
  esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
  esp_bt_gap_set_security_param(param, &iocap, sizeof(iocap));
  esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
  esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_FIXED, 4, pin);
  // Remote control before A2DP (the profiles' order the stack expects).
  esp_avrc_ct_register_callback(onAvrcCt);
  esp_avrc_tg_register_callback(onAvrcTg);
  if (esp_avrc_ct_init() != ESP_OK || esp_avrc_tg_init() != ESP_OK) {
    Serial.println("[bt] remote control (AVRCP) failed to start");
  }  // its keys are set when it's up (setAvrcKeys)
  esp_a2d_register_callback(onA2d);
  esp_a2d_source_register_data_callback(onData);
  if (esp_a2d_source_init() != ESP_OK) {
    Serial.println("[bt] A2DP source failed to start");
    return false;
  }
  esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
  stackUp = true;
  Serial.printf("[bt] up in %lu ms, %u KB of internal RAM (%u KB left)\n", millis() - t0,
                (before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024,
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
  return true;
}

void stopStack() {
  if (!stackUp) return;
  audioSetBluetooth(false);
  esp_a2d_source_deinit();
  esp_avrc_tg_deinit();
  esp_avrc_ct_deinit();
  esp_bluedroid_disable();
  esp_bluedroid_deinit();
  esp_bt_controller_disable();
  esp_bt_controller_deinit();  // its allocations back too; its reserved block stays for a restart
  stackUp = false;
  state = BT_OFF;
}

void connectTo(const uint8_t *addr, const String &name) {
  if (!stackUp) return;
  if (scanning) esp_bt_gap_cancel_discovery();
  memcpy(connectingTo, addr, 6);
  connectingName = name;
  lastAttempt = millis();
  state = BT_CONNECTING;
  Serial.printf("[bt] connecting to %s (%s)\n", name.c_str(), addrText(addr).c_str());
  if (esp_a2d_source_connect(const_cast<uint8_t *>(addr)) != ESP_OK) state = BT_IDLE;
}

}  // namespace

// The setting as saved (NVS), readable before setup().
bool btOnAtBoot() {
  static int8_t on = -1;
  if (on < 0) {
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open("bt", NVS_READONLY, &h) == ESP_OK) {
      nvs_get_u8(h, "on", &v);
      nvs_close(h);
    }
    on = v;
  }
  return on;
}

// Read by the Arduino core before setup(): "in use", so it releases
// nothing; btBegin() does, all of it when Bluetooth is off. (The core
// releases only the controller's block, and after that the host stack's
// .bss and .data can't be released any more.)
extern "C" bool btClassicInUse(void) { return true; }
extern "C" bool bleInUse(void) { return true; }

void btBegin() {
  loadSettings();
  if (!enabled) {
    // The controller's and the host stack's memory back to the heap;
    // Bluetooth then needs a restart to come on.
    const uint32_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    const esp_err_t err = esp_bt_mem_release(ESP_BT_MODE_BTDM);
    Serial.printf("[bt] off: %u KB of memory released%s\n", (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) - before) / 1024,
                  err == ESP_OK ? "" : " (failed)");
    return;
  }
  esp_bt_controller_mem_release(ESP_BT_MODE_BLE);  // Classic only: BLE's controller block back
  memKept = btOnAtBoot();
  if (!memKept || !startStack()) {
    state = BT_RESTART;
    return;
  }
  state = BT_IDLE;
  if (hasPeer) connectTo(peer, peerName);
}

// Shuts the stack down for a download, or brings it back after one.
static void pauseTick() {
  if (wantResume.exchange(false) && paused) {
    paused = false;
    if (enabled && startStack()) {
      state = BT_IDLE;
      lastAttempt = 0;  // reconnect right away
      Serial.println("[bt] back after the download");
    }
  }
  if (!wantPause || paused) return;
  if (!stackUp) {  // off: nothing to give back
    wantPause = false;
    paused = true;
    return;
  }
  if (state == BT_STREAMING && audioState() == PLAYING) {  // music in the headphones: downloads wait
    wantPause = false;
    pauseRefused = true;
    return;
  }
  const BtState st = btState();
  if ((st == BT_CONNECTED || st == BT_STREAMING || st == BT_CONNECTING) && millis() - disconnectAskedAt < 3000) {
    return;  // waiting for the disconnect
  }
  if ((st == BT_CONNECTED || st == BT_STREAMING) && !disconnectAskedAt) {
    disconnectAskedAt = millis() | 1;
    esp_a2d_source_disconnect(peer);
    return;
  }
  disconnectAskedAt = 0;
  if (scanning) esp_bt_gap_cancel_discovery();
  const uint32_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  stopStack();
  state = BT_PAUSED;
  wantPause = false;
  paused = true;
  Serial.printf("[bt] off for a download: %u KB of internal RAM back (%u KB free)\n",
                (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) - before) / 1024,
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
}

void btTick() {
  pauseTick();
  if (!stackUp) return;
  avrcTick();
  if (evConnected.exchange(false)) {
    state = BT_CONNECTED;
    memcpy(peer, connectingTo, 6);
    if (connectingName.length()) peerName = connectingName;
    else if (!memcmp(connectingTo, peer, 6) && peerName.isEmpty()) peerName = addrText(peer);
    hasPeer = true;
    autoConnect = true;
    savePeer();
    Serial.printf("[bt] connected to %s\n", peerName.c_str());
    esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
  }
  if (evSrcReady.exchange(false)) esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
  if (evStarted.exchange(false) && state != BT_STREAMING) {
    if (audioSetBluetooth(true)) {
      state = BT_STREAMING;
      Serial.printf("[bt] streaming to %s, internal RAM %u KB free\n", peerName.c_str(),
                    heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    }
  }
  if (evStartFailed.exchange(false)) Serial.println("[bt] the headphones didn't accept the stream");
  if (evDisconnected.exchange(false)) {
    const bool wasStreaming = state == BT_STREAMING;
    const bool wasConnecting = state == BT_CONNECTING;
    state = BT_IDLE;
    audioSetBluetooth(false);
    if (wasStreaming && audioState() == PLAYING) audioPause();  // like a phone: don't jump to the speaker
    Serial.printf("[bt] %s\n", wasConnecting ? "couldn't connect" : "disconnected");
  }
  if (evScanDone.exchange(false)) Serial.printf("[bt] scan done: %d audio devices\n", foundCount);
  // The remembered device, now and then, while it isn't there.
  if (state == BT_IDLE && hasPeer && autoConnect && !scanning && !wantPause &&
      millis() - lastAttempt > BT_RECONNECT_MS) {
    connectTo(peer, peerName);
  }
}

bool btEnabled() { return enabled; }
void btSetKeyHandler(void (*fn)(BtKey)) { keyHandler = fn; }

void btSetEnabled(bool on) {
  if (on == enabled) return;
  enabled = on;
  Preferences p;
  if (p.begin("bt", false)) {
    p.putBool("on", on);
    p.end();
  }
  if (!on) {
    stopStack();
    paused = false;
  } else if (!stackUp && memKept && !paused) {
    if (startStack()) {  // off and on again since a restart: its block is still ours
      state = BT_IDLE;
      lastAttempt = 0;
    }
  } else if (!stackUp && !paused) {
    state = BT_RESTART;  // the controller's memory went at boot
  }
}

bool btPauseForDownload() {
  if (!enabled || !memKept) return true;  // nothing of Bluetooth's to free
  if (paused) return true;
  pauseRefused = false;
  wantPause = true;
  const uint32_t t0 = millis();
  while (millis() - t0 < 6000) {
    if (paused) return true;
    if (pauseRefused) return false;
    delay(20);
  }
  wantPause = false;
  return paused;
}

void btDownloadDone() {
  if (paused && enabled && memKept) wantResume = true;
  else paused = false;
}

bool btPausedForDownload() { return paused && enabled && memKept; }

bool btHeadphonesConnected() {
  const BtState st = btState();
  return st == BT_STREAMING || st == BT_CONNECTED;
}

void btWaitForHeadphones(uint32_t ms) {
  const uint32_t t0 = millis();
  bool tried = false;
  while (millis() - t0 < ms) {
    btTick();
    const BtState st = btState();
    if (st == BT_STREAMING || !hasPeer || !autoConnect || !enabled) return;
    if (st == BT_CONNECTING || st == BT_CONNECTED) tried = true;
    else if (st == BT_IDLE && tried) return;  // not there: the speaker it is
    delay(20);
  }
}

BtState btState() { return static_cast<BtState>(state.load()); }
String btPeerName() { return hasPeer ? peerName : String(""); }
bool btHasPeer() { return hasPeer; }

void btScan() {
  if (!stackUp || scanning) return;
  if (state == BT_CONNECTING) return;  // paging and inquiry don't mix well
  portENTER_CRITICAL(&foundLock);
  foundCount = 0;
  portEXIT_CRITICAL(&foundLock);
  scanning = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, BT_SCAN_UNITS, 0) == ESP_OK;
  Serial.printf("[bt] scan %s\n", scanning ? "started" : "failed");
}

bool btScanning() { return scanning; }
int btFoundCount() { return foundCount; }
const BtDevice *btFound(int i) { return i >= 0 && i < foundCount ? &found[i] : nullptr; }

void btPair(int i) {
  const BtDevice *d = btFound(i);
  if (!d) return;
  if (state == BT_CONNECTED || state == BT_STREAMING) {
    if (!memcmp(d->addr, peer, 6)) return;
    esp_a2d_source_disconnect(peer);  // one at a time
  }
  autoConnect = true;
  connectTo(d->addr, d->name[0] ? String(d->name) : addrText(d->addr));
}

void btConnect() {
  if (paused) {  // during a download: after it (Ui stops it first)
    autoConnect = true;
    return;
  }
  if (!hasPeer || state == BT_CONNECTED || state == BT_STREAMING || state == BT_CONNECTING) return;
  autoConnect = true;
  connectTo(peer, peerName);
}

void btDisconnect() {
  autoConnect = false;
  if (stackUp && (state == BT_CONNECTED || state == BT_STREAMING || state == BT_CONNECTING)) {
    esp_a2d_source_disconnect(peer);
  }
}

void btForget() {
  if (!hasPeer) return;
  btDisconnect();
  if (stackUp) esp_bt_gap_remove_bond_device(peer);
  hasPeer = false;
  peerName = "";
  savePeer();
}

String btStatusLine() {
  static const char *const names[] = {"off", "on after a restart", "idle", "connecting", "connected", "streaming",
                                      "off for a download"};
  String s = String("[bt] ") + names[btState()] + ", device " + (hasPeer ? peerName + " " + addrText(peer) : String("none")) +
             ", underruns " + audioBtUnderruns() + ", internal RAM " + heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024 + " KB";
  for (int i = 0; i < foundCount; i++) {
    s += "\n[bt]   " + String(i) + ": " + (found[i].name[0] ? found[i].name : "(no name)") + " " + addrText(found[i].addr) +
         " " + found[i].rssi + " dBm";
  }
  return s;
}
