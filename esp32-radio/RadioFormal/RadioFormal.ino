// RadioFormal - pure radio firmware for the ESP32-S3 "Xiaozhi" board.
//
// Reuses the proven AvailablePlayer radio logic:
//   * ESP32-audioI2S 3.4.6 (patched, bundled in src/) for HLS/AAC/TS playback
//   * embedded 286-channel validated list (available_stations.h)
//   * 128x32 SSD1306 OLED showing the station name (auto scroll if too long)
//   * NVS memory: last channel resumes after reboot / power loss, volume kept
//   * web page at http://<ip>/ : enable/disable channels, click to play
//
// Controls (this version):
//   * EC11 rotary encoder  A=GPIO17  B=GPIO18  push=GPIO0
//       - rotate: previous / next enabled channel (in volume mode: volume +-5)
//       - short press: stop playback and enter VOLUME MODE (big 0-100 number +
//         progress bar on the OLED); press again to leave and resume playing
//       - long press (2.5s): Wi-Fi setup AP "RadioSetup"
//   * External volume buttons: VOL+ = GPIO40, VOL- = GPIO39   (active low)
//
// The Gitee list refresh is kept but OFF by default: on this board the Gitee
// raw redirect did not work reliably, the embedded list is the source of truth.
// Enable with  #define ENABLE_LIST_REFRESH 1  if wanted later.

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#define U8G2_USE_LARGE_FONTS
#include <U8g2lib.h>
#include <vector>
#include "src/Audio.h"
#include "available_stations.h"

// ---------------------------------------------------------------- pin map ----
// ESP32-S3 Xiaozhi board (bread-compact-wifi)
#define I2S_BCLK  15
#define I2S_LRCK  16
#define I2S_DOUT  7
#define LED_PIN   48

#define ENC_A_PIN 17   // EC11 A phase
#define ENC_B_PIN 18   // EC11 B phase
#define ENC_BTN   0    // EC11 push (also the boot button)
#define BTN_VOLUP 40   // external volume +
#define BTN_VOLDW 39   // external volume -

// OLED header from the schematic: SDA=GPIO41, SCL=GPIO42, VCC=3V3, GND=GND
#define OLED_SDA  41
#define OLED_SCL  42

// Optional Gitee refresh on boot (off: it did not work reliably on this board).
#ifndef ENABLE_LIST_REFRESH
#define ENABLE_LIST_REFRESH 0
#endif
static const char *LIST_URL =
  "https://gitee.com/malaotou/m3u8/raw/master/AvailableList.m3u8";

// Wi-Fi credentials live in NVS (prefs namespace "radio": ssid / pass) and are
// shared with the earlier radio firmware, so an already-configured board
// connects without any setup. A blank SSID starts the AP portal "RadioSetup"
// where the web page lets you save credentials.
#define WIFI_PORTAL_SSID "RadioSetup"

Audio audio;
WebServer server(80);
Preferences prefs;

std::vector<String> stationNames, stationUrls, stationGroups;
std::vector<int> activeList;
String enabledMask;
String enabledSig;
int currentChannel = -1;
bool playing = true;
bool wifiOnline = false;   // true once station Wi-Fi is connected (audio only then)
bool apMode = false;       // true while in AP setup mode (RadioSetup)
bool volMode = false;      // true while the knob adjusts volume (playback paused)
uint8_t volume = 50;
bool refreshedAtBoot = false;

// On-screen status / error messages:
//   alertMsg - persistent state shown instead of the station name (AP mode, WiFi lost)
//   tempMsg  - transient message (connect timeout, stream error, knob peek in AP mode)
String alertMsg;
String tempMsg;
unsigned long tempUntil = 0;
bool streamReady = false;        // audio library reported "stream ready"
unsigned long connectAt = 0;     // when the current connecttohost() was issued

// ------------------------------------------------------------------- OLED ----
U8G2 *oled = nullptr;
int oledHeight = 32;
static U8G2_SSD1306_128X64_NONAME_F_HW_I2C panelSSD1306_64(
    U8G2_R0, U8X8_PIN_NONE, OLED_SCL, OLED_SDA);
static U8G2_SH1106_128X64_NONAME_F_HW_I2C panelSH1106_64(
    U8G2_R0, U8X8_PIN_NONE, OLED_SCL, OLED_SDA);
static U8G2_SSD1306_128X32_UNIVISION_F_HW_I2C panelSSD1306_32(
    U8G2_R0, U8X8_PIN_NONE, OLED_SCL, OLED_SDA);
unsigned long lastDraw = 0;
int scrollOffset = 0;
int nameWidth = 0;

void playChannel(int idx);
void drawDisplay();
void startWifiPortal();
void handlePortalSave();

// ------------------------------------------------------------- small utils ---
static String trimStr(const String &s) {
  int a = 0, b = (int)s.length() - 1;
  while (a <= b && isspace((unsigned char)s[a])) a++;
  while (b >= a && isspace((unsigned char)s[b])) b--;
  return s.substring(a, b + 1);
}

static uint8_t utf8Len(uint8_t c) {
  if (c < 0x80) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  return 4;
}

// ------------------------------------------------------ status / error text --
// Persistent alert (shown instead of the station name until cleared).
static void setAlert(const String &m) {
  alertMsg = m;
  scrollOffset = 0;
  lastDraw = millis();
  if (tempMsg.length() == 0) drawDisplay();
}

static void clearAlert() {
  if (alertMsg.length() == 0) return;
  alertMsg = "";
  scrollOffset = 0;
  lastDraw = millis();
  if (tempMsg.length() == 0) drawDisplay();
}

// Transient message shown for ms milliseconds, then the alert/station returns.
static void showTemp(const String &m, unsigned long ms) {
  tempMsg = m;
  tempUntil = millis() + ms;
  scrollOffset = 0;
  lastDraw = millis();
  drawDisplay();
}

static void clearTemp() {
  if (tempMsg.length() == 0) return;
  tempMsg = "";
  scrollOffset = 0;
  lastDraw = millis();
  drawDisplay();
}

void audioInfo(Audio::msg_t m) {
  if (m.msg == nullptr || m.msg[0] == '\0') return;
  Serial.print("[audio] ");
  Serial.println(m.msg);
  String s(m.msg);
  if (s.indexOf("stream ready") >= 0) {
    streamReady = true;
    if (tempMsg.length() > 0) clearTemp();
  } else if (s.indexOf("Stream lost") >= 0 ||
             s.indexOf("Network error") >= 0 ||
             s.indexOf("host has disconnected") >= 0) {
    streamReady = false;
    connectAt = millis();
    showTemp("网络中断,重连中", 5000);
  } else if (s.indexOf("syncword not found") >= 0) {
    showTemp("解码失败", 4000);
  }
}

// ---------------------------------------------------------------- display ----
static void initDisplay() {
  Wire.begin(OLED_SDA, OLED_SCL);
  // 0=SSD1306 128x64, 1=SH1106 128x64, 2=SSD1306 128x32 (this board)
  int panel = prefs.getInt("oledPanelV2", 2);
  bool ok = false;
  if (panel == 0) ok = panelSSD1306_64.begin();
  else if (panel == 1) ok = panelSH1106_64.begin();
  else ok = panelSSD1306_32.begin();

  if (!ok) {  // fall back to trying the other panels
    if (panelSSD1306_32.begin()) { panel = 2; ok = true; }
    else if (panelSSD1306_64.begin()) { panel = 0; ok = true; }
    else if (panelSH1106_64.begin()) { panel = 1; ok = true; }
  }
  if (!ok) {
    Serial.println("OLED: not detected on GPIO41/42");
    return;
  }
  if (panel == 1) { oled = &panelSH1106_64; oledHeight = 64; }
  else if (panel == 2) { oled = &panelSSD1306_32; oledHeight = 32; }
  else { oled = &panelSSD1306_64; oledHeight = 64; }
  Serial.printf("OLED detected: panel=%d height=%d\n", panel, oledHeight);
  oled->clearBuffer();
  oled->sendBuffer();
  drawDisplay();
}

// Volume screen: huge 0-100 number (logisoso digits) + progress bar below.
// Digit metrics were verified from the U8g2 font data: logisoso26_tn digits are
// 26 px tall and sit on baseline y=26 (rows 0..25); logisoso50_tn digits are
// 50 px tall and sit on baseline y=50 (rows 0..49).
static void drawVolumeScreen() {
  if (oled == nullptr) return;
  nameWidth = 0;
  char buf[8];
  snprintf(buf, sizeof(buf), "%u", (unsigned)volume);
  if (oledHeight >= 64) {
    oled->setFont(u8g2_font_logisoso50_tn);
    int w = oled->getUTF8Width(buf);
    oled->drawUTF8((128 - w) / 2, 50, buf);
    oled->drawFrame(0, 56, 128, 8);                 // rows 56..63
    int fill = (int)volume * 126 / 100;
    if (fill > 0) oled->drawBox(1, 57, fill, 6);    // inner rows 57..62
  } else {
    oled->setFont(u8g2_font_logisoso26_tn);
    int w = oled->getUTF8Width(buf);
    oled->drawUTF8((128 - w) / 2, 26, buf);
    oled->drawFrame(0, 28, 128, 4);                 // rows 28..31
    int fill = (int)volume * 126 / 100;
    if (fill > 0) oled->drawBox(1, 29, fill, 2);    // inner rows 29..30
  }
  oled->sendBuffer();
}

void drawDisplay() {
  if (oled == nullptr) return;
  oled->clearBuffer();
  if (volMode) {
    drawVolumeScreen();
    return;
  }
  String name;
  if (tempMsg.length() > 0) name = tempMsg;
  else if (alertMsg.length() > 0) name = alertMsg;
  else if (currentChannel >= 0 && currentChannel < (int)stationNames.size())
    name = stationNames[currentChannel];
  else name = "No station";

  if (oledHeight >= 64) {
    // 128x64: two lines, big ASCII + GB2312 fallback for Chinese glyphs.
    int x = 0, lineY = 42;
    for (int i = 0; i < (int)name.length();) {
      uint8_t len = utf8Len((uint8_t)name[i]);
      String ch = name.substring(i, i + len);
      oled->setFont(len == 1 ? u8g2_font_gb24st_t_1 : u8g2_font_wqy16_t_gb2312);
      int w = oled->getUTF8Width(ch.c_str());
      if (x + w > 128 && x > 0) { x = 0; lineY -= 26; }
      oled->drawUTF8(x, lineY, ch.c_str());
      x += w;
      i += len;
    }
  } else {
    // 128x32: one line; scroll horizontally if the name is too long.
    nameWidth = 0;
    for (int i = 0; i < (int)name.length();) {
      uint8_t len = utf8Len((uint8_t)name[i]);
      String ch = name.substring(i, i + len);
      oled->setFont(u8g2_font_wqy16_t_gb2312);
      nameWidth += oled->getUTF8Width(ch.c_str());
      i += len;
    }
    int x0 = nameWidth <= 128 ? (128 - nameWidth) / 2 : -scrollOffset;
    int x = x0;
    for (int i = 0; i < (int)name.length();) {
      uint8_t len = utf8Len((uint8_t)name[i]);
      String ch = name.substring(i, i + len);
      oled->setFont(u8g2_font_wqy16_t_gb2312);
      int w = oled->getUTF8Width(ch.c_str());
      if (x >= -w && x < 128) oled->drawUTF8(x, 27, ch.c_str());
      if (nameWidth > 128 && x + w >= 128) {
        if (x - nameWidth - 8 >= -w && x - nameWidth - 8 < 128)
          oled->drawUTF8(x - nameWidth - 8, 27, ch.c_str());
      }
      x += w;
      i += len;
    }
  }
  oled->sendBuffer();
}

// ------------------------------------------------------------- channel list --
static String listSignature() {
  uint32_t h = 2166136261u;
  for (const String &u : stationUrls) {
    for (unsigned int i = 0; i < u.length(); i++) {
      h ^= (uint8_t)u[i];
      h *= 16777619u;
    }
    h ^= 0xFF;
    h *= 16777619u;
  }
  char buf[16];
  snprintf(buf, sizeof(buf), "%08x", (unsigned int)h);
  return String(buf);
}

static void embedList() {
  stationNames.clear(); stationUrls.clear(); stationGroups.clear();
  for (int i = 0; i < AVAILABLE_COUNT; i++) {
    stationNames.push_back(String(AVAILABLE_NAMES[i]));
    stationUrls.push_back(String(AVAILABLE_URLS[i]));
    stationGroups.push_back(String(AVAILABLE_GROUPS[i]));
  }
  Serial.printf("Embedded AvailableList: %d channels\n", AVAILABLE_COUNT);
}

static void parseListText(const String &text) {
  std::vector<String> names, urls, groups;
  String name, group;
  int start = 0;
  while (start < (int)text.length()) {
    int end = text.indexOf('\n', start);
    if (end < 0) end = text.length();
    String line = trimStr(text.substring(start, end));
    start = end + 1;
    if (line.startsWith("#EXTGRP:")) {
      group = trimStr(line.substring(8));
    } else if (line.startsWith("#EXTINF")) {
      int comma = line.lastIndexOf(',');
      name = trimStr(line.substring(comma + 1));
    } else if (line.startsWith("http://") || line.startsWith("https://")) {
      if (name.length() > 0) {
        names.push_back(name); urls.push_back(line); groups.push_back(group);
        name = "";
      }
    }
  }
  if (names.size() == 0) return;
  stationNames = names; stationUrls = urls; stationGroups = groups;
  Serial.printf("Fetched AvailableList: %d channels\n", (int)stationNames.size());
}

#if ENABLE_LIST_REFRESH
// Optional: refresh the list from Gitee on boot. Failure is non-fatal on
// purpose: the embedded list stays in use (this is how it behaves today).
static void refreshListFromGitee() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
  http.setReuse(false);
  http.setUserAgent("Mozilla/5.0");
  static const char *headerKeys[] = {"Location"};
  http.collectHeaders(headerKeys, 1);
  http.setConnectTimeout(8000);
  http.setTimeout(12000);
  if (!http.begin(client, LIST_URL)) {
    Serial.println("Boot list check: begin failed, using embedded list");
    return;
  }
  int code = http.GET();
  if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
    String location = http.header("Location");
    http.end();
    Serial.printf("Boot list check: redirect %d -> %s\n", code,
                  location.substring(0, 70).c_str());
    if (location.length() == 0 || !http.begin(client, location)) {
      Serial.println("Boot list check: redirect failed, using embedded list");
      return;
    }
    code = http.GET();
  }
  if (code != 200) {
    Serial.printf("Boot list check: HTTP %d, using embedded list\n", code);
    http.end();
    return;
  }
  String body = http.getString();
  http.end();
  parseListText(body);
  refreshedAtBoot = true;
}
#endif

static void rebuildActive() {
  activeList.clear();
  for (int i = 0; i < (int)stationUrls.size(); i++) {
    if (i < (int)enabledMask.length() && enabledMask[i] == '1') activeList.push_back(i);
  }
}

static void loadEnabled() {
  enabledSig = listSignature();
  String savedSig = prefs.getString("listSig", "");
  enabledMask = prefs.getString("enabled", "");
  if (savedSig != enabledSig || (int)enabledMask.length() != (int)stationUrls.size()) {
    enabledMask = "";
    for (size_t i = 0; i < stationUrls.size(); i++) enabledMask += '1';
    prefs.putString("listSig", enabledSig);
    prefs.putString("enabled", enabledMask);
  }
  rebuildActive();
}

static void saveEnabled() {
  String mask = "";
  for (size_t i = 0; i < stationUrls.size(); i++) {
    mask += server.hasArg("e" + String(i)) ? '1' : '0';
  }
  if (mask.indexOf('1') < 0) {  // never allow an empty playlist
    mask = "";
    for (size_t i = 0; i < stationUrls.size(); i++) mask += '1';
  }
  prefs.putString("enabled", mask);
  prefs.putString("listSig", enabledSig);
  enabledMask = mask;
  rebuildActive();
  Serial.printf("Enabled channels saved: %d\n", (int)activeList.size());
  if (activeList.size() > 0) {
    bool currentOK = false;
    for (int idx : activeList) if (idx == currentChannel) currentOK = true;
    playChannel(currentOK ? currentChannel : activeList[0]);
  }
}

// ------------------------------------------------------------- playback ------
void playChannel(int idx) {
  if (idx < 0 || idx >= (int)stationUrls.size()) return;
  if ((int)enabledMask.length() == (int)stationUrls.size() && enabledMask[idx] != '1') return;
  volMode = false;                      // any channel start leaves volume mode
  currentChannel = idx;
  prefs.putInt("curCh", idx);           // resume after reboot / power loss
  prefs.putString("curChSig", enabledSig);
  playing = true;
  digitalWrite(LED_PIN, HIGH);
  Serial.printf("Channel %d [%s]: %s\n", idx,
                (idx < (int)stationGroups.size() ? stationGroups[idx].c_str() : ""),
                stationNames[idx].c_str());
  Serial.printf("URL: %s\n", stationUrls[idx].c_str());
  streamReady = false;
  connectAt = millis();
  // In AP setup mode there is no internet: do not call connecttohost(), it
  // blocks for many seconds on DNS/TCP failures and would freeze the knob.
  if (wifiOnline) {
    clearTemp();
    audio.connecttohost(stationUrls[idx].c_str());
  } else {
    // AP mode: show the station name briefly, then return to the AP hint.
    showTemp(stationNames[idx], 2500);
  }
  drawDisplay();
}

// Step through the enabled channels, wrapping around.
static void stepChannel(int dir) {
  if (activeList.size() == 0) return;
  int pos = 0;
  for (size_t k = 0; k < activeList.size(); k++) {
    if (activeList[k] == currentChannel) { pos = (int)k; break; }
  }
  pos = (pos + dir + (int)activeList.size()) % (int)activeList.size();
  Serial.printf("ENC turn %d -> pos %d\n", dir, pos);
  playChannel(activeList[pos]);
}

// Shared volume setter: encoder in volume mode and the two volume buttons.
static void applyVolume(int v) {
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  if ((uint8_t)v == volume) return;
  volume = (uint8_t)v;
  audio.setVolume(volume);
  prefs.putUChar("vol", volume);
  Serial.printf("Volume %u\n", volume);
  if (volMode) drawDisplay();                        // big number + bar refresh
  else showTemp("音量 " + String((int)volume), 1200); // brief feedback while playing
}

// EC11 short press: stop playback and switch the knob to volume adjustment.
static void enterVolumeMode() {
  volMode = true;
  if (playing && wifiOnline) audio.pauseResume();   // pause the stream output
  playing = false;
  digitalWrite(LED_PIN, LOW);
  tempMsg = "";
  scrollOffset = 0;
  lastDraw = millis();
  Serial.printf("VOLUME MODE (vol %u)\n", volume);
  drawDisplay();
}

// EC11 short press again: leave volume mode and resume playing the station.
static void exitVolumeMode() {
  volMode = false;
  scrollOffset = 0;
  lastDraw = millis();
  Serial.printf("EXIT VOLUME MODE (vol %u)\n", volume);
  if (wifiOnline && currentChannel >= 0) {
    // Fresh connect instead of pauseResume(): a paused live stream may be
    // stale after a while, a clean connecttohost() always resumes reliably.
    playChannel(currentChannel);
  } else {
    playing = true;
    digitalWrite(LED_PIN, HIGH);
    drawDisplay();
  }
}

// ------------------------------------------------------------- web page ------
void handleRoot() {
  // No Wi-Fi connection: this is the AP setup mode, show the setup page.
  if (WiFi.getMode() == WIFI_AP || WiFi.status() != WL_CONNECTED) {
    handlePortalSave();
    return;
  }
  if (server.hasArg("panel")) {
    prefs.putInt("oledPanelV2", server.arg("panel").toInt());
    server.send(200, "text/html; charset=utf-8", "<h2>OLED panel saved, rebooting...</h2>");
    delay(500);
    ESP.restart();
    return;
  }
  if (server.hasArg("save")) saveEnabled();
  if (server.hasArg("i")) playChannel(server.arg("i").toInt());

  String html = "<!doctype html><html><head><meta charset='utf-8'>";
  html += "<meta name='viewport' content='width=device-width'>";
  html += "<title>Available channels</title>";
  html += "<style>body{font-family:sans-serif;max-width:760px;margin:auto;padding:10px}"
          ".row{display:flex;align-items:center;border-bottom:1px solid #ddd;padding:3px}"
          ".row a{flex:1;padding:2px;text-decoration:none;color:#222}"
          ".row.off a{color:#999;text-decoration:line-through}"
          "a.cur{background:#ffe08a;font-weight:bold}"
          ".grp{background:#eee;padding:5px;margin-top:10px;font-weight:bold}"
          "button{padding:8px 14px;font-size:16px}.bar{margin:12px 0}"
          ".note{color:#666;font-size:13px}</style></head><body>";
  html += "<h2>Available channels (" + String((int)activeList.size()) + "/" +
          String((int)stationUrls.size()) + " enabled) - VOL " + String(volume) + "/100</h2>";
  html += "<div class='note'>Source: " + String(refreshedAtBoot ? "Gitee (boot refresh)" : "embedded list") +
          ". Edit checkboxes then save; disabled channels are skipped.</div>";
  html += "<form method='get' action='/'>";
  html += "<div class='bar'><button type='submit' name='save' value='1'>Save enabled list</button></div>";
  String lastGroup;
  for (int i = 0; i < (int)stationUrls.size(); i++) {
    String group = (i < (int)stationGroups.size()) ? stationGroups[i] : "";
    if (group != lastGroup) {
      html += "<div class='grp'>" + (group.length() ? group : String("Other")) + "</div>";
      lastGroup = group;
    }
    bool on = (i < (int)enabledMask.length() && enabledMask[i] == '1');
    html += "<div class='row";
    if (!on) html += " off";
    html += "'>";
    html += "<input type='checkbox' name='e" + String(i) + "' value='1'";
    if (on) html += " checked";
    html += ">";
    html += "<a href='/?i=" + String(i) + "'";
    if (i == currentChannel) html += " class='cur'";
    html += ">" + String(i) + ". " + stationNames[i] + "</a></div>";
  }
  html += "<div class='bar'><button type='submit' name='save' value='1'>Save enabled list</button></div>";
  html += "</form>";
  html += "<div class='note'><a href='/save'>Wi-Fi settings</a></div>";
  html += "</body></html>";
  server.send(200, "text/html; charset=utf-8", html);
}

// ------------------------------------------------------------ EC11 encoder ---
// Same scheme as the standalone ec11_test sketch that was verified working on
// this board: both A and B trigger a CHANGE interrupt, the ISR accumulates
// quarter-step counts, and every 4 quarter-steps (DETENT_DIV) = one detent.
// (Polling from loop() missed transitions because audio.loop() can block.)
static const int8_t ENC_TABLE[16] = {
  // state = (A<<1)|B,  index = (prev<<2)|curr
   0, -1,  1,  0,
   1,  0,  0, -1,
  -1,  0,  0,  1,
   0,  1, -1,  0
};
static const int ENC_DETENT_DIV = 4;
static volatile int32_t encQuarter = 0;   // accumulated quarter-steps (ISR)
static volatile uint8_t encPrevState = 0;

static void IRAM_ATTR encoderISR() {
  uint8_t cur = (uint8_t)((digitalRead(ENC_A_PIN) ? 1 : 0) << 1 |
                          (digitalRead(ENC_B_PIN) ? 1 : 0));
  encQuarter += ENC_TABLE[(encPrevState << 2) | cur];
  encPrevState = cur;
}

// returns: +1 (clockwise), -1 (counter-clockwise), 0 (no new detent)
static int8_t encoderReadDetent(int &lastDetent) {
  int detent = (int)(encQuarter / ENC_DETENT_DIV);
  if (detent == lastDetent) return 0;
  int8_t d = (int8_t)((detent > lastDetent) ? 1 : -1);
  lastDetent = detent;
  return d;
}

// ---------------------------------------------------------------- buttons ----
void handleInput() {
  unsigned long now = millis();

  // EC11 rotation: volume in volume mode, otherwise prev / next station
  static int lastDetent = 0;
  int8_t turn = encoderReadDetent(lastDetent);
  if (turn != 0) {
    if (volMode) applyVolume((int)volume + turn * 5);
    else stepChannel(turn);
  }

  // EC11 short press = enter/exit volume mode; long press (2.5s) = wifi portal
  static unsigned long btnDownAt = 0;
  static bool btnWasDown = false;
  static bool btnLongFired = false;
  bool btnDown = digitalRead(ENC_BTN) == LOW;
  if (btnDown && !btnWasDown) {
    btnDownAt = now;
    btnLongFired = false;
  }
  if (btnDown && !btnLongFired && now - btnDownAt >= 2500) {
    btnLongFired = true;
    Serial.println("EC11 long press -> wifi portal");
    startWifiPortal();
  }
  if (!btnDown && btnWasDown && !btnLongFired && now - btnDownAt > 40) {
    if (volMode) exitVolumeMode();
    else enterVolumeMode();
  }
  btnWasDown = btnDown;

  // volume buttons (active low): act on press-edge only, one step per press.
  // Also require the pin to stay low across a short confirm window, so a
  // floating / bouncing line cannot run the volume to the rails.
  static bool upWas = false, downWas = false;
  static unsigned long lastBtn = 0;
  bool upNow = digitalRead(BTN_VOLUP) == LOW;
  bool downNow = digitalRead(BTN_VOLDW) == LOW;
  if (upNow && !upWas) {
    if (now - lastBtn > 60) {
      lastBtn = now;
      applyVolume((int)volume + 5);
    }
  }
  if (downNow && !downWas) {
    if (now - lastBtn > 60) {
      lastBtn = now;
      applyVolume((int)volume - 5);
    }
  }
  upWas = upNow;
  downWas = downNow;
}

// ------------------------------------------------------------- wifi portal ---
// Long-press EC11 (or first boot without saved credentials) opens a tiny AP
// where the web page lets you save ssid/pass into NVS, then reboots.
void startWifiPortal() {
  if (audio.isRunning()) audio.stopSong();
  WiFi.mode(WIFI_AP);
  WiFi.softAP(WIFI_PORTAL_SSID);
  apMode = true;
  wifiOnline = false;
  volMode = false;
  playing = false;
  tempMsg = "";
  Serial.printf("AP: %s -> http://%s\n", WIFI_PORTAL_SSID,
                WiFi.softAPIP().toString().c_str());
  setAlert("配网 AP:RadioSetup");
}

void handlePortalSave() {
  // Only reachable in AP setup mode (fresh board / no saved credentials):
  // POST or GET with ssid/pass saves the Wi-Fi settings and reboots.
  if (server.hasArg("ssid")) {
    prefs.putString("ssid", server.arg("ssid"));
    prefs.putString("pass", server.arg("pass"));
    server.send(200, "text/html; charset=utf-8",
                "<h2>Saved, rebooting...</h2>");
    delay(500);
    ESP.restart();
  } else {
    server.send(200, "text/html; charset=utf-8",
                "<!doctype html><meta charset='utf-8' name='viewport' content='width=device-width'>"
                "<h2>Wi-Fi setup</h2><form method='get' action='/save'>"
                "SSID: <input name='ssid'><br>Password: <input name='pass' type='password'><br>"
                "<button type='submit'>Save</button></form>");
  }
}

// ---------------------------------------------------------------- setup ------
void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  pinMode(ENC_A_PIN, INPUT_PULLUP);
  pinMode(ENC_B_PIN, INPUT_PULLUP);
  pinMode(ENC_BTN, INPUT_PULLUP);
  pinMode(BTN_VOLUP, INPUT_PULLUP);
  pinMode(BTN_VOLDW, INPUT_PULLUP);
  encPrevState = (uint8_t)((digitalRead(ENC_A_PIN) ? 1 : 0) << 1 |
                           (digitalRead(ENC_B_PIN) ? 1 : 0));
  attachInterrupt(digitalPinToInterrupt(ENC_A_PIN), encoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(ENC_B_PIN), encoderISR, CHANGE);
  Serial.printf("pins: A17=%d B18=%d BTN0=%d VOL+=%d VOL-=%d (1=released, 0=pressed)\n",
                digitalRead(ENC_A_PIN), digitalRead(ENC_B_PIN), digitalRead(ENC_BTN),
                digitalRead(BTN_VOLUP), digitalRead(BTN_VOLDW));

  prefs.begin("radio", false);
  volume = prefs.getUChar("vol", 50);
  if (prefs.getUChar("volScale", 0) != 100) {  // migrate old 0..21 scale
    volume = (uint8_t)((uint16_t)volume * 100 / 21);
    prefs.putUChar("volScale", 100);
    prefs.putUChar("vol", volume);
  }
  if (volume > 100) volume = 100;

  embedList();
  loadEnabled();

  audio.audio_info_callback = audioInfo;
  audio.setPinout(I2S_BCLK, I2S_LRCK, I2S_DOUT);
  audio.setVolumeSteps(100);
  audio.setVolume(volume);

  server.on("/", handleRoot);

  // Display first, so Wi-Fi status / errors are visible on the OLED.
  initDisplay();

  String ssid = prefs.getString("ssid", "");
  bool connected = false;
  if (ssid.length() > 0) {
    showTemp("连接WiFi:" + ssid, 25000);
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), prefs.getString("pass", "").c_str());
    Serial.print("Connecting to ");
    Serial.println(ssid);
    int tries = 0;
    while (WiFi.status() != WL_CONNECTED && tries++ < 40) {
      delay(500);
      Serial.print(".");
    }
    Serial.println();
    connected = WiFi.status() == WL_CONNECTED;
    Serial.printf("WiFi %s, IP: %s\n", connected ? "connected" : "failed",
                  WiFi.localIP().toString().c_str());
  }
  if (!connected) startWifiPortal();        // AP mode with setup page
  else {
    WiFi.setSleep(false);
    wifiOnline = connected;
    tempMsg = "";                           // clear "连接WiFi" hint, playChannel redraws
  }

#if ENABLE_LIST_REFRESH
  if (connected) refreshListFromGitee();
#endif

  server.on("/save", handlePortalSave);
  server.begin();

  if (activeList.size() > 0) {
    // Resume the station that was playing before reboot / power loss, as long
    // as the list has not changed and that channel is still enabled.
    int saved = prefs.getInt("curCh", -1);
    String savedSig = prefs.getString("curChSig", "");
    bool usable = saved >= 0 && saved < (int)stationUrls.size() &&
                  savedSig == enabledSig && (int)enabledMask.length() == (int)stationUrls.size() &&
                  enabledMask[saved] == '1';
    if (usable) {
      Serial.printf("Resuming saved channel %d\n", saved);
      playChannel(saved);
    } else {
      Serial.println("No usable saved channel; starting first enabled channel");
      playChannel(activeList[0]);
    }
  }
}

// Keep Wi-Fi and the audio stream alive; surface problems on the OLED.
static void maintainNetwork() {
  static unsigned long lastWifiTry = 0;

  if (!apMode) {
    if (WiFi.status() == WL_CONNECTED) {
      if (!wifiOnline) {
        wifiOnline = true;
        Serial.printf("WiFi reconnected, IP: %s\n", WiFi.localIP().toString().c_str());
        clearAlert();
        if (currentChannel >= 0 && currentChannel < (int)stationUrls.size()) {
          streamReady = false;
          connectAt = millis();
          audio.connecttohost(stationUrls[currentChannel].c_str());
        }
      }
    } else {
      if (wifiOnline) {
        wifiOnline = false;
        Serial.println("WiFi lost");
        setAlert("WiFi断开 重连中");
      }
      if (millis() - lastWifiTry > 5000) {
        lastWifiTry = millis();
        WiFi.reconnect();
      }
    }
  }

  // No "stream ready" within 12 s after connecttohost() -> retry and say so.
  if (wifiOnline && playing && !streamReady && currentChannel >= 0 &&
      currentChannel < (int)stationUrls.size() && millis() - connectAt > 12000) {
    connectAt = millis();
    Serial.println("Stream connect timeout, retrying");
    showTemp("连接超时,重试中", 4000);
    audio.connecttohost(stationUrls[currentChannel].c_str());
  }

  // expire a transient message and fall back to alert / station name
  if (tempMsg.length() > 0 && (long)(millis() - tempUntil) >= 0) {
    tempMsg = "";
    scrollOffset = 0;
    lastDraw = millis();
    drawDisplay();
  }
}

// ----------------------------------------------------------------- loop ------
void loop() {
  if (wifiOnline) audio.loop();
  handleInput();
  server.handleClient();
  maintainNetwork();

  // OLED scrolling for long names on the 128x32 panel, slow refresh otherwise
  if (oled != nullptr && oledHeight < 64 && nameWidth > 128 &&
      millis() - lastDraw > 120) {
    scrollOffset = (scrollOffset + 2) % (nameWidth + 8);
    drawDisplay();
    lastDraw = millis();
  } else if (millis() - lastDraw > 2000) {
    lastDraw = millis();
    scrollOffset = 0;
    drawDisplay();
  }
}
