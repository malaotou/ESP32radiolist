#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <vector>
#include "src/Audio.h"
#include "stations.h"

// 原理图确认的引脚
// 功放 U2 (MAX98357A): DIN=GPIO7, BCLK=GPIO15, LRC=GPIO16
// GAIN 由板载电阻固定，SD 接 3V3 常开，不能通过 GPIO 调硬件增益
// 按键: SW4 唤醒=GPIO0, SW2 加=GPIO40, SW1 减=GPIO39, SW3=RST
// LED=GPIO48
#define I2S_BCLK  15
#define I2S_LRCK  16
#define I2S_DOUT  7
#define LED_PIN   48
#define BTN_WAKE  0
#define BTN_VOLUP 40
#define BTN_VOLDW 39

// 节目表（Gitee 上的 m3u 频道列表，不是单个流）
static const char *PLAYLIST_URL =
  "https://gitee.com/czwok/m3u8/raw/master/%E5%B9%BF%E6%92%AD%E7%94%B5%E5%8F%B02023.m3u8";
static const char *FALLBACK_URL = "https://ls.qingting.fm/live/2227017.m3u8";

Audio audio;
WebServer server(80);
Preferences prefs;

std::vector<String> stationNames;
std::vector<String> stationUrls;
int currentChannel = -1;

bool playing = true;
uint8_t volume = 6;
unsigned long lastButton = 0;
String wifiSSID, wifiPass;
unsigned long lastReconnect = 0;
bool wasConnected = true;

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

// 优先用编译进固件的节目表（源自 Gitee 的 m3u），上电即可用，不依赖网络
void loadEmbeddedPlaylist() {
  stationNames.clear();
  stationUrls.clear();
  for (int i = 0; i < STATION_COUNT; i++) {
    stationNames.push_back(String(STATION_NAMES[i]));
    stationUrls.push_back(String(STATION_URLS[i]));
  }
  Serial.printf("Embedded playlist: %d stations\n", (int)stationNames.size());
}

// 在线刷新节目表（失败时保留已加载的内置表）
void loadPlaylist() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  http.setConnectTimeout(10000);
  http.setTimeout(20000);
  if (!http.begin(client, PLAYLIST_URL)) {
    Serial.println("Playlist begin failed");
    return;
  }
  int code = http.GET();
  if (code != 200) {
    Serial.printf("Playlist HTTP %d (%s)\n", code, http.errorToString(code).c_str());
    http.end();
    return;
  }
  String body = http.getString();
  http.end();

  std::vector<String> names, urls;
  String name;
  int start = 0;
  while (start < body.length()) {
    int end = body.indexOf('\n', start);
    if (end < 0) end = body.length();
    String line = trimStr(body.substring(start, end));
    start = end + 1;
    if (line.startsWith("#EXTINF")) {
      int comma = line.lastIndexOf(',');
      name = trimStr(line.substring(comma + 1));
    } else if (line.length() > 0 && line[0] != '#' && name.length() > 0 &&
               (line.startsWith("http://") || line.startsWith("https://"))) {
      names.push_back(name);
      urls.push_back(line);
      name = "";
    }
  }
  if (names.size() == 0) {
    Serial.println("Playlist parse empty, keeping current list");
    return;
  }
  stationNames = names;
  stationUrls = urls;
  currentChannel = -1;
  Serial.printf("Playlist refreshed: %d stations\n", (int)stationNames.size());
}

void playChannel(int idx) {
  if (idx < 0 || idx >= (int)stationUrls.size()) return;
  currentChannel = idx;
  prefs.putInt("ch", idx);
  playing = true;
  digitalWrite(LED_PIN, HIGH);
  Serial.printf("Channel %d: %s\n", idx, stationNames[idx].c_str());
  audio.connecttohost(stationUrls[idx].c_str());
}

void handleWiFiSetup() {
  String html = "<!doctype html><html><head><meta charset='utf-8'>";
  html += "<title>Radio WiFi setup</title></head><body>";
  html += "<h2>Minimal radio - WiFi setup</h2>";
  html += "<form action='/save' method='post'>";
  html += "WiFi SSID:<br><input name='ssid'><br><br>";
  html += "WiFi password:<br><input type='password' name='pass'><br><br>";
  html += "<input type='submit' value='Save and reboot'>";
  html += "</form></body></html>";
  server.send(200, "text/html; charset=utf-8", html);
}

void handleChannelList() {
  if (server.hasArg("refresh")) {
    loadPlaylist();
  }
  if (server.hasArg("i")) {
    playChannel(server.arg("i").toInt());
  }

  const int perPage = 25;
  int pages = max(1, ((int)stationNames.size() + perPage - 1) / perPage);
  int page = server.hasArg("p") ? server.arg("p").toInt() : 0;
  if (page < 0) page = 0;
  if (page >= pages) page = pages - 1;

  String html = "<!doctype html><html><head><meta charset='utf-8'>";
  html += "<meta name='viewport' content='width=device-width'>";
  html += "<title>Radio channels</title>";
  html += "<style>body{font-family:sans-serif;max-width:720px;margin:auto;padding:10px}"
          "a{display:block;padding:6px;text-decoration:none;border-bottom:1px solid #ddd;color:#222}"
          "a.cur{background:#ffe08a;font-weight:bold}.nav{margin:14px 0}</style></head><body>";
  html += "<h2>Radio channels (" + String(stationNames.size()) + ")</h2>";
  html += "<div class='nav'><a href='/?refresh=1'>&#x21bb; Refresh list</a></div>";

  for (int i = page * perPage; i < min((int)stationNames.size(), (page + 1) * perPage); i++) {
    html += "<a href='/?i=" + String(i) + "&p=" + String(page) + "'";
    if (i == currentChannel) html += " class='cur'";
    html += ">" + String(i) + ". " + stationNames[i] + "</a>";
  }

  html += "<div class='nav'>";
  if (page > 0) html += "<a href='/?p=" + String(page - 1) + "'>&#x2190; Prev</a>";
  html += "<span> Page " + String(page + 1) + "/" + String(pages) + " </span>";
  if (page < pages - 1) html += "<a href='/?p=" + String(page + 1) + "'>Next &#x2192;</a>";
  html += "</div></body></html>";
  server.send(200, "text/html; charset=utf-8", html);
}

void handleRoot() {
  if (WiFi.getMode() == WIFI_AP) handleWiFiSetup();
  else handleChannelList();
}

void handleSave() {
  prefs.putString("ssid", server.arg("ssid"));
  prefs.putString("pass", server.arg("pass"));
  server.send(200, "text/html; charset=utf-8", "<h2>Saved. Rebooting...</h2>");
  delay(500);
  ESP.restart();
}

void setupButtons() {
  pinMode(BTN_WAKE, INPUT_PULLUP);
  pinMode(BTN_VOLUP, INPUT_PULLUP);
  pinMode(BTN_VOLDW, INPUT_PULLUP);
}

void handleButtons() {
  unsigned long now = millis();
  static unsigned long bothStart = 0, wakeStart = 0;
  bool wake = digitalRead(BTN_WAKE) == LOW;
  bool up = digitalRead(BTN_VOLUP) == LOW;
  bool down = digitalRead(BTN_VOLDW) == LOW;

  // 同时按住「唤醒」+「减」3 秒：清除 WiFi 配置，重启进入配网模式
  if (wake && down) {
    if (bothStart == 0) bothStart = now;
    if (now - bothStart >= 3000) {
      Serial.println("WiFi config erased -> AP mode");
      prefs.remove("ssid");
      prefs.remove("pass");
      ESP.restart();
    }
    lastButton = now;
    return;
  }
  bothStart = 0;

  // 长按「唤醒」3 秒：切到下一台
  if (wake) {
    if (wakeStart == 0) wakeStart = now;
    if (now - wakeStart >= 3000 && stationNames.size() > 0) {
      wakeStart = 0;
      lastButton = now;
      playChannel((currentChannel + 1) % (int)stationNames.size());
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
  setupButtons();

  prefs.begin("radio", false);
  volume = prefs.getUChar("vol", 6);
  if (volume > 21) volume = 6;

  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  wifiSSID = ssid;
  wifiPass = pass;

  server.on("/", handleRoot);
  server.on("/save", HTTP_POST, handleSave);

  if (ssid.length() == 0) {
    WiFi.mode(WIFI_AP);
    WiFi.softAP("RadioSetup");
    server.begin();
    Serial.println("AP started: RadioSetup -> http://192.168.4.1");
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());
  Serial.print("Connecting to ");
  Serial.println(ssid);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries++ < 40) {
    delay(500);
    Serial.print(".");
    if (tries % 2 == 0) digitalWrite(LED_PIN, !digitalRead(LED_PIN));
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("\nWiFi failed, clearing config");
    prefs.clear();
    ESP.restart();
    return;
  }

  // 关闭 WiFi 睡眠，减少网络音频断续
  WiFi.setSleep(false);
  digitalWrite(LED_PIN, HIGH);
  Serial.println();
  Serial.print("IP: ");
  Serial.println(WiFi.localIP());

  Audio::audio_info_callback = audioInfo;
  audio.setPinout(I2S_BCLK, I2S_LRCK, I2S_DOUT);
  audio.setVolumeSteps(21);
  audio.setVolume(volume);

  server.begin();
  Serial.print("Channel list: http://");
  Serial.println(WiFi.localIP());

  loadEmbeddedPlaylist();
  if (stationNames.size() > 0) {
    int saved = prefs.getInt("ch", 0);
    if (saved < 0 || saved >= (int)stationNames.size()) saved = 0;
    playChannel(saved);
  } else {
    Serial.println("Playlist unavailable, using fallback stream");
    audio.connecttohost(FALLBACK_URL);
  }
}

void loop() {
  audio.loop();
  handleButtons();
  server.handleClient();

  if (WiFi.getMode() == WIFI_AP) return;

  if (WiFi.status() != WL_CONNECTED) {
    digitalWrite(LED_PIN, LOW);
    wasConnected = false;
    if (wifiSSID.length() && millis() - lastReconnect > 5000) {
      lastReconnect = millis();
      Serial.println("WiFi lost, reconnecting...");
      WiFi.begin(wifiSSID.c_str(), wifiPass.c_str());
    }
  } else if (!wasConnected) {
    wasConnected = true;
    digitalWrite(LED_PIN, playing ? HIGH : LOW);
    Serial.print("WiFi back, IP: ");
    Serial.println(WiFi.localIP());
    if (currentChannel >= 0 && currentChannel < (int)stationUrls.size()) {
      audio.connecttohost(stationUrls[currentChannel].c_str());
    }
  }
}
