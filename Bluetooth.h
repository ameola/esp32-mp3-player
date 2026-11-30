#pragma once
// Bluetooth headphones: the player as an A2DP source (Bluedroid, Classic
// BT). While a stream runs the music goes there instead of the speaker
// (AudioPlayer's Bluetooth ring). One device is remembered and reconnected
// to; others are found with a scan and paired from Settings > Bluetooth.
//
// Memory: the controller's RAM (~36 KB) is only kept at boot when
// Bluetooth is on (btClassicInUse(), read from NVS before setup), so
// turning it on takes a restart when it was off at boot; otherwise off and
// on work at once (off gives the memory back on the next restart).
#include <Arduino.h>

enum BtState : uint8_t {
  BT_OFF,         // setting off (or the stack wouldn't start)
  BT_RESTART,     // turned on: takes effect after a restart
  BT_IDLE,        // on, not connected
  BT_CONNECTING,
  BT_CONNECTED,   // connected, the stream starting
  BT_STREAMING,   // music goes to the headphones
  BT_PAUSED,      // shut down while a download uses WiFi (its memory); back after
};

// Headphone buttons (AVRCP passthrough). Volume stays in the headphones.
enum BtKey : uint8_t { BT_KEY_PLAY_PAUSE, BT_KEY_STOP, BT_KEY_NEXT, BT_KEY_PREV };

struct BtDevice {
  uint8_t addr[6];
  char name[32];
  int8_t rssi;
};

bool btOnAtBoot();            // the saved setting (usable before btBegin)
void btBegin();               // in setup(), after audioInit()
void btTick();                // from loop()
bool btEnabled();             // the setting
void btSetKeyHandler(void (*fn)(BtKey));  // called from btTick() (the loop)
void btSetEnabled(bool on);   // saved; on after an off boot needs a restart (BT_RESTART)
BtState btState();
String btPeerName();          // the remembered device, "" for none
bool btHasPeer();

void btScan();                // ~10 s; results in btFound()
bool btScanning();
int btFoundCount();
const BtDevice *btFound(int i);
void btPair(int i);           // connect to a found device (pairs on the way)
void btConnect();             // the remembered device
void btDisconnect();          // and don't reconnect until asked
void btForget();              // unpair the remembered device
String btStatusLine();        // Serial "btstat"

// Downloads (ArtFetch, from its task): WiFi and HTTPS need the stack's
// memory, so it's shut down for a pass (headphones disconnected) and
// started again after (and reconnected). Not while music plays in the
// headphones: then false, and the download waits.
bool btPauseForDownload();      // blocks up to ~6 s
void btDownloadDone();          // after WiFi is off again
bool btPausedForDownload();
bool btHeadphonesConnected();
// Before playing (UI): with the stack paused, the caller stops the download
// (which brings it back), then this waits for the headphones (up to ms),
// so the song doesn't start on the speaker.
void btWaitForHeadphones(uint32_t ms);
