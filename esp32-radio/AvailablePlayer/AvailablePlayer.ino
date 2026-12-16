#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <vector>
#include "src/Audio.h"
#include "available_stations.h"

// ESP32-S3 Xiaozhi board pinout
#define I2S_BCLK  15
#define I2S_LRCK  16
#define I2S_DOUT  7
#define LED_PIN   48
#define BTN_WAKE  0
#define BTN_VOLUP 40
#define BTN_VOLDW 39

// AvailableList.m3u8 is the single source of truth. It is embedded at build
// time, and refreshed from Gitee on every boot when the network allows it.
static const char *LIST_URL =
  "https://gitee.com/malaotou/m3u8/raw/master/AvailableList.m3u8";

Audio audio;
WebServer server(80);
Preferences prefs;

std::vector<String> stationNames, stationUrls, stationGroups;
std::vector<int> activeList;
String enabledMask;
String enabledSig;
int currentChannel = -1;
bool playing = true;
uint8_t volume = 6;
unsigned long lastButton = 0;
bool refreshedAtBoot = false;

void playChannel(int idx);  // forward declaration (used by saveEnabled)

void audioInfo(Audio::msg_t m) {
  if (m.msg != nullptr && m.msg[0] != '\0') {
    Serial.print("[audio] ");
    Serial.println(m.msg);
  }
}

static String trimStr(const String &s) {
  int a = 0, b = (int)s.length() - 1;
  while (a <= b && isspace((unsigned char)s[a])) a++;
  while (b >= a && isspace((unsigned char)s[b])) b--;
  return s.substring(a, b + 1);
}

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
  while (start < text.length()) {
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

// Runs on every boot. Failure is non-fatal: the embedded list stays in use.
static void refreshListFromGitee() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  // Gitee raw answers with a 302 to raw.giteeusercontent.com. Follow it
  // manually so the TLS client is re-opened for the new host; automatic
  // redirect handling reuses the old connection and gets a 404 here.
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
  if (savedSig != enabledSig || enabledMask.length() != stationUrls.size()) {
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

void playChannel(int idx) {
  if (idx < 0 || idx >= (int)stationUrls.size()) return;
  if (enabledMask.length() == stationUrls.size() && enabledMask[idx] != '1') return;
  currentChannel = idx;
  playing = true;
  digitalWrite(LED_PIN, HIGH);
  Serial.printf("Channel %d [%s]: %s\n", idx,
                (idx < (int)stationGroups.size() ? stationGroups[idx].c_str() : ""),
                stationNames[idx].c_str());
  Serial.printf("URL: %s\n", stationUrls[idx].c_str());
  audio.connecttohost(stationUrls[idx].c_str());
}

void handleRoot() {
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
  html += "<h2>Available channels (" + String(activeList.size()) + "/" +
          String(stationUrls.size()) + " enabled)</h2>";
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
  html += "</form></body></html>";
  server.send(200, "text/html; charset=utf-8", html);
}

void handleButtons() {
  unsigned long now = millis();
  static unsigned long wakeStart = 0;
  bool wake = digitalRead(BTN_WAKE) == LOW;
  bool up = digitalRead(BTN_VOLUP) == LOW;
  bool down = digitalRead(BTN_VOLDW) == LOW;

  if (wake) {
    if (wakeStart == 0) wakeStart = now;
    if (now - wakeStart >= 3000) {
      wakeStart = 0;
      lastButton = now;
      if (activeList.size() > 0) {
        int pos = 0;
        for (size_t k = 0; k < activeList.size(); k++) {
          if (activeList[k] == currentChannel) pos = (int)k;
        }
        playChannel(activeList[(pos + 1) % activeList.size()]);
      }
      return;
    }
  } else {
    wakeStart = 0;
  }

  if (now - lastButton < 250) return;
  if (wake) {
    lastButton = now;
    playing = !playing;
    audio.pauseResume();
    digitalWrite(LED_PIN, playing ? HIGH : LOW);
    Serial.println(playing ? "PLAY" : "PAUSE");
  } else if (up) {
    lastButton = now;
    if (volume < 21) volume++;
    audio.setVolume(volume);
    prefs.putUChar("vol", volume);
    Serial.printf("Volume %u\n", volume);
  } else if (down) {
    lastButton = now;
    if (volume > 0) volume--;
    audio.setVolume(volume);
    prefs.putUChar("vol", volume);
    Serial.printf("Volume %u\n", volume);
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  pinMode(BTN_WAKE, INPUT_PULLUP);
  pinMode(BTN_VOLUP, INPUT_PULLUP);
  pinMode(BTN_VOLDW, INPUT_PULLUP);

  prefs.begin("radio", false);
  volume = prefs.getUChar("vol", 6);
  if (volume > 21) volume = 6;

  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  if (ssid.length() == 0) {
    WiFi.mode(WIFI_AP);
    WiFi.softAP("RadioSetup");
    Serial.println("AP: RadioSetup -> http://192.168.4.1");
  } else {
    WiFi.mode(WIFI_STA);
    WiFi.begin(ssid.c_str(), pass.c_str());
    Serial.print("Connecting to ");
    Serial.println(ssid);
    int tries = 0;
    while (WiFi.status() != WL_CONNECTED && tries++ < 40) {
      delay(500);
      Serial.print(".");
    }
    Serial.println();
    Serial.print("IP: ");
    Serial.println(WiFi.localIP());
  }
  WiFi.setSleep(false);

  embedList();
  if (WiFi.status() == WL_CONNECTED) refreshListFromGitee();
  loadEnabled();

  Audio::audio_info_callback = audioInfo;
  audio.setPinout(I2S_BCLK, I2S_LRCK, I2S_DOUT);
  audio.setVolumeSteps(21);
  audio.setVolume(volume);

  server.on("/", handleRoot);
  server.begin();
  if (activeList.size() > 0) playChannel(activeList[0]);
}

void loop() {
  audio.loop();
  handleButtons();
  server.handleClient();
}
