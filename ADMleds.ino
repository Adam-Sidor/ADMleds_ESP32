#include <WiFi.h>
#include <Update.h>
#include <esp_mac.h>
#include <ESPAsyncWebServer.h>
#include <WebSocketsServer.h>
#include <FastLED.h>

#include "GlobalConfig.h"
#include "webConfig.h"
#include "lightEffects.h"
#include "PIR.h"
#include "webSocketHandler.h"
#include "httpRequestHandler.h" 

uint16_t NUM_LEDS = 108;       // default LED count, overridden per board below (max MAX_LEDS)
#define DATA_PIN 18            //set pin where data pin is connected
#define PIR_PIN 23             //set pin where PIR sensor is connected

// WIFI_SSID, WIFI_PASSWORD and OTA_PASSWORD are set in webConfig.h
// (not in the repo, see webConfig.example.h)

// Per-board settings, matched by MAC: static IP and LED count.
// Unknown boards use DHCP and the default NUM_LEDS.
struct BoardEntry {
  const char* mac;
  IPAddress ip;
  uint16_t numLeds;
};
const BoardEntry BOARDS[] = {
  { "84:CC:A8:5C:2F:D8", IPAddress(10, 0, 4, 9), 108 },   // was 10.0.1.20
  { "10:52:1C:67:63:5C", IPAddress(10, 0, 4, 10), 119 },  // was 10.0.1.21
};
const IPAddress NET_GATEWAY(10, 0, 4, 1);
const IPAddress NET_MASK(255, 255, 255, 0);

DeviceConfig cfg;
AsyncWebServer server(80);
WebSocketsServer webSocket = WebSocketsServer(81);
CRGB leds[MAX_LEDS];
PIR pir(PIR_PIN);
unsigned long rebootAt = 0;  // set after a successful firmware update
bool otaWritten = false;     // a complete image was written by /update
volatile bool otaInProgress = false;
volatile unsigned long otaLastChunk = 0;  // millis() of the last received chunk

void setupWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // no modem sleep: faster answers to HA polling
  WiFi.setAutoReconnect(true);

  // WiFi.macAddress() is all zeros until the STA interface has started,
  // so read the station MAC straight from eFuse
  uint8_t m[6];
  esp_read_mac(m, ESP_MAC_WIFI_STA);
  char mac[18];
  snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  Serial.println("MAC: " + String(mac));
  for (const BoardEntry& e : BOARDS) {
    if (strcasecmp(mac, e.mac) == 0) {
      WiFi.config(e.ip, NET_GATEWAY, NET_MASK, NET_GATEWAY);
      NUM_LEDS = min<uint16_t>(e.numLeds, MAX_LEDS);
      Serial.println("Static IP: " + e.ip.toString() + ", LEDs: " + String(NUM_LEDS));
      break;
    }
  }

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);  // works with a hidden SSID too
  // Wait a while, but do not block forever: LEDs and PIR work without Wi-Fi
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println(WiFi.isConnected() ? "\nConnected: " + WiFi.localIP().toString()
                                    : "\nNo Wi-Fi yet, retrying in background");
}

// Firmware update over HTTP: POST the .bin to /update (user "admin", OTA_PASSWORD).
// Pushed from the client, so it works through a firewall that only lets LAN -> IoT.
//   curl -u admin:<OTA_PASSWORD> -F firmware=@build/ADMleds.ino.bin http://<ip>/update
void registerOtaHandler() {
  server.on("/update", HTTP_POST,
    [](AsyncWebServerRequest* request) {
      if (!request->authenticate("admin", OTA_PASSWORD)) return request->requestAuthentication();
      bool ok = otaWritten;  // stays false if no file was sent or the update failed
      AsyncWebServerResponse* response =
        request->beginResponse(ok ? 200 : 500, "text/plain", ok ? "OK, rebooting" : "Update failed");
      response->addHeader("Connection", "close");
      request->send(response);
      if (ok) rebootAt = millis() + 1000;
    },
    [](AsyncWebServerRequest* request, const String& filename, size_t index, uint8_t* data, size_t len, bool final) {
      if (!request->authenticate("admin", OTA_PASSWORD)) return;
      if (index == 0) {
        otaLastChunk = millis();  // set before the flag so loop() sees a fresh time
        otaInProgress = true;  // loop() stops driving the strip, see there
        Serial.println("OTA start: " + filename);
        if (!Update.begin(UPDATE_SIZE_UNKNOWN)) Update.printError(Serial);
      }
      otaLastChunk = millis();
      if (!Update.hasError() && Update.write(data, len) != len) Update.printError(Serial);
      if (final) {
        if (Update.end(true)) {
          otaWritten = true;
          Serial.printf("OTA done: %u bytes\n", index + len);
        } else {
          Update.printError(Serial);
          otaInProgress = false;  // failed: go back to normal LED output
        }
      }
    });
}

void setup() {
  Serial.begin(115200);
  Serial.println("ADMleds build " __DATE__ " " __TIME__);
  cfg.load();

  setupWiFi();

  FastLED.addLeds<NEOPIXEL, DATA_PIN>(leds, NUM_LEDS);
  pir.setEnable(cfg.pirEnabled);
  pir.setDelay(cfg.pirDelay);

  webSocket.begin();
  webSocket.onEvent(onWebSocketEvent);

  registerHttpHandlers();
  registerOtaHandler();

  server.begin();
}

void loop() {
  if (otaInProgress) {
    // Flash writes stall the RMT output and the strip shows random colours.
    // Hold the last frame instead of sending new ones until the reboot.
    if (rebootAt && (long)(millis() - rebootAt) >= 0) ESP.restart();
    if (!rebootAt && millis() - otaLastChunk > 15000) {  // upload stalled or dropped
      Update.abort();
      otaInProgress = false;
      Serial.println("OTA aborted: no data for 15 s");
    }
    delay(10);
    return;
  }

  if (cfg.ledStatus) {
    if (cfg.isNightModeOn)
      FastLED.setBrightness(cfg.nightModeBrighness);
    else
      FastLED.setBrightness(cfg.brightness);

    if (cfg.warning) {
      cfg.warning = catchWarning(3, 250);
    } else {
      switch (cfg.ledMode) {
        case 0: rainbowARGB(50); break;
        case 1: rainbowRGB(10); break;
        case 2: setColor(); break;
        case 3: thunder(250); break;
        case 4: gradient(100); break;
        case 5: webSocket.loop(); break;
        default: FastLED.clear();
      }
    }
  } else if (pir.isTriggered()) {
    pir.start();
  } else {
    FastLED.setBrightness(0);
  }

  FastLED.show();
  pir.update();

  if (rebootAt && (long)(millis() - rebootAt) >= 0) ESP.restart();
}