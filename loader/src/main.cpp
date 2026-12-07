#include <Arduino.h>
#include <ESP8266HTTPUpdateServer.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <TFT_eSPI.h>

TFT_eSPI tft = TFT_eSPI();
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;

void setup() {
  pinMode(5, OUTPUT);
  digitalWrite(5, LOW);  // Backlight ON (active LOW)

  tft.init();
  tft.setRotation(0);
  tft.invertDisplay(true);
  tft.fillScreen(0x0000);

  // Header
  tft.fillRect(0, 0, 240, 38, 0x08C5);
  tft.fillRect(0, 38, 240, 2, 0x055F);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(0x055F, 0x08C5);
  tft.drawString("SPACEX LOADER", 120, 19, 4);

  // Instructions
  tft.setTextColor(0x2668, 0x0000);
  tft.drawString("KROK 1 OK!", 120, 68, 4);

  tft.setTextColor(0xFFFF, 0x0000);
  tft.drawString("1. Polacz z Wi-Fi:", 120, 108, 2);
  tft.setTextColor(0x055F, 0x0000);
  tft.drawString("SpaceX-Loader", 120, 130, 4);

  tft.setTextColor(0xFFFF, 0x0000);
  tft.drawString("2. Otworz w przegladarce:", 120, 166, 2);
  tft.setTextColor(0xFD20, 0x0000);
  tft.drawString("http://192.168.4.1", 120, 188, 2);

  tft.setTextColor(0x9CD3, 0x0000);
  tft.drawString("i wgraj docelowy .bin", 120, 214, 2);

  WiFi.mode(WIFI_AP);
  WiFi.softAP("SpaceX-Loader");

  server.on("/", HTTP_GET, []() {
    server.send(
        200, "text/html",
        "<!DOCTYPE html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>SpaceX Loader</title></head>"
        "<body style='font-family:sans-serif;background:#0b0e14;color:#fff;padding:24px;text-align:center'>"
        "<h2>SpaceX-Loader (Krok 2/2)</h2>"
        "<p>Kliknij ponizej, aby wgrac docelowy plik <b>spacex-smalltv-ultra.bin</b>:</p>"
        "<p><a href='/update' style='display:inline-block;padding:12px 20px;background:#0284c7;"
        "color:#fff;text-decoration:none;border-radius:8px;font-weight:bold'>Przejdz do /update</a></p>"
        "</body></html>");
  });

  httpUpdater.setup(&server, "/update");
  server.begin();
}

void loop() {
  server.handleClient();
}
