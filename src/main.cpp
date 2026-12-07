#include <Arduino.h>
#include <ArduinoJson.h>
#include <EEPROM.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266HTTPUpdateServer.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#include <TFT_eSPI.h>
#include <WiFiClientSecureBearSSL.h>
#include <WiFiManager.h>
#include <ctype.h>
#include <math.h>
#include <pgmspace.h>
#include <time.h>

// Hardware pin for backlight (active LOW on SmallTV-Ultra rev 0702)
static constexpr uint8_t PIN_BL = 5;

// Bottom bezel on SmallTV-Ultra crops below ~y=225 -> keep all UI <= 222
static constexpr int SAFE_BOTTOM_Y = 222;

static constexpr const char LL2_HOST[] PROGMEM = "ll.thespacedevs.com";
static constexpr const char LLDEV_HOST[] PROGMEM = "lldev.thespacedevs.com";

static constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

static constexpr uint16_t COL_BG = 0x0000;
static constexpr uint16_t COL_SPACE_BG = rgb565(5, 8, 15);
static constexpr uint16_t COL_CARD = rgb565(15, 23, 42);
static constexpr uint16_t COL_BORDER = rgb565(30, 41, 59);
static constexpr uint16_t COL_BLUE = rgb565(0, 168, 243);
static constexpr uint16_t COL_ORANGE = rgb565(249, 115, 22);
static constexpr uint16_t COL_TEXT = 0xFFFF;
static constexpr uint16_t COL_MUTED = rgb565(148, 163, 184);
static constexpr uint16_t COL_DIM = rgb565(71, 85, 105);
static constexpr uint16_t COL_STAR = rgb565(51, 65, 85);
static constexpr uint16_t COL_GO = rgb565(34, 197, 94);
static constexpr uint16_t COL_WARN = rgb565(245, 158, 11);
static constexpr uint16_t COL_HOLD = rgb565(239, 68, 68);

enum RocketKind : uint8_t {
  RKT_AUTO = 0,
  RKT_FALCON9 = 1,
  RKT_FALCON_HEAVY = 2,
  RKT_STARSHIP = 3,
  RKT_DRAGON = 4,
  RKT_GENERIC = 5,
  RKT_ELECTRON = 6,
  RKT_NEUTRON = 7,
  RKT_ARIANE = 8,
  RKT_VEGA = 9,
  RKT_VULCAN = 10,
  RKT_ATLAS = 11,
  RKT_GLENN = 12,
  RKT_SOYUZ = 13,
  RKT_H3 = 14,
  RKT_LONGMARCH = 15,
  RKT_PSLV = 16,
  RKT_LVM3 = 17,
  RKT_ALPHA = 18
};

struct Settings {
  uint32_t magic;
  uint8_t brightness;       // 5..100 (day / default)
  uint8_t rotation;         // 0..3
  uint8_t invertColors;     // 0 or 1
  uint8_t spacexOnly;       // 1 = SpaceX only ("121"), 0 = custom/all agencies
  uint8_t uiStyle;          // 0 = Classic, 1 = Mission Control (default), 2 = Orbital HUD
  uint8_t autoAccent;       // 1 = Auto by rocket, 0 = custom accent565
  uint8_t iconOverride;     // 0 = Auto, 1..RKT_ALPHA = forced icon preview
  uint8_t barDrain;         // 1 = Shrinks to 0 (default), 0 = Fills to 100%
  uint16_t pollMinutes;     // 10..120
  uint16_t bgColor565;
  uint16_t cardColor565;
  uint16_t accentColor565;
  uint16_t textColor565;
  uint8_t nightMode;        // 0 = off, 1 = auto day/night brightness
  uint8_t nightBrightness;  // 0..100
  uint8_t nightStartHour;   // 0..23
  uint8_t nightEndHour;     // 0..23
  uint16_t postWaitMinutes; // 15..360 (max wait after NET when status stays non-final)
};

static constexpr int EEPROM_SIZE = 640;
static constexpr int EEPROM_CACHE_ADDR = 64;
static constexpr uint32_t SETTINGS_MAGIC_V6 = 0x53505836;  // "SPX6"
static constexpr uint32_t SETTINGS_MAGIC_V7 = 0x53505837;  // "SPX7"
static constexpr uint32_t SETTINGS_MAGIC = 0x53505838;     // "SPX8"
static constexpr uint32_t CACHE_MAGIC = 0x4C434832;        // "LCH2"
Settings cfg;

struct LaunchCache {
  uint32_t magic;
  uint8_t spacexOnly;
  char agency[32];
  char rocket[32];
  char mission[64];
  char status[16];
  char netIso[28];
  char netPrecision[8];
  int64_t netEpoch;
  uint8_t nextValid;
  char nextRocket[32];
  char nextMission[64];
  int64_t nextEpoch;
};

struct LaunchFilters {
  uint32_t magic;
  char ids[112];
  uint8_t reservedWebcast;  // deprecated (kept for EEPROM layout compatibility; always 0)
  uint8_t reservedFooter;   // deprecated (kept for EEPROM layout compatibility; always 0)
};

static constexpr uint32_t FILTER_MAGIC = 0x41474632;  // "AGF2"
static constexpr int FILTER_ADDR = EEPROM_CACHE_ADDR + sizeof(LaunchCache);
static constexpr int TRACK_ID_ADDR = FILTER_ADDR + sizeof(LaunchFilters);
static constexpr int CHECKED_ADDR = TRACK_ID_ADDR + 37;
static_assert(sizeof(Settings) <= EEPROM_CACHE_ADDR, "Settings overlaps LaunchCache in EEPROM");
static_assert(CHECKED_ADDR + sizeof(int64_t) <= EEPROM_SIZE, "EEPROM layout exceeds EEPROM_SIZE");

TFT_eSPI tft = TFT_eSPI();
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer httpUpdater;

struct LaunchInfo {
  bool valid = false;
  String agency = "SpaceX";
  String rocket = "Falcon 9";
  String mission = "Loading...";
  String status = "TBD";
  String netIso = "";
  String netPrecision = "";
  time_t netEpoch = 0;
  String lastError = "";
  String sourceHost = "";
  unsigned long lastFetchMs = 0;
};

struct NextEventInfo {
  bool valid = false;
  String rocket = "";
  String mission = "";
  time_t netEpoch = 0;
};

LaunchFilters prefs{};
unsigned scanOffset = 0;
String missionId;
String delayedId;
bool lookingUpMission = false;

bool haveLlRequest = false;
unsigned long lastLlRequestMs = 0;
unsigned long llCooldownStartMs = 0;
unsigned long llCooldownDurMs = 0;

time_t lastCheckedAt = 0;
LaunchInfo currentLaunch;
NextEventInfo nextEvent;
unsigned long lastSecondDrawMs = 0;
unsigned long lastFetchAttemptMs = 0;
unsigned long lastDevFetchMs = 0;

bool lastFetchOk = false;
bool forceFetch = false;
bool needsStaticRedraw = true;
uint8_t ramRejectCount = 0;

void reserveLaunchBuffers() {
  missionId.reserve(40);
  delayedId.reserve(40);
  currentLaunch.agency.reserve(64);
  currentLaunch.rocket.reserve(40);
  currentLaunch.mission.reserve(80);
  currentLaunch.status.reserve(20);
  currentLaunch.netIso.reserve(32);
  currentLaunch.netPrecision.reserve(8);
  currentLaunch.lastError.reserve(48);
  currentLaunch.sourceHost.reserve(32);
  nextEvent.rocket.reserve(40);
  nextEvent.mission.reserve(80);
}

void clearLaunchState(bool clearNext) {
  currentLaunch.valid = false;
  currentLaunch.agency = "";
  currentLaunch.rocket = "";
  currentLaunch.mission = "";
  currentLaunch.status = "";
  currentLaunch.netIso = "";
  currentLaunch.netPrecision = "";
  currentLaunch.netEpoch = 0;
  currentLaunch.lastError = "";
  currentLaunch.sourceHost = "";
  currentLaunch.lastFetchMs = 0;
  if (clearNext) {
    nextEvent.valid = false;
    nextEvent.rocket = "";
    nextEvent.mission = "";
    nextEvent.netEpoch = 0;
  }
}

// Draw state caches to eliminate flicker and 1 Hz heap fragmentation
char prevTiles[4][8] = {{0}, {0}, {0}, {0}};
char prevClassicDays[24] = "";
char prevClassicTime[16] = "";
char prevOrbitalMain[24] = "";
char prevOrbitalSec[16] = "";
char previousStamp[36] = "";
char prevWaitKey[28] = "";
char prevFinalText[12] = "";
int prevProgressPct = -1;
bool prevWaitState = false;
bool prevFinalMode = false;
bool prevFlameOn = false;
int lastAppliedBrightness = -1;
int64_t lastBrightnessMinute = -1;

// Low-stack blocking Stream wrapper for ESP8266 BearSSL WiFiClientSecure:
// uses a small 64 B stack buffer, yields on every chunk (feeds WDT), and waits cleanly on packet gaps.
class DirectClientStream : public Stream {
 public:
  DirectClientStream(WiFiClient& client, uint32_t timeoutMs = 15000, int contentLen = -1)
      : client_(client), timeoutMs_(timeoutMs), remaining_(contentLen) {}

  int available() override {
    if (pos_ < len_) return static_cast<int>(len_ - pos_);
    return client_.available();
  }

  int read() override {
    if (pos_ >= len_ && !fill()) return -1;
    return buf_[pos_++];
  }

  int peek() override {
    if (pos_ >= len_ && !fill()) return -1;
    return buf_[pos_];
  }

  size_t write(uint8_t) override { return 0; }

  size_t readBytes(char* out, size_t count) override {
    size_t got = 0;
    while (got < count) {
      if (pos_ >= len_ && !fill()) break;
      size_t avail = len_ - pos_;
      size_t take = (count - got < avail) ? (count - got) : avail;
      memcpy(out + got, buf_ + pos_, take);
      pos_ += take;
      got += take;
    }
    return got;
  }

 private:
  bool fill() {
    if (remaining_ == 0) return false;
    pos_ = 0;
    len_ = 0;
    unsigned long start = millis();
    while (millis() - start < timeoutMs_) {
      yield();
      size_t toRead = sizeof(buf_);
      if (remaining_ > 0 && static_cast<size_t>(remaining_) < toRead) {
        toRead = static_cast<size_t>(remaining_);
      }
      int n = client_.read(buf_, toRead);
      if (n > 0) {
        len_ = static_cast<size_t>(n);
        if (remaining_ > 0) remaining_ -= n;
        return true;
      }
      if (n < 0) {
        int av = client_.available();
        if (av > 0) {
          size_t rem = static_cast<size_t>(av) < toRead ? static_cast<size_t>(av) : toRead;
          n = client_.read(buf_, rem);
          if (n > 0) {
            len_ = static_cast<size_t>(n);
            if (remaining_ > 0) remaining_ -= n;
            return true;
          }
        }
        return false;
      }
      delay(2);
    }
    return false;
  }

  WiFiClient& client_;
  uint32_t timeoutMs_;
  int remaining_;
  uint8_t buf_[64];
  size_t pos_ = 0;
  size_t len_ = 0;
};

// --- Helpers & API Pacing ---
bool llInCooldown() {
  return llCooldownDurMs > 0 && (millis() - llCooldownStartMs < llCooldownDurMs);
}

bool llApiReady() {
  return !haveLlRequest || (millis() - lastLlRequestMs >= 60000UL);
}

bool finalStatus(const String& st) {
  return st == F("Success") || st == F("Failure") || st == F("Partial Failure");
}

PGM_P flightLabelP(const String& st) {
  if (st == F("Hold")) return PSTR("START WSTRZYMANY");
  if (st == F("In Flight")) return PSTR("RAKIETA W LOCIE");
  if (st == F("Deployed")) return PSTR("LADUNEK UWOLNIONY");
  if (st == F("Success")) return PSTR("MISJA UDANA");
  if (st == F("Failure")) return PSTR("MISJA NIEUDANA");
  if (st == F("Partial Failure")) return PSTR("CZESC. NIEPOWODZENIE");
  return nullptr;
}

bool uuidValid(const String& id) {
  if (id.length() != 36) return false;
  for (unsigned i = 0; i < 36; ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (id[i] != '-') return false;
    } else if (!isxdigit(static_cast<unsigned char>(id[i]))) {
      return false;
    }
  }
  return true;
}

bool validIds(const String& csv) {
  if (csv.length() >= sizeof(prefs.ids)) return false;
  if (!csv.length()) return true;
  unsigned digits = 0;
  for (unsigned i = 0; i < csv.length(); ++i) {
    char ch = csv[i];
    if (ch == ',' && digits) {
      digits = 0;
    } else if (ch >= '0' && ch <= '9' && digits < 8) {
      ++digits;
    } else {
      return false;
    }
  }
  return digits > 0;
}

bool spacexActiveInFilter() {
  if (!prefs.ids[0]) return true;
  String s = "," + String(prefs.ids) + ",";
  return s.indexOf(F(",121,")) >= 0;
}

// --- Color Conversions ---
String rgb565ToHex(uint16_t c) {
  uint8_t r = ((c >> 11) & 0x1F) * 255 / 31;
  uint8_t g = ((c >> 5) & 0x3F) * 255 / 63;
  uint8_t b = (c & 0x1F) * 255 / 31;
  char buf[8];
  snprintf(buf, sizeof(buf), "#%02x%02x%02x", r, g, b);
  return String(buf);
}

uint16_t hexToRgb565(const String& hex, uint16_t fallback) {
  String s = hex;
  s.trim();
  if (s.startsWith("#")) s = s.substring(1);
  if (s.length() != 6) return fallback;
  uint32_t val = strtoul(s.c_str(), nullptr, 16);
  uint8_t r = (val >> 16) & 0xFF;
  uint8_t g = (val >> 8) & 0xFF;
  uint8_t b = val & 0xFF;
  return rgb565(r, g, b);
}

// --- Backlight & EEPROM ---
void applyBrightness(uint8_t pct) {
  if (pct > 100) pct = 100;
  uint8_t pwmVal = map(pct, 0, 100, 255, 0);  // Active LOW
  analogWrite(PIN_BL, pwmVal);
}

bool isNightHour(int hour, uint8_t startH, uint8_t endH) {
  if (startH == endH) return false;
  if (startH < endH) return hour >= startH && hour < endH;
  return hour >= startH || hour < endH;
}

uint8_t effectiveBrightness(time_t utc) {
  if (!cfg.nightMode || utc < 1700000000) return cfg.brightness;
  tm local{};
  localtime_r(&utc, &local);
  return isNightHour(local.tm_hour, cfg.nightStartHour, cfg.nightEndHour) ? cfg.nightBrightness
                                                                          : cfg.brightness;
}

void syncBrightness(bool force = false) {
  time_t utc = time(nullptr);
  int64_t minuteBucket = utc >= 1700000000 ? static_cast<int64_t>(utc / 60) : -1;
  if (!force && minuteBucket == lastBrightnessMinute && lastAppliedBrightness >= 0) return;
  lastBrightnessMinute = minuteBucket;
  uint8_t pct = effectiveBrightness(utc);
  if (force || static_cast<int>(pct) != lastAppliedBrightness) {
    lastAppliedBrightness = pct;
    applyBrightness(pct);
  }
}

void saveSettings() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.put(0, cfg);
  EEPROM.commit();
  EEPROM.end();
}

void clearLaunchCache() {
  EEPROM.begin(EEPROM_SIZE);
  uint32_t invalid = 0;
  EEPROM.put(EEPROM_CACHE_ADDR, invalid);
  EEPROM.commit();
  EEPROM.end();
}

void saveLaunchCache() {
  if (!currentLaunch.valid) return;
  LaunchCache cache{};
  cache.magic = CACHE_MAGIC;
  cache.spacexOnly = cfg.spacexOnly;
  strlcpy(cache.agency, currentLaunch.agency.c_str(), sizeof(cache.agency));
  strlcpy(cache.rocket, currentLaunch.rocket.c_str(), sizeof(cache.rocket));
  strlcpy(cache.mission, currentLaunch.mission.c_str(), sizeof(cache.mission));
  strlcpy(cache.status, currentLaunch.status.c_str(), sizeof(cache.status));
  strlcpy(cache.netIso, currentLaunch.netIso.c_str(), sizeof(cache.netIso));
  strlcpy(cache.netPrecision, currentLaunch.netPrecision.c_str(), sizeof(cache.netPrecision));
  cache.netEpoch = static_cast<int64_t>(currentLaunch.netEpoch);
  cache.nextValid = nextEvent.valid ? 1 : 0;
  strlcpy(cache.nextRocket, nextEvent.rocket.c_str(), sizeof(cache.nextRocket));
  strlcpy(cache.nextMission, nextEvent.mission.c_str(), sizeof(cache.nextMission));
  cache.nextEpoch = static_cast<int64_t>(nextEvent.netEpoch);

  EEPROM.begin(EEPROM_SIZE);
  LaunchCache oldCache{};
  char oldId[37]{};
  EEPROM.get(EEPROM_CACHE_ADDR, oldCache);
  EEPROM.get(TRACK_ID_ADDR, oldId);
  char storedId[37]{};
  missionId.toCharArray(storedId, sizeof(storedId));
  if (memcmp(&cache, &oldCache, sizeof(cache)) != 0 ||
      memcmp(storedId, oldId, sizeof(storedId)) != 0) {
    EEPROM.put(EEPROM_CACHE_ADDR, cache);
    EEPROM.put(TRACK_ID_ADDR, storedId);
    int64_t stamp = static_cast<int64_t>(lastCheckedAt);
    EEPROM.put(CHECKED_ADDR, stamp);
    EEPROM.commit();
  }
  EEPROM.end();
}

void loadLaunchCache() {
  LaunchCache cache{};
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(EEPROM_CACHE_ADDR, cache);
  char storedId[37]{};
  EEPROM.get(TRACK_ID_ADDR, storedId);
  int64_t stamp = 0;
  EEPROM.get(CHECKED_ADDR, stamp);
  storedId[36] = 0;
  EEPROM.end();

  if (cache.magic != CACHE_MAGIC || cache.spacexOnly != cfg.spacexOnly || cache.netEpoch < 0 ||
      (cache.netEpoch == 0 && !uuidValid(storedId))) {
    return;
  }
  currentLaunch.valid = true;
  currentLaunch.agency = String(cache.agency);
  currentLaunch.rocket = String(cache.rocket);
  currentLaunch.mission = String(cache.mission);
  currentLaunch.status = String(cache.status);
  currentLaunch.netIso = String(cache.netIso);
  cache.netPrecision[sizeof(cache.netPrecision) - 1] = 0;
  currentLaunch.netPrecision = String(cache.netPrecision);
  currentLaunch.netEpoch = static_cast<time_t>(cache.netEpoch);
  currentLaunch.sourceHost = F("EEPROM cache");
  time_t now = time(nullptr);
  lastCheckedAt =
      (stamp >= 1700000000 && (now < 1700000000 || stamp <= static_cast<int64_t>(now) + 300))
          ? static_cast<time_t>(stamp)
          : 0;
  missionId = uuidValid(storedId) ? String(storedId) : String();
  if (cache.nextValid) {
    nextEvent.valid = true;
    nextEvent.rocket = String(cache.nextRocket);
    nextEvent.mission = String(cache.nextMission);
    nextEvent.netEpoch = static_cast<time_t>(cache.nextEpoch);
  }
}

void loadSettings() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(0, cfg);
  EEPROM.end();
  const bool validCore = (cfg.brightness >= 5 && cfg.brightness <= 100 && cfg.rotation <= 3 &&
                          cfg.uiStyle <= 2 && cfg.iconOverride <= RKT_ALPHA &&
                          cfg.pollMinutes >= 10 && cfg.pollMinutes <= 120);
  if (cfg.magic == SETTINGS_MAGIC_V6 && validCore) {
    cfg.magic = SETTINGS_MAGIC;
    cfg.nightMode = 1;
    cfg.nightBrightness = 10;
    cfg.nightStartHour = 22;
    cfg.nightEndHour = 7;
    cfg.postWaitMinutes = 30;
    saveSettings();
    return;
  }
  if (cfg.magic == SETTINGS_MAGIC_V7 && validCore && cfg.nightMode <= 1 &&
      cfg.nightBrightness <= 100 && cfg.nightStartHour <= 23 && cfg.nightEndHour <= 23) {
    cfg.magic = SETTINGS_MAGIC;
    cfg.postWaitMinutes = 30;
    saveSettings();
    return;
  }
  if (cfg.magic != SETTINGS_MAGIC || !validCore || cfg.nightMode > 1 ||
      cfg.nightBrightness > 100 || cfg.nightStartHour > 23 || cfg.nightEndHour > 23 ||
      cfg.postWaitMinutes < 15 || cfg.postWaitMinutes > 360) {
    cfg.magic = SETTINGS_MAGIC;
    cfg.brightness = 80;
    cfg.rotation = 0;
    cfg.invertColors = 1;
    cfg.spacexOnly = 1;
    cfg.uiStyle = 1;
    cfg.autoAccent = 1;
    cfg.iconOverride = RKT_AUTO;
    cfg.barDrain = 1;
    cfg.pollMinutes = 30;
    cfg.bgColor565 = COL_SPACE_BG;
    cfg.cardColor565 = COL_CARD;
    cfg.accentColor565 = COL_BLUE;
    cfg.textColor565 = COL_TEXT;
    cfg.nightMode = 1;
    cfg.nightBrightness = 10;
    cfg.nightStartHour = 22;
    cfg.nightEndHour = 7;
    cfg.postWaitMinutes = 30;
    saveSettings();
  }
}

void loadFilters() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(FILTER_ADDR, prefs);
  EEPROM.end();
  prefs.ids[sizeof(prefs.ids) - 1] = 0;
  if (prefs.magic != FILTER_MAGIC || !validIds(prefs.ids)) {
    prefs = LaunchFilters{};
    prefs.magic = FILTER_MAGIC;
    prefs.reservedWebcast = 0;
    prefs.reservedFooter = 0;
    if (cfg.spacexOnly) strlcpy(prefs.ids, "121", sizeof(prefs.ids));
    EEPROM.begin(EEPROM_SIZE);
    EEPROM.put(FILTER_ADDR, prefs);
    EEPROM.commit();
    EEPROM.end();
  } else if (prefs.reservedWebcast != 0 || prefs.reservedFooter != 0) {
    bool invalidateCache = (prefs.reservedWebcast != 0);
    prefs.reservedWebcast = 0;
    prefs.reservedFooter = 0;
    uint32_t invalid = 0;
    EEPROM.begin(EEPROM_SIZE);
    EEPROM.put(FILTER_ADDR, prefs);
    if (invalidateCache) EEPROM.put(EEPROM_CACHE_ADDR, invalid);
    EEPROM.commit();
    EEPROM.end();
  }
}

void resetDrawCaches() {
  previousStamp[0] = 0;
  for (int i = 0; i < 4; i++) prevTiles[i][0] = 0;
  prevClassicDays[0] = 0;
  prevClassicTime[0] = 0;
  prevOrbitalMain[0] = 0;
  prevOrbitalSec[0] = 0;
  prevWaitKey[0] = 0;
  prevFinalText[0] = 0;
  prevProgressPct = -1;
  prevWaitState = false;
  prevFinalMode = false;
  prevFlameOn = false;
}

void applyDisplayConfig() {
  tft.setRotation(cfg.rotation);
  tft.invertDisplay(cfg.invertColors != 0);
  syncBrightness(true);
  needsStaticRedraw = true;
}

// --- UTC ISO-8601 Parser ---
int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

time_t parseIsoUtcToEpoch(const char* iso) {
  if (!iso || strlen(iso) < 19) return 0;
  int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
  if (sscanf(iso, "%4d-%2d-%2dT%2d:%2d:%2d", &yr, &mo, &dy, &hr, &mn, &sc) != 6) {
    return 0;
  }
  int64_t days = daysFromCivil(yr, static_cast<unsigned>(mo), static_cast<unsigned>(dy));
  return static_cast<time_t>(days * 86400LL + hr * 3600LL + mn * 60LL + sc);
}

// --- Rocket Detection & Graphics (tables stored in Flash PROGMEM) ---
struct FamilyMap {
  char key[12];
  RocketKind icon;
};

static const FamilyMap ROCKET_FAMILIES[] PROGMEM = {
    {"electron", RKT_ELECTRON},      {"neutron", RKT_NEUTRON},
    {"ariane", RKT_ARIANE},          {"vega", RKT_VEGA},
    {"vulcan", RKT_VULCAN},          {"atlas", RKT_ATLAS},
    {"new glenn", RKT_GLENN},        {"soyuz", RKT_SOYUZ},
    {"h-iii", RKT_H3},               {"long march", RKT_LONGMARCH},
    {"chang zheng", RKT_LONGMARCH},  {"pslv", RKT_PSLV},
    {"lvm3", RKT_LVM3},              {"gslv mk iii", RKT_LVM3},
    {"alpha", RKT_ALPHA},
};

RocketKind activeRocketKind() {
  if (cfg.iconOverride >= RKT_FALCON9 && cfg.iconOverride <= RKT_ALPHA) {
    return static_cast<RocketKind>(cfg.iconOverride);
  }
  String r = currentLaunch.rocket;
  String m = currentLaunch.mission;
  r.toLowerCase();
  m.toLowerCase();
  if (r.indexOf(F("starship")) >= 0 || r.indexOf(F("super heavy")) >= 0) return RKT_STARSHIP;
  if (r.indexOf(F("falcon heavy")) >= 0) return RKT_FALCON_HEAVY;
  if (r.indexOf(F("falcon 9")) >= 0 &&
      (m.indexOf(F("dragon")) >= 0 || m.indexOf(F("crew")) >= 0 || m.indexOf(F("crs")) >= 0 ||
       m.indexOf(F("axiom")) >= 0 || m.indexOf(F("polaris")) >= 0 || m.indexOf(F("fram")) >= 0)) {
    return RKT_DRAGON;
  }
  if (r.indexOf(F("falcon 9")) >= 0) return RKT_FALCON9;

  for (size_t i = 0; i < sizeof(ROCKET_FAMILIES) / sizeof(ROCKET_FAMILIES[0]); ++i) {
    FamilyMap f;
    memcpy_P(&f, &ROCKET_FAMILIES[i], sizeof(f));
    if (r.indexOf(f.key) >= 0) return f.icon;
  }
  if (r.startsWith(F("h3")) || r.indexOf(F(" h3")) >= 0) return RKT_H3;
  return RKT_GENERIC;
}

uint16_t currentAccent() {
  if (cfg.autoAccent) {
    RocketKind kind = activeRocketKind();
    if (kind == RKT_STARSHIP) return COL_ORANGE;
    if (kind == RKT_FALCON_HEAVY) return rgb565(168, 85, 247);
    if (kind == RKT_ELECTRON || kind == RKT_NEUTRON) return rgb565(226, 232, 240);
    if (kind == RKT_GLENN) return rgb565(56, 189, 248);
    if (kind == RKT_VULCAN || kind == RKT_ALPHA) return rgb565(245, 158, 11);
    return COL_BLUE;
  }
  return cfg.accentColor565;
}

uint16_t statusColor(const String& st) {
  String s = st;
  s.toUpperCase();
  if (s.indexOf(F("IN FLIGHT")) >= 0 || s.indexOf(F("FLIGHT")) >= 0) return COL_ORANGE;
  if (s.indexOf(F("GO")) >= 0 || s.indexOf(F("SUCCESS")) >= 0 || s.indexOf(F("DEPLOYED")) >= 0) {
    return COL_GO;
  }
  if (s.indexOf(F("HOLD")) >= 0 || s.indexOf(F("FAIL")) >= 0 || s.indexOf(F("PARTIAL")) >= 0) {
    return COL_HOLD;
  }
  return COL_WARN;
}

String shortStatusBadge(const String& st) {
  if (!currentLaunch.valid) return F("SYNC");
  if (st == F("In Flight")) return F("IN FLIGHT");
  if (st == F("Partial Failure")) return F("PARTIAL");
  if (st.length() > 9) return st.substring(0, 9);
  return st;
}

void splitRocketAndMission(const String& fullName, const String& rocketCfg, String& outRocket,
                           String& outMission) {
  int sep = fullName.indexOf(F(" | "));
  if (sep > 0) {
    outRocket = fullName.substring(0, sep);
    outMission = fullName.substring(sep + 3);
  } else {
    outRocket = rocketCfg.length() > 0 ? rocketCfg : String(F("Rakieta"));
    outMission = fullName;
  }
  outRocket.trim();
  outMission.trim();
}

void drawFlame(int cx, int topY, int len, uint16_t accent) {
  tft.fillTriangle(cx - 2, topY, cx + 2, topY, cx, topY + len, accent);
  tft.fillTriangle(cx - 1, topY, cx + 1, topY, cx, topY + (len - 2), cfg.textColor565);
}

struct RocketProfile {
  uint8_t w, fairing, nose, boosters;
  uint16_t body, stripe;
};

static const RocketProfile ROCKET_PROFILES[] PROGMEM = {
    {3, 4, 6, 0, 0xbdf7, 0x8410},   // GENERIC
    {2, 3, 5, 0, 0x528a, 0xffff},   // ELECTRON
    {5, 6, 8, 0, 0xdedb, 0x4208},   // NEUTRON
    {4, 5, 7, 15, 0xffff, 0x041f},  // ARIANE
    {3, 4, 6, 0, 0xf7be, 0x041f},   // VEGA
    {4, 5, 6, 11, 0xffff, 0xf800},  // VULCAN
    {3, 5, 7, 8, 0xc408, 0xffff},   // ATLAS
    {5, 6, 8, 0, 0xffff, 0x0418},   // NEW GLENN
    {3, 4, 6, 17, 0x94b2, 0xe480},  // SOYUZ
    {4, 5, 6, 12, 0xe4c9, 0xffff},  // H3
    {3, 4, 6, 10, 0xf7be, 0xc800},  // LONG MARCH
    {3, 4, 5, 12, 0xffff, 0xd300},  // PSLV
    {4, 6, 7, 15, 0xffff, 0x7bef},  // LVM3
    {3, 4, 7, 0, 0x6b4d, 0xf480}    // ALPHA
};

void drawRocketIcon(int cx, int cy, RocketKind kind, uint16_t accent, bool flameOn,
                    uint16_t bgCol) {
  tft.fillRect(cx - 15, cy + 18, 31, 10, bgCol);

  uint16_t body = rgb565(248, 250, 252);
  uint16_t band = rgb565(30, 41, 59);
  uint16_t leg = rgb565(148, 163, 184);

  if (kind >= RKT_GENERIC && kind <= RKT_ALPHA) {
    RocketProfile p;
    memcpy_P(&p, &ROCKET_PROFILES[kind - RKT_GENERIC], sizeof(p));
    tft.fillRect(cx - p.w, cy - 10, 2 * p.w + 1, 27, p.body);
    tft.fillTriangle(cx, cy - 17 - p.nose, cx - p.fairing, cy - 17, cx + p.fairing, cy - 17,
                     p.body);
    tft.fillRect(cx - p.fairing, cy - 17, 2 * p.fairing + 1, 7, p.body);
    tft.fillRect(cx - p.w, cy - 4, 2 * p.w + 1, 3, p.stripe);
    if (p.boosters) {
      for (int side : {-1, 1}) {
        int x = cx + side * (p.w + 3);
        tft.fillTriangle(x, cy + 12 - p.boosters, x - 2, cy + 17 - p.boosters, x + 2,
                         cy + 17 - p.boosters, p.body);
        tft.fillRect(x - 2, cy + 17 - p.boosters, 4, p.boosters, p.body);
      }
    }
    if (flameOn) drawFlame(cx, cy + 19, 7, accent);
    return;
  }

  if (kind == RKT_STARSHIP) {
    uint16_t steel = rgb565(209, 213, 219);
    uint16_t flap = rgb565(75, 85, 99);
    uint16_t tile = rgb565(31, 41, 55);
    tft.fillTriangle(cx, cy - 22, cx - 6, cy - 8, cx + 6, cy - 8, steel);
    tft.fillRect(cx - 6, cy - 8, 13, 25, steel);
    tft.fillRect(cx + 1, cy - 9, 5, 26, tile);
    tft.fillTriangle(cx - 6, cy - 8, cx - 10, cy - 2, cx - 6, cy, flap);
    tft.fillTriangle(cx + 6, cy - 8, cx + 10, cy - 2, cx + 6, cy, flap);
    tft.fillTriangle(cx - 6, cy + 5, cx - 12, cy + 17, cx - 6, cy + 17, flap);
    tft.fillTriangle(cx + 6, cy + 5, cx + 12, cy + 17, cx + 6, cy + 17, flap);
    if (flameOn) drawFlame(cx, cy + 19, 7, accent);
  } else if (kind == RKT_FALCON_HEAVY) {
    tft.fillTriangle(cx, cy - 24, cx - 3, cy - 16, cx + 3, cy - 16, body);
    tft.fillRect(cx - 3, cy - 16, 7, 33, body);
    tft.fillRect(cx - 3, cy - 8, 7, 4, band);
    tft.fillTriangle(cx - 8, cy - 13, cx - 11, cy - 6, cx - 5, cy - 6, body);
    tft.fillRect(cx - 10, cy - 6, 5, 23, body);
    tft.fillRect(cx - 10, cy - 2, 5, 3, band);
    tft.fillTriangle(cx + 8, cy - 13, cx + 5, cy - 6, cx + 11, cy - 6, body);
    tft.fillRect(cx + 6, cy - 6, 5, 23, body);
    tft.fillRect(cx + 6, cy - 2, 5, 3, band);
    tft.drawLine(cx - 10, cy + 13, cx - 13, cy + 18, leg);
    tft.drawLine(cx + 10, cy + 13, cx + 13, cy + 18, leg);
    if (flameOn) {
      drawFlame(cx - 8, cy + 19, 5, accent);
      drawFlame(cx, cy + 19, 8, accent);
      drawFlame(cx + 8, cy + 19, 5, accent);
    }
  } else if (kind == RKT_DRAGON) {
    tft.fillTriangle(cx, cy - 25, cx - 4, cy - 16, cx + 4, cy - 16, body);
    tft.fillRect(cx - 4, cy - 16, 9, 6, body);
    tft.fillRect(cx - 6, cy - 13, 2, 5, accent);
    tft.fillRect(cx + 5, cy - 13, 2, 5, accent);
    tft.fillRect(cx - 1, cy - 19, 3, 2, band);
    tft.fillRect(cx - 3, cy - 10, 7, 27, body);
    tft.fillRect(cx - 3, cy - 5, 7, 4, band);
    tft.drawLine(cx - 3, cy + 12, cx - 7, cy + 18, leg);
    tft.drawLine(cx + 3, cy + 12, cx + 7, cy + 18, leg);
    if (flameOn) drawFlame(cx, cy + 19, 7, accent);
  } else {
    tft.fillTriangle(cx, cy - 24, cx - 4, cy - 14, cx + 4, cy - 14, body);
    tft.fillRect(cx - 4, cy - 14, 9, 31, body);
    tft.fillRect(cx - 4, cy - 7, 9, 4, band);
    tft.drawLine(cx - 4, cy + 12, cx - 8, cy + 18, leg);
    tft.drawLine(cx - 3, cy + 12, cx - 7, cy + 18, leg);
    tft.drawLine(cx + 4, cy + 12, cx + 8, cy + 18, leg);
    tft.drawLine(cx + 3, cy + 12, cx + 7, cy + 18, leg);
    if (flameOn) drawFlame(cx, cy + 19, 7, accent);
  }
}

void drawBootScreen(const String& line1, const String& line2 = "", const String& line3 = "") {
  uint16_t bg = cfg.bgColor565;
  uint16_t acc = currentAccent();
  tft.setTextPadding(0);
  tft.fillScreen(bg);
  tft.setTextColor(acc, bg);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(F("LAUNCHES"), 120, 60, 4);
  tft.drawFastHLine(40, 86, 160, COL_BORDER);

  tft.setTextColor(cfg.textColor565, bg);
  tft.drawString(line1, 120, 120, 2);
  if (line2.length() > 0) {
    tft.setTextColor(COL_MUTED, bg);
    tft.drawString(line2, 120, 148, 2);
  }
  if (line3.length() > 0) {
    tft.setTextColor(acc, bg);
    tft.drawString(line3, 120, 178, 2);
  }
}

String formatAgencyTitle(const String& lsp) {
  if (!lsp.length()) return F("LAUNCHES");
  String s = lsp;
  s.trim();
  String low = s;
  low.toLowerCase();
  if (low.indexOf(F("spacex")) >= 0) return F("SPACEX");
  if (low.indexOf(F("united launch alliance")) >= 0) return F("ULA");
  if (low.indexOf(F("rocket lab")) >= 0) return F("ROCKET LAB");
  if (low.indexOf(F("blue origin")) >= 0) return F("BLUE ORIGIN");
  if (low.indexOf(F("arianespace")) >= 0) return F("ARIANE");
  if (low.indexOf(F("roscosmos")) >= 0 || low.indexOf(F("russian federal")) >= 0) return F("ROSCOSMOS");
  if (low.indexOf(F("china aerospace")) >= 0 || low.indexOf(F("casc")) >= 0) return F("CASC");
  if (low.indexOf(F("indian space")) >= 0 || low.indexOf(F("isro")) >= 0) return F("ISRO");
  if (low.indexOf(F("japan aerospace")) >= 0 || low.indexOf(F("jaxa")) >= 0) return F("JAXA");
  if (low.indexOf(F("firefly")) >= 0) return F("FIREFLY");
  if (low.indexOf(F("relativity")) >= 0) return F("RELATIVITY");
  if (low.indexOf(F("northrop")) >= 0) return F("NORTHROP");
  if (low.indexOf(F("galactic energy")) >= 0) return F("GALACTIC");
  if (low.indexOf(F("landspace")) >= 0) return F("LANDSPACE");
  if (low.indexOf(F("isar aerospace")) >= 0) return F("ISAR");
  if (low.indexOf(F("rocket factory")) >= 0) return F("RFA");
  s.toUpperCase();
  return s;
}

void drawHeaderBar(uint16_t accent) {
  tft.setTextPadding(0);
  tft.fillRect(0, 0, 240, 32, cfg.cardColor565);

  String badge = shortStatusBadge(currentLaunch.status);
  uint16_t bCol = currentLaunch.valid ? statusColor(currentLaunch.status) : COL_MUTED;
  int badgeW = tft.textWidth(badge, 2) + 14;
  if (badgeW < 42) badgeW = 42;
  tft.fillRoundRect(230 - badgeW, 5, badgeW, 22, 5, bCol);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(COL_BG, bCol);
  tft.drawString(badge, 230 - badgeW / 2, 16, 2);

  String title =
      currentLaunch.valid ? formatAgencyTitle(currentLaunch.agency)
                          : (spacexActiveInFilter() && prefs.ids[0] ? String(F("SPACEX"))
                                                                    : String(F("LAUNCHES")));
  int maxTitleW = 214 - badgeW;
  tft.setTextDatum(ML_DATUM);
  tft.setTextColor(accent, cfg.cardColor565);
  if (tft.textWidth(title, 4) <= maxTitleW) {
    tft.drawString(title, 10, 19, 4);
  } else {
    while (title.length() > 3 && tft.textWidth(title, 2) > maxTitleW) {
      title = title.substring(0, title.length() - 4) + F("...");
    }
    tft.drawString(title, 10, 16, 2);
  }

  tft.fillRect(0, 32, 240, 2, accent);
}

void drawMissionWrappedLeft(const String& text, int x, int yStart, int maxW, uint16_t bgCol) {
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(cfg.textColor565, bgCol);

  if (tft.textWidth(text, 2) <= maxW) {
    tft.drawString(text, x, yStart + 6, 2);
    return;
  }

  int splitPos = -1;
  for (int i = text.length() - 1; i > 0; i--) {
    if (text[i] == ' ' && tft.textWidth(text.substring(0, i), 2) <= maxW) {
      splitPos = i;
      break;
    }
  }

  if (splitPos > 0) {
    String l1 = text.substring(0, splitPos);
    String l2 = text.substring(splitPos + 1);
    while (l2.length() > 3 && tft.textWidth(l2, 2) > maxW) {
      l2 = l2.substring(0, l2.length() - 4) + F("...");
    }
    tft.drawString(l1, x, yStart, 2);
    tft.drawString(l2, x, yStart + 18, 2);
  } else {
    String trimmed = text;
    while (trimmed.length() > 3 && tft.textWidth(trimmed, 2) > maxW) {
      trimmed = trimmed.substring(0, trimmed.length() - 4) + F("...");
    }
    tft.drawString(trimmed, x, yStart + 6, 2);
  }
}

void drawMissionWrappedCenter(const String& text, int yStart, uint16_t bgCol) {
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(cfg.textColor565, bgCol);
  tft.setTextPadding(228);

  if (tft.textWidth(text, 4) <= 226) {
    tft.drawString(text, 120, yStart + 4, 4);
    tft.setTextPadding(0);
    return;
  }

  int splitIdx = -1;
  int len = text.length();
  for (int i = len / 2; i < len; i++) {
    if (text[i] == ' ') {
      splitIdx = i;
      break;
    }
  }
  if (splitIdx < 0) {
    for (int i = len / 2; i >= 0; i--) {
      if (text[i] == ' ') {
        splitIdx = i;
        break;
      }
    }
  }

  if (splitIdx > 0) {
    String l1 = text.substring(0, splitIdx);
    String l2 = text.substring(splitIdx + 1);
    if (l2.length() > 26) l2 = l2.substring(0, 23) + F("...");
    tft.drawString(l1, 120, yStart + 2, 2);
    tft.drawString(l2, 120, yStart + 20, 2);
  } else {
    String trimmed = text.length() > 26 ? text.substring(0, 23) + F("...") : text;
    tft.drawString(trimmed, 120, yStart + 8, 2);
  }
  tft.setTextPadding(0);
}

bool isCoarsePrecision(const String& prec) {
  return prec.length() > 0 && prec != F("SEC") && prec != F("MIN") && prec != F("HR");
}

void formatCoarseNet(char* out, size_t outSize) {
  if (!currentLaunch.netEpoch) {
    snprintf_P(out, outSize, PSTR("TERMIN NIEUSTALONY"));
    return;
  }
  struct tm lt{};
  localtime_r(&currentLaunch.netEpoch, &lt);
  const int yr = lt.tm_year + 1900;
  const int mo = lt.tm_mon;
  const String& p = currentLaunch.netPrecision;
  if (p == F("M") || p == F("MONTH")) {
    static const char* const MONTHS_PL[12] PROGMEM = {
        "STYCZEN", "LUTY",     "MARZEC",   "KWIECIEN", "MAJ",      "CZERWIEC",
        "LIPIEC",  "SIERPIEN", "WRZESIEN", "PAZDZ.",   "LISTOPAD", "GRUDZIEN"};
    const char* mName = (mo >= 0 && mo < 12) ? MONTHS_PL[mo] : "";
    snprintf(out, outSize, "%s %04d", mName, yr);
  } else if (p == F("Q1") || p == F("Q2") || p == F("Q3") || p == F("Q4") || p == F("H1") ||
             p == F("H2")) {
    snprintf(out, outSize, "%s %04d", p.c_str(), yr);
  } else if (p == F("Y") || p == F("YEAR") || p == F("FY") || p == F("DEC")) {
    snprintf(out, outSize, "%04d", yr);
  } else if (p == F("AM") || p == F("PM")) {
    snprintf(out, outSize, "%02u.%02u.%04d %s", static_cast<unsigned>(lt.tm_mday) % 100U,
             static_cast<unsigned>(mo + 1) % 100U, static_cast<unsigned>(yr) % 10000U,
             p == F("AM") ? "RANO" : "POPOL.");
  } else {
    snprintf(out, outSize, "%02u.%02u.%04d", static_cast<unsigned>(lt.tm_mday) % 100U,
             static_cast<unsigned>(mo + 1) % 100U, static_cast<unsigned>(yr) % 10000U);
  }
}

int computeBarPercent(int64_t diff, bool isFuture) {
  if (!isFuture) return cfg.barDrain ? 0 : 100;
  constexpr double MAX_WINDOW = 604800.0;
  double ratio = static_cast<double>(diff) / MAX_WINDOW;
  if (ratio > 1.0) ratio = 1.0;
  if (ratio < 0.0) ratio = 0.0;
  int remainingPct = static_cast<int>(sqrt(ratio) * 100.0 + 0.5);
  if (diff > 0 && remainingPct < 3) remainingPct = 3;
  return cfg.barDrain ? remainingPct : (100 - remainingPct);
}

void compactStamp(char* out, size_t outSize) {
  bool stale = (WiFi.status() != WL_CONNECTED || !lastFetchOk);
  if (!lastCheckedAt) {
    snprintf_P(out, outSize, stale ? PSTR("STARE --:--") : PSTR("OK --:--"));
    return;
  }
  tm local{};
  localtime_r(&lastCheckedAt, &local);
  snprintf_P(out, outSize, stale ? PSTR("STARE %02d:%02d") : PSTR("OK %02d:%02d"),
             local.tm_hour, local.tm_min);
}

String fullStatusStamp() {
  String label =
      (WiFi.status() != WL_CONNECTED || !lastFetchOk) ? F("Ostatnie dane") : F("Odczyt");
  if (!lastCheckedAt) return label + F(": czas nieznany");
  tm local{};
  localtime_r(&lastCheckedAt, &local);
  char t[18];
  strftime(t, sizeof(t), "%d.%m %H:%M", &local);
  return label + " " + t;
}

// Draws bottom panel strictly within y=187..222 (18px bezel margin!)
void drawStyle1BottomPanel(bool forceAll = true) {
  uint16_t bg = cfg.bgColor565;
  uint16_t accent = currentAccent();
  char stamp[16];
  compactStamp(stamp, sizeof(stamp));
  uint16_t stampCol = (WiFi.status() != WL_CONNECTED || !lastFetchOk) ? COL_WARN : COL_DIM;

  if (forceAll) {
    strlcpy(previousStamp, stamp, sizeof(previousStamp));
    tft.fillRect(0, 187, 240, 36, bg);
    tft.setTextPadding(0);

    if (nextEvent.valid) {
      String nextHeader = F("KOLEJNY:");
      if (nextEvent.netEpoch > 0) {
        struct tm nlt;
        localtime_r(&nextEvent.netEpoch, &nlt);
        char nbuf[32];
        snprintf(nbuf, sizeof(nbuf), "KOLEJNY %02u.%02u %02u:%02u",
                 static_cast<unsigned>(nlt.tm_mday) % 100U,
                 static_cast<unsigned>(nlt.tm_mon + 1) % 100U,
                 static_cast<unsigned>(nlt.tm_hour) % 100U,
                 static_cast<unsigned>(nlt.tm_min) % 100U);
        nextHeader = nbuf;
      }
      tft.setTextDatum(TL_DATUM);
      tft.setTextColor(accent, bg);
      tft.drawString(nextHeader, 10, 189, 1);

      String nextLine = nextEvent.mission;
      if (nextEvent.rocket.length() > 0 && nextLine.indexOf(nextEvent.rocket) < 0) {
        nextLine = nextEvent.rocket + F(" | ") + nextLine;
      }
      while (nextLine.length() > 3 && tft.textWidth(nextLine, 2) > 220) {
        nextLine = nextLine.substring(0, nextLine.length() - 4) + F("...");
      }
      tft.setTextColor(COL_MUTED, bg);
      tft.drawString(nextLine, 10, 202, 2);
    } else {
      tft.setTextDatum(MC_DATUM);
      tft.setTextColor(COL_DIM, bg);
      tft.drawString(F("Brak kolejnego startu w API"), 120, 208, 1);
    }

    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(stampCol, bg);
    tft.drawString(stamp, 230, 189, 1);
  } else if (strcmp(stamp, previousStamp) != 0) {
    strlcpy(previousStamp, stamp, sizeof(previousStamp));
    tft.fillRect(160, 188, 74, 10, bg);
    tft.setTextDatum(TR_DATUM);
    tft.setTextPadding(0);
    tft.setTextColor(stampCol, bg);
    tft.drawString(stamp, 230, 189, 1);
  }
}

void drawStaticLayout() {
  needsStaticRedraw = false;
  resetDrawCaches();
  tft.setTextPadding(0);

  uint16_t accent = currentAccent();
  uint16_t bg = cfg.bgColor565;
  uint16_t card = cfg.cardColor565;
  RocketKind rKind = activeRocketKind();

  if (cfg.uiStyle == 0) {
    tft.fillScreen(bg);
    drawHeaderBar(accent);
    if (!currentLaunch.valid) {
      tft.setTextDatum(MC_DATUM);
      tft.setTextColor(COL_WARN, bg);
      tft.drawString(currentLaunch.lastError.length() ? currentLaunch.lastError
                                                      : String(F("Oczekiwanie na API...")),
                     120, 115, 2);
      tft.setTextDatum(BC_DATUM);
      tft.setTextColor(COL_DIM, bg);
      tft.drawString(WiFi.localIP().toString(), 120, 218, 1);
      return;
    }
    tft.setTextDatum(TC_DATUM);
    tft.setTextColor(accent, bg);
    tft.drawString(currentLaunch.rocket.substring(0, 24), 120, 42, 2);
    drawMissionWrappedCenter(currentLaunch.mission, 62, bg);

    tft.drawFastHLine(12, 186, 216, COL_DIM);
    if (currentLaunch.netEpoch > 0) {
      char buf[40];
      if (isCoarsePrecision(currentLaunch.netPrecision)) {
        char coarse[24];
        formatCoarseNet(coarse, sizeof(coarse));
        snprintf(buf, sizeof(buf), "TERMIN: %s", coarse);
      } else {
        struct tm lt{};
        localtime_r(&currentLaunch.netEpoch, &lt);
        snprintf(buf, sizeof(buf), "NET: %02u.%02u.%04u %02u:%02u",
                 static_cast<unsigned>(lt.tm_mday) % 100U,
                 static_cast<unsigned>(lt.tm_mon + 1) % 100U,
                 static_cast<unsigned>(lt.tm_year + 1900) % 10000U,
                 static_cast<unsigned>(lt.tm_hour) % 100U,
                 static_cast<unsigned>(lt.tm_min) % 100U);
      }
      tft.setTextDatum(BC_DATUM);
      tft.setTextColor(COL_MUTED, bg);
      tft.drawString(buf, 120, 207, 2);
    }
  } else if (cfg.uiStyle == 1) {
    tft.fillScreen(bg);
    static const uint8_t stars[][2] PROGMEM = {{18, 44},  {44, 84},  {210, 50}, {195, 94},
                                               {28, 166}, {220, 164}, {150, 40}};
    for (size_t i = 0; i < sizeof(stars) / sizeof(stars[0]); ++i) {
      tft.fillRect(pgm_read_byte(&stars[i][0]), pgm_read_byte(&stars[i][1]), 2, 2, COL_STAR);
    }

    drawHeaderBar(accent);

    if (!currentLaunch.valid) {
      tft.setTextDatum(MC_DATUM);
      tft.setTextColor(COL_WARN, bg);
      tft.drawString(F("Pobieram starty..."), 120, 110, 2);
      if (currentLaunch.lastError.length() > 0) {
        tft.setTextColor(COL_HOLD, bg);
        tft.drawString(currentLaunch.lastError.substring(0, 28), 120, 136, 2);
      }
      tft.setTextDatum(BC_DATUM);
      tft.setTextColor(COL_DIM, bg);
      tft.drawString(WiFi.localIP().toString(), 120, 218, 1);
      return;
    }

    drawRocketIcon(34, 67, rKind, accent, false, bg);

    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(accent, bg);
    String rUpper = currentLaunch.rocket;
    rUpper.toUpperCase();
    if (rUpper.length() > 19) rUpper = rUpper.substring(0, 18);
    tft.drawString(rUpper, 66, 37, 2);

    drawMissionWrappedLeft(currentLaunch.mission, 66, 54, 166, bg);

    static const char* const labels[4] = {"DNI", "GODZ", "MIN", "SEK"};
    for (int i = 0; i < 4; i++) {
      int bx = 10 + i * 56;
      int by = 97;
      tft.fillRoundRect(bx, by, 51, 50, 7, card);
      tft.drawRoundRect(bx, by, 51, 50, 7, (i == 3) ? accent : COL_BORDER);
      tft.setTextDatum(MC_DATUM);
      tft.setTextColor((i == 3) ? accent : COL_MUTED, card);
      tft.drawString(labels[i], bx + 25, by + 40, 1);
    }

    tft.fillRoundRect(10, 154, 220, 7, 3, COL_BORDER);

    if (currentLaunch.netEpoch > 0) {
      char buf[32];
      if (isCoarsePrecision(currentLaunch.netPrecision)) {
        char coarse[24];
        formatCoarseNet(coarse, sizeof(coarse));
        snprintf(buf, sizeof(buf), "OKNO %s", coarse);
      } else {
        struct tm lt{};
        localtime_r(&currentLaunch.netEpoch, &lt);
        snprintf(buf, sizeof(buf), "START %02u.%02u %02u:%02u",
                 static_cast<unsigned>(lt.tm_mday) % 100U,
                 static_cast<unsigned>(lt.tm_mon + 1) % 100U,
                 static_cast<unsigned>(lt.tm_hour) % 100U,
                 static_cast<unsigned>(lt.tm_min) % 100U);
      }
      tft.setTextDatum(TL_DATUM);
      tft.setTextColor(COL_MUTED, bg);
      tft.drawString(buf, 10, 167, 2);
    }
    tft.setTextDatum(TR_DATUM);
    uint16_t hintCol = COL_DIM;
    String hint = WiFi.localIP().toString();
    if (delayedId.length() && delayedId == missionId) {
      hint = F("NOWY TERMIN");
      hintCol = COL_WARN;
    }
    tft.setTextColor(hintCol, bg);
    tft.drawString(hint, 230, 171, 1);

    tft.drawFastHLine(10, 185, 220, COL_BORDER);
    drawStyle1BottomPanel(true);
  } else {
    tft.fillScreen(bg);
    tft.drawArc(120, 122, 96, 90, 40, 320, card, bg, true);

    String badge = shortStatusBadge(currentLaunch.status);
    uint16_t bCol = currentLaunch.valid ? statusColor(currentLaunch.status) : COL_MUTED;
    int bw = tft.textWidth(badge, 2) + 14;
    if (bw < 56) bw = 56;
    tft.fillRoundRect(120 - bw / 2, 4, bw, 18, 9, bCol);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_BG, bCol);
    tft.drawString(badge, 120, 13, 2);

    if (!currentLaunch.valid) {
      tft.setTextColor(COL_WARN, bg);
      tft.drawString(currentLaunch.lastError.length() ? currentLaunch.lastError
                                                      : String(F("Oczekiwanie na API...")),
                     120, 120, 2);
      return;
    }

    tft.setTextColor(accent, bg);
    String rUpper = currentLaunch.rocket;
    rUpper.toUpperCase();
    if (tft.textWidth(rUpper, 2) <= 106) {
      tft.drawString(rUpper, 120, 60, 2);
    } else {
      while (rUpper.length() > 3 && tft.textWidth(rUpper, 1) > 114) {
        rUpper = rUpper.substring(0, rUpper.length() - 4) + F("...");
      }
      tft.drawString(rUpper, 120, 60, 1);
    }

    tft.setTextColor(COL_MUTED, bg);
    String mShort = currentLaunch.mission;
    while (mShort.length() > 3 && tft.textWidth(mShort, 2) > 132) {
      mShort = mShort.substring(0, mShort.length() - 4) + F("...");
    }
    tft.drawString(mShort, 120, 78, 2);

    drawRocketIcon(120, 178, rKind, accent, false, bg);
  }
}

void drawNonStyle1Stamp() {
  char compact[16];
  compactStamp(compact, sizeof(compact));
  char stamp[36];
  if (cfg.uiStyle == 2 && currentLaunch.netEpoch > 0) {
    struct tm lt{};
    localtime_r(&currentLaunch.netEpoch, &lt);
    snprintf(stamp, sizeof(stamp), "%02u.%02u %02u:%02u | %s",
             static_cast<unsigned>(lt.tm_mday) % 100U,
             static_cast<unsigned>(lt.tm_mon + 1) % 100U,
             static_cast<unsigned>(lt.tm_hour) % 100U,
             static_cast<unsigned>(lt.tm_min) % 100U, compact);
  } else {
    IPAddress ip = WiFi.localIP();
    snprintf(stamp, sizeof(stamp), "%u.%u.%u.%u  %s", ip[0], ip[1], ip[2], ip[3], compact);
  }
  if (strcmp(stamp, previousStamp) == 0) return;
  strlcpy(previousStamp, stamp, sizeof(previousStamp));
  uint16_t bg = cfg.bgColor565;
  uint16_t col = (WiFi.status() != WL_CONNECTED || !lastFetchOk) ? COL_WARN : COL_DIM;
  tft.setTextDatum(BC_DATUM);
  tft.setTextPadding(224);
  tft.setTextColor(col, bg);
  tft.drawString(stamp, 120, 220, 1);
  tft.setTextPadding(0);
}

void updateProgressAndFlame(int64_t diff, bool isFuture, uint16_t accent, uint16_t bg,
                            uint16_t card, RocketKind rKind) {
  if (cfg.uiStyle == 0) return;
  int pct = computeBarPercent(diff, isFuture);
  if (cfg.uiStyle == 1) {
    if (pct != prevProgressPct) {
      prevProgressPct = pct;
      tft.fillRoundRect(10, 154, 220, 7, 3, COL_BORDER);
      if (pct > 0) {
        int fillW = (220 * pct) / 100;
        if (fillW < 8) fillW = 8;
        tft.fillRoundRect(10, 154, fillW, 7, 3, isFuture ? accent : COL_GO);
      }
    }
    if ((diff < 86400) && !prevFlameOn) {
      prevFlameOn = true;
      drawRocketIcon(34, 67, rKind, accent, true, bg);
    }
  } else {
    if (pct != prevProgressPct) {
      prevProgressPct = pct;
      tft.drawArc(120, 122, 96, 90, 40, 320, card, bg, true);
      if (pct > 0) {
        uint16_t endAngle = 40 + (280 * pct) / 100;
        tft.drawArc(120, 122, 96, 90, 40, endAngle, isFuture ? accent : COL_GO, bg, true);
      }
    }
    if ((diff < 86400) && !prevFlameOn) {
      prevFlameOn = true;
      drawRocketIcon(120, 178, rKind, accent, true, bg);
    }
  }
}

void drawCountdownTick() {
  if (!currentLaunch.valid) return;

  if (cfg.uiStyle == 1) {
    drawStyle1BottomPanel(false);
  } else {
    drawNonStyle1Stamp();
  }

  time_t now = time(nullptr);
  const bool hasTime = (now >= 1700000000);
  const bool coarseNet = isCoarsePrecision(currentLaunch.netPrecision);
  int64_t diff =
      hasTime ? (static_cast<int64_t>(currentLaunch.netEpoch) - static_cast<int64_t>(now)) : 0;
  PGM_P stateP = flightLabelP(currentLaunch.status);
  bool waitState =
      (!hasTime || currentLaunch.netEpoch == 0 || stateP != nullptr || coarseNet || diff < -15);

  if (prevWaitState && !waitState) {
    needsStaticRedraw = true;
    return;
  }

  if (waitState) {
    char keyBuf[28];
    if (stateP) {
      strncpy_P(keyBuf, stateP, sizeof(keyBuf) - 1);
      keyBuf[sizeof(keyBuf) - 1] = 0;
    } else if (coarseNet && currentLaunch.netEpoch > 0) {
      formatCoarseNet(keyBuf, sizeof(keyBuf));
    } else if (!hasTime) {
      snprintf_P(keyBuf, sizeof(keyBuf),
                 WiFi.status() == WL_CONNECTED ? PSTR("NO_NTP") : PSTR("OFFLINE"));
    } else {
      snprintf_P(keyBuf, sizeof(keyBuf), PSTR("WAIT"));
    }
    if (prevWaitState && strcmp(prevWaitKey, keyBuf) == 0) return;
    prevWaitState = true;
    prevFinalMode = false;
    prevFinalText[0] = 0;
    strlcpy(prevWaitKey, keyBuf, sizeof(prevWaitKey));

    const uint16_t bg = cfg.bgColor565;
    const uint16_t accent = currentAccent();
    const uint16_t col =
        (stateP && (currentLaunch.status == F("Hold") || currentLaunch.status == F("Failure") ||
                    currentLaunch.status == F("Partial Failure")))
            ? COL_HOLD
        : (stateP && (currentLaunch.status == F("Success") || currentLaunch.status == F("Deployed")))
            ? COL_GO
        : (coarseNet && !stateP) ? accent
                                 : COL_WARN;
    char line1[28];
    char line2[32];
    if (stateP) {
      strncpy_P(line1, stateP, sizeof(line1) - 1);
      line1[sizeof(line1) - 1] = 0;
      strncpy_P(line2, PSTR("Status wg Launch Library"), sizeof(line2) - 1);
    } else if (coarseNet && currentLaunch.netEpoch > 0) {
      strlcpy(line1, keyBuf, sizeof(line1));
      strncpy_P(line2, PSTR("Godzina nieustalona"), sizeof(line2) - 1);
    } else if (!hasTime) {
      strncpy_P(line1,
                WiFi.status() == WL_CONNECTED ? PSTR("OCZEKIWANIE NA CZAS") : PSTR("TRYB OFFLINE"),
                sizeof(line1) - 1);
      line1[sizeof(line1) - 1] = 0;
      strncpy_P(line2,
                WiFi.status() == WL_CONNECTED ? PSTR("Synchronizacja NTP...") : PSTR("Czekam na Wi-Fi"),
                sizeof(line2) - 1);
    } else {
      strncpy_P(line1,
                currentLaunch.netEpoch ? PSTR("MINAL PLANOWANY CZAS") : PSTR("TERMIN NIEUSTALONY"),
                sizeof(line1) - 1);
      line1[sizeof(line1) - 1] = 0;
      strncpy_P(line2, PSTR("Czekamy na potwierdzenie"), sizeof(line2) - 1);
    }
    line2[sizeof(line2) - 1] = 0;

    tft.setTextDatum(MC_DATUM);
    tft.setTextPadding(0);
    if (cfg.uiStyle == 0) {
      tft.fillRect(6, 100, 228, 82, bg);
      tft.setTextColor(col, bg);
      tft.drawString(line1, 120, 125, 2);
      tft.setTextColor(COL_MUTED, bg);
      tft.drawString(line2, 120, 152, 2);
    } else if (cfg.uiStyle == 1) {
      tft.fillRect(6, 95, 228, 69, bg);
      tft.setTextColor(col, bg);
      tft.drawString(line1, 120, 118, 2);
      tft.setTextColor(COL_MUTED, bg);
      tft.drawString(line2, 120, 144, 2);
    } else {
      tft.fillRect(42, 98, 156, 52, bg);
      tft.setTextColor(col, bg);
      tft.drawString(line1, 120, 116, 2);
      tft.setTextColor(COL_MUTED, bg);
      tft.drawString(line2, 120, 137, 1);
    }
    return;
  }

  prevWaitState = false;
  prevWaitKey[0] = 0;

  bool finalMode = (diff <= 10 && diff >= -15);
  if (prevFinalMode && !finalMode) {
    needsStaticRedraw = true;
    return;
  }

  bool isFuture = diff > 0;
  uint16_t accent = currentAccent();
  uint16_t bg = cfg.bgColor565;
  uint16_t card = cfg.cardColor565;
  uint16_t txt = cfg.textColor565;
  RocketKind rKind = activeRocketKind();

  if (finalMode) {
    char finalBuf[12];
    if (diff > 0) {
      snprintf(finalBuf, sizeof(finalBuf), "%ld", static_cast<long>(diff));
    } else {
      snprintf_P(finalBuf, sizeof(finalBuf), PSTR("LIFTOFF!"));
    }

    if (!prevFinalMode || strcmp(finalBuf, prevFinalText) != 0) {
      const bool enteringFinal = !prevFinalMode;
      const bool isLiftoff = (diff <= 0);
      const bool enteringLiftoff = isLiftoff && (strcmp(prevFinalText, "LIFTOFF!") != 0);
      prevFinalMode = true;
      strlcpy(prevFinalText, finalBuf, sizeof(prevFinalText));

      tft.setTextDatum(MC_DATUM);
      if (cfg.uiStyle == 0) {
        if (enteringFinal || enteringLiftoff) {
          tft.fillRect(6, 100, 228, 84, bg);
          if (!isLiftoff) {
            tft.setTextPadding(0);
            tft.setTextColor(COL_MUTED, bg);
            tft.drawString(F("T- MINUS"), 120, 110, 2);
          }
        }
        if (isLiftoff) {
          tft.setTextPadding(0);
          tft.setTextColor(COL_GO, bg);
          tft.drawString(finalBuf, 120, 140, 4);
        } else {
          tft.setTextPadding(84);
          tft.setTextColor(diff <= 3 ? COL_ORANGE : accent, bg);
          tft.drawString(finalBuf, 120, 148, 6);
        }
      } else if (cfg.uiStyle == 1) {
        if (enteringFinal && !isLiftoff) {
          tft.fillRect(8, 95, 224, 52, bg);
          tft.fillRoundRect(10, 95, 220, 52, 8, card);
        }
        if (isLiftoff) {
          if (enteringLiftoff) {
            uint16_t goBg = rgb565(7, 34, 19);
            tft.fillRoundRect(10, 95, 220, 52, 8, goBg);
            tft.drawRoundRect(10, 95, 220, 52, 8, COL_GO);
            tft.setTextPadding(0);
            tft.setTextColor(COL_GO, goBg);
            tft.drawString(finalBuf, 120, 122, 4);
          }
        } else {
          tft.drawRoundRect(10, 95, 220, 52, 8, diff <= 3 ? COL_ORANGE : accent);
          tft.setTextPadding(84);
          tft.setTextColor(diff <= 3 ? COL_ORANGE : txt, card);
          tft.drawString(finalBuf, 120, 122, 6);
        }
      } else {
        if (enteringFinal || enteringLiftoff) {
          tft.fillRect(46, 98, 148, 52, bg);
        }
        if (isLiftoff) {
          if (enteringLiftoff) {
            tft.setTextPadding(0);
            tft.setTextColor(COL_GO, bg);
            tft.drawString(finalBuf, 120, 122, 4);
          }
        } else {
          tft.setTextPadding(84);
          tft.setTextColor(diff <= 3 ? COL_ORANGE : txt, bg);
          tft.drawString(finalBuf, 120, 122, 6);
        }
      }
      tft.setTextPadding(0);
    }

    updateProgressAndFlame(diff, isFuture, accent, bg, card, rKind);
    return;
  }

  prevFinalMode = false;
  prevFinalText[0] = 0;

  int64_t absDiff = isFuture ? diff : -diff;
  uint32_t days = static_cast<uint32_t>(absDiff / 86400);
  uint32_t rem = static_cast<uint32_t>(absDiff % 86400);
  uint32_t hrs = rem / 3600;
  uint32_t mins = (rem % 3600) / 60;
  uint32_t secs = rem % 60;

  if (cfg.uiStyle == 0) {
    char daysBuf[24];
    if (!isFuture)
      snprintf(daysBuf, sizeof(daysBuf), "T+ LIFTOFF");
    else if (days == 0)
      snprintf(daysBuf, sizeof(daysBuf), "T- LAUNCH DAY");
    else if (days == 1)
      snprintf(daysBuf, sizeof(daysBuf), "T- 1 DAY");
    else
      snprintf(daysBuf, sizeof(daysBuf), "T- %lu DAYS", static_cast<unsigned long>(days));

    char timeBuf[16];
    snprintf(timeBuf, sizeof(timeBuf), "%02lu:%02lu:%02lu", static_cast<unsigned long>(hrs),
             static_cast<unsigned long>(mins), static_cast<unsigned long>(secs));

    if (strcmp(daysBuf, prevClassicDays) != 0) {
      strlcpy(prevClassicDays, daysBuf, sizeof(prevClassicDays));
      tft.setTextDatum(MC_DATUM);
      tft.setTextPadding(220);
      tft.setTextColor(isFuture ? (days == 0 ? COL_GO : accent) : COL_HOLD, bg);
      tft.drawString(daysBuf, 120, 120, 4);
    }
    if (strcmp(timeBuf, prevClassicTime) != 0) {
      strlcpy(prevClassicTime, timeBuf, sizeof(prevClassicTime));
      tft.setTextDatum(MC_DATUM);
      tft.setTextPadding(232);
      tft.setTextColor(isFuture ? txt : COL_HOLD, bg);
      tft.drawString(timeBuf, 120, 162, 6);
    }
  } else if (cfg.uiStyle == 1) {
    uint32_t vals[4] = {days > 99 ? 99 : days, hrs, mins, secs};
    for (int i = 0; i < 4; i++) {
      char buf[8];
      snprintf(buf, sizeof(buf), "%02lu", static_cast<unsigned long>(vals[i]));
      if (strcmp(buf, prevTiles[i]) != 0) {
        strlcpy(prevTiles[i], buf, sizeof(prevTiles[i]));
        int bx = 10 + i * 56;
        int by = 97;
        tft.setTextDatum(MC_DATUM);
        tft.setTextPadding(42);
        tft.setTextColor(isFuture ? txt : COL_HOLD, card);
        tft.drawString(buf, bx + 25, by + 19, 4);
      }
    }
    updateProgressAndFlame(diff, isFuture, accent, bg, card, rKind);
  } else {
    char mainBuf[24];
    char secBuf[16];
    if (days > 0 && isFuture) {
      snprintf(mainBuf, sizeof(mainBuf), "%lud %02lu:%02lu", static_cast<unsigned long>(days),
               static_cast<unsigned long>(hrs), static_cast<unsigned long>(mins));
      snprintf(secBuf, sizeof(secBuf), ":%02lu", static_cast<unsigned long>(secs));
    } else {
      snprintf(mainBuf, sizeof(mainBuf), "%02lu:%02lu:%02lu", static_cast<unsigned long>(hrs),
               static_cast<unsigned long>(mins), static_cast<unsigned long>(secs));
      snprintf(secBuf, sizeof(secBuf), isFuture ? "T- MINUS" : "LIFTOFF!");
    }

    if (strcmp(mainBuf, prevOrbitalMain) != 0) {
      strlcpy(prevOrbitalMain, mainBuf, sizeof(prevOrbitalMain));
      tft.setTextDatum(MC_DATUM);
      tft.setTextPadding(170);
      tft.setTextColor(isFuture ? txt : COL_GO, bg);
      tft.drawString(mainBuf, 120, 114, 4);
    }
    if (strcmp(secBuf, prevOrbitalSec) != 0) {
      strlcpy(prevOrbitalSec, secBuf, sizeof(prevOrbitalSec));
      tft.setTextDatum(MC_DATUM);
      tft.setTextPadding(96);
      tft.setTextColor(accent, bg);
      tft.drawString(secBuf, 120, 139, 2);
    }
    updateProgressAndFlame(diff, isFuture, accent, bg, card, rKind);
  }
  tft.setTextPadding(0);
}

// --- Launch Library 2 API Queries & Lightweight Streaming ---
String launchQuery(PGM_P hostP) {
  String url = String(F("https://")) + FPSTR(hostP) + F("/2.3.0/launches/");
  if (lookingUpMission) {
    return url + F("?mode=normal&id=") + missionId;
  }
  url += F("upcoming/?limit=5&mode=normal&ordering=net&hide_recent_previous=true");
  if (prefs.ids[0]) url += String(F("&lsp__id=")) + prefs.ids;
  if (scanOffset) url += String(F("&offset=")) + String(scanOffset);
  return url;
}

bool fetchFromHost(PGM_P hostP, const char* url, int& outHttpCode, uint32_t& outRetrySec) {
  outHttpCode = 0;
  outRetrySec = 1800;

  String hostName = FPSTR(hostP);
  uint32_t freeHeap = ESP.getFreeHeap();
  uint32_t maxBlk = ESP.getMaxFreeBlockSize();
  Serial.printf_P(PSTR("Fetch %s heap=%u blk=%u\n"), hostName.c_str(), freeHeap, maxBlk);
  if (freeHeap < 23500 || maxBlk < 16800) {
    currentLaunch.lastError = String(F("RAM ")) + String(freeHeap) + "/" + String(maxBlk);
    if (ramRejectCount < 255) ++ramRejectCount;
    return false;
  }
  ramRejectCount = 0;

  JsonDocument doc;
  {
    BearSSL::WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(15000);
    client.setBufferSizes(16384, 512);

    HTTPClient http;
    http.useHTTP10(true);
    http.setTimeout(15000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    http.setUserAgent(F("SmallTV-SpaceX/2.1"));

    const char* headerKeys[] = {"Retry-After"};
    http.collectHeaders(headerKeys, 1);

    if (!http.begin(client, url)) {
      currentLaunch.lastError = F("HTTP begin err");
      return false;
    }

    outHttpCode = http.GET();
    if (outHttpCode == 429) {
      String ra = http.header("Retry-After");
      long parsed = ra.toInt();
      if (parsed >= 60 && parsed <= 7200) {
        outRetrySec = static_cast<uint32_t>(parsed + 60);
      }
      currentLaunch.lastError = String(F("HTTP 429 (")) + FPSTR(hostP) + ")";
      http.end();
      return false;
    }

    if (outHttpCode != HTTP_CODE_OK) {
      currentLaunch.lastError =
          String(F("HTTP ")) + String(outHttpCode) + F(" H:") + String(ESP.getFreeHeap());
      http.end();
      return false;
    }

    JsonDocument filter;
    filter[F("next")] = true;
    auto entry = filter[F("results")][0].to<JsonObject>();
    entry[F("id")] = true;
    entry[F("name")] = true;
    entry[F("net")] = true;
    entry[F("net_precision")][F("abbrev")] = true;
    entry[F("launch_service_provider")][F("name")] = true;
    entry[F("rocket")][F("configuration")][F("name")] = true;
    entry[F("status")][F("name")] = true;
    entry[F("status")][F("abbrev")] = true;

    DirectClientStream stream(http.getStream(), 15000, http.getSize());
    auto err = deserializeJson(doc, stream, DeserializationOption::Filter(filter),
                               DeserializationOption::NestingLimit(16));
    http.end();
    if (err) {
      currentLaunch.lastError = String(F("JSON: ")) + err.c_str();
      return false;
    }
  }

  JsonArray results = doc[F("results")].as<JsonArray>();
  if (results.isNull()) {
    currentLaunch.lastError = F("Empty results");
    return false;
  }

  time_t now = time(nullptr);
  size_t chosenIdx = results.size();
  if (lookingUpMission) {
    for (size_t i = 0; i < results.size(); ++i) {
      const char* id = results[i][F("id")] | "";
      if (missionId == id) {
        chosenIdx = i;
        break;
      }
    }
    if (chosenIdx == results.size()) {
      currentLaunch.lastError = F("Oczekiwanie na status misji");
      needsStaticRedraw = true;
      return false;
    }
  }

  for (size_t i = 0; !lookingUpMission && i < results.size(); i++) {
    const char* netStr = results[i][F("net")] | "";
    time_t ep = parseIsoUtcToEpoch(netStr);
    String candidateStatus = results[i][F("status")][F("abbrev")] | "";
    if (finalStatus(candidateStatus)) continue;
    bool newerSoon = false;
    if (now >= 1700000000 && ep > 0 && ep < now && i + 1 < results.size()) {
      String nextSt = results[i + 1][F("status")][F("abbrev")] | "";
      time_t nextEp = parseIsoUtcToEpoch(results[i + 1][F("net")] | "");
      newerSoon = (!finalStatus(nextSt) && nextEp >= now && nextEp <= now + 1800);
    }
    if ((ep > 0 || !candidateStatus.length() || candidateStatus == F("TBD") ||
         candidateStatus == F("TBC")) &&
        (ep == 0 || now < 1700000000 || ep >= now - (newerSoon ? 0 : 600))) {
      chosenIdx = i;
      break;
    }
  }

  if (chosenIdx == results.size()) {
    missionId = "";
    bool more = !doc[F("next")].isNull() && results.size();
    scanOffset = more ? scanOffset + results.size() : 0;
    if (!more) clearLaunchCache();
    lastCheckedAt = 0;
    clearLaunchState(true);
    currentLaunch.lastError =
        more ? F("Szukam kolejnych startow") : F("Brak pasujacych startow");
    needsStaticRedraw = true;
    return true;
  }

  scanOffset = 0;
  JsonObject chosen = results[chosenIdx];
  String receivedId = chosen[F("id")] | "";
  if (lookingUpMission && receivedId != missionId) {
    currentLaunch.lastError = F("Brak potwierdzenia misji");
    return false;
  }

  time_t revised = parseIsoUtcToEpoch(chosen[F("net")] | "");
  if (receivedId == missionId && currentLaunch.valid && revised != currentLaunch.netEpoch) {
    delayedId = receivedId;
  }
  if (missionId != receivedId) delayedId = "";
  missionId = uuidValid(receivedId) ? receivedId : String();

  String fullName = chosen[F("name")] | "Unknown Mission";
  String agencyName = chosen[F("launch_service_provider")][F("name")] | "";
  String st = chosen[F("status")][F("abbrev")] | "";
  if (st.length() == 0) st = chosen[F("status")][F("name")] | "TBD";
  String netIso = chosen[F("net")] | "";
  String netPrec = chosen[F("net_precision")][F("abbrev")] | "";
  netPrec.trim();
  netPrec.toUpperCase();
  time_t netEp = parseIsoUtcToEpoch(netIso.c_str());

  String rName, mName;
  splitRocketAndMission(fullName, chosen[F("rocket")][F("configuration")][F("name")] | "Rakieta",
                        rName, mName);

  bool uiChanged = !currentLaunch.valid || currentLaunch.agency != agencyName ||
                   currentLaunch.rocket != rName || currentLaunch.mission != mName ||
                   currentLaunch.status != st || currentLaunch.netEpoch != netEp ||
                   currentLaunch.netPrecision != netPrec;

  currentLaunch.valid = true;
  currentLaunch.agency = agencyName;
  currentLaunch.rocket = rName;
  currentLaunch.mission = mName;
  currentLaunch.status = st;
  currentLaunch.netIso = netIso;
  currentLaunch.netPrecision = netPrec;
  currentLaunch.netEpoch = netEp;
  currentLaunch.sourceHost = String(FPSTR(hostP));
  currentLaunch.lastError = "";
  currentLaunch.lastFetchMs = millis();
  lastCheckedAt = now >= 1700000000 ? now : 0;

  size_t following = chosenIdx + 1;
  while (following < results.size() &&
         (finalStatus(results[following][F("status")][F("abbrev")] | "") ||
          parseIsoUtcToEpoch(results[following][F("net")] | "") < netEp)) {
    ++following;
  }
  if (following < results.size()) {
    JsonObject nextObj = results[following];
    String nFull = nextObj[F("name")] | "";
    String nRCfg = nextObj[F("rocket")][F("configuration")][F("name")] | "Rakieta";
    String nIso = nextObj[F("net")] | "";
    String nR, nM;
    splitRocketAndMission(nFull, nRCfg, nR, nM);
    time_t nEp = parseIsoUtcToEpoch(nIso.c_str());
    bool nVal = nM.length() > 0;
    if (nextEvent.valid != nVal || nextEvent.rocket != nR || nextEvent.mission != nM ||
        nextEvent.netEpoch != nEp) {
      uiChanged = true;
    }
    nextEvent.valid = nVal;
    nextEvent.rocket = nR;
    nextEvent.mission = nM;
    nextEvent.netEpoch = nEp;
  } else if (!lookingUpMission) {
    if (nextEvent.valid) uiChanged = true;
    nextEvent.valid = false;
  }

  saveLaunchCache();
  if (uiChanged) needsStaticRedraw = true;
  return true;
}

bool followingMission(time_t utc) {
  if (!currentLaunch.valid || !uuidValid(missionId) || finalStatus(currentLaunch.status)) {
    return false;
  }
  if (!currentLaunch.netEpoch) return true;
  if (utc >= 1700000000) {
    if (utc > currentLaunch.netEpoch + 15 && nextEvent.valid &&
        nextEvent.netEpoch > currentLaunch.netEpoch && utc >= nextEvent.netEpoch - 1800) {
      return false;
    }
    const time_t maxWaitSec =
        (currentLaunch.status == F("Hold") || currentLaunch.status == F("In Flight"))
            ? 21600
            : static_cast<time_t>(cfg.postWaitMinutes) * 60;
    if (utc > currentLaunch.netEpoch + maxWaitSec) return false;
    return currentLaunch.status == F("Hold") || utc >= currentLaunch.netEpoch - 900;
  }
  return currentLaunch.status == F("Hold");
}

bool fetchNextLaunch() {
  lastFetchAttemptMs = millis();
  if (WiFi.status() != WL_CONNECTED) {
    currentLaunch.lastError = F("No WiFi");
    lastFetchOk = false;
    return false;
  }

  time_t utc = time(nullptr);
  lookingUpMission = followingMission(utc);

  int httpCode = 0;
  uint32_t retrySec = 1800;

  if (!llInCooldown() && llApiReady()) {
    haveLlRequest = true;
    lastLlRequestMs = millis();
    String llUrl = launchQuery(LL2_HOST);
    if (fetchFromHost(LL2_HOST, llUrl.c_str(), httpCode, retrySec)) {
      lastFetchOk = true;
      return true;
    }
    if (httpCode == 429) {
      llCooldownStartMs = millis();
      llCooldownDurMs = retrySec * 1000UL;
    }
  }

  if (!currentLaunch.valid &&
      (lastDevFetchMs == 0 || (millis() - lastDevFetchMs >= 5000UL))) {
    lastDevFetchMs = millis();
    String devUrl = launchQuery(LLDEV_HOST);
    if (fetchFromHost(LLDEV_HOST, devUrl.c_str(), httpCode, retrySec)) {
      lastFetchOk = true;
      return true;
    }
  }

  lastFetchOk = false;
  if (ramRejectCount >= 6) {
    Serial.println(F("Heap fragmented, rebooting to recover contiguous TLS block..."));
    delay(100);
    ESP.restart();
  }
  return false;
}

// --- Web Dashboard (streamed directly from PROGMEM to minimize RAM) ---
static const char HTML_HEAD[] PROGMEM = R"rawliteral(<!DOCTYPE html><html lang="pl"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SpaceX SmallTV</title>
<style>
body{font-family:system-ui,sans-serif;background:#0b0e14;color:#e6edf3;margin:0;padding:20px}
.card{max-width:480px;margin:0 auto 16px;background:#161b22;border:1px solid #30363d;border-radius:12px;padding:18px}
h1{margin:0 0 8px;font-size:20px;color:#38bdf8}
h2{margin:0 0 10px;font-size:15px;color:#93c5fd}
.muted{color:#8b949e;font-size:13px}
label{display:block;margin:12px 0 4px;font-size:14px}
label.chk{display:flex;align-items:center;gap:8px;margin:8px 0;cursor:pointer}
input[type=range],select,input[type=number],input[type=text]{width:100%;padding:8px;border-radius:6px;border:1px solid #30363d;background:#0d1117;color:#fff;box-sizing:border-box}
.cgrid{display:grid;grid-template-columns:1fr 1fr;gap:10px}
.cbox{display:flex;align-items:center;gap:8px;background:#0d1117;border:1px solid #30363d;border-radius:6px;padding:6px 10px}
input[type=color]{width:34px;height:28px;border:none;background:none;cursor:pointer;padding:0}
.presets,.row{display:flex;gap:8px;flex-wrap:wrap;margin-top:10px}
.preset,.btn-sm{padding:6px 10px;font-size:12px;border-radius:6px;border:1px solid #30363d;background:#21262d;color:#e6edf3;cursor:pointer}
button.main,a.btn,button.btn{flex:1;text-align:center;padding:10px 14px;border:none;border-radius:8px;background:#0284c7;color:#fff;font-weight:600;text-decoration:none;cursor:pointer;font-size:14px}
.btn-warn{background:#b45309}
.btn-danger{background:#b91c1c}
#agencyHits{max-height:170px;overflow-y:auto;margin-top:6px;padding-left:2px}
</style>
<script>
function setPreset(autoAcc,bg,card,acc,txt){
  document.getElementById('autoacc').value = autoAcc;
  document.getElementById('c_bg').value = bg;
  document.getElementById('c_card').value = card;
  document.getElementById('c_acc').value = acc;
  document.getElementById('c_txt').value = txt;
}
</script>
</head><body><div class="card">
<h1>SpaceX SmallTV-Ultra</h1>
)rawliteral";

static const char HTML_PRESETS[] PROGMEM = R"rawliteral(<div class='presets'>
<button type='button' class='preset' onclick="setPreset('1','#05080f','#0f172a','#00a8f3','#ffffff')">SpaceX Domyslny</button>
<button type='button' class='preset' onclick="setPreset('0','#000000','#141414','#f97316','#ffffff')">Starship Pomarancz</button>
<button type='button' class='preset' onclick="setPreset('0','#020a04','#071a0c','#22c55e','#dcfce7')">Matrix Zielony</button>
<button type='button' class='preset' onclick="setPreset('0','#0a0412','#1b0f2e','#e879f9','#faf5ff')">Cyberpunk</button>
<button type='button' class='preset' onclick="setPreset('0','#000000','#111111','#ffffff','#ffffff')">Czysta Biel</button>
</div>
)rawliteral";

static const char HTML_AGENCY_UI[] PROGMEM = R"rawliteral(<div style="margin-top:8px">
<div class="row" style="margin-top:0">
<input id="agencyName" type="text" style="flex:1" placeholder="Nazwa operatora, np. Rocket Lab">
<button type="button" class="btn-sm" id="agencyFind">Szukaj</button>
<button type="button" class="btn-sm" id="agencyAll">Wszystkie</button>
</div>
<div id="agencyHint" class="muted" style="margin-top:6px"></div>
<div id="agencyHits"></div></div>
<script>
(()=>{
const el=id=>document.getElementById(id), ids=el('agencyIds'), hits=el('agencyHits'), hint=el('agencyHint');
const selected=()=>ids.value.split(',').filter(Boolean);
const names=new Map();
const known={'121':'SpaceX','147':'Rocket Lab','124':'United Launch Alliance','141':'Blue Origin','115':'Arianespace'};
try {Object.assign(known,JSON.parse(localStorage.getItem('launchProviders')||'{}'));} catch(e){}
function show(){
 hints(); hits.replaceChildren();
 for(const [id,name] of Object.entries(known)){
  if(!selected().includes(id)&&!names.has(id)&&!['121','147','124','141','115'].includes(id))continue;
  const label=document.createElement('label');label.className='chk';
  const box=document.createElement('input');box.type='checkbox';box.checked=selected().includes(id);
  box.onchange=()=>{const next=new Set(selected());if(box.checked)next.add(id);else next.delete(id);
   const value=[...next].join(',');if(value.length>111){box.checked=false;hint.textContent='Limit pamieci wyboru';return;}
   ids.value=value;hints();};
  label.append(box,document.createTextNode(name+' (#'+id+')'));hits.append(label);
 }
}
function hints(){hint.textContent=selected().length?'Wybrane: '+selected().map(i=>known[i]||('#'+i)).join(', '):'Wszystkie agencje';}
el('agencyAll').onclick=()=>{ids.value='';show();};ids.oninput=show;
el('agencyFind').onclick=async()=>{
 const q=el('agencyName').value.trim();if(!q)return;
 hint.textContent='Szukam...';
 const fetchAg=async host=>{
  const u=new URL('https://'+host+'/2.3.0/agencies/');
  u.search=new URLSearchParams({search:q,mode:'list',limit:'25'});
  const r=await fetch(u);if(!r.ok)throw Error(r.status);return r.json();
 };
 try{
  let data;
  try{data=await fetchAg('ll.thespacedevs.com');}
  catch(e){data=await fetchAg('lldev.thespacedevs.com');}
  names.clear();
  for(const item of data.results){known[item.id]=item.name;names.set(String(item.id),item.name);}
  try{localStorage.setItem('launchProviders',JSON.stringify(known));}catch(e){}
  show();if(!data.results.length)hint.textContent='Brak wynikow. Podaj inna nazwe.';
 }catch(e){hint.textContent='Katalog niedostepny. Wpisz ID recznie (np. 121).';}
};show();})();
</script>
)rawliteral";

static const char MODEL_NAMES[] PROGMEM =
    "Uniwersalna|Electron|Neutron|Ariane|Vega|Vulcan|Atlas|New Glenn|Sojuz|H3|Long March|PSLV|"
    "LVM3|Firefly Alpha";

String htmlText(String value) {
  value.replace("&", "&amp;");
  value.replace("<", "&lt;");
  value.replace(">", "&gt;");
  value.replace("\"", "&quot;");
  return value;
}

void sendDashboardHtml() {
  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, F("text/html"), emptyString);
  server.sendContent_P(HTML_HEAD);

  String s;
  s.reserve(512);
  if (currentLaunch.valid) s += String(F("<p class='muted'>")) + fullStatusStamp() + F("</p>");
  s += String(F("<p><strong>Agencja:</strong> ")) + htmlText(currentLaunch.agency) + F("<br>");
  s += String(F("<strong>Rakieta:</strong> ")) + htmlText(currentLaunch.rocket) + F("<br>");
  s += String(F("<strong>Misja:</strong> ")) + htmlText(currentLaunch.mission) + F("<br>");
  s += String(F("<strong>Status:</strong> ")) + htmlText(currentLaunch.status) + F("<br>");
  s += String(F("<strong>NET (UTC):</strong> ")) + htmlText(currentLaunch.netIso) + F("</p>");
  server.sendContent(s);

  s = "";
  if (nextEvent.valid) {
    s += String(F("<p class='muted'><strong>Kolejny start:</strong> ")) +
         htmlText(nextEvent.rocket) + F(" | ") + htmlText(nextEvent.mission) + F("</p>");
  }
  if (currentLaunch.sourceHost.length() > 0) {
    s += String(F("<p class='muted'>Zrodlo: ")) + htmlText(currentLaunch.sourceHost);
    if (llInCooldown()) {
      unsigned long remMin = (llCooldownDurMs - (millis() - llCooldownStartMs)) / 60000UL + 1;
      s += String(F(" (limit ll.thespacedevs.com, powrot za ~")) + String(remMin) + F(" min)");
    }
    s += F("</p>");
  }
  if (currentLaunch.lastError.length() > 0) {
    s += String(F("<p style='color:#f87171'>Ostatni komunikat: ")) +
         htmlText(currentLaunch.lastError) + F("</p>");
  }
  s += String(F("<p class='muted'>Wolny RAM: ")) + String(ESP.getFreeHeap()) + F(" B (blok: ") +
       String(ESP.getMaxFreeBlockSize()) + F(" B) | Reset: ") +
       htmlText(ESP.getResetReason()) + F("</p>");
  s += F("<div class='row'><a class='btn' href='/refresh'>Odswiez API teraz</a>"
         "<a class='btn btn-warn' href='/update'>Aktualizacja OTA (.bin)</a></div></div>");
  server.sendContent(s);

  s = F("<div class='card'><form method='POST' action='/save'><h2>Wyglad i kolory</h2>");
  s += F("<label>Styl graficzny ekranu:</label><select name='style'>");
  s += String(F("<option value='1'")) + (cfg.uiStyle == 1 ? F(" selected") : F("")) +
       F(">Mission Control (Rakieta + Kafelki + Kolejny start)</option>");
  s += String(F("<option value='2'")) + (cfg.uiStyle == 2 ? F(" selected") : F("")) +
       F(">Orbital HUD (Pierscien)</option>");
  s += String(F("<option value='0'")) + (cfg.uiStyle == 0 ? F(" selected") : F("")) +
       F(">Klasyczny czysty</option></select>");

  s += F("<label>Pasek postepu:</label><select name='drain'>");
  s += String(F("<option value='1'")) + (cfg.barDrain ? F(" selected") : F("")) +
       F(">Zmniejsza sie do zera (ubywa czasu)</option>");
  s += String(F("<option value='0'")) + (!cfg.barDrain ? F(" selected") : F("")) +
       F(">Rosnie do 100% (ladowanie do startu)</option></select>");
  server.sendContent(s);

  s = F("<label>Ikona rakiety (auto z API albo podglad):</label><select name='icon'>");
  s += String(F("<option value='0'")) + (cfg.iconOverride == 0 ? F(" selected") : F("")) +
       F(">Auto (wg nazwy rakiety z API)</option>");
  s += String(F("<option value='1'")) + (cfg.iconOverride == 1 ? F(" selected") : F("")) +
       F(">Falcon 9</option>");
  s += String(F("<option value='2'")) + (cfg.iconOverride == 2 ? F(" selected") : F("")) +
       F(">Falcon Heavy (3 boostery)</option>");
  s += String(F("<option value='3'")) + (cfg.iconOverride == 3 ? F(" selected") : F("")) +
       F(">Starship</option>");
  s += String(F("<option value='4'")) + (cfg.iconOverride == 4 ? F(" selected") : F("")) +
       F(">Crew / Cargo Dragon</option>");
  String allModels = FPSTR(MODEL_NAMES);
  int startPos = 0;
  unsigned idx = 0;
  while (startPos < static_cast<int>(allModels.length())) {
    int sep = allModels.indexOf('|', startPos);
    if (sep < 0) sep = allModels.length();
    unsigned val = RKT_GENERIC + idx++;
    s += String(F("<option value='")) + String(val) + "'" +
         (cfg.iconOverride == val ? F(" selected>") : F(">")) +
         allModels.substring(startPos, sep) + F("</option>");
    startPos = sep + 1;
  }
  s += F("</select><label>Tryb akcentu:</label><select id='autoacc' name='autoacc'>");
  s += String(F("<option value='1'")) + (cfg.autoAccent ? F(" selected") : F("")) +
       F(">Auto (wg typu rakiety)</option>");
  s += String(F("<option value='0'")) + (!cfg.autoAccent ? F(" selected") : F("")) +
       F(">Wlasny kolor akcentu (ponizej)</option></select>");
  server.sendContent(s);

  server.sendContent_P(HTML_PRESETS);

  s = F("<div class='cgrid' style='margin-top:10px'>");
  s += String(F("<div class='cbox'><input id='c_acc' type='color' name='c_acc' value='")) +
       rgb565ToHex(cfg.accentColor565) +
       F("' onchange=\"document.getElementById('autoacc').value='0'\"><span>Akcent</span></div>");
  s += String(F("<div class='cbox'><input id='c_txt' type='color' name='c_txt' value='")) +
       rgb565ToHex(cfg.textColor565) + F("'><span>Tekst / Cyfry</span></div>");
  s += String(F("<div class='cbox'><input id='c_bg' type='color' name='c_bg' value='")) +
       rgb565ToHex(cfg.bgColor565) + F("'><span>Tlo</span></div>");
  s += String(F("<div class='cbox'><input id='c_card' type='color' name='c_card' value='")) +
       rgb565ToHex(cfg.cardColor565) + F("'><span>Kafelki / Pasek</span></div></div>");

  s += String(F("<label>Jasnosc w dzien (<span>")) + String(cfg.brightness) + F("%</span>):</label>");
  s += String(F("<input type='range' name='brightness' min='5' max='100' value='")) +
       String(cfg.brightness) +
       F("' oninput=\"this.previousElementSibling.querySelector('span').textContent=this.value+'%'\">");
  s += String(F("<label class='chk'><input type='checkbox' name='night' value='1'")) +
       (cfg.nightMode ? F(" checked") : F("")) +
       F("> Tryb nocny (auto przyciemnianie wg czasu)</label>");
  s += String(F("<label>Jasnosc w nocy (<span>")) + String(cfg.nightBrightness) +
       F("%</span>, 0% = wygaszony):</label>");
  s += String(F("<input type='range' name='nbright' min='0' max='100' value='")) +
       String(cfg.nightBrightness) +
       F("' oninput=\"this.previousElementSibling.querySelector('span').textContent=this.value+'%'\">");
  s += F("<div class='cgrid'><div><label style='margin-top:4px'>Noc od (godz.):</label><select name='nstart'>");
  for (int h = 0; h < 24; h++) {
    char hb[8];
    snprintf(hb, sizeof(hb), "%02d:00", h);
    s += String(F("<option value='")) + String(h) + "'" +
         (cfg.nightStartHour == h ? F(" selected") : F("")) + ">" + hb + F("</option>");
  }
  s += F("</select></div><div><label style='margin-top:4px'>Noc do (godz.):</label><select name='nend'>");
  for (int h = 0; h < 24; h++) {
    char hb[8];
    snprintf(hb, sizeof(hb), "%02d:00", h);
    s += String(F("<option value='")) + String(h) + "'" +
         (cfg.nightEndHour == h ? F(" selected") : F("")) + ">" + hb + F("</option>");
  }
  s += F("</select></div></div>");
  s += F("<label>Obrot ekranu (Rotation):</label><select name='rotation'>");
  for (int i = 0; i < 4; i++) {
    s += String(F("<option value='")) + String(i) + "'" +
         (cfg.rotation == i ? F(" selected") : F("")) + ">" + String(i * 90) + F("&deg;</option>");
  }
  s += F("</select><label>Inwersja kolorow:</label><select name='invert'>");
  s += String(F("<option value='1'")) + (cfg.invertColors ? F(" selected") : F("")) +
       F(">Wlaczona (domyslnie)</option>");
  s += String(F("<option value='0'")) + (!cfg.invertColors ? F(" selected") : F("")) +
       F(">Wylaczona</option></select>");
  s += String(F("<label>Agencje startowe (puste = wszystkie):</label>"
                "<input id='agencyIds' type='text' name='agencyIds' maxlength='111' value='")) +
       htmlText(String(prefs.ids)) + F("' placeholder='ID agencji, np. 121'>");
  server.sendContent(s);

  server.sendContent_P(HTML_AGENCY_UI);

  s = String(F("<label>Odswiezanie API (minuty, min 10):</label>"
                "<input type='number' name='poll' min='10' max='120' value='")) +
      String(cfg.pollMinutes) + F("'>");
  s += F("<label>Czekaj po starcie na potwierdzenie (gdy brak kolejnego):</label><select name='postwait'>");
  const uint16_t waitOpts[] = {15, 30, 60, 120, 360};
  for (uint16_t w : waitOpts) {
    s += String(F("<option value='")) + String(w) + "'" +
         (cfg.postWaitMinutes == w ? F(" selected") : F("")) + ">" +
         (w == 360 ? String(F("6 godzin (maks.)")) : String(w) + F(" minut")) +
         (w == 30 ? F(" (domyslnie)") : F("")) + F("</option>");
  }
  s += F("</select>");
  s += F("<div class='row'><button class='main' type='submit'>Zapisz i zastosuj na ekranie</button>"
         "</div></form>");
  s += F("<form method='POST' action='/resetwifi' class='row' "
         "onsubmit=\"return confirm('Zresetowac Wi-Fi i wlaczyc punkt dostepowy SpaceX-TV-Setup?')\">"
         "<button type='submit' class='btn btn-danger'>Zmien / Resetuj Wi-Fi</button></form>"
         "</div></body></html>");
  server.sendContent(s);
  server.sendContent_P(PSTR(""));
}

void setupWebServer() {
  server.on(F("/"), HTTP_GET, sendDashboardHtml);

  server.on(F("/refresh"), HTTP_GET, []() {
    forceFetch = true;
    server.sendHeader(F("Location"), F("/"));
    server.send(302, F("text/plain"), F("Refreshing..."));
  });

  server.on(F("/save"), HTTP_POST, []() {
    if (server.hasArg(F("style"))) cfg.uiStyle = constrain(server.arg(F("style")).toInt(), 0, 2);
    if (server.hasArg(F("drain"))) cfg.barDrain = server.arg(F("drain")).toInt() != 0 ? 1 : 0;
    if (server.hasArg(F("icon"))) {
      cfg.iconOverride = constrain(server.arg(F("icon")).toInt(), 0L, static_cast<long>(RKT_ALPHA));
    }
    if (server.hasArg(F("autoacc"))) cfg.autoAccent = server.arg(F("autoacc")).toInt() != 0 ? 1 : 0;
    if (server.hasArg(F("c_acc"))) cfg.accentColor565 = hexToRgb565(server.arg(F("c_acc")), cfg.accentColor565);
    if (server.hasArg(F("c_txt"))) cfg.textColor565 = hexToRgb565(server.arg(F("c_txt")), cfg.textColor565);
    if (server.hasArg(F("c_bg"))) cfg.bgColor565 = hexToRgb565(server.arg(F("c_bg")), cfg.bgColor565);
    if (server.hasArg(F("c_card"))) cfg.cardColor565 = hexToRgb565(server.arg(F("c_card")), cfg.cardColor565);
    if (server.hasArg(F("brightness"))) {
      cfg.brightness = constrain(server.arg(F("brightness")).toInt(), 5, 100);
      cfg.nightMode = server.hasArg(F("night")) ? 1 : 0;
    }
    if (server.hasArg(F("nbright"))) {
      cfg.nightBrightness = constrain(server.arg(F("nbright")).toInt(), 0, 100);
    }
    if (server.hasArg(F("nstart"))) {
      cfg.nightStartHour = constrain(server.arg(F("nstart")).toInt(), 0, 23);
    }
    if (server.hasArg(F("nend"))) {
      cfg.nightEndHour = constrain(server.arg(F("nend")).toInt(), 0, 23);
    }
    if (server.hasArg(F("rotation"))) cfg.rotation = constrain(server.arg(F("rotation")).toInt(), 0, 3);
    if (server.hasArg(F("invert"))) cfg.invertColors = server.arg(F("invert")).toInt() != 0 ? 1 : 0;

    bool filterChanged = false;
    bool prefsDirty = false;
    if (server.hasArg(F("agencyIds"))) {
      String ids = server.arg(F("agencyIds"));
      ids.trim();
      if (!validIds(ids)) {
        server.send(400, F("text/plain"), F("Niepoprawna lista ID"));
        return;
      }
      if (ids != String(prefs.ids) || prefs.reservedWebcast != 0) {
        strlcpy(prefs.ids, ids.c_str(), sizeof(prefs.ids));
        prefs.reservedWebcast = 0;
        cfg.spacexOnly = (ids == F("121")) ? 1 : 0;
        filterChanged = true;
        prefsDirty = true;
      }
    }

    if (server.hasArg(F("poll"))) cfg.pollMinutes = constrain(server.arg(F("poll")).toInt(), 10, 120);
    if (server.hasArg(F("postwait"))) {
      cfg.postWaitMinutes = constrain(server.arg(F("postwait")).toInt(), 15, 360);
    }

    if (prefsDirty) {
      EEPROM.begin(EEPROM_SIZE);
      EEPROM.put(FILTER_ADDR, prefs);
      EEPROM.put(0, cfg);
      if (filterChanged) {
        uint32_t invalid = 0;
        EEPROM.put(EEPROM_CACHE_ADDR, invalid);
      }
      EEPROM.commit();
      EEPROM.end();
    } else {
      saveSettings();
    }

    if (filterChanged) {
      lastCheckedAt = 0;
      clearLaunchState(true);
      missionId = "";
      delayedId = "";
      scanOffset = 0;
      forceFetch = true;
    }

    applyDisplayConfig();
    server.sendHeader(F("Location"), F("/"));
    server.send(302, F("text/plain"), F("Saved"));
  });

  auto handleWifiReset = []() {
    server.send(200, F("text/plain"), F("Resetting WiFi... Connect to SpaceX-TV-Setup (192.168.4.1)"));
    delay(500);
    WiFiManager wm;
    wm.resetSettings();
    ESP.restart();
  };
  server.on(F("/resetwifi"), HTTP_POST, handleWifiReset);

  httpUpdater.setup(&server, "/update");
  server.begin();
}

void configModeCallback(WiFiManager* myWiFiManager) {
  drawBootScreen(F("Polacz z Wi-Fi:"), myWiFiManager->getConfigPortalSSID(), F("http://192.168.4.1"));
}

void setup() {
  Serial.begin(115200);
  reserveLaunchBuffers();
  Serial.printf_P(PSTR("\nSpaceX SmallTV boot reset=%s heap=%u blk=%u\n"),
                  ESP.getResetReason().c_str(), ESP.getFreeHeap(), ESP.getMaxFreeBlockSize());
  analogWriteRange(255);
  pinMode(PIN_BL, OUTPUT);

  loadSettings();
  loadFilters();
  loadLaunchCache();

  tft.init();
  applyDisplayConfig();
  if (currentLaunch.valid) {
    drawStaticLayout();
    drawCountdownTick();
  } else {
    drawBootScreen(F("Laczenie z Wi-Fi..."), F("Sprawdzam siec"));
  }

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);

  bool wifiReady = false;
  {
    WiFiManager wm;
    wm.setAPCallback(configModeCallback);
    wm.setConfigPortalTimeout(180);
    wm.setConnectTimeout(20);
    wifiReady = wm.autoConnect("SpaceX-TV-Setup");
  }  // Destroy WiFiManager completely before MDNS / TLS to reclaim stack & heap

  if (!wifiReady) {
    if (!currentLaunch.valid) {
      drawBootScreen(F("Brak Wi-Fi"), F("Restartuje za 3s..."));
      delay(3000);
      ESP.restart();
    }
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin();
  }

  MDNS.begin("spacex-tv");
  setupWebServer();

  configTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.nist.gov", "time.cloudflare.com");
  if (wifiReady || WiFi.status() == WL_CONNECTED) {
    if (!currentLaunch.valid) {
      drawBootScreen(F("Synchronizacja czasu"), WiFi.localIP().toString());
    }
    unsigned long ntpStart = millis();
    while (time(nullptr) < 1700000000 && millis() - ntpStart < 15000) {
      server.handleClient();
      MDNS.update();
      delay(50);
    }
  }
  syncBrightness(true);

  if (currentLaunch.valid) {
    drawStaticLayout();
    drawCountdownTick();
    // Refresh gently right after setup renders cached countdown (when Wi-Fi is up)
    if (WiFi.status() == WL_CONNECTED) forceFetch = true;
  } else {
    drawBootScreen(F("Pobieram starty..."), WiFi.localIP().toString());
    fetchNextLaunch();
    drawStaticLayout();
    drawCountdownTick();
  }
}

void loop() {
  server.handleClient();
  MDNS.update();

  unsigned long nowMs = millis();
  unsigned long pollIntervalMs = static_cast<unsigned long>(cfg.pollMinutes) * 60000UL;
  unsigned long waitIntervalMs = lastFetchOk ? pollIntervalMs : 600000UL;
  const time_t utc = time(nullptr);
  static bool ntpReconfigured = false;
  if (!ntpReconfigured && utc < 1700000000 && WiFi.status() == WL_CONNECTED) {
    ntpReconfigured = true;
    configTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.nist.gov", "time.cloudflare.com");
  }
  const bool following = followingMission(utc);
  const bool launchFinal = currentLaunch.valid && finalStatus(currentLaunch.status);
  bool pauseForFinalCountdown = false;
  if (currentLaunch.valid && currentLaunch.netEpoch > 0 && utc >= 1700000000) {
    const int64_t diff = static_cast<int64_t>(currentLaunch.netEpoch) - static_cast<int64_t>(utc);
    const bool overdueExpired = (!following && !launchFinal && diff < -600);
    pauseForFinalCountdown =
        (!launchFinal && !isCoarsePrecision(currentLaunch.netPrecision) && diff <= 20 && diff >= -15);
    if (!launchFinal && diff <= 360 && diff >= -600) {
      waitIntervalMs = 120000UL;
    } else if (following || launchFinal) {
      waitIntervalMs = 300000UL;
    } else if (overdueExpired) {
      waitIntervalMs = lastFetchOk ? 15000UL : 300000UL;
    } else if (diff <= 3600 && diff > 900 && waitIntervalMs > 900000UL) {
      waitIntervalMs = 900000UL;
    }
  } else if (following || launchFinal) {
    waitIntervalMs = 300000UL;
  }
  if (scanOffset) waitIntervalMs = 10000UL;

  if (forceFetch || (!pauseForFinalCountdown && (nowMs - lastFetchAttemptMs >= waitIntervalMs))) {
    forceFetch = false;
    fetchNextLaunch();
    nowMs = millis();
  }

  if (needsStaticRedraw) {
    drawStaticLayout();
    drawCountdownTick();
  }

  if (nowMs - lastSecondDrawMs >= 1000) {
    lastSecondDrawMs = nowMs;
    syncBrightness(false);
    drawCountdownTick();
  }
}
