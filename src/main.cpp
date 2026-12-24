#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include <time.h>

TFT_eSPI tft = TFT_eSPI();
WebServer server(80);
Preferences prefs;

const char* ALERT_URL = "http://ubilling.net.ua/aerialalerts/";
const char* REGION_NAME = "Дніпропетровська область";

String wifi_ssid = "";
String wifi_pass = "";
bool ap_mode = false;
bool is_alarm = false;
bool last_alarm_state = false;
unsigned long last_check = 0;

void drawStatus(const char* line1, const char* line2, uint16_t bg, uint16_t fg) {
  tft.fillScreen(bg);
  tft.setTextColor(fg, bg);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(line1, 120, 100, 4);
  tft.drawString(line2, 120, 145, 2);
}

void drawMainScreen() {
  struct tm timeinfo;
  String timeStr = "--:--";
  if (getLocalTime(&timeinfo)) {
    char buf[10];
    strftime(buf, sizeof(buf), "%H:%M", &timeinfo);
    timeStr = String(buf);
  }

  if (is_alarm) {
    tft.fillScreen(TFT_RED);
    tft.setTextColor(TFT_WHITE, TFT_RED);
    tft.setTextDatum(MC_DATUM);
    tft.drawString("ALARM!", 120, 80, 4);
    tft.drawString("DNIPRO", 120, 130, 4);
    tft.drawString(timeStr, 120, 185, 4);
  } else {
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(TFT_GREEN, TFT_BLACK);
    tft.setTextDatum(MC_DATUM);
    tft.drawString("OK", 120, 75, 4);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString("DNIPRO", 120, 125, 4);
    tft.setTextColor(TFT_CYAN, TFT_BLACK);
    tft.drawString(timeStr, 120, 180, 4);
  }
}

void checkAlert() {
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  http.begin(ALERT_URL);
  http.setTimeout(5000);
  int httpCode = http.GET();

  if (httpCode == 200) {
    String payload = http.getString();
    JsonDocument doc;
    DeserializationError error = deserializeJson(doc, payload);
    if (!error) {
      bool alertNow = doc["states"][REGION_NAME]["alertnow"] | false;
      is_alarm = alertNow;
      drawMainScreen();
    }
  }
  http.end();
}

void handleRoot() {
  String html = "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>";
  html += "<title>SmallTV Wi-Fi</title><style>body{font-family:sans-serif;text-align:center;background:#111;color:#fff;padding:20px;}";
  html += "input,select,button{width:90%;max-width:300px;padding:12px;margin:8px;border-radius:8px;border:none;font-size:16px;}";
  html += "button{background:#28a745;color:#fff;font-weight:bold;}</style></head><body>";
  html += "<h2>SmallTV Alerts Wi-Fi</h2><form action='/save' method='POST'>";
  html += "<input name='ssid' placeholder='Wi-Fi Name (SSID)' value='" + wifi_ssid + "' required><br>";
  html += "<input name='pass' type='password' placeholder='Wi-Fi Password'><br>";
  html += "<button type='submit'>Save & Restart</button></form></body></html>";
  server.send(200, "text/html", html);
}

void handleSave() {
  if (server.hasArg("ssid")) {
    prefs.begin("wifi", false);
    prefs.putString("ssid", server.arg("ssid"));
    prefs.putString("pass", server.arg("pass"));
    prefs.end();
    server.send(200, "text/html", "<h2>Saved! Restarting...</h2>");
    delay(1500);
    ESP.restart();
  }
}

void startAPMode() {
  ap_mode = true;
  WiFi.mode(WIFI_AP);
  WiFi.softAP("SmallTV-Alerts");
  server.on("/", handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.begin();
  drawStatus("Wi-Fi Setup", "AP: SmallTV-Alerts", TFT_BLUE, TFT_WHITE);
}

void setup() {
  tft.init();
  tft.setRotation(0);
  pinMode(2, OUTPUT);
  digitalWrite(2, HIGH);

  prefs.begin("wifi", true);
  wifi_ssid = prefs.getString("ssid", "");
  wifi_pass = prefs.getString("pass", "");
  prefs.end();

  if (wifi_ssid == "") {
    startAPMode();
    return;
  }

  drawStatus("Connecting...", wifi_ssid.c_str(), TFT_BLACK, TFT_YELLOW);
  WiFi.mode(WIFI_STA);
  WiFi.begin(wifi_ssid.c_str(), wifi_pass.c_str());

  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 25) {
    delay(500);
    tries++;
  }

  if (WiFi.status() != WL_CONNECTED) {
    startAPMode();
    return;
  }

  configTime(2 * 3600, 0, "pool.ntp.org");
  checkAlert();
}

void loop() {
  if (ap_mode) {
    server.handleClient();
    return;
  }

  if (millis() - last_check > 15000) {
    last_check = millis();
    checkAlert();
  }
}
