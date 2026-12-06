#include <WiFi.h>
#include <esp_wifi.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include "ESP32-HUB75-MatrixPanel-I2S-DMA.h"
#include "Tiny4x6.h"

// --------------------------------------------------
// WIFI
// --------------------------------------------------
const char* WIFI_SSID = "FRITZ!Box 7530 CX";
const char* WIFI_PASS = "your wifi password";

// --------------------------------------------------
// WEATHER (Open-Meteo, free, no API key)
// --------------------------------------------------
// Set location to London. Find coordinates e.g. on https://www.latlong.net/
const float WEATHER_LATITUDE = 51.5074;
const float WEATHER_LONGITUDE = -0.1278;

const int WEATHER_SCREEN = 0;                                   // Screen dedicated to weather
const unsigned long WEATHER_UPDATE_INTERVAL_MS = 10 * 60 * 1000; // Refresh every 10 min
const unsigned long WEATHER_RETRY_INTERVAL_MS = 60 * 1000;       // Retry after failure
const unsigned long WEATHER_STALE_INTERVAL_MS = 30 * 60 * 1000;  // Mark stale after 30 min

// --------------------------------------------------
// PANEL + BUTTON
// --------------------------------------------------
#define PANEL_RES_X 64
#define PANEL_RES_Y 32
#define PANEL_CHAIN 1

const int BUTTON1_PIN = 34;
const int BUTTON2_PIN = 36;

MatrixPanel_I2S_DMA *dma_display = nullptr;
WebServer server(80);
Preferences prefs;

// --------------------------------------------------
// APP CONFIG
// --------------------------------------------------
const int NUM_SCREENS = 8;
const int MAX_OBJECTS = 10;

volatile int currentScreen = 0;
volatile bool renderRequested = false;
volatile int brightnessLevel = 0;  // Start at Low

const int BRIGHTNESSES[] = {20, 64, 255};
const int NUM_BRIGHTNESS_LEVELS = sizeof(BRIGHTNESSES) / sizeof(BRIGHTNESSES[0]);

bool lastButtonState1 = HIGH;
bool buttonStableState1 = HIGH;
unsigned long lastDebounceTime1 = 0;

bool lastButtonState2 = HIGH;
bool buttonStableState2 = HIGH;
unsigned long lastDebounceTime2 = 0;

const unsigned long debounceDelay = 50;

// delayed save
bool prefsDirty = false;
unsigned long lastPrefsChangeMs = 0;
const unsigned long prefsSaveDelayMs = 1000;

// preferences
const char* PREF_NAMESPACE = "matrixapp";
const char* KEY_CURRENT_SCREEN = "curscr";
const char* KEY_BRIGHTNESS_LEVEL = "brightness";

// CONSTANTS
int16_t SENTINEL_SLIGHTLY_NEGATIVE_BAR_VALUE = -255;

// Stale chart variables
const unsigned long CHART_STALE_INTERVAL_MS = 60 * 1000;
unsigned long last_chart_update_time = 0;
bool is_chart_stale = false;

// --------------------------------------------------
// COLOURS
// --------------------------------------------------
uint16_t myBLACK = dma_display->color565(0, 0, 0);
uint16_t myWHITE = dma_display->color565(255, 255, 255);
uint16_t myRED = dma_display->color565(255, 0, 0);
uint16_t myGREEN = dma_display->color565(0, 255, 0);
uint16_t myBLUE = dma_display->color565(0, 0, 255);

// Chart colours
uint16_t colourUpShade = dma_display->color565(0, 0, 60);
uint16_t colourUpRange = dma_display->color565(0, 0, 120);
uint16_t colourUpClose = dma_display->color565(0, 0, 255);
uint16_t colourDownShade = dma_display->color565(60, 0, 0);
uint16_t colourDownRange = dma_display->color565(120, 0, 0);
uint16_t colourDownClose = dma_display->color565(255, 0, 0);

// --------------------------------------------------
// DATA MODEL
// --------------------------------------------------
enum ObjectType {
  OBJ_NONE = 0,
  OBJ_TEXT,
  OBJ_RECT,
  OBJ_CIRCLE,
  OBJ_LINE,
  OBJ_CHART
};

struct ColorRGB {
  uint8_t r = 255;
  uint8_t g = 255;
  uint8_t b = 255;
};

struct Bar {
  int16_t  h = 0;
  int16_t  l = 0;
  int16_t  c = 0;
};

struct DrawingObject {
  bool used = false;
  bool visible = true;
  ObjectType type = OBJ_NONE;
  ColorRGB color;

  // Shared
  int x = 0;
  int y = 0;

  // Text
  char text[64] = "";
  uint8_t size = 1;

  // Rect
  int w = 0;
  int h = 0;
  bool filled = false;

  // Circle
  int radius = 0;

  // Line
  int x1 = 0;
  int y1 = 0;
  int x2 = 0;
  int y2 = 0;

  // Chart
  uint8_t base = 15;
  uint8_t len = 0;
  Bar* bars = nullptr;
};

DrawingObject screens[NUM_SCREENS][MAX_OBJECTS];

// --------------------------------------------------
// DISPLAY FUNCTIONS
// --------------------------------------------------
void displayBegin() {
  HUB75_I2S_CFG mxconfig(
    PANEL_RES_X,
    PANEL_RES_Y,
    PANEL_CHAIN
  );

  mxconfig.clkphase = false;
  mxconfig.driver = HUB75_I2S_CFG::FM6047;

  dma_display = new MatrixPanel_I2S_DMA(mxconfig);

  if (!dma_display->begin()) {
    Serial.println("Matrix allocation failed!");
    while (true) delay(1000);
  }

  dma_display->setBrightness8(BRIGHTNESSES[brightnessLevel]);
  dma_display->clearScreen();

  delay(1000);
  for (int y = 0; y < PANEL_RES_Y; y++) {
    int intensity = y / 2;
    dma_display->drawLine(0, y, PANEL_RES_X - 1, y, dma_display->color444(intensity, intensity, intensity));
  }

  dma_display->fillCircle(40, 22, 10, dma_display->color444(15, 0, 15));
  delay(1000);
}

uint16_t rgbTo565(uint8_t r, uint8_t g, uint8_t b) {
  return dma_display->color565(r, g, b);
}

void displayClear() {
  dma_display->clearScreen();
}

void drawTextOnDisplay(int x, int y, const char* text, uint8_t size, uint16_t color) {
  dma_display->setTextWrap(false);
  dma_display->setTextSize(size);
  dma_display->setTextColor(color);
  dma_display->setCursor(x, y);
  dma_display->print(text);
}

void drawRectOnDisplay(int x, int y, int w, int h, bool filled, uint16_t color) {
  if (filled) dma_display->fillRect(x, y, w, h, color);
  else dma_display->drawRect(x, y, w, h, color);
}

void drawCircleOnDisplay(int x, int y, int radius, bool filled, uint16_t color) {
  if (filled) dma_display->fillCircle(x, y, radius, color);
  else dma_display->drawCircle(x, y, radius, color);
}

void drawLineOnDisplay(int x1, int y1, int x2, int y2, uint16_t color) {
  dma_display->drawLine(x1, y1, x2, y2, color);
}

int16_t toY(int16_t y) {
  return PANEL_RES_Y - y;

}

void drawChartOnDisplay(int base, int len, Bar* bars) {

  for (int x = 0; x < len; x++) {
    Bar& bar = bars[x];
    int bar_c = (bar.c == SENTINEL_SLIGHTLY_NEGATIVE_BAR_VALUE) ? base : bar.c;

    if (bar_c > bar.h or bar_c < bar.l or bar.h < bar.l) {
      Serial.printf("ERROR: Invalid bar: base=%d, h=%d, l=%d, c=%d\n", base, bar.h, bar.l, bar.c);
      continue;
    }

    if (bar.h == base and bar.l == base) {
      // do nothing

    } else if (bar.h > base && bar.l < base) {
      dma_display->drawLine(x, toY(bar.l), x, toY(base - 1), colourDownRange);
      dma_display->drawLine(x, toY(base), x, toY(bar.h), colourUpRange);

    } else if (bar.l < base) {
      if (bar.h < base) {
        dma_display->drawLine(x, toY(bar.h + 1), x, toY(base), colourDownShade);
      }
      if (bar.l < bar.h) {
        dma_display->drawLine(x, toY(bar.l), x, toY(bar.h), colourDownRange);
      }
    
    } else if (bar.h > base) {
      if (bar.l > base) {
        dma_display->drawLine(x, toY(base), x, toY(bar.l - 1), colourUpShade);
      }
      if (bar.l < bar.h) {
        dma_display->drawLine(x, toY(bar.l), x, toY(bar.h), colourUpRange);
      }
    }

    dma_display->drawPixel(x, toY(bar_c), bar.c < base ? colourDownClose : colourUpClose);
  }

  // Draw stale mark
  if (is_chart_stale) {
    dma_display->drawLine(0, 1, 8, 9, myRED);
    dma_display->drawLine(0, 9, 8, 1, myRED);
  }
}

// --------------------------------------------------
// WEATHER
// --------------------------------------------------
struct WeatherData {
  bool valid = false;
  float temperature = 0;   // °C
  int humidity = 0;        // %
  int code = 0;            // WMO weather code
  bool isDay = true;
  unsigned long updatedMs = 0;
};

WeatherData weather;
unsigned long lastWeatherAttemptMs = 0;
bool weatherAttempted = false;
bool lastWeatherFetchOk = false;
bool isWeatherStale = false;

// This panel has green and blue swapped (see renderCurrentScreen), so swap here too.
uint16_t panelColor(uint8_t r, uint8_t g, uint8_t b) {
  return dma_display->color565(r, b, g);
}

bool fetchWeather() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Weather: WiFi not connected");
    return false;
  }

  char url[200];
  snprintf(url, sizeof(url),
    "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
    "&current=temperature_2m,relative_humidity_2m,weather_code,is_day",
    WEATHER_LATITUDE, WEATHER_LONGITUDE);

  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(5000);

  if (!http.begin(url)) {
    Serial.println("Weather: http.begin failed");
    return false;
  }

  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("Weather: HTTP error %d\n", code);
    http.end();
    return false;
  }

  String body = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body);
  if (err) {
    Serial.printf("Weather: JSON parse failed: %s\n", err.c_str());
    return false;
  }

  JsonObject cur = doc["current"];
  if (cur.isNull() || !cur["temperature_2m"].is<float>()) {
    Serial.println("Weather: missing 'current' data");
    return false;
  }

  weather.temperature = cur["temperature_2m"];
  weather.humidity = cur["relative_humidity_2m"] | 0;
  weather.code = cur["weather_code"] | 0;
  weather.isDay = (cur["is_day"] | 1) == 1;
  weather.valid = true;
  weather.updatedMs = millis();

  Serial.printf("Weather: %.1fC, %d%%, code %d\n", weather.temperature, weather.humidity, weather.code);
  return true;
}

void handleWeatherUpdate() {
  unsigned long interval = lastWeatherFetchOk ? WEATHER_UPDATE_INTERVAL_MS : WEATHER_RETRY_INTERVAL_MS;

  if (!weatherAttempted || millis() - lastWeatherAttemptMs > interval) {
    weatherAttempted = true;
    lastWeatherAttemptMs = millis();
    lastWeatherFetchOk = fetchWeather();
    if (lastWeatherFetchOk && currentScreen == WEATHER_SCREEN) {
      renderRequested = true;
    }
  }

  unsigned long now = millis();

  bool stale = !weather.valid || (now - weather.updatedMs > WEATHER_STALE_INTERVAL_MS);
  if (stale != isWeatherStale) {
    isWeatherStale = stale;
    if (currentScreen == WEATHER_SCREEN) renderRequested = true;
  }
}

const char* weatherLabel(int code) {
  switch (code) {
    case 0:  return "Clear";
    case 1:  return "Mostly clr";
    case 2:  return "Part cloud";
    case 3:  return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: case 56: case 57: return "Drizzle";
    case 61: case 63: case 65: return "Rain";
    case 66: case 67: return "Frz rain";
    case 71: case 73: case 75: case 77: return "Snow";
    case 80: case 81: case 82: return "Showers";
    case 85: case 86: return "Snow shwr";
    case 95: return "Thunder";
    case 96: case 99: return "T-storm";
    default: return "?";
  }
}

// ---- Colour helpers ----
uint16_t lerpColor(uint8_t r1, uint8_t g1, uint8_t b1, uint8_t r2, uint8_t g2, uint8_t b2, float t) {
  if (t < 0) t = 0;
  if (t > 1) t = 1;
  return panelColor(r1 + (r2 - r1) * t, g1 + (g2 - g1) * t, b1 + (b2 - b1) * t);
}

// Hue 0..359 -> fully saturated colour
uint16_t hueColor(int hue) {
  hue %= 360;
  int sector = hue / 60;
  uint8_t x = (hue % 60) * 255 / 60;
  switch (sector) {
    case 0:  return panelColor(255, x, 0);
    case 1:  return panelColor(255 - x, 255, 0);
    case 2:  return panelColor(0, 255, x);
    case 3:  return panelColor(0, 255 - x, 255);
    case 4:  return panelColor(x, 0, 255);
    default: return panelColor(255, 0, 255 - x);
  }
}

void drawRainbowText(int x, int y, const char* text, int hueStart, int hueStep) {
  char ch[2] = {0, 0};
  for (int i = 0; text[i]; i++) {
    ch[0] = text[i];
    drawTextOnDisplay(x + i * 6, y, ch, 1, hueColor(hueStart + i * hueStep));
  }
}

// Smooth scale: blue (cold) -> cyan -> green -> yellow -> orange -> red (hot)
uint16_t temperatureColor(float t) {
  struct Stop { float t; uint8_t r, g, b; };
  static const Stop stops[] = {
    {-10,  90,  90, 255},
    {  0,   0, 200, 255},
    { 10,   0, 255, 120},
    { 18, 255, 230,   0},
    { 25, 255, 120,   0},
    { 32, 255,   0,   0},
  };
  const int n = sizeof(stops) / sizeof(stops[0]);
  if (t <= stops[0].t) return panelColor(stops[0].r, stops[0].g, stops[0].b);
  for (int i = 1; i < n; i++) {
    if (t <= stops[i].t) {
      const Stop &a = stops[i - 1], &b = stops[i];
      return lerpColor(a.r, a.g, a.b, b.r, b.g, b.b, (t - a.t) / (b.t - a.t));
    }
  }
  return panelColor(stops[n - 1].r, stops[n - 1].g, stops[n - 1].b);
}

// Accent colour for the condition label
uint16_t weatherAccent(int code, bool isDay) {
  if (code <= 1)  return isDay ? panelColor(255, 210, 0) : panelColor(170, 170, 255);
  if (code == 2)  return isDay ? panelColor(255, 230, 140) : panelColor(190, 190, 255);
  if (code == 3)  return panelColor(170, 200, 255);
  if (code == 45 || code == 48) return panelColor(190, 160, 230);
  if ((code >= 71 && code <= 77) || code == 85 || code == 86) return panelColor(200, 245, 255);
  if (code >= 95) return panelColor(230, 110, 255);
  if (code >= 51) return panelColor(0, 170, 255);
  return panelColor(200, 200, 200);
}

uint16_t humidityColor(int h) {
  if (h < 30) return panelColor(255, 140, 0);   // dry
  if (h < 60) return panelColor(0, 230, 100);   // comfortable
  if (h < 80) return panelColor(0, 200, 255);   // humid
  return panelColor(60, 100, 255);              // very humid
}

// ---- Icon parts ----
// Cloud about 14x10 px with top-left at (ox, oy), with a shaded underside
void drawCloudShape(int ox, int oy, uint16_t c) {
  dma_display->fillCircle(ox + 4, oy + 5, 3, c);
  dma_display->fillCircle(ox + 9, oy + 4, 4, c);
  dma_display->fillRect(ox + 1, oy + 5, 13, 4, c);
}

void drawCloud(int ox, int oy, bool stormy) {
  uint16_t shade = stormy ? panelColor(60, 60, 110)   : panelColor(80, 110, 170);
  uint16_t light = stormy ? panelColor(140, 140, 170) : panelColor(235, 235, 245);
  drawCloudShape(ox, oy + 1, shade);
  drawCloudShape(ox, oy, light);
  // highlight on top of the big bump
  dma_display->drawPixel(ox + 8, oy + 1, stormy ? panelColor(190, 190, 210) : myWHITE);
  dma_display->drawPixel(ox + 9, oy + 1, stormy ? panelColor(190, 190, 210) : myWHITE);
}

void drawSun(int cx, int cy, int r) {
  uint16_t orange = panelColor(255, 100, 0);
  uint16_t yellow = panelColor(255, 210, 0);
  uint16_t core   = panelColor(255, 250, 150);

  // Rays, alternating orange and yellow
  int d = r + 2;
  int e = (d * 7) / 10 + 1;
  dma_display->drawLine(cx, cy - d - 1, cx, cy - d, yellow);
  dma_display->drawLine(cx, cy + d, cx, cy + d + 1, yellow);
  dma_display->drawLine(cx - d - 1, cy, cx - d, cy, yellow);
  dma_display->drawLine(cx + d, cy, cx + d + 1, cy, yellow);
  dma_display->drawPixel(cx - e, cy - e, orange);
  dma_display->drawPixel(cx + e, cy - e, orange);
  dma_display->drawPixel(cx - e, cy + e, orange);
  dma_display->drawPixel(cx + e, cy + e, orange);

  // Disc: orange rim, yellow body, pale core
  dma_display->fillCircle(cx, cy, r, orange);
  dma_display->fillCircle(cx, cy, r - 1, yellow);
  if (r >= 3) dma_display->fillCircle(cx - 1, cy - 1, r - 3, core);
}

void drawMoon(int cx, int cy, int r, bool stars) {
  dma_display->fillCircle(cx, cy, r, panelColor(255, 240, 160));
  dma_display->fillCircle(cx + 3, cy - 2, r - 1, myBLACK);
  if (stars) {
    dma_display->drawPixel(13, 2, myWHITE);
    dma_display->drawPixel(11, 9, panelColor(120, 200, 255));
    dma_display->drawPixel(14, 13, panelColor(255, 200, 120));
  }
}

void drawSnowflake(int x, int y, uint16_t c) {
  dma_display->drawPixel(x, y, c);
  dma_display->drawPixel(x - 1, y, c);
  dma_display->drawPixel(x + 1, y, c);
  dma_display->drawPixel(x, y - 1, c);
  dma_display->drawPixel(x, y + 1, c);
}

// 16x16 weather icon with top-left at (0, 0)
void drawWeatherIcon(int code, bool isDay) {
  if (code == 0 || code == 1) {
    if (isDay) drawSun(7, 7, 4);
    else       drawMoon(6, 7, 5, true);

  } else if (code == 2) {
    if (isDay) drawSun(5, 5, 3);
    else       drawMoon(5, 5, 4, false);
    drawCloud(2, 6, false);

  } else if (code == 3) {
    drawCloud(1, 3, false);

  } else if (code == 45 || code == 48) {
    uint16_t c1 = panelColor(150, 140, 210);
    uint16_t c2 = panelColor(210, 200, 240);
    dma_display->drawLine(1, 3, 12, 3, c1);
    dma_display->drawLine(3, 6, 14, 6, c2);
    dma_display->drawLine(0, 9, 11, 9, c1);
    dma_display->drawLine(4, 12, 15, 12, c2);

  } else if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
    drawCloud(1, 0, false);
    uint16_t white = myWHITE;
    uint16_t ice   = panelColor(120, 220, 255);
    drawSnowflake(3, 12, white);
    drawSnowflake(8, 14, ice);
    drawSnowflake(13, 12, white);

  } else if (code >= 95) {
    drawCloud(1, 0, true);
    uint16_t yellow = panelColor(255, 230, 0);
    uint16_t orange = panelColor(255, 110, 0);
    dma_display->drawLine(9, 10, 6, 13, yellow);
    dma_display->drawLine(6, 13, 10, 13, yellow);
    dma_display->drawLine(10, 13, 8, 15, orange);
    // a few rain drops either side
    dma_display->drawPixel(3, 12, panelColor(0, 170, 255));
    dma_display->drawPixel(13, 11, panelColor(0, 170, 255));

  } else if (code >= 51) {  // drizzle / rain / showers
    bool showers = (code >= 80);
    if (showers && isDay) drawSun(11, 3, 2);
    drawCloud(1, 0, code >= 63);
    bool heavy = (code >= 61);
    uint16_t cyan = panelColor(0, 220, 255);
    uint16_t blue = panelColor(0, 90, 255);
    int i = 0;
    for (int x = 3; x <= 12; x += 3, i++) {
      dma_display->drawLine(x, 11, x - 1, heavy ? 14 : 12, (i % 2) ? blue : cyan);
    }

  } else {
    drawTextOnDisplay(4, 4, "?", 1, panelColor(200, 200, 200));
  }
}

void drawWeatherScreen() {
  if (!weather.valid) {
    drawRainbowText(2, 8, "Weather", 0, 45);
    drawTextOnDisplay(2, 18, "loading..", 1, panelColor(110, 110, 140));
    return;
  }

  drawWeatherIcon(weather.code, weather.isDay);

  // Temperature: size 2 (12px per char) with a drop shadow and a degree ring
  char buf[16];
  snprintf(buf, sizeof(buf), "%d", (int)lroundf(weather.temperature));
  uint16_t tc = temperatureColor(weather.temperature);
  uint16_t shadow = panelColor(40, 40, 80);
  int tx = 20;
  int degX = tx + strlen(buf) * 12;
  drawTextOnDisplay(tx + 1, 2, buf, 2, shadow);
  dma_display->drawCircle(degX + 1, 3, 1, shadow);
  drawTextOnDisplay(tx, 1, buf, 2, tc);
  dma_display->drawCircle(degX, 2, 1, tc);

  // Condition, coloured by weather type
  drawTextOnDisplay(1, 16, weatherLabel(weather.code), 1, weatherAccent(weather.code, weather.isDay));

  // Humidity: dim label, coloured value, and a gradient bar
  drawTextOnDisplay(1, 24, "Hum", 1, panelColor(120, 120, 150));
  snprintf(buf, sizeof(buf), "%d%%", weather.humidity);
  drawTextOnDisplay(25, 24, buf, 1, humidityColor(weather.humidity));

  const int barX = 50, barY = 26, barW = 13, barH = 4;
  dma_display->drawRect(barX - 1, barY - 1, barW + 2, barH + 2, panelColor(40, 40, 70));
  int fill = (constrain(weather.humidity, 0, 100) * barW + 50) / 100;
  for (int i = 0; i < fill; i++) {
    uint16_t c = lerpColor(0, 230, 255, 60, 60, 255, (float)i / (barW - 1));
    dma_display->drawLine(barX + i, barY, barX + i, barY + barH - 1, c);
  }

  // Stale mark (top-right): data older than WEATHER_STALE_INTERVAL_MS
  if (isWeatherStale) {
    dma_display->fillRect(61, 0, 3, 3, myRED);
  }
}

// --------------------------------------------------
// HELPERS
// --------------------------------------------------
bool validScreen(int s) {
  return s >= 0 && s < NUM_SCREENS;
}

bool validSlot(int s) {
  return s >= 0 && s < MAX_OBJECTS;
}

void clearObject(int screen, int slot) {
  if (screens[screen][slot].bars != nullptr) {
    delete[] screens[screen][slot].bars;
  }
  screens[screen][slot] = DrawingObject();
}

void clearScreenData(int screen) {
  for (int i = 0; i < MAX_OBJECTS; i++) {
    clearObject(screen, i);
  }
}

ObjectType parseType(const char* typeStr) {
  if (strcmp(typeStr, "text") == 0) return OBJ_TEXT;
  if (strcmp(typeStr, "rect") == 0) return OBJ_RECT;
  if (strcmp(typeStr, "circle") == 0) return OBJ_CIRCLE;
  if (strcmp(typeStr, "line") == 0) return OBJ_LINE;
  if (strcmp(typeStr, "chart") == 0) return OBJ_CHART;
  return OBJ_NONE;
}

void renderCurrentScreen() {
  displayClear();

  // The weather screen is drawn from live data rather than stored objects.
  if (currentScreen == WEATHER_SCREEN) {
    drawWeatherScreen();
    return;
  }

  for (int i = 0; i < MAX_OBJECTS; i++) {
    DrawingObject &obj = screens[currentScreen][i];
    if (!obj.used || !obj.visible) continue;

    uint16_t color565 = rgbTo565(obj.color.r, obj.color.b, obj.color.g);

    switch (obj.type) {
      case OBJ_TEXT:
        drawTextOnDisplay(obj.x, obj.y, obj.text, obj.size, color565);
        break;

      case OBJ_RECT:
        drawRectOnDisplay(obj.x, obj.y, obj.w, obj.h, obj.filled, color565);
        break;

      case OBJ_CIRCLE:
        drawCircleOnDisplay(obj.x, obj.y, obj.radius, obj.filled, color565);
        break;

      case OBJ_LINE:
        drawLineOnDisplay(obj.x1, obj.y1, obj.x2, obj.y2, color565);
        break;

      case OBJ_CHART:
        drawChartOnDisplay(obj.base, obj.len, obj.bars);
        break;

      default:
        break;
    }
  }
}

// --------------------------------------------------
// PREFERENCES
// --------------------------------------------------
String makeObjectKey(int screen, int slot) {
  return "s" + String(screen) + "o" + String(slot);
}

bool loadObjectFromPrefs(int screen, int slot) {
  if (!validScreen(screen) || !validSlot(slot)) return false;

  String key = makeObjectKey(screen, slot);
  size_t len = prefs.getBytesLength(key.c_str());

  if (len != sizeof(DrawingObject)) {
    clearObject(screen, slot);
    return false;
  }

  size_t read = prefs.getBytes(key.c_str(), &screens[screen][slot], sizeof(DrawingObject));
  return read == sizeof(DrawingObject);
}

void saveAllScreensToPrefs() {
  for (int s = 0; s < NUM_SCREENS; s++) {
    for (int i = 0; i < MAX_OBJECTS; i++) {
      DrawingObject& obj = screens[s][i];
      String key = makeObjectKey(s, i);
      // Do not save chart which is big.
      if (obj.used && obj.type != ObjectType::OBJ_CHART) {
        size_t written = prefs.putBytes(key.c_str(), &obj, sizeof(DrawingObject));
        if (written != sizeof(DrawingObject)) {
          Serial.printf("ERROR: Failed to save s%do%d (written=%d)\n", s, i, written);
        }
      } else {
        prefs.remove(key.c_str());
      }
    }
  }
  prefs.putUChar(KEY_CURRENT_SCREEN, (uint8_t)currentScreen);
  prefs.putUChar(KEY_BRIGHTNESS_LEVEL, (uint8_t)brightnessLevel);
  Serial.println("Saved screens to Preferences");
}

void loadAllScreensFromPrefs() {
  for (int s = 0; s < NUM_SCREENS; s++) {
    for (int i = 0; i < MAX_OBJECTS; i++) {
      loadObjectFromPrefs(s, i);
    }
  }

  currentScreen = prefs.getUChar(KEY_CURRENT_SCREEN, 0);
  if (currentScreen >= NUM_SCREENS) currentScreen = 0;

  brightnessLevel = prefs.getUChar(KEY_BRIGHTNESS_LEVEL, 0);
  if (brightnessLevel >= NUM_BRIGHTNESS_LEVELS) brightnessLevel = 0;

  Serial.println("Loaded screens from Preferences");
}

void markPrefsDirty() {
  prefsDirty = true;
  lastPrefsChangeMs = millis();
}

void handleDeferredPrefsSave() {
  if (prefsDirty && (millis() - lastPrefsChangeMs > prefsSaveDelayMs)) {
    saveAllScreensToPrefs();
    prefsDirty = false;
  }
}

// --------------------------------------------------
// JSON OBJECT PARSE
// --------------------------------------------------
bool parseDrawingObject(JsonObject objJson, DrawingObject &obj, String &err) {
  const char* typeStr = objJson["type"] | "";
  ObjectType type = parseType(typeStr);

  if (type == OBJ_NONE) {
    err = "Invalid type";
    return false;
  }

  obj = DrawingObject();
  obj.used = true;
  obj.visible = objJson["visible"] | true;
  obj.type = type;
  obj.color.r = objJson["r"] | 255;
  obj.color.g = objJson["g"] | 255;
  obj.color.b = objJson["b"] | 255;

  switch (type) {
    case OBJ_TEXT: {
      obj.x = objJson["x"] | 0;
      obj.y = objJson["y"] | 8;
      obj.size = objJson["size"] | 1;
      const char* txt = objJson["text"] | "";
      strncpy(obj.text, txt, sizeof(obj.text) - 1);
      obj.text[sizeof(obj.text) - 1] = '\0';
      break;
    }

    case OBJ_RECT: {
      obj.x = objJson["x"] | 0;
      obj.y = objJson["y"] | 0;
      obj.w = objJson["w"] | 0;
      obj.h = objJson["h"] | 0;
      obj.filled = objJson["filled"] | false;
      break;
    }

    case OBJ_CIRCLE: {
      obj.x = objJson["x"] | 0;
      obj.y = objJson["y"] | 0;
      obj.radius = objJson["radius"] | 0;
      obj.filled = objJson["filled"] | false;
      break;
    }

    case OBJ_LINE: {
      obj.x1 = objJson["x1"] | 0;
      obj.y1 = objJson["y1"] | 0;
      obj.x2 = objJson["x2"] | 0;
      obj.y2 = objJson["y2"] | 0;
      break;
    }

    case OBJ_CHART: {
      obj.base = objJson["base"] | 15;

      JsonArray arr = objJson["bars"].as<JsonArray>();
      size_t numBars = arr.size();
      obj.bars = new Bar[numBars];

      int i = 0;
      for (JsonObject jsonBar : arr) {
        Bar& bar = obj.bars[i];
        bar.h = jsonBar["h"];
        bar.l = jsonBar["l"];
        bar.c = jsonBar["c"];
        i++;
      }

      obj.len = i;
      last_chart_update_time = millis();
      break;
    }

    default:
      err = "Unsupported type";
      return false;
  }

  return true;
}

// --------------------------------------------------
// HTTP HELPERS
// --------------------------------------------------
void sendJsonResponse(int code, const String &status, const String &message = "") {
  JsonDocument doc;
  doc["status"] = status;
  if (message.length()) doc["message"] = message;
  doc["currentScreen"] = currentScreen;

  String out;
  serializeJson(doc, out);

  server.sendHeader("Connection", "close");
  server.send(code, "application/json", out);

  // The library can only serve one client at time, so forcing stop client connection after every response.
  server.client().stop();
}

// --------------------------------------------------
// HTTP ROUTES
// --------------------------------------------------
void handleRoot() {
  server.sendHeader("Connection", "close");
  server.send(200, "text/plain",
    "ESP32 RGB Matrix API\n"
    "GET  /api/status\n"
    "POST /api/object\n"
    "POST /api/clearObject\n"
    "POST /api/clearScreen\n"
    "POST /api/showScreen\n"
    "POST /api/resetStorage\n"
  );
}

void handleStatus() {
  JsonDocument doc;
  doc["status"] = "ok";
  doc["currentScreen"] = currentScreen;

  JsonArray arr = doc["screens"].to<JsonArray>();
  for (int s = 0; s < NUM_SCREENS; s++) {
    int count = 0;
    for (int i = 0; i < MAX_OBJECTS; i++) {
      if (screens[s][i].used) count++;
    }
    arr.add(count);
  }

  String out;
  serializeJson(doc, out);
  server.sendHeader("Connection", "close");
  server.send(200, "application/json", out);
}

bool applyObjectUpdate(int screen, int slot, JsonObject objJson, String &err, int index) {
  if (!validScreen(screen) || !validSlot(slot)) {
    err = String("Invalid screen or slot at index ") + index;
    return false;
  }
  if (objJson.isNull()) {
    err = String("Missing object at index ") + index;
    return false;
  }
  DrawingObject temp;
  if (!parseDrawingObject(objJson, temp, err)) {
    err = String("Index ") + index + ": " + err;
    return false;
  }
  clearObject(screen, slot);  // Make sure allocated memory is freed up.
  screens[screen][slot] = temp;
  if (screen == currentScreen) renderRequested = true;
  return true;
}

void handleSetObject() {
  String body = server.arg("plain");
  if (body.length() == 0) {
    sendJsonResponse(400, "error", "Missing JSON body");
    return;
  }

  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, body);
  if (error) {
    sendJsonResponse(400, "error", String("JSON parse failed: ") + error.c_str());
    return;
  }

  String err;
  int updated = 0;

  if (doc["objects"].is<JsonArray>()) {
    int index = 0;
    for (JsonObject item : doc["objects"].as<JsonArray>()) {
      if (!applyObjectUpdate(item["screen"] | -1, item["slot"] | -1, item["object"].as<JsonObject>(), err, index)) {
        sendJsonResponse(400, "error", err);
        return;
      }
      updated++;
      index++;
    }
  } else {
    if (!applyObjectUpdate(doc["screen"] | -1, doc["slot"] | -1, doc["object"].as<JsonObject>(), err, 0)) {
      sendJsonResponse(400, "error", err);
      return;
    }
    updated = 1;
  }

  markPrefsDirty();
  sendJsonResponse(200, "ok", String(updated) + " object(s) updated");
}

void handleClearObject() {
  int screen = -1;
  int slot = -1;

  if (server.hasArg("screen")) screen = server.arg("screen").toInt();
  if (server.hasArg("slot")) slot = server.arg("slot").toInt();

  if (screen < 0 || slot < 0) {
    String body = server.arg("plain");
    if (body.length()) {
      JsonDocument doc;
      if (deserializeJson(doc, body) == DeserializationError::Ok) {
        screen = doc["screen"] | -1;
        slot = doc["slot"] | -1;
      }
    }
  }

  if (!validScreen(screen) || !validSlot(slot)) {
    sendJsonResponse(400, "error", "Invalid screen or slot");
    return;
  }

  clearObject(screen, slot);
  markPrefsDirty();

  if (screen == currentScreen) {
    renderRequested = true;
  }

  sendJsonResponse(200, "ok", "Object cleared");
}

void handleClearScreen() {
  int screen = -1;

  if (server.hasArg("screen")) {
    screen = server.arg("screen").toInt();
  } else {
    String body = server.arg("plain");
    if (body.length()) {
      JsonDocument doc;
      if (deserializeJson(doc, body) == DeserializationError::Ok) {
        screen = doc["screen"] | -1;
      }
    }
  }

  if (!validScreen(screen)) {
    sendJsonResponse(400, "error", "Invalid screen");
    return;
  }

  clearScreenData(screen);
  markPrefsDirty();

  if (screen == currentScreen) {
    renderRequested = true;
  }

  sendJsonResponse(200, "ok", "Screen cleared");
}

void handleShowScreen() {
  int screen = -1;

  if (server.hasArg("screen")) {
    screen = server.arg("screen").toInt();
  } else {
    String body = server.arg("plain");
    if (body.length()) {
      JsonDocument doc;
      if (deserializeJson(doc, body) == DeserializationError::Ok) {
        screen = doc["screen"] | -1;
      }
    }
  }

  if (!validScreen(screen)) {
    sendJsonResponse(400, "error", "Invalid screen");
    return;
  }

  currentScreen = screen;
  prefs.putUChar(KEY_CURRENT_SCREEN, (uint8_t)currentScreen);
  renderRequested = true;

  sendJsonResponse(200, "ok", "Screen changed");
}

void handleResetStorage() {
  prefs.clear();

  for (int s = 0; s < NUM_SCREENS; s++) {
    clearScreenData(s);
  }

  currentScreen = 0;
  renderRequested = true;
  prefsDirty = false;

  sendJsonResponse(200, "ok", "Storage cleared");
}

// Switch to the next non-blank screen
void toNextScreen() {
  int screen = (currentScreen + 1) % NUM_SCREENS;

  while (not screens[screen][0].used and screen != WEATHER_SCREEN and screen != currentScreen) {
    screen = (screen + 1) % NUM_SCREENS;
  }

  currentScreen = screen;

  Serial.printf("Current screen: %d\n", currentScreen);
}

// Rotate brightness level
void setNextBrightness() {
    brightnessLevel++;
    if (brightnessLevel >= NUM_BRIGHTNESS_LEVELS) brightnessLevel = 0; // Cycle: Low -> Med -> High

    int brightness = BRIGHTNESSES[brightnessLevel];

    dma_display->setBrightness8(brightness);
    Serial.print("Set brightness to "); Serial.println(brightness);
}

// --------------------------------------------------
// WIFI / SERVER
// --------------------------------------------------
void connectWifi() {
  esp_wifi_set_ps(WIFI_PS_NONE);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();
  Serial.print("Connected. IP: ");
  Serial.println(WiFi.localIP());

  drawText4x6(dma_display, 0, 2, WiFi.localIP().toString().c_str(), myBLUE);

  delay(5000);
}

void setupServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/object", HTTP_POST, handleSetObject);
  server.on("/api/clearObject", HTTP_POST, handleClearObject);
  server.on("/api/clearScreen", HTTP_POST, handleClearScreen);
  server.on("/api/showScreen", HTTP_POST, handleShowScreen);
  server.begin();
}

// --------------------------------------------------
// SETUP / LOOP
// --------------------------------------------------
void setup() {
  Serial.begin(115200);
  pinMode(BUTTON1_PIN, INPUT_PULLUP);
  pinMode(BUTTON2_PIN, INPUT_PULLUP);

  displayBegin();

  prefs.begin(PREF_NAMESPACE, false);

  for (int s = 0; s < NUM_SCREENS; s++) {
    clearScreenData(s);
  }

  loadAllScreensFromPrefs();

  connectWifi();
  setupServer();
  renderRequested = true;
}

void loop() {
  server.handleClient();

  bool reading1 = digitalRead(BUTTON1_PIN);

  if (reading1 != lastButtonState1) {
    lastDebounceTime1 = millis();
  }

  if ((millis() - lastDebounceTime1) > debounceDelay) {
    if (reading1 != buttonStableState1) {
      buttonStableState1 = reading1;

      if (buttonStableState1 == LOW) {
        setNextBrightness();
        prefs.putUChar(KEY_CURRENT_SCREEN, (uint8_t)currentScreen);
        renderRequested = true;
      }
    }
  }

  lastButtonState1 = reading1;

  bool reading2 = digitalRead(BUTTON2_PIN);

  if (reading2 != lastButtonState2) {
    lastDebounceTime2 = millis();
  }

  if ((millis() - lastDebounceTime2) > debounceDelay) {
    if (reading2 != buttonStableState2) {
      buttonStableState2 = reading2;

      if (buttonStableState2 == LOW) {
        toNextScreen();
        prefs.putUChar(KEY_CURRENT_SCREEN, (uint8_t)currentScreen);
        renderRequested = true;

      }
    }
  }

  lastButtonState2 = reading2;

  // Check for stale chart
  if (millis() - last_chart_update_time > CHART_STALE_INTERVAL_MS) {
    if (!is_chart_stale) {
      Serial.println("stale chart");
      is_chart_stale = true;
      renderRequested = true;
    }
  } else {
    if (is_chart_stale) {
      Serial.println("chart ok");
      is_chart_stale = false;
      renderRequested = true;
    }
  }

  handleWeatherUpdate();

  if (renderRequested) {
    renderRequested = false;
    renderCurrentScreen();
  }

  handleDeferredPrefsSave();
}
