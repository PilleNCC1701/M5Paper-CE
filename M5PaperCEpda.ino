#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <SD.h>
#include <SPI.h>
#include <Wire.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <esp_sleep.h>
#include <vector>
#include <algorithm>

// ================= Konfiguration =================
// E-Ink-Grundfarben (1-Bit-/Kontrast-Darstellung)
static const uint16_t BLACK_C = TFT_BLACK;
static const uint16_t WHITE_C = TFT_WHITE;

// Display- und Fenstergeometrie (wird in setup() bei Bedarf an die Rotation angepasst)
static int W = 960;
static int H = 540;
static const int STATUS_H = 30;
static const int HEADER_H = 72;
static const int TASKBAR_H = 48;
static int TASKBAR_Y = H - TASKBAR_H;
static const int WIN_X = 12;
static const int WIN_Y = STATUS_H + 8;
static int WIN_W = W - 24;
static int WIN_H = H - STATUS_H - TASKBAR_H - 16;
static const int TITLE_H = 34;
static const int CONTENT_X = WIN_X + 8;
static const int CONTENT_Y = WIN_Y + TITLE_H + 6;
static int CONTENT_W = WIN_W - 16;
static int CONTENT_BOTTOM = WIN_Y + WIN_H - 6;

// SPI-Pins fuer den SD-Kartenslot am M5Paper
static const int SD_SCK  = 14;
static const int SD_MISO = 13;
static const int SD_MOSI = 12;
static const int SD_CS   = 4;

// Powermanagement: 3 Minuten Inaktivitaet -> Deep Sleep
static const uint32_t AUTO_SLEEP_MS = 180000UL;

// ================= Typen =================
// Klickbare Touch-Region fuer den aktuellen Frame
struct HitZone {
  int x, y, w, h;
  String kind;
  String arg;
  int argInt1 = 0;
  int argInt2 = 0;
};

// Gecachte RTC-Zeitdaten
struct ClockData {
  bool valid = false;
  int y = 2026, mo = 1, da = 1, h = 0, mi = 0, se = 0;
};

// Tagesvorhersage aus Open-Meteo
struct DailyForecast {
  bool valid = false;
  String date; // YYYY-MM-DD
  int code = 0;
  float tMin = 0.0f;
  float tMax = 0.0f;
};

// Aktuelles Wetter + 3-Tage-Vorschau
struct WeatherData {
  bool valid = false;
  float t = 0.0f;
  int h = 0;
  float w = 0.0f;
  int code = 0;
  DailyForecast days[3];
};

// ================= Zustand =================
static Preferences PREFS; // Persistenter NVS-Speicher (z. B. WLAN-Zugangsdaten)

// Aktives Speichermedium (SD bevorzugt, sonst LittleFS)
static bool HAS_SD = false;
static bool HAS_FS = false;
static String STORE_DIR = "/flash";
static String STORE_LABEL = "Flash";

// Aktive App, modaler Dialog ("", "menu", "kb", "time", "wifi") und Hitbox-Liste
static String APP = "desktop";
static String MODAL = "";
static std::vector<HitZone> HIT;

// Zeit-, Intervall- und Idle-Timer
static ClockData CLOCK;
static int LAST_MIN_KEY = -1;
static uint32_t LAST_CHECK = 0;
static uint32_t LAST_CLIMATE = 0;
static uint32_t LAST_BATTERY = 0;
static uint32_t LAST_INTERACTION = 0;

// Sensoren, Akku und E-Ink-Refresh-Zaehler
static bool HAS_SHT30 = false;
static uint8_t SHT30_ADDR = 0x44;
static float TEMP_C = NAN;
static float HUM_RH = NAN;
static int BAT_MV = -1;
static int BAT_PCT = -1;
static int REFRESH_COUNT = 0;

// Zustand der Notizen-App
static String NOTES_VIEW = "list";
static std::vector<String> NOTES_FILES;
static int NOTES_OFF = 0;
static String NOTES_FILE = "";
static bool NOTES_DIRTY = false;
static String NOTES_MSG = "";
static String EDIT_BUF = "";

// Zustand der Reader-App
static String READER_VIEW = "list";
static std::vector<String> READER_FILES;
static int READER_OFF = 0;
static String READER_FILE = "";
static std::vector<String> READER_LINES;
static int READER_PAGE = 0;

// Zustand des Taschenrechners
static String CALC_DISP = "0";
static double CALC_ACC = 0.0;
static String CALC_OP = "";
static bool CALC_NEW = true;
static bool CALC_ERR = false;

// Wetter-Cache
static WeatherData WX;
static String WX_MSG = "";
static String WX_TS = "";

// System- & Uhren-Editor
static String SYS_MSG = "";
static String TIME_MSG = "";
static int TIME_VALUES[5] = {0, 0, 1, 1, 2026}; // h, mi, da, mo, y

// WLAN-Einstellungen (WIFI_SCROLL_OFF statt WIFI_OFF wegen WiFiType.h Makro)
static std::vector<String> WIFI_LIST;
static int WIFI_SCROLL_OFF = 0;
static String WIFI_SSID = "";
static String WIFI_PASS = "";
static String WIFI_MSG = "";

// Bildschirmtastatur
static String KB_TITLE = "";
static String KB_BUF = "";
static String KB_MODE = "text"; // "text", "name", "wifi_pass"
static String KB_ACTION = "";
static String KB_MSG = "";
static bool SHIFT_ON = false;
static bool SYM_ON = false;

// Touch-Entprellung und Tap-Erkennung
static bool T_ACTIVE = false;
static int T_X = 0, T_Y = 0;
static uint32_t T_START = 0;
static int T_UP = 3;

// Vorwaertsdeklarationen
void render(bool forceQuality = false);
void drawStatus();
void drawCalcDisplay();
void openKeyboard(const String& title, const String& initial, const String& mode, const String& action);
void openTimeEditor();
void fetchWeather();
void sampleClimate();
void sampleBattery();
void readClock();
void enterDeepSleep(const String& reason);

// ================= Text & UTF-8 -> ASCII Fold =================
// Wandelt UTF-8-Umlaute/Sonderzeichen in ASCII-Ersatz um, da der Font sie sonst als '?' zeigt
String foldUmlauts(const String& s) {
  String out;
  out.reserve(s.length());
  for (size_t i = 0; i < s.length(); ++i) {
    uint8_t c = (uint8_t)s[i];
    if (c < 0x80) {
      out += (char)c;
    } else if (c == 0xC3 && i + 1 < s.length()) {
      uint8_t n = (uint8_t)s[++i];
      switch (n) {
        case 0xA4: out += "ae"; break;
        case 0xB6: out += "oe"; break;
        case 0xBC: out += "ue"; break;
        case 0x84: out += "Ae"; break;
        case 0x96: out += "Oe"; break;
        case 0x9C: out += "Ue"; break;
        case 0x9F: out += "ss"; break;
        case 0xA9: case 0xA8: out += "e"; break;
        case 0xA0: out += "a"; break;
        case 0xA7: out += "c"; break;
        default: out += '?'; break;
      }
    } else if (c == 0xC2 && i + 1 < s.length()) {
      uint8_t n = (uint8_t)s[++i];
      if (n == 0xB0) out += " deg";
      else out += '?';
    } else {
      out += '?';
    }
  }
  return out;
}

// Waehlt den passenden DejaVu-Font anhand der gewuenschten Pixelhoehe
const lgfx::IFont* fontForPx(int px) {
  if (px >= 24) return &fonts::DejaVu24;
  if (px >= 18) return &fonts::DejaVu18;
  return &fonts::DejaVu12;
}

// Berechnet die Textbreite inklusive Skalierung fuer grosse Anzeigen (>= 40 px)
int textW(const String& s, int px) {
  String t = foldUmlauts(s);
  M5.Display.setFont(fontForPx(px));
  M5.Display.setTextSize(px >= 40 ? 2 : 1);
  int w = M5.Display.textWidth(t.c_str());
  M5.Display.setTextSize(1);
  return w;
}

// Zeichnet Text linksbuendig an (x, y)
void put(const String& s, int x, int y, int px = 18, uint16_t fg = BLACK_C, uint16_t bg = WHITE_C) {
  String t = foldUmlauts(s);
  M5.Display.setFont(fontForPx(px));
  M5.Display.setTextSize(px >= 40 ? 2 : 1);
  M5.Display.setTextColor(fg, bg);
  M5.Display.drawString(t.c_str(), x, y);
  M5.Display.setTextSize(1);
}

// Zeichnet Text rechtsbuendig bis xr
void putRight(const String& s, int xr, int y, int px = 18, uint16_t fg = BLACK_C, uint16_t bg = WHITE_C) {
  put(s, xr - textW(s, px), y, px, fg, bg);
}

// Zentriert Text horizontal innerhalb [x, x+w]
void putCenter(const String& s, int x, int w, int y, int px = 18, uint16_t fg = BLACK_C, uint16_t bg = WHITE_C) {
  put(s, x + (w - textW(s, px)) / 2, y, px, fg, bg);
}

// Kuerzt Text auf maxW Pixel und haengt '...' an
String cutText(const String& s, int maxW, int px) {
  String t = foldUmlauts(s);
  if (textW(t, px) <= maxW) return t;
  while (t.length() > 0 && textW(t + "...", px) > maxW) {
    t.remove(t.length() - 1);
  }
  return t + "...";
}

// Bricht Text inkl. Zeilenumbruechen auf maxW Pixel um
std::vector<String> wrapLines(const String& s, int maxW, int px) {
  String t = foldUmlauts(s);
  std::vector<String> result;
  int start = 0;
  while (start <= (int)t.length()) {
    int nl = t.indexOf('\n', start);
    String raw = (nl < 0) ? t.substring(start) : t.substring(start, nl);
    String current = "";
    int pos = 0;
    while (pos <= (int)raw.length()) {
      int sp = raw.indexOf(' ', pos);
      String word = (sp < 0) ? raw.substring(pos) : raw.substring(pos, sp);
      String cand = current.isEmpty() ? word : (current + " " + word);
      if (textW(cand, px) <= maxW) {
        current = cand;
      } else {
        if (!current.isEmpty()) {
          result.push_back(current);
          current = "";
        }
        // Sehr lange Einzelwoerter zeichenweise trennen
        while (!word.isEmpty() && textW(word, px) > maxW) {
          String piece = "";
          size_t i = 0;
          while (i < word.length() && textW(piece + word[i], px) <= maxW) {
            piece += word[i++];
          }
          if (piece.isEmpty()) { piece += word[0]; i = 1; }
          result.push_back(piece);
          word.remove(0, i);
        }
        current = word;
      }
      if (sp < 0) break;
      pos = sp + 1;
    }
    result.push_back(current);
    if (nl < 0) break;
    start = nl + 1;
  }
  return result;
}

// Registriert eine klickbare Zone fuer den aktuellen Frame
void addZone(int x, int y, int w, int h, const String& kind, const String& arg = "", int i1 = 0, int i2 = 0) {
  HIT.push_back({x, y, w, h, kind, arg, i1, i2});
}

// Zeichnet einen Rechteckrahmen mit Staerke t
void boxRect(int x, int y, int w, int h, int t = 1, uint16_t c = BLACK_C) {
  for (int i = 0; i < t; ++i) {
    M5.Display.drawRect(x + i, y + i, w - 2 * i, h - 2 * i, c);
  }
}

// ================= Datum & RTC =================
// Wochentag (0=Montag .. 6=Sonntag) nach Sakamoto
int weekdayIndex(int y, int m, int d) {
  static const int off[12] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  if (m < 3) y -= 1;
  return (y + y / 4 - y / 100 + y / 400 + off[m - 1] + d) % 7;
}

// Monatslaenge inkl. Schaltjahr-Regel
int daysInMonth(int y, int m) {
  if (m == 2) {
    bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
    return leap ? 29 : 28;
  }
  if (m == 4 || m == 6 || m == 9 || m == 11) return 30;
  return 31;
}

String twoDigits(int v) {
  char buf[4];
  snprintf(buf, sizeof(buf), "%02d", v);
  return String(buf);
}

// Liest Datum & Uhrzeit aus der RTC und prueft auf plausiblen Bereich
void readClock() {
  m5::rtc_date_t d;
  m5::rtc_time_t t;
  if (M5.Rtc.getDate(&d) && M5.Rtc.getTime(&t)) {
    if (d.year >= 2020 && d.year <= 2099 && d.month >= 1 && d.month <= 12 && d.date >= 1 && d.date <= 31) {
      CLOCK = {true, d.year, d.month, d.date, t.hours, t.minutes, t.seconds};
      return;
    }
  }
  CLOCK.valid = false;
}

String fmtClock() {
  if (!CLOCK.valid) return "--:--";
  return twoDigits(CLOCK.h) + ":" + twoDigits(CLOCK.mi);
}

String fmtDateShort() {
  if (!CLOCK.valid) return "--.--.----";
  return twoDigits(CLOCK.da) + "." + twoDigits(CLOCK.mo) + "." + String(CLOCK.y);
}

String fmtDateLong() {
  if (!CLOCK.valid) return "Zeit nicht gestellt";
  static const char* WD[7] = {"Montag", "Dienstag", "Mittwoch", "Donnerstag", "Freitag", "Samstag", "Sonntag"};
  static const char* MO[12] = {"Januar", "Februar", "Maerz", "April", "Mai", "Juni", "Juli", "August", "September", "Oktober", "November", "Dezember"};
  int wi = weekdayIndex(CLOCK.y, CLOCK.mo, CLOCK.da);
  return String(WD[wi]) + ", " + String(CLOCK.da) + ". " + String(MO[CLOCK.mo - 1]) + " " + String(CLOCK.y);
}

// Formatiert ISO-Datum (YYYY-MM-DD) als "Mo 21.12."
String fmtShortDayFromIso(const String& iso) {
  if (iso.length() < 10) return iso;
  int y = iso.substring(0, 4).toInt();
  int m = iso.substring(5, 7).toInt();
  int d = iso.substring(8, 10).toInt();
  if (m < 1 || m > 12 || d < 1 || d > 31) return iso;
  static const char* WD[7] = {"Mo", "Di", "Mi", "Do", "Fr", "Sa", "So"};
  int wi = weekdayIndex(y, m, d);
  return String(WD[wi]) + " " + twoDigits(d) + "." + twoDigits(m) + ".";
}

String fmt1(float x) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%.1f", x);
  return String(buf);
}

// ================= Sensoren & Akku =================
// Schaetzt den Ladezustand grob linear zwischen 3300 mV (0 %) und 4150 mV (100 %)
void sampleBattery() {
  int mv = M5.Power.getBatteryVoltage();
  if (mv >= 2600 && mv <= 4400) {
    BAT_MV = mv;
    int pct = (mv - 3300) * 100 / 850;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    BAT_PCT = pct;
  } else {
    BAT_MV = -1;
    BAT_PCT = -1;
  }
}

// CRC-8-Pruefsumme (Polynom 0x31) fuer SHT30-Messwerte
uint8_t sht30Crc8(const uint8_t* data, size_t len) {
  uint8_t crc = 0xFF;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
  }
  return crc;
}

// Startet eine Einzelmessung am SHT30 (0x2400) und prueft die CRC-Bytes
bool probeSHT30(uint8_t addr) {
  Wire.beginTransmission(addr);
  Wire.write(0x24);
  Wire.write(0x00);
  if (Wire.endTransmission() != 0) return false;
  delay(20);
  if (Wire.requestFrom((int)addr, 6) != 6) return false;
  uint8_t d[6];
  for (int i = 0; i < 6; ++i) d[i] = Wire.read();
  if (sht30Crc8(d, 2) != d[2] || sht30Crc8(d + 3, 2) != d[5]) return false;
  uint16_t rawT = ((uint16_t)d[0] << 8) | d[1];
  uint16_t rawH = ((uint16_t)d[3] << 8) | d[4];
  TEMP_C = -45.0f + 175.0f * ((float)rawT / 65535.0f);
  HUM_RH = 100.0f * ((float)rawH / 65535.0f);
  return true;
}

// Testet Adressen 0x44 / 0x45 inkl. kurzem I2C-Recovery-Versuch
void sampleClimate() {
  if (probeSHT30(0x44)) { HAS_SHT30 = true; SHT30_ADDR = 0x44; return; }
  if (probeSHT30(0x45)) { HAS_SHT30 = true; SHT30_ADDR = 0x45; return; }
  Wire.endTransmission(true);
  delay(5);
  if (probeSHT30(0x44)) { HAS_SHT30 = true; SHT30_ADDR = 0x44; return; }
  if (probeSHT30(0x45)) { HAS_SHT30 = true; SHT30_ADDR = 0x45; return; }
  HAS_SHT30 = false;
  TEMP_C = NAN;
  HUM_RH = NAN;
}

// ================= Powermanagement =================
// Trennt WLAN, schreibt einen Sleep-Hinweis in die Taskbar und geht in Deep Sleep
void enterDeepSleep(const String& reason) {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);

  M5.Display.setEpdMode(epd_mode_t::epd_fast);
  M5.Display.startWrite();
  M5.Display.fillRect(0, TASKBAR_Y, W, TASKBAR_H, BLACK_C);
  put("Sleep: " + reason + " (Reset/Power zum Wecken)", 12, TASKBAR_Y + 14, 18, WHITE_C, BLACK_C);
  M5.Display.endWrite();
  M5.Display.waitDisplay();

  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  esp_deep_sleep_start();
}

// ================= Speicher (SD / LittleFS) =================
// Mountet SD-Karte (20 MHz, Fallback 4 MHz), sonst LittleFS als Fallback
void initStorage() {
  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (SD.begin(SD_CS, SPI, 20000000) || SD.begin(SD_CS, SPI, 4000000)) {
    HAS_SD = true;
    STORE_DIR = "/sd";
    STORE_LABEL = "SD";
    return;
  }
  HAS_SD = false;
  if (LittleFS.begin(true)) {
    HAS_FS = true;
    STORE_DIR = "/flash";
    STORE_LABEL = "Flash";
  }
}

String fullPath(const String& name) {
  if (name.startsWith("/")) return name;
  return "/" + name;
}

// Listet alle sortierten .txt-Dateien im Wurzelverzeichnis des aktiven Mediums
std::vector<String> listTextFiles() {
  std::vector<String> out;
  File root = HAS_SD ? SD.open("/") : (HAS_FS ? LittleFS.open("/") : File());
  if (!root || !root.isDirectory()) return out;
  File entry = root.openNextFile();
  while (entry) {
    if (!entry.isDirectory()) {
      String n = String(entry.name());
      if (n.startsWith("/")) n.remove(0, 1);
      String low = n; low.toLowerCase();
      if (low.endsWith(".txt")) out.push_back(n);
    }
    entry = root.openNextFile();
  }
  std::sort(out.begin(), out.end());
  return out;
}

size_t fileSize(const String& name) {
  String p = fullPath(name);
  File f = HAS_SD ? SD.open(p, FILE_READ) : LittleFS.open(p, FILE_READ);
  if (!f) return 0;
  size_t sz = f.size();
  f.close();
  return sz;
}

String readFileLimit(const String& name, size_t limit) {
  String p = fullPath(name);
  File f = HAS_SD ? SD.open(p, FILE_READ) : LittleFS.open(p, FILE_READ);
  if (!f) return "";
  size_t toRead = std::min(limit, f.size());
  String out;
  out.reserve(toRead);
  while (out.length() < toRead && f.available()) {
    out += (char)f.read();
  }
  f.close();
  return out;
}

bool writeFile(const String& name, const String& text) {
  String p = fullPath(name);
  File f = HAS_SD ? SD.open(p, FILE_WRITE) : LittleFS.open(p, FILE_WRITE);
  if (!f) return false;
  size_t written = f.print(text);
  f.close();
  return written == text.length();
}

bool fileExists(const String& name) {
  String p = fullPath(name);
  return HAS_SD ? SD.exists(p) : LittleFS.exists(p);
}

// Bereinigt Dateinamen auf ASCII, max. 24 Zeichen + .txt
String cleanFilename(const String& raw) {
  String s = foldUmlauts(raw);
  s.trim();
  String out = "";
  for (size_t i = 0; i < s.length() && out.length() < 24; ++i) {
    char c = s[i];
    if (isalnum((unsigned char)c) || c == '-' || c == '_') out += c;
    else if (c == ' ') out += '_';
  }
  if (out.isEmpty()) return "";
  return out + ".txt";
}

// Vermeidet Ueberschreiben durch Anhaengen von _2 .. _99
String uniqueFilename(const String& name) {
  if (name.isEmpty()) return "";
  String base = name.substring(0, name.length() - 4);
  String cand = name;
  for (int n = 2; n <= 99; ++n) {
    if (!fileExists(cand)) return cand;
    cand = base + "_" + String(n) + ".txt";
  }
  return cand;
}

// ================= WLAN & Wetter =================
bool wifiConnected() {
  return WiFi.status() == WL_CONNECTED;
}

void loadSavedWifi() {
  PREFS.begin("pda_wifi", true);
  WIFI_SSID = PREFS.getString("ssid", "");
  WIFI_PASS = PREFS.getString("pass", "");
  PREFS.end();
}

void saveWifiPrefs(const String& ssid, const String& pass) {
  PREFS.begin("pda_wifi", false);
  PREFS.putString("ssid", ssid);
  PREFS.putString("pass", pass);
  PREFS.end();
}

void autoConnectWifi() {
  if (WIFI_SSID.isEmpty()) return;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID.c_str(), WIFI_PASS.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 5000) {
    delay(100);
  }
}

// Scannt nach WLAN-Netzen und entfernt doppelte SSIDs
void scanWifiNetworks() {
  WIFI_LIST.clear();
  WIFI_SCROLL_OFF = 0;
  WIFI_MSG = "Suche Netzwerke ...";
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
  int n = WiFi.scanNetworks();
  if (n <= 0) {
    WIFI_MSG = "Keine Netzwerke gefunden.";
    return;
  }
  for (int i = 0; i < n; ++i) {
    String ssid = WiFi.SSID(i);
    if (!ssid.isEmpty()) {
      bool exists = false;
      for (const auto& s : WIFI_LIST) {
        if (s == ssid) { exists = true; break; }
      }
      if (!exists) WIFI_LIST.push_back(ssid);
    }
  }
  WiFi.scanDelete();
  WIFI_MSG = String(WIFI_LIST.size()) + " Netze gefunden.";
}

void connectWifi() {
  if (WIFI_SSID.isEmpty()) {
    WIFI_MSG = "Bitte zuerst ein WLAN waehlen.";
    return;
  }
  WIFI_MSG = "Verbinde mit " + WIFI_SSID + " ...";
  render();
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID.c_str(), WIFI_PASS.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) {
    delay(200);
  }
  if (WiFi.status() == WL_CONNECTED) {
    saveWifiPrefs(WIFI_SSID, WIFI_PASS);
    WIFI_MSG = "Verbunden: " + WiFi.localIP().toString();
    SYS_MSG = "WLAN verbunden.";
  } else {
    WIFI_MSG = "Verbindung fehlgeschlagen.";
  }
}

const char* wmoText(int code) {
  switch (code) {
    case 0: return "Klar";
    case 1: return "Ueberwiegend klar";
    case 2: return "Teilweise bewoelkt";
    case 3: return "Bewoelkt";
    case 45: case 48: return "Nebel";
    case 51: case 53: case 55: return "Nieselregen";
    case 56: case 57: return "Gefrierender Niesel";
    case 61: case 63: case 65: return "Regen";
    case 66: case 67: return "Gefrierender Regen";
    case 71: case 73: case 75: return "Schneefall";
    case 77: return "Schneegriesel";
    case 80: case 81: case 82: return "Regenschauer";
    case 85: case 86: return "Schneeschauer";
    case 95: return "Gewitter";
    case 96: case 99: return "Gewitter mit Hagel";
    default: return "Unbekannt";
  }
}

const char* wmoKind(int code) {
  if (code == 0) return "sun";
  if (code == 1 || code == 2) return "partly";
  if (code == 3) return "cloud";
  if (code == 45 || code == 48) return "fog";
  if (code == 71 || code == 73 || code == 75 || code == 77 || code == 85 || code == 86) return "snow";
  if (code == 95 || code == 96 || code == 99) return "storm";
  if (code >= 51 && code <= 82) return "rain";
  return "cloud";
}

// Schlanker JSON-Helfer ohne externe Parser-Bibliothek
bool extractJsonNumber(const String& src, const char* key, double& outVal) {
  int p = src.indexOf(key);
  if (p < 0) return false;
  p = src.indexOf(':', p);
  if (p < 0) return false;
  p++;
  while (p < (int)src.length() && (src[p] == ' ' || src[p] == '\t')) p++;
  outVal = strtod(src.c_str() + p, nullptr);
  return true;
}

bool extractJsonArrayValues(const String& arrSrc, int count, std::vector<String>& stringsOut, std::vector<double>& numsOut, bool asStrings) {
  int lb = arrSrc.indexOf('[');
  int rb = arrSrc.indexOf(']', lb);
  if (lb < 0 || rb < 0) return false;
  String body = arrSrc.substring(lb + 1, rb);
  int pos = 0;
  for (int i = 0; i < count; ++i) {
    int comma = body.indexOf(',', pos);
    String item = (comma < 0) ? body.substring(pos) : body.substring(pos, comma);
    item.trim();
    if (item.isEmpty()) return false;
    if (asStrings) {
      item.replace("\"", "");
      stringsOut.push_back(item);
    } else {
      numsOut.push_back(strtod(item.c_str(), nullptr));
    }
    if (comma < 0) break;
    pos = comma + 1;
  }
  return (asStrings ? (int)stringsOut.size() : (int)numsOut.size()) >= count;
}

// Ruft aktuelles Wetter und 3-Tage-Vorhersage fuer Dortmund von Open-Meteo ab
void fetchWeather() {
  if (!wifiConnected()) {
    WX_MSG = "Kein WLAN verbunden.";
    return;
  }
  WX_MSG = "Lade Wetter ...";
  HTTPClient http;
  http.setTimeout(10000);
  const char* url =
      "https://api.open-meteo.com/v1/forecast"
      "?latitude=51.5136&longitude=7.4653"
      "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m"
      "&daily=weather_code,temperature_2m_max,temperature_2m_min"
      "&forecast_days=4"
      "&timezone=Europe%2FBerlin";
  http.begin(url);
  int code = http.GET();
  if (code != 200) {
    http.end();
    WX_MSG = "HTTP " + String(code);
    return;
  }
  String body = http.getString();
  http.end();

  int curPos = body.indexOf("\"current\"");
  if (curPos < 0) { WX_MSG = "Antwort nicht lesbar."; return; }
  String cur = body.substring(curPos);

  double t = 0, h = 0, w = 0, wc = 0;
  if (!extractJsonNumber(cur, "\"temperature_2m\"", t) ||
      !extractJsonNumber(cur, "\"relative_humidity_2m\"", h) ||
      !extractJsonNumber(cur, "\"wind_speed_10m\"", w) ||
      !extractJsonNumber(cur, "\"weather_code\"", wc)) {
    WX_MSG = "Antwort nicht lesbar.";
    return;
  }

  WeatherData nextWx;
  nextWx.valid = true;
  nextWx.t = (float)t;
  nextWx.h = (int)h;
  nextWx.w = (float)w;
  nextWx.code = (int)wc;

  int dailyPos = body.indexOf("\"daily\"");
  if (dailyPos >= 0) {
    String daily = body.substring(dailyPos);
    int timePos = daily.indexOf("\"time\"");
    int codePos = daily.indexOf("\"weather_code\"");
    int maxPos = daily.indexOf("\"temperature_2m_max\"");
    int minPos = daily.indexOf("\"temperature_2m_min\"");
    std::vector<String> dates;
    std::vector<double> codes, maxs, mins;
    if (timePos >= 0 && codePos >= 0 && maxPos >= 0 && minPos >= 0 &&
        extractJsonArrayValues(daily.substring(timePos), 4, dates, codes, true) &&
        extractJsonArrayValues(daily.substring(codePos), 4, dates, codes, false) &&
        extractJsonArrayValues(daily.substring(maxPos), 4, dates, maxs, false) &&
        extractJsonArrayValues(daily.substring(minPos), 4, dates, mins, false)) {
      // Index 0 ist heute; Indices 1..3 sind die naechsten 3 Tage
      for (int i = 0; i < 3; ++i) {
        nextWx.days[i] = {true, dates[i + 1], (int)codes[i + 1], (float)mins[i + 1], (float)maxs[i + 1]};
      }
    }
  }

  WX = nextWx;
  WX_TS = fmtClock();
  WX_MSG = "";
}

// ================= Zeichenhelfer =================
void drawCircleOutline(int cx, int cy, int r, int t = 1) {
  for (int i = 0; i < t; ++i) M5.Display.drawCircle(cx, cy, r - i, BLACK_C);
}

void drawSun(int cx, int cy, int r) {
  drawCircleOutline(cx, cy, r, 2);
  static const int dirs[8][2] = {{1,0},{1,1},{0,1},{-1,1},{-1,0},{-1,-1},{0,-1},{1,-1}};
  for (auto& d : dirs) {
    M5.Display.drawLine(cx + d[0]*(r+8), cy + d[1]*(r+8), cx + d[0]*(r+20), cy + d[1]*(r+20), BLACK_C);
  }
}

void drawCloud(int cx, int cy, float scale = 1.0f) {
  int r1 = (int)(24 * scale), r2 = (int)(20 * scale);
  drawCircleOutline(cx - r1, cy, r1, 2);
  drawCircleOutline(cx + 4, cy - 10, r1 + 4, 2);
  drawCircleOutline(cx + r1 + 10, cy + 2, r2, 2);
  M5.Display.drawLine(cx - 2*r1, cy + r1 - 2, cx + r1 + 26, cy + r1 - 2, BLACK_C);
}

void drawWeatherIcon(const char* kind, int cx, int cy) {
  if (!strcmp(kind, "sun")) drawSun(cx, cy, 34);
  else if (!strcmp(kind, "partly")) { drawSun(cx + 26, cy - 26, 22); drawCloud(cx - 8, cy + 8, 1.2f); }
  else if (!strcmp(kind, "cloud")) drawCloud(cx, cy, 1.4f);
  else if (!strcmp(kind, "fog")) {
    drawCloud(cx, cy - 12, 1.2f);
    for (int i = 0; i < 3; ++i) M5.Display.drawLine(cx - 60, cy + 30 + i*12, cx + 60, cy + 30 + i*12, BLACK_C);
  } else if (!strcmp(kind, "snow")) {
    drawCloud(cx, cy - 12, 1.2f);
    for (int i = 0; i < 3; ++i) drawCircleOutline(cx - 40 + i*36, cy + 34, 6, 2);
  } else if (!strcmp(kind, "storm")) {
    drawCloud(cx, cy - 12, 1.2f);
    M5.Display.drawLine(cx - 8, cy + 20, cx + 8, cy + 40, BLACK_C);
    M5.Display.drawLine(cx + 8, cy + 40, cx - 4, cy + 40, BLACK_C);
    M5.Display.drawLine(cx - 4, cy + 40, cx + 10, cy + 64, BLACK_C);
  } else {
    drawCloud(cx, cy - 14, 1.2f);
    for (int i = 0; i < 3; ++i) M5.Display.drawLine(cx - 36 + i*34, cy + 32, cx - 42 + i*34, cy + 48, BLACK_C);
  }
}

void drawButton(int x, int y, int w, int h, const String& label, const String& kind, const String& arg = "", bool dark = false, int px = 18) {
  if (dark) {
    M5.Display.fillRect(x, y, w, h, BLACK_C);
    boxRect(x, y, w, h, 2, BLACK_C);
    putCenter(label, x, w, y + (h - px) / 2 - 1, px, WHITE_C, BLACK_C);
  } else {
    M5.Display.fillRect(x, y, w, h, WHITE_C);
    boxRect(x, y, w, h, 2, BLACK_C);
    putCenter(label, x, w, y + (h - px) / 2 - 1, px, BLACK_C, WHITE_C);
  }
  addZone(x, y, w, h, kind, arg);
}

void drawWindow(const String& title) {
  M5.Display.fillRect(WIN_X, WIN_Y, WIN_W, WIN_H, WHITE_C);
  boxRect(WIN_X, WIN_Y, WIN_W, WIN_H, 2, BLACK_C);
  M5.Display.fillRect(WIN_X + 2, WIN_Y + 2, WIN_W - 4, TITLE_H - 2, BLACK_C);
  put(cutText(title, 780, 18), WIN_X + 12, WIN_Y + 9, 18, WHITE_C, BLACK_C);
  int cx = WIN_X + WIN_W - TITLE_H;
  boxRect(cx + 4, WIN_Y + 7, 24, 24, 1, WHITE_C);
  M5.Display.drawLine(cx + 9, WIN_Y + 12, cx + 24, WIN_Y + 27, WHITE_C);
  M5.Display.drawLine(cx + 24, WIN_Y + 12, cx + 9, WIN_Y + 27, WHITE_C);
  addZone(cx, WIN_Y, TITLE_H, TITLE_H, "close");
}

// ================= Statusleiste & Taskbar =================
String appTitle() {
  if (APP == "notes") return "Notizen";
  if (APP == "weather") return "Wetter - Dortmund";
  if (APP == "calc") return "Rechner";
  if (APP == "reader") return "Lesen";
  if (APP == "system") return "System & Sensoren";
  return "Desktop";
}

void drawStatus() {
  M5.Display.fillRect(0, 0, W, STATUS_H, BLACK_C);
  put(cutText(appTitle(), 520, 12), 12, 8, 12, WHITE_C, BLACK_C);

  // WLAN-Signalbalken
  bool conn = wifiConnected();
  int wx = 640, wy = 8;
  for (int i = 0; i < 3; ++i) {
    int bh = 4 + i * 4;
    if (conn) M5.Display.fillRect(wx + i * 7, wy + 14 - bh, 4, bh, WHITE_C);
    else M5.Display.drawRect(wx + i * 7, wy + 14 - bh, 4, bh, WHITE_C);
  }
  if (!conn) M5.Display.drawLine(wx - 2, wy + 2, wx + 20, wy + 16, WHITE_C);

  // Akku-Indikator
  int bx = 700, by = 8;
  M5.Display.drawRect(bx, by, 30, 14, WHITE_C);
  M5.Display.fillRect(bx + 30, by + 4, 3, 6, WHITE_C);
  if (BAT_PCT >= 0) {
    int iw = 24 * BAT_PCT / 100;
    if (iw > 0) M5.Display.fillRect(bx + 3, by + 3, iw, 8, WHITE_C);
    putRight(String(BAT_PCT) + "%", 764, 8, 12, WHITE_C, BLACK_C);
  } else {
    putRight("--%", 764, 8, 12, WHITE_C, BLACK_C);
  }
  putRight(fmtDateShort(), 880, 8, 12, WHITE_C, BLACK_C);
  putRight(fmtClock(), 948, 8, 18, WHITE_C, BLACK_C);
}

// Partielles Update nur der Statusleiste (alle 8 Schritte Vollrefresh)
void drawStatusPartial() {
  if (REFRESH_COUNT >= 8) { render(true); return; }
  M5.Display.setEpdMode(epd_mode_t::epd_text);
  M5.Display.startWrite();
  drawStatus();
  M5.Display.endWrite();
  REFRESH_COUNT++;
}

void drawTaskbar() {
  M5.Display.fillRect(0, TASKBAR_Y, W, TASKBAR_H, BLACK_C);
  M5.Display.fillRect(6, TASKBAR_Y + 6, 90, 36, WHITE_C);
  putCenter("Start", 6, 90, TASKBAR_Y + 14, 18, BLACK_C, WHITE_C);
  addZone(6, TASKBAR_Y + 6, 90, 36, "start");
  put(appTitle(), 112, TASKBAR_Y + 14, 18, WHITE_C, BLACK_C);
  putRight("M5Paper CE 1.0", 948, TASKBAR_Y + 14, 12, WHITE_C, BLACK_C);
}

void drawStartMenu() {
  const char* keys[7] = {"desktop", "notes", "weather", "calc", "reader", "system", "power_off"};
  const char* lbls[7] = {"Desktop", "Notizen", "Wetter", "Rechner", "Lesen", "System", "Ausschalten"};
  int panelH = 7 * 46;
  int px = 6, py = TASKBAR_Y - 6 - panelH, pw = 300;
  M5.Display.fillRect(px, py, pw, panelH, WHITE_C);
  boxRect(px, py, pw, panelH, 2, BLACK_C);
  M5.Display.fillRect(px + 2, py + 2, 26, panelH - 4, BLACK_C);
  addZone(px, py, pw, panelH, "noop"); // Blockiert Durchklicken auf dahinterliegende Icons
  for (int i = 0; i < 7; ++i) {
    int ey = py + i * 46;
    if (i > 0) M5.Display.drawLine(px + 34, ey, px + pw - 4, ey, BLACK_C);
    put(lbls[i], px + 40, ey + 13, 18);
    addZone(px + 2, ey, pw - 4, 46, "menu", keys[i]);
  }
}

void drawAppIcon(const char* kind, int cx, int cy) {
  if (!strcmp(kind, "notes")) {
    boxRect(cx - 24, cy - 30, 48, 60, 2);
    for (int i = 0; i < 4; ++i) M5.Display.drawLine(cx - 15, cy - 18 + i*10, cx + 15, cy - 18 + i*10, BLACK_C);
  } else if (!strcmp(kind, "weather")) {
    drawSun(cx + 8, cy - 8, 16);
    drawCloud(cx - 8, cy + 12, 0.7f);
  } else if (!strcmp(kind, "calc")) {
    boxRect(cx - 26, cy - 32, 52, 64, 2);
    M5.Display.fillRect(cx - 18, cy - 24, 36, 12, BLACK_C);
    for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) boxRect(cx - 18 + c*13, cy - 4 + r*12, 9, 8, 1);
  } else if (!strcmp(kind, "reader")) {
    boxRect(cx - 30, cy - 24, 28, 48, 2);
    boxRect(cx + 2, cy - 24, 28, 48, 2);
    M5.Display.drawLine(cx - 2, cy - 24, cx - 2, cy + 24, BLACK_C);
  } else {
    drawCircleOutline(cx, cy, 26, 2);
    putCenter("i", cx - 12, 24, cy - 16, 24);
  }
}

void drawDesktop() {
  put("M5Paper CE", 40, 52, 24);
  put("Ein kleiner Buero-Computer auf E-Papier.", 42, 100, 18);
  const char* keys[5] = {"notes", "weather", "calc", "reader", "system"};
  const char* lbls[5] = {"Notizen", "Wetter", "Rechner", "Lesen", "System"};
  for (int i = 0; i < 5; ++i) {
    int ix = 70 + i * 175, iy = 130;
    boxRect(ix, iy, 84, 84, 2);
    drawAppIcon(keys[i], ix + 42, iy + 42);
    putCenter(lbls[i], ix - 20, 124, iy + 94, 18);
    addZone(ix - 20, iy - 6, 124, 118, "app", keys[i]);
  }

  // Systemstatus-Karte
  boxRect(40, 292, 880, 172, 1);
  put("SYSTEMSTATUS", 60, 306, 12);
  put("INNEN", 60, 336, 12);
  if (isnan(TEMP_C)) put("--", 60, 360, 24);
  else put(fmt1(TEMP_C) + " C", 60, 360, 24);
  if (isnan(HUM_RH)) put("-- % rF", 60, 396, 18);
  else put(String((int)(HUM_RH + 0.5f)) + " % rF", 60, 396, 18);

  put("AKKU", 360, 336, 12);
  if (BAT_PCT < 0) put("-- %", 360, 360, 24);
  else {
    put(String(BAT_PCT) + " %", 360, 360, 24);
    boxRect(360, 396, 180, 16, 1);
    M5.Display.fillRect(363, 399, 174 * BAT_PCT / 100, 10, BLACK_C);
  }
  put("NETZ", 620, 336, 12);
  put(wifiConnected() ? "WLAN aktiv" : "WLAN aus", 620, 360, 18);
  put(STORE_LABEL + "-Speicher", 620, 392, 18);

  put("UHR", 820, 306, 12);
  put(fmtClock(), 820, 330, 24);
  put(fmtDateShort(), 820, 382, 18);
}

void drawFileList(const String& kind) {
  std::vector<String>& files = (kind == "notes") ? NOTES_FILES : READER_FILES;
  int& off = (kind == "notes") ? NOTES_OFF : READER_OFF;
  put("Textdateien auf " + STORE_LABEL, CONTENT_X, CONTENT_Y + 8, 18);
  if (files.empty()) {
    put("Keine .txt-Dateien gefunden.", CONTENT_X, CONTENT_Y + 70, 18);
    put("Neue Datei mit 'Neu' anlegen.", CONTENT_X, CONTENT_Y + 100, 18);
    return;
  }
  const int rows = 6;
  for (int i = 0; i < rows; ++i) {
    int idx = off + i;
    if (idx >= (int)files.size()) break;
    int y = CONTENT_Y + 46 + i * 50;
    boxRect(CONTENT_X, y, CONTENT_W, 44, 1);
    String name = files[idx];
    put(cutText(name, 620, 18), CONTENT_X + 12, y + 12, 18);
    putRight(String(fileSize(name)) + " B", CONTENT_X + CONTENT_W - 8, y + 14, 12);
    addZone(CONTENT_X, y, CONTENT_W, 44, kind == "notes" ? "note_open" : "reader_open", name);
  }
  if (off > 0) { drawButton(CONTENT_X, CONTENT_BOTTOM - 38, 90, 34, "<", "scroll", kind, false, 18); HIT.back().argInt1 = -1; }
  if (off + rows < (int)files.size()) { drawButton(CONTENT_X + 100, CONTENT_BOTTOM - 38, 90, 34, ">", "scroll", kind, false, 18); HIT.back().argInt1 = 1; }
  putRight(String(off + 1) + "-" + String(std::min(off + rows, (int)files.size())) + " / " + String(files.size()),
           CONTENT_X + CONTENT_W, CONTENT_BOTTOM - 28, 12);
}

void drawWindowNotes() {
  if (NOTES_VIEW == "edit" && !NOTES_FILE.isEmpty()) {
    String title = "Notizen - " + NOTES_FILE + (NOTES_DIRTY ? " *" : "");
    drawWindow(title);
    auto lines = wrapLines(EDIT_BUF, CONTENT_W - 20, 18);
    int shown = std::min(10, (int)lines.size());
    for (int i = 0; i < shown; ++i) put(lines[i], CONTENT_X, CONTENT_Y + 8 + i * 28, 18);
    if (!NOTES_MSG.isEmpty()) put(NOTES_MSG, CONTENT_X, CONTENT_BOTTOM - 74, 12);
    drawButton(CONTENT_X, CONTENT_BOTTOM - 42, 160, 38, "Bearbeiten", "note_edit");
    drawButton(CONTENT_X + 172, CONTENT_BOTTOM - 42, 150, 38, "Speichern", "note_save");
    drawButton(CONTENT_X + 334, CONTENT_BOTTOM - 42, 130, 38, "Zurueck", "note_back");
  } else {
    drawWindow("Notizen - " + STORE_LABEL);
    drawFileList("notes");
    drawButton(CONTENT_X + CONTENT_W - 140, CONTENT_Y, 140, 36, "Neu", "note_new");
  }
}

void drawWindowWeather() {
  drawWindow("Wetter - Dortmund");
  put("Dortmund, NRW", CONTENT_X, CONTENT_Y + 4, 18);
  if (!WX.valid) {
    put(WX_MSG.isEmpty() ? "Keine Wetterdaten." : WX_MSG, CONTENT_X, CONTENT_Y + 60, 24);
    drawButton(CONTENT_X, CONTENT_BOTTOM - 48, 220, 42, "Aktualisieren", "wx_refresh");
    return;
  }
  put(fmt1(WX.t) + " C", CONTENT_X, CONTENT_Y + 34, 40);
  put(wmoText(WX.code), CONTENT_X, CONTENT_Y + 102, 24);
  put("Luftfeuchte: " + String(WX.h) + " %", CONTENT_X, CONTENT_Y + 144, 18);
  put("Wind: " + fmt1(WX.w) + " km/h", CONTENT_X, CONTENT_Y + 168, 18);
  put("Stand: " + WX_TS, CONTENT_X, CONTENT_Y + 194, 12);
  drawWeatherIcon(wmoKind(WX.code), 780, CONTENT_Y + 106);

  // 3-Tage-Vorhersagekacheln
  int fy = CONTENT_Y + 220;
  int fw = (CONTENT_W - 24) / 3;
  for (int i = 0; i < 3; ++i) {
    int fx = CONTENT_X + i * (fw + 12);
    boxRect(fx, fy, fw, 96, 1);
    const auto& d = WX.days[i];
    if (d.valid) {
      put(fmtShortDayFromIso(d.date), fx + 12, fy + 8, 18);
      put(cutText(wmoText(d.code), fw - 24, 12), fx + 12, fy + 36, 12);
      put(fmt1(d.tMin) + " .. " + fmt1(d.tMax) + " C", fx + 12, fy + 60, 18);
    } else {
      put("Vorschau --", fx + 12, fy + 36, 18);
    }
  }

  drawButton(CONTENT_X, CONTENT_BOTTOM - 48, 220, 42, "Aktualisieren", "wx_refresh");
  if (!wifiConnected()) putRight("WLAN getrennt", CONTENT_X + CONTENT_W, CONTENT_BOTTOM - 34, 12);
}

void drawCalcDisplay() {
  M5.Display.fillRect(40, 84, 880, 76, BLACK_C);
  put("CALC", 56, 96, 12, WHITE_C, BLACK_C);
  String t = CALC_ERR ? "Fehler" : CALC_DISP;
  putRight(cutText(t, 840, 24), 900, 110, 24, WHITE_C, BLACK_C);
}

void drawCalcPartial() {
  if (REFRESH_COUNT >= 8) { render(true); return; }
  M5.Display.setEpdMode(epd_mode_t::epd_text);
  M5.Display.startWrite();
  drawCalcDisplay();
  M5.Display.endWrite();
  REFRESH_COUNT++;
}

void drawWindowCalc() {
  drawWindow("Rechner");
  drawCalcDisplay();
  struct Key { const char* lbl; int c, r, span, rows; };
  static const Key keys[] = {
    {"C",0,0,1,1},{"/",1,0,1,1},{"*",2,0,1,1},{"-",3,0,1,1},
    {"7",0,1,1,1},{"8",1,1,1,1},{"9",2,1,1,1},{"+",3,1,1,1},
    {"4",0,2,1,1},{"5",1,2,1,1},{"6",2,2,1,1},
    {"1",0,3,1,1},{"2",1,3,1,1},{"3",2,3,1,1},{"=",3,2,1,3},
    {"0",0,4,2,1},{".",2,4,1,1}
  };
  int kw = 210, gap = 12, x0 = 40, y0 = 178, kh = 48;
  for (auto& k : keys) {
    int x = x0 + k.c * (kw + gap);
    int y = y0 + k.r * (kh + 8);
    int w = kw * k.span + gap * (k.span - 1);
    int h = kh * k.rows + 8 * (k.rows - 1);
    if (!strcmp(k.lbl, "=")) {
      M5.Display.fillRect(x, y, w, h, BLACK_C);
      putCenter("=", x, w, y + h / 2 - 12, 24, WHITE_C, BLACK_C);
    } else {
      M5.Display.fillRect(x, y, w, h, WHITE_C);
      boxRect(x, y, w, h, 2, BLACK_C);
      putCenter(k.lbl, x, w, y + (h - 24) / 2, 24);
    }
    addZone(x, y, w, h, "calc", k.lbl);
  }
}

void drawWindowReader() {
  if (READER_VIEW == "read" && !READER_FILE.isEmpty()) {
    drawWindow("Lesen - " + READER_FILE);
    const int perPage = 9;
    int start = READER_PAGE * perPage;
    for (int i = 0; i < perPage; ++i) {
      int idx = start + i;
      if (idx >= (int)READER_LINES.size()) break;
      put(READER_LINES[idx], CONTENT_X, CONTENT_Y + 8 + i * 34, 24);
    }
    int pages = std::max(1, ((int)READER_LINES.size() + perPage - 1) / perPage);
    drawButton(CONTENT_X, CONTENT_BOTTOM - 42, 90, 38, "<", "reader_page", "", false, 18);
    HIT.back().argInt1 = -1;
    drawButton(CONTENT_X + 102, CONTENT_BOTTOM - 42, 130, 38, "Weiter", "reader_page", "", false, 18);
    HIT.back().argInt1 = 1;
    putCenter("Seite " + String(READER_PAGE + 1) + " / " + String(pages), CONTENT_X + 260, 260, CONTENT_BOTTOM - 32, 18);
    drawButton(CONTENT_X + CONTENT_W - 130, CONTENT_BOTTOM - 42, 130, 38, "Zurueck", "reader_back");
  } else {
    drawWindow("Lesen - " + STORE_LABEL);
    drawFileList("reader");
  }
}

void drawWindowSystem() {
  drawWindow("System & Sensoren");
  String climate = isnan(TEMP_C) ? "SHT30: --" : (fmt1(TEMP_C) + " C / " + String((int)(HUM_RH + 0.5f)) + " %");
  String bat = (BAT_PCT < 0) ? "-- V / -- %" : (fmt1(BAT_MV / 1000.0f) + " V / " + String(BAT_PCT) + " %");
  const char* lKeys[5] = {"SHT30 INNEN", "AKKU", "WLAN", "SPEICHER", "MEDIUM"};
  String lVals[5] = {climate, bat, wifiConnected() ? "verbunden" : "getrennt", STORE_LABEL, HAS_SD ? "SD aktiv" : "Flash"};
  const char* rKeys[5] = {"UHRZEIT", "DATUM", "DISPLAY", "AUTO-SLEEP", "VERSION"};
  String rVals[5] = {fmtClock() + "  " + fmtDateShort(), fmtDateLong(), String(W) + " x " + String(H) + " E-Ink", "3 Min Deep Sleep", "M5Paper CE 1.0"};
  for (int i = 0; i < 5; ++i) {
    int y = CONTENT_Y + 6 + i * 62;
    put(lKeys[i], CONTENT_X, y, 12);
    put(cutText(lVals[i], 400, 18), CONTENT_X, y + 20, 18);
    put(rKeys[i], CONTENT_X + 470, y, 12);
    put(cutText(rVals[i], 430, 18), CONTENT_X + 470, y + 20, 18);
  }
  drawButton(CONTENT_X, CONTENT_BOTTOM - 44, 165, 40, "Uhr stellen", "sys_time");
  drawButton(CONTENT_X + 177, CONTENT_BOTTOM - 44, 165, 40, "Aktualisieren", "sys_refresh");
  drawButton(CONTENT_X + 354, CONTENT_BOTTOM - 44, 120, 40, "WLAN", "sys_wifi");
  drawButton(CONTENT_X + 486, CONTENT_BOTTOM - 44, 165, 40, "Ausschalten", "sys_power_off", "", true);
  if (!SYS_MSG.isEmpty()) put(cutText(SYS_MSG, 240, 18), CONTENT_X + 663, CONTENT_BOTTOM - 32, 18);
}

void drawKeyboard() {
  M5.Display.fillRect(0, 0, W, HEADER_H, BLACK_C);
  put(KB_TITLE, 28, 20, 24, WHITE_C, BLACK_C);
  boxRect(766, 12, 166, 44, 2, WHITE_C);
  putCenter("Abbrechen", 766, 166, 24, 18, WHITE_C, BLACK_C);
  addZone(766, 12, 166, 44, "kb_cancel");

  boxRect(28, 84, 904, 92, 2);
  if (KB_BUF.isEmpty()) {
    put("Eingabe ...", 44, 118, 18);
  } else {
    // WLAN-Passwoerter im Editor aus Datenschutzgruenden maskieren
    String shownBuf = (KB_MODE == "wifi_pass") ? String(KB_BUF.length()) + " Zeichen (*)" : KB_BUF;
    auto lines = wrapLines(shownBuf + "|", 864, 24);
    int start = std::max(0, (int)lines.size() - 3);
    for (int i = 0; i < 3 && start + i < (int)lines.size(); ++i) {
      put(lines[start + i], 44, 96 + i * 30, 24);
    }
  }

  static const char* alphaRows[3] = {"QWERTZUIOP", "ASDFGHJKL#", "YXCVBNM###"};
  static const char* symRows[3]   = {"1234567890", "-_!@#$%&*+", "/:?=^~()[]"};
  for (int r = 0; r < 3; ++r) {
    for (int c = 0; c < 10; ++c) {
      char ch = SYM_ON ? symRows[r][c] : alphaRows[r][c];
      if (ch == '#') continue;
      int x = 28 + c * 91, y = 190 + r * 64;
      char shown = ch;
      if (!SYM_ON && isalpha((unsigned char)ch)) {
        shown = SHIFT_ON ? (char)toupper((unsigned char)ch) : (char)tolower((unsigned char)ch);
      }
      String lbl(shown);
      String val(shown);
      M5.Display.fillRect(x, y, 85, 58, WHITE_C);
      boxRect(x, y, 85, 58, 2);
      putCenter(lbl, x, 85, y + 16, 24);
      addZone(x, y, 85, 58, "kb_ch", val);
    }
  }
  drawButton(28, 402, 100, 58, "Shift", "kb_shift", "", SHIFT_ON && !SYM_ON, 18);
  drawButton(134, 402, 100, 58, SYM_ON ? "ABC" : "123", "kb_sym", "", SYM_ON, 18);
  drawButton(240, 402, 194, 58, "Leertaste", "kb_space", "", false, 18);
  drawButton(440, 402, 70, 58, ",", "kb_ch", ",", false, 24);
  drawButton(516, 402, 70, 58, ".", "kb_ch", ".", false, 24);
  if (KB_MODE == "text") {
    drawButton(592, 402, 80, 58, "NL", "kb_nl", "", false, 18);
    drawButton(678, 402, 100, 58, "Del", "kb_del", "", false, 18);
  } else {
    drawButton(592, 402, 180, 58, "Del", "kb_del", "", false, 18);
  }
  drawButton(784, 402, 154, 58, "OK", "kb_ok", "", true, 24);
  if (!KB_MSG.isEmpty()) put(KB_MSG, 28, 506, 12);
}

void drawTimeEditor() {
  M5.Display.fillRect(0, 0, W, HEADER_H, BLACK_C);
  put("UHR STELLEN", 28, 20, 24, WHITE_C, BLACK_C);
  boxRect(766, 12, 166, 44, 2, WHITE_C);
  putCenter("Abbrechen", 766, 166, 24, 18, WHITE_C, BLACK_C);
  addZone(766, 12, 166, 44, "time_cancel");

  const char* lbls[5] = {"Stunde", "Minute", "Tag", "Monat", "Jahr"};
  for (int i = 0; i < 5; ++i) {
    int y = 92 + i * 62;
    put(lbls[i], 60, y + 14, 18);
    String txt = (i == 4) ? String(TIME_VALUES[i]) : twoDigits(TIME_VALUES[i]);
    putCenter(txt, 380, 160, y + 2, 24);
    drawButton(580, y, 90, 48, "-", "time_adj", "", false, 24); HIT.back().argInt1 = i; HIT.back().argInt2 = -1;
    drawButton(682, y, 90, 48, "+", "time_adj", "", false, 24); HIT.back().argInt1 = i; HIT.back().argInt2 = 1;
  }
  drawButton(300, 404, 360, 52, "Speichern", "time_save", "", true, 24);
  if (!TIME_MSG.isEmpty()) put(TIME_MSG, 40, 476, 18);
}

void drawWifiEditor() {
  M5.Display.fillRect(0, 0, W, HEADER_H, BLACK_C);
  put("WLAN EINSTELLUNGEN", 28, 20, 24, WHITE_C, BLACK_C);
  boxRect(766, 12, 166, 44, 2, WHITE_C);
  putCenter("Zurueck", 766, 166, 24, 18, WHITE_C, BLACK_C);
  addZone(766, 12, 166, 44, "wifi_cancel");

  String st = wifiConnected()
      ? ("Aktiv: " + WiFi.SSID() + " (" + WiFi.localIP().toString() + ")")
      : "Nicht verbunden";
  put(cutText(st, 580, 18), 28, 86, 18);
  if (!WIFI_SSID.isEmpty()) {
    put("Auswahl: " + cutText(WIFI_SSID, 320, 18), 28, 114, 18);
  }

  drawButton(620, 82, 145, 42, "Scan", "wifi_scan", "", false, 18);
  drawButton(775, 82, 155, 42, wifiConnected() ? "Trennen" : "Verbinden",
             wifiConnected() ? "wifi_disc" : "wifi_conn", "", true, 18);

  const int rows = 6;
  if (WIFI_LIST.empty()) {
    put("Tippe auf 'Scan', um WLAN-Netze zu suchen.", 28, 180, 18);
  } else {
    for (int i = 0; i < rows; ++i) {
      int idx = WIFI_SCROLL_OFF + i;
      if (idx >= (int)WIFI_LIST.size()) break;
      int y = 148 + i * 48;
      bool sel = (WIFI_LIST[idx] == WIFI_SSID);
      if (sel) {
        M5.Display.fillRect(28, y, 902, 42, BLACK_C);
        put(cutText(WIFI_LIST[idx], 820, 18), 44, y + 11, 18, WHITE_C, BLACK_C);
      } else {
        boxRect(28, y, 902, 42, 1);
        put(cutText(WIFI_LIST[idx], 820, 18), 44, y + 11, 18);
      }
      addZone(28, y, 902, 42, "wifi_pick", WIFI_LIST[idx]);
    }
  }

  if (WIFI_SCROLL_OFF > 0) { drawButton(28, 452, 90, 42, "<", "wifi_scroll", "", false, 18); HIT.back().argInt1 = -1; }
  if (WIFI_SCROLL_OFF + rows < (int)WIFI_LIST.size()) { drawButton(128, 452, 90, 42, ">", "wifi_scroll", "", false, 18); HIT.back().argInt1 = 1; }
  drawButton(238, 452, 190, 42, "Passwort", "wifi_pass", "", false, 18);
  if (!WIFI_MSG.isEmpty()) put(cutText(WIFI_MSG, 480, 18), 448, 464, 18);
}

// ================= Aktionen =================
void openKeyboard(const String& title, const String& initial, const String& mode, const String& action) {
  MODAL = "kb"; KB_TITLE = title; KB_BUF = initial; KB_MODE = mode; KB_ACTION = action; KB_MSG = ""; SHIFT_ON = false; SYM_ON = false;
  render();
}

void openTimeEditor() {
  if (!CLOCK.valid) { TIME_VALUES[0]=12; TIME_VALUES[1]=0; TIME_VALUES[2]=1; TIME_VALUES[3]=1; TIME_VALUES[4]=2026; }
  else { TIME_VALUES[0]=CLOCK.h; TIME_VALUES[1]=CLOCK.mi; TIME_VALUES[2]=CLOCK.da; TIME_VALUES[3]=CLOCK.mo; TIME_VALUES[4]=CLOCK.y; }
  TIME_MSG = ""; MODAL = "time";
  render();
}

void openApp(const String& name) {
  APP = name; MODAL = ""; SYS_MSG = "";
  if (name == "notes") { NOTES_VIEW = "list"; NOTES_OFF = 0; NOTES_FILES = listTextFiles(); NOTES_MSG = ""; render(); return; }
  if (name == "reader") { READER_VIEW = "list"; READER_OFF = 0; READER_FILES = listTextFiles(); render(); return; }
  if (name == "system") { sampleClimate(); sampleBattery(); render(); return; }
  if (name == "weather") {
    if (!WX.valid) WX_MSG = "Lade Wetter ...";
    render();
    if (!WX.valid) { fetchWeather(); render(); }
    return;
  }
  render();
}

double calcApply(double a, double b, const String& op, bool& err) {
  if (op == "+") return a + b;
  if (op == "-") return a - b;
  if (op == "*") return a * b;
  if (b == 0.0) { err = true; return 0.0; }
  return a / b;
}

String calcFormat(double v) {
  if (isnan(v) || isinf(v) || v > 999999999999.0 || v < -999999999999.0) { CALC_ERR = true; return "Fehler"; }
  char buf[32];
  snprintf(buf, sizeof(buf), "%.6g", v);
  return String(buf);
}

// Verarbeitet Tasten- und Operatorlogik des Taschenrechners
void calcPress(const String& k) {
  if (k == "C") { CALC_DISP = "0"; CALC_ACC = 0; CALC_OP = ""; CALC_NEW = true; CALC_ERR = false; drawCalcPartial(); return; }
  if (CALC_ERR) { CALC_DISP = "0"; CALC_ACC = 0; CALC_OP = ""; CALC_NEW = true; CALC_ERR = false; }
  if (k.length() == 1 && isdigit((unsigned char)k[0])) {
    if (CALC_NEW || CALC_DISP == "0") { CALC_DISP = k; CALC_NEW = false; }
    else if (CALC_DISP.length() < 12) CALC_DISP += k;
  } else if (k == ".") {
    if (CALC_NEW) { CALC_DISP = "0."; CALC_NEW = false; }
    else if (CALC_DISP.indexOf('.') < 0) CALC_DISP += ".";
  } else if (k == "+" || k == "-" || k == "*" || k == "/") {
    double val = CALC_DISP.toDouble();
    if (!CALC_OP.isEmpty() && !CALC_NEW) val = calcApply(CALC_ACC, val, CALC_OP, CALC_ERR);
    CALC_ACC = val;
    CALC_DISP = CALC_ERR ? "Fehler" : calcFormat(val);
    CALC_OP = k; CALC_NEW = true;
  } else if (k == "=") {
    double val = CALC_DISP.toDouble();
    if (!CALC_OP.isEmpty()) val = calcApply(CALC_ACC, val, CALC_OP, CALC_ERR);
    CALC_DISP = CALC_ERR ? "Fehler" : calcFormat(val);
    CALC_OP = ""; CALC_NEW = true;
  }
  drawCalcPartial();
}

// Zentraler Dispatcher fuer alle Touch-Aktionen
void doZone(const HitZone& z) {
  if (z.kind == "start") { MODAL = (MODAL == "menu") ? "" : "menu"; render(); return; }
  if (z.kind == "menu") {
    if (z.arg == "power_off") { enterDeepSleep("Manuell"); return; }
    openApp(z.arg);
    return;
  }
  if (z.kind == "app") { openApp(z.arg); return; }
  if (z.kind == "close") { MODAL = ""; APP = "desktop"; render(); return; }
  if (z.kind == "noop") return;
  if (z.kind == "scroll") {
    if (z.arg == "notes") NOTES_OFF = std::max(0, std::min(NOTES_OFF + z.argInt1, std::max(0, (int)NOTES_FILES.size() - 1)));
    else READER_OFF = std::max(0, std::min(READER_OFF + z.argInt1, std::max(0, (int)READER_FILES.size() - 1)));
    render(); return;
  }
  if (z.kind == "note_new") { NOTES_VIEW = "list"; openKeyboard("NEUE DATEI", "", "name", "new_file"); return; }
  if (z.kind == "note_open") {
    NOTES_FILE = z.arg;
    EDIT_BUF = readFileLimit(z.arg, 2000);
    NOTES_DIRTY = false; NOTES_VIEW = "edit"; NOTES_MSG = ""; render(); return;
  }
  if (z.kind == "note_edit") { openKeyboard("NOTIZ BEARBEITEN", EDIT_BUF, "text", "note_edit"); return; }
  if (z.kind == "note_save") {
    NOTES_MSG = writeFile(NOTES_FILE, EDIT_BUF) ? "Gespeichert." : "Speichern fehlgeschlagen.";
    if (NOTES_MSG == "Gespeichert.") NOTES_DIRTY = false;
    render(); return;
  }
  if (z.kind == "note_back") { NOTES_VIEW = "list"; NOTES_FILES = listTextFiles(); render(); return; }
  if (z.kind == "reader_open") {
    String txt = readFileLimit(z.arg, 16000);
    if (txt.isEmpty()) return;
    READER_FILE = z.arg; READER_LINES = wrapLines(txt, CONTENT_W - 20, 24);
    READER_PAGE = 0; READER_VIEW = "read"; render(); return;
  }
  if (z.kind == "reader_page") {
    int pages = std::max(1, ((int)READER_LINES.size() + 8) / 9);
    READER_PAGE = std::max(0, std::min(READER_PAGE + z.argInt1, pages - 1));
    render(); return;
  }
  if (z.kind == "reader_back") { READER_VIEW = "list"; READER_FILES = listTextFiles(); render(); return; }
  if (z.kind == "calc") { calcPress(z.arg); return; }
  if (z.kind == "wx_refresh") { render(); fetchWeather(); render(); return; }
  if (z.kind == "sys_time") { openTimeEditor(); return; }
  if (z.kind == "sys_refresh") { sampleClimate(); sampleBattery(); SYS_MSG = "Werte aktualisiert."; render(); return; }
  if (z.kind == "sys_wifi") { MODAL = "wifi"; WIFI_MSG = ""; render(); return; }
  if (z.kind == "sys_power_off") { enterDeepSleep("Manuell"); return; }
  if (z.kind == "wifi_cancel") { MODAL = ""; render(); return; }
  if (z.kind == "wifi_scan") {
    WIFI_MSG = "Suche Netzwerke ...";
    render();
    scanWifiNetworks();
    render();
    return;
  }
  if (z.kind == "wifi_pick") {
    WIFI_SSID = z.arg;
    WIFI_MSG = "Netz gewaehlt.";
    render();
    return;
  }
  if (z.kind == "wifi_scroll") {
    WIFI_SCROLL_OFF = std::max(0, std::min(WIFI_SCROLL_OFF + z.argInt1, std::max(0, (int)WIFI_LIST.size() - 1)));
    render();
    return;
  }
  if (z.kind == "wifi_pass") {
    openKeyboard("WLAN PASSWORT", WIFI_PASS, "wifi_pass", "wifi_pass");
    return;
  }
  if (z.kind == "wifi_conn") {
    connectWifi();
    render();
    return;
  }
  if (z.kind == "wifi_disc") {
    WiFi.disconnect();
    WIFI_MSG = "Getrennt.";
    render();
    return;
  }
  if (z.kind == "time_cancel") { MODAL = ""; render(); return; }
  if (z.kind == "time_adj") {
    int f = z.argInt1, d = z.argInt2;
    int v = TIME_VALUES[f] + d;
    if (f == 0) v = (v + 24) % 24;
    else if (f == 1) v = (v + 60) % 60;
    else if (f == 2) { int md = daysInMonth(TIME_VALUES[4], TIME_VALUES[3]); v = 1 + (v - 1 + md * 2) % md; }
    else if (f == 3) { v = 1 + (v - 1 + 24) % 12; int md = daysInMonth(TIME_VALUES[4], v); if (TIME_VALUES[2] > md) TIME_VALUES[2] = md; }
    else { if (v < 2020) v = 2099; if (v > 2099) v = 2020; }
    TIME_VALUES[f] = v; render(); return;
  }
  if (z.kind == "time_save") {
    m5::rtc_date_t dt{(int16_t)TIME_VALUES[4], (int8_t)TIME_VALUES[3], (int8_t)TIME_VALUES[2], 0};
    m5::rtc_time_t tm{(int8_t)TIME_VALUES[0], (int8_t)TIME_VALUES[1], 0};
    M5.Rtc.setDate(&dt); M5.Rtc.setTime(&tm);
    readClock();
    SYS_MSG = "Uhr gestellt: " + fmtClock();
    MODAL = ""; render(true); return;
  }
  if (z.kind == "kb_cancel") {
    MODAL = (KB_ACTION == "wifi_pass") ? "wifi" : "";
    render();
    return;
  }
  if (z.kind == "kb_shift") { SYM_ON = false; SHIFT_ON = !SHIFT_ON; render(); return; }
  if (z.kind == "kb_sym") { SYM_ON = !SYM_ON; render(); return; }
  if (z.kind == "kb_space") { KB_BUF += " "; render(); return; }
  if (z.kind == "kb_nl") { if (KB_MODE == "text") KB_BUF += "\n"; render(); return; }
  if (z.kind == "kb_del") { if (!KB_BUF.isEmpty()) KB_BUF.remove(KB_BUF.length() - 1); render(); return; }
  if (z.kind == "kb_ch") {
    size_t lim = (KB_MODE == "text") ? 2000 : ((KB_MODE == "wifi_pass") ? 64 : 24);
    if (KB_BUF.length() < lim) {
      KB_BUF += z.arg;
    }
    render(); return;
  }
  if (z.kind == "kb_ok") {
    if (KB_ACTION == "note_edit") { EDIT_BUF = KB_BUF.substring(0, 2000); NOTES_DIRTY = true; MODAL = ""; render(); return; }
    if (KB_ACTION == "wifi_pass") {
      WIFI_PASS = KB_BUF;
      MODAL = "wifi";
      WIFI_MSG = "Passwort uebernommen.";
      render();
      return;
    }
    if (KB_ACTION == "new_file") {
      String name = uniqueFilename(cleanFilename(KB_BUF));
      if (name.isEmpty()) { KB_MSG = "Bitte einen Namen eingeben."; render(); return; }
      if (writeFile(name, "")) {
        NOTES_FILE = name; EDIT_BUF = ""; NOTES_DIRTY = false; NOTES_VIEW = "edit"; NOTES_MSG = "Neu: " + name; MODAL = ""; render();
      } else { KB_MSG = "Datei konnte nicht angelegt werden."; render(); }
    }
  }
}

// Zeichnet den kompletten Screen und waehlt den E-Ink-Refresh-Modus
void render(bool forceQuality) {
  epd_mode_t mode = (forceQuality || REFRESH_COUNT >= 8) ? epd_mode_t::epd_quality
                   : ((MODAL == "kb" || APP == "calc") ? epd_mode_t::epd_text : epd_mode_t::epd_fast);
  HIT.clear();
  M5.Display.setEpdMode(mode);
  M5.Display.startWrite();
  M5.Display.fillRect(0, 0, W, H, WHITE_C);
  if (MODAL == "kb") drawKeyboard();
  else if (MODAL == "time") drawTimeEditor();
  else if (MODAL == "wifi") drawWifiEditor();
  else {
    drawStatus();
    drawTaskbar();
    if (APP == "desktop") drawDesktop();
    else if (APP == "notes") drawWindowNotes();
    else if (APP == "weather") drawWindowWeather();
    else if (APP == "calc") drawWindowCalc();
    else if (APP == "reader") drawWindowReader();
    else if (APP == "system") drawWindowSystem();
    if (MODAL == "menu") drawStartMenu();
  }
  M5.Display.endWrite();
  REFRESH_COUNT = (mode == epd_mode_t::epd_quality) ? 0 : (REFRESH_COUNT + 1);
}

// Sucht rueckwaerts, damit ueberlappende Top-Layer (z. B. Startmenue) Vorrang haben
void handleTap(int x, int y) {
  if (x < 0 || x >= W || y < 0 || y >= H) return;
  for (int i = (int)HIT.size() - 1; i >= 0; --i) {
    const auto& z = HIT[i];
    if (x >= z.x && x <= z.x + z.w && y >= z.y && y <= z.y + z.h) {
      doZone(z);
      return;
    }
  }
  if (MODAL == "menu") { MODAL = ""; render(); }
}

// Entprelltes Touch-Polling mit Mindestdauer (40 ms) fuer einen Tap
void pollTouch() {
  uint32_t now = millis();
  if (M5.Touch.getCount() > 0) {
    auto det = M5.Touch.getDetail();
    if (!T_ACTIVE && T_UP >= 3) { T_ACTIVE = true; T_START = now; }
    T_X = det.x; T_Y = det.y; T_UP = 0;
    LAST_INTERACTION = now;
  } else {
    if (T_ACTIVE) {
      T_ACTIVE = false;
      if (now - T_START >= 40) {
        LAST_INTERACTION = now;
        handleTap(T_X, T_Y);
      }
    }
    if (T_UP < 3) T_UP++;
  }
}

void setup() {
  auto cfg = M5.config();
  cfg.clear_display = true;
  M5.begin(cfg);

  // Querformat sicherstellen und Geometrie an tatsaechliche Displaymasse anpassen
  if (M5.Display.width() < M5.Display.height()) M5.Display.setRotation(1);
  W = M5.Display.width();
  H = M5.Display.height();
  TASKBAR_Y = H - TASKBAR_H;
  WIN_W = W - 24;
  WIN_H = H - STATUS_H - TASKBAR_H - 16;
  CONTENT_W = WIN_W - 16;
  CONTENT_BOTTOM = WIN_Y + WIN_H - 6;

  initStorage();
  loadSavedWifi();
  autoConnectWifi();
  sampleClimate();
  sampleBattery();
  readClock();
  if (CLOCK.valid) LAST_MIN_KEY = CLOCK.h * 60 + CLOCK.mi;

  uint32_t now = millis();
  LAST_CHECK = LAST_CLIMATE = LAST_BATTERY = LAST_INTERACTION = now;
  render(true);
}

void loop() {
  M5.update();
  uint32_t now = millis();

  // Inaktivitaets-Timer fuer Deep Sleep
  if (now - LAST_INTERACTION >= AUTO_SLEEP_MS) {
    enterDeepSleep("Auto 3m");
  }

  // Sekundentakt: bei Minutenwechsel Statusleiste partiell aktualisieren
  if (now - LAST_CHECK >= 1000) {
    LAST_CHECK = now;
    readClock();
    if (CLOCK.valid && MODAL.isEmpty()) {
      int k = CLOCK.h * 60 + CLOCK.mi;
      if (k != LAST_MIN_KEY) { LAST_MIN_KEY = k; drawStatusPartial(); }
    }
  }
  // SHT30 alle 15 Minuten neu lesen
  if (now - LAST_CLIMATE >= 900000) {
    LAST_CLIMATE = now;
    sampleClimate();
    if (MODAL.isEmpty() && (APP == "desktop" || APP == "system")) render();
  }
  // Akku alle 5 Minuten neu messen
  if (now - LAST_BATTERY >= 300000) {
    LAST_BATTERY = now;
    sampleBattery();
    if (MODAL.isEmpty() && (APP == "desktop" || APP == "system")) render();
  }

  pollTouch();
  delay(40);
}
