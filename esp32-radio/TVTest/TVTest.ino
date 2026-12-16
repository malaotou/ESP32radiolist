#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <vector>
#include "src/Audio.h"
#include "tv_stations.h"

// ESP32-S3 Xiaozhi board pinout
#define I2S_BCLK  15
#define I2S_LRCK  16
#define I2S_DOUT  7
#define LED_PIN   48
#define BTN_WAKE  0
#define BTN_VOLUP 40
#define BTN_VOLDW 39

Audio audio;
WebServer server(80);
Preferences prefs;

int currentChannel = -1;
String enabledMask;
std::vector<int> activeList;
bool playing = true;
uint8_t volume = 6;
unsigned long lastButton = 0;

void audioInfo(Audio::msg_t m) {
  if (m.msg != nullptr && m.msg[0] != '\0') {
    Serial.print("[audio] ");
    Serial.println(m.msg);
  }
}

void playChannel(int idx) {
  if (idx < 0 || idx >= TV_COUNT) return;
  if (enabledMask.length() == TV_COUNT && enabledMask[idx] != '1') return;
  currentChannel = idx;
  playing = true;
  digitalWrite(LED_PIN, HIGH);
  Serial.printf("Channel %d: %s\n", idx, TV_NAMES[idx]);
  Serial.printf("URL: %s\n", TV_URLS[idx]);
  audio.connecttohost(TV_URLS[idx]);
}

static void rebuildActive() {
  activeList.clear();
  for (int i = 0; i < TV_COUNT; i++) {
    if (i < (int)enabledMask.length() && enabledMask[i] == '1') activeList.push_back(i);
  }
}

static void loadEnabled() {
  enabledMask = prefs.getString("enabled", "");
  if (enabledMask.length() != TV_COUNT) {
    enabledMask = "";
    for (int i = 0; i < TV_COUNT; i++) enabledMask += '1';
    prefs.putString("enabled", enabledMask);
  }
  rebuildActive();
}

static void saveEnabled() {
  String mask = "";
  for (int i = 0; i < TV_COUNT; i++) {
    mask += server.hasArg("e" + String(i)) ? '1' : '0';
  }
  if (mask.indexOf('1') < 0) {  // 不允许全部禁用
    mask = "";
    for (int i = 0; i < TV_COUNT; i++) mask += '1';
  }
  prefs.putString("enabled", mask);
  enabledMask = mask;
  rebuildActive();
  Serial.printf("Enabled channels saved: %d\n", (int)activeList.size());
  if (activeList.size() > 0) {
    bool currentOK = false;
    for (int idx : activeList) if (idx == currentChannel) currentOK = true;
    playChannel(currentOK ? currentChannel : activeList[0]);
  }
}

void handleRoot() {
  if (server.hasArg("save")) saveEnabled();
  if (server.hasArg("i")) playChannel(server.arg("i").toInt());

  String html = "<!doctype html><html><head><meta charset='utf-8'>";
  html += "<meta name='viewport' content='width=device-width'>";
  html += "<title>TV audio channels</title>";
  html += "<style>body{font-family:sans-serif;max-width:720px;margin:auto;padding:10px}"
          ".row{display:flex;align-items:center;border-bottom:1px solid #ddd;padding:4px}"
          ".row a{flex:1;padding:2px;text-decoration:none;color:#222}"
          ".row.off a{color:#999;text-decoration:line-through}"
          "a.cur{background:#ffe08a;font-weight:bold}"
          "button{padding:8px 14px;font-size:16px}.bar{margin:12px 0}"
          "</style></head><body>";
  html += "<h2>TV audio channels (" + String(activeList.size()) + "/" + String(TV_COUNT) + " enabled)</h2>";
  html += "<form method='get' action='/'>";
  html += "<div class='bar'><button type='submit' name='save' value='1'>Save enabled list</button></div>";
  for (int i = 0; i < TV_COUNT; i++) {
    bool on = (i < (int)enabledMask.length() && enabledMask[i] == '1');
    html += "<div class='row";
    if (!on) html += " off";
    html += "'>";
    html += "<input type='checkbox' name='e" + String(i) + "' value='1'";
    if (on) html += " checked";
    html += ">";
    html += "<a href='/?i=" + String(i) + "'";
    if (i == currentChannel) html += " class='cur'";
    html += ">" + String(i) + ". " + String(TV_NAMES[i]) + "</a></div>";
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

  Audio::audio_info_callback = audioInfo;
  audio.setPinout(I2S_BCLK, I2S_LRCK, I2S_DOUT);
  audio.setVolumeSteps(21);
  audio.setVolume(volume);

  server.on("/", handleRoot);
  server.begin();
  loadEnabled();
  if (activeList.size() > 0) playChannel(activeList[0]);
}

void loop() {
  audio.loop();
  handleButtons();
  server.handleClient();
}
