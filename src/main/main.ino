/*
 * ESP8266 Channel Buffer TFT Terminal  (v3 — Arduino_GFX ILI9341 / ST7796 / ST7735 Edition)
 * ─────────────────────────────────────────────────────────────────────────────
 * Drop-in upgrade of v1.  The channel system (control topic, round-robin
 * switch, status events, and single-command dispatch) is preserved and
 * wire-compatible.  New in v3:
 *
 *   • Arduino_GFX display abstraction matching the TCP terminal v9 command set.
 *   • Full command parity with TCP terminal v9:
 *       ellipse | fill_ellipse | arc | fill_arc
 *       pixel | triangle | fill_triangle | rounded_rect | fill_rounded_rect
 *       brightness | ping | query
 *   • Backlight PWM pin support via TFT_BL_PIN.
 *   • "ping" and "query" publish their responses on CHANNEL_BUFFER_STATUS_CHANNEL.
 *   • "rotation" likewise publishes new w/h on CHANNEL_BUFFER_STATUS_CHANNEL.
 *
 * ─────────────────────────────────────────────────────────────────────────────
 *  SUPPORTED DISPLAYS  (uncomment ONE #define in USER CONFIGURATION)
 * ─────────────────────────────────────────────────────────────────────────────
 *  SPI TFT
 *   DISPLAY_ILI9341   Arduino_ILI9341     240×320   2.4 / 2.8 in
 *   DISPLAY_ST7796    Arduino_ST7796      320×480   4 in
 *   DISPLAY_ST7735    Arduino_ST7735      128×128 / 128×160   1.8 in
 *
 * ─────────────────────────────────────────────────────────────────────────────
 * DEPENDENCIES (Arduino Library Manager):
 *   ESP8266WiFi    — bundled with the esp8266 board package
 *   ArduinoJson    — v6.x by Benoit Blanchon
 *   Arduino_GFX   — by moononournation
 *
 * ─────────────────────────────────────────────────────────────────────────────
 * CHANNEL BUFFER PROTOCOL
 * ─────────────────────────────────────────────────────────────────────────────
 * Control channel  (CHANNEL_BUFFER_CTRL_CHANNEL)
 *   PUB tft/control, then send a JSON array of display channel names:
 *     ["weather","stockticker","sysmon","alerts"]
 *
 * Display channels  (one active at a time)
 *   Single command:  {"cmd":"text","x":10,"y":20,"text":"Hi","color":"#0F0"}
 *   Commands are sent as individual JSON objects and execute as soon as each
 *   top-level object is complete.
 *
 * Status channel  (CHANNEL_BUFFER_STATUS_CHANNEL, published by the terminal)
 *   {"event":"boot","ip":"192.168.1.42","hostname":"esp_tft3"}
 *   {"event":"channel","name":"weather","index":0}
 *   {"event":"channels","count":4}
 *   {"event":"error","msg":"<description>"}
 *   {"event":"pong","uptime_ms":12345}               ← response to "ping"
 *   {"event":"query","w":320,"h":240,"rotation":1,   ← response to "query"
 *    "bg":0,"free_heap":28000}
 *   {"event":"rotation","r":1,"w":320,"h":240}        ← after rotation cmd
 *
 * Full command set (v3)
 * ─────────────────────
 *   text | clear | bg | fill_rect | rect | fill_circle | circle
 *   ellipse | fill_ellipse | arc | fill_arc
 *   hline | vline | line | fill_screen | rotation
 *   pixel | triangle | fill_triangle | rounded_rect | fill_rounded_rect
 *   brightness | ping | query
 *
 * ─────────────────────────────────────────────────────────────────────────────
 * SWITCH WIRING
 * ─────────────────────────────────────────────────────────────────────────────
 *   Switch input idles LOW and goes HIGH when pressed.
 *   Each press advances one channel.
 *
 * ─────────────────────────────────────────────────────────────────────────────
 */

// ═══════════════════════════════════════════════════════════════════════════
//  USER CONFIGURATION  ← edit only this section
// ═══════════════════════════════════════════════════════════════════════════

// WiFi
static const char* WIFI_SSID     = "TRNNET-2G";
static const char* WIFI_PASSWORD = "ripcord1";
static const char* WIFI_HOSTNAME = "esp_tft3";     // "" = SDK default

// Channel buffer server
static const char* CHANNEL_BUFFER_HOST = "t2.lan";
static const int   CHANNEL_BUFFER_PORT = 12000;

// Channel buffer names
static const char* CHANNEL_BUFFER_CTRL_CHANNEL   = "tft/control";
static const char* CHANNEL_BUFFER_STATUS_CHANNEL = "tft/status";

// Channel list
static const uint8_t  MAX_CHANNELS    = 8;
static const uint8_t  MAX_TOPIC_LEN   = 64;
static const char* DEFAULT_CHANNELS[] = { "ch1", "ch2", "ch3", "ch4" };
static const uint8_t DEFAULT_CHANNEL_COUNT = sizeof(DEFAULT_CHANNELS) / sizeof(DEFAULT_CHANNELS[0]);
// Max JSON command/control payload bytes.
static const uint16_t MAX_PAYLOAD_LEN = 2048;
// Control channel list payloads are still page-oriented because the channel
// list protocol is one JSON array.
static const uint16_t CONTROL_PAGE_IDLE_MS = 250;

// Channel splash duration (ms)
static const uint32_t SPLASH_MS   = 500;

// Switch pin (idle LOW, active HIGH). D2 = GPIO4 on NodeMCU/D1 Mini.
// Use an external pull-down resistor; ESP8266 GPIO4 has no internal pull-down.
static const uint8_t  SWITCH_PIN  = 4;
static const uint32_t DEBOUNCE_MS = 50;

// ── Display selection ────────────────────────────────────────────────────
// Uncomment EXACTLY ONE:

#define DISPLAY_ILI9341          // Arduino_ILI9341   240×320
// #define DISPLAY_ST7796        // Arduino_ST7796    320×480
// #define DISPLAY_ST7735        // Arduino_ST7735    128×128 / 128×160

// ── SPI pins (NodeMCU / Wemos D1 Mini) ──────────────────────────────────
// Used by all SPI displays; ignored by I2C displays.
#define TFT_CS   D8  // D8
#define TFT_DC   D1  // D1
#define TFT_RST   -1  // D3 — use -1 to skip hardware reset

// ── ST7796 panel options ─────────────────────────────────────────────────
// Set ST7796_COLOR_ORDER_BGR to false if red/blue are swapped on your panel.
// Set ST7796_INVERT_DISPLAY to true if black and white are reversed.
#define ST7796_COLOR_ORDER_BGR true
#define ST7796_INVERT_DISPLAY  false

// ── ST7735 panel geometry ────────────────────────────────────────────────
// Common 1.8 in modules are 128x160 with zero offsets.  If your ST7735 panel
// needs color/row offsets, adjust these values for your tab variant.
#define ST7735_WIDTH        128
#define ST7735_HEIGHT       160
#define ST7735_COL_OFFSET1  0
#define ST7735_ROW_OFFSET1  0
#define ST7735_COL_OFFSET2  0
#define ST7735_ROW_OFFSET2  0
#define ST7735_BGR          true

// ── Screen rotation ──────────────────────────────────────────────────────
// 0=portrait  1=landscape  2=portrait-flip  3=landscape-flip
#define TFT_ROTATION  3

// ── Backlight PWM pin ────────────────────────────────────────────────────
// Set to a free GPIO to enable the "brightness" command.  -1 = disabled.
// Do NOT reuse any SPI pin above.
#define TFT_BL_PIN  -1

// ═══════════════════════════════════════════════════════════════════════════
//  DISPLAY ABSTRACTION LAYER  — do not edit below this line
// ═══════════════════════════════════════════════════════════════════════════

#include <ESP8266WiFi.h>
#include <ArduinoJson.h>
#include <Arduino_GFX_Library.h>

// ── Exactly-one-display guard ────────────────────────────────────────────
#define DISP_COUNT_DEFINED ( \
    defined(DISPLAY_ILI9341) + \
    defined(DISPLAY_ST7796)  + \
    defined(DISPLAY_ST7735)    \
)
#if DISP_COUNT_DEFINED != 1
  #error "Uncomment EXACTLY ONE DISPLAY_xxx define in the USER CONFIGURATION section."
#endif

// ── Per-driver: constructor, DISP_BEGIN(), color macros ──────────────────

#if defined(DISPLAY_ST7796)
class Configurable_ST7796 : public Arduino_ST7796 {
public:
    Configurable_ST7796(Arduino_DataBus* bus, int8_t rst, bool bgr)
        : Arduino_ST7796(bus, rst), _bgr(bgr) {}

    void setRotation(uint8_t r) override {
        Arduino_TFT::setRotation(r);
        uint8_t madctl = _bgr ? ST7796_MADCTL_BGR : ST7796_MADCTL_RGB;

        switch (_rotation) {
        case 1:
            madctl |= ST7796_MADCTL_MX | ST7796_MADCTL_MV;
            break;
        case 2:
            madctl |= ST7796_MADCTL_MX | ST7796_MADCTL_MY;
            break;
        case 3:
            madctl |= ST7796_MADCTL_MY | ST7796_MADCTL_MV;
            break;
        case 4:
            madctl |= ST7796_MADCTL_MX;
            break;
        case 5:
            madctl |= ST7796_MADCTL_MX | ST7796_MADCTL_MY | ST7796_MADCTL_MV;
            break;
        case 6:
            madctl |= ST7796_MADCTL_MY;
            break;
        case 7:
            madctl |= ST7796_MADCTL_MV;
            break;
        default:
            break;
        }

        _bus->beginWrite();
        _bus->writeC8D8(ST7796_MADCTL, madctl);
        _bus->endWrite();
    }

private:
    bool _bgr;
};
#endif

static Arduino_ESP8266SPI displayBus(TFT_DC, TFT_CS);

#if defined(DISPLAY_ILI9341)
  static Arduino_ILI9341 tft(&displayBus, TFT_RST, 0, false,
                             ILI9341_TFTWIDTH, ILI9341_TFTHEIGHT,
                             0, 0, 0, 0,
                             ili9341_type2_init_operations,
                             sizeof(ili9341_type2_init_operations));
  #define DISP_BEGIN()  tft.begin()
  #define DISP_NAME     "ILI9341"
  #define COLOR_BLACK   RGB565_BLACK
  #define COLOR_WHITE   RGB565_WHITE
  #define COLOR_GREEN   RGB565_GREEN
  #define COLOR_CYAN    RGB565_CYAN
  #define COLOR_YELLOW  RGB565_YELLOW
  #define COLOR_ORANGE  RGB565_ORANGE

#elif defined(DISPLAY_ST7796)
  static Configurable_ST7796 tft(&displayBus, TFT_RST, ST7796_COLOR_ORDER_BGR);
  #define DISP_BEGIN()  tft.begin()
  #define DISP_POST_BEGIN() tft.invertDisplay(!ST7796_INVERT_DISPLAY)
  #define DISP_NAME     "ST7796"
  #define COLOR_BLACK   RGB565_BLACK
  #define COLOR_WHITE   RGB565_WHITE
  #define COLOR_GREEN   RGB565_GREEN
  #define COLOR_CYAN    RGB565_CYAN
  #define COLOR_YELLOW  RGB565_YELLOW
  #define COLOR_ORANGE  RGB565_ORANGE

#elif defined(DISPLAY_ST7735)
  static Arduino_ST7735 tft(&displayBus, TFT_RST, 0, false,
                            ST7735_WIDTH, ST7735_HEIGHT,
                            ST7735_COL_OFFSET1, ST7735_ROW_OFFSET1,
                            ST7735_COL_OFFSET2, ST7735_ROW_OFFSET2,
                            ST7735_BGR);
  #define DISP_BEGIN()  tft.begin()
  #define DISP_NAME     "ST7735"
  #define COLOR_BLACK   RGB565_BLACK
  #define COLOR_WHITE   RGB565_WHITE
  #define COLOR_GREEN   RGB565_GREEN
  #define COLOR_CYAN    RGB565_CYAN
  #define COLOR_YELLOW  RGB565_YELLOW
  #define COLOR_ORANGE  RGB565_ORANGE

#endif  // display selection

#ifndef DISP_POST_BEGIN
  #define DISP_POST_BEGIN() /* nothing */
#endif

// ── Commit shim — no-op for SPI TFTs that draw immediately ───────────────
#ifndef DISP_NEEDS_COMMIT
  #define DISP_NEEDS_COMMIT 0
  #define DISP_COMMIT()     /* nothing */
#endif

// ─── Network / channel buffer ────────────────────────────────────────────
struct ChannelBufferStream {
    WiFiClient client;
    char channel[MAX_TOPIC_LEN];
    char payload[MAX_PAYLOAD_LEN + 1];
    uint16_t length;
    uint32_t lastByteMs;
    bool skippingGreeting;
    int16_t jsonDepth;
    bool inString;
    bool escapeNext;
};

static ChannelBufferStream controlStream;
static ChannelBufferStream commandStream;

// ─── Runtime state ───────────────────────────────────────────────────────
static uint16_t bgColor  = COLOR_BLACK;
static int16_t  DISP_W   = 0;
static int16_t  DISP_H   = 0;

static char    channels[MAX_CHANNELS][MAX_TOPIC_LEN];
static uint8_t channelCount  = 0;
static int8_t  activeChannel = -1;

static bool     lastSwitchState  = LOW;
static bool     stableSwitchState = LOW;
static uint32_t lastDebounceTime = 0;

static char errBuf[256];

// ═══════════════════════════════════════════════════════════════════════════
//  VALIDATION HELPERS
// ═══════════════════════════════════════════════════════════════════════════

static inline bool isHexDigit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

static bool validateColorString(const char* s, char* errOut, size_t errLen) {
    if (!s || s[0] != '#') {
        snprintf(errOut, errLen, "color \"%s\" must start with '#'", s ? s : "null");
        return false;
    }
    size_t len = strlen(s + 1);
    if (len != 3 && len != 6) {
        snprintf(errOut, errLen,
                 "color \"%s\": expected 3 or 6 hex digits, got %u", s, (unsigned)len);
        return false;
    }
    for (size_t i = 1; i <= len; ++i) {
        if (!isHexDigit(s[i])) {
            snprintf(errOut, errLen,
                     "color \"%s\": non-hex char '%c' at pos %u", s, s[i], (unsigned)i);
            return false;
        }
    }
    return true;
}

static uint16_t hexToColor565(const char* hex) {
    uint32_t rgb = 0;
    size_t len = strlen(hex + 1);
    if (len == 3) {
        char exp[7];
        snprintf(exp, sizeof(exp), "%c%c%c%c%c%c",
                 hex[1], hex[1], hex[2], hex[2], hex[3], hex[3]);
        rgb = strtoul(exp, nullptr, 16);
    } else {
        rgb = strtoul(hex + 1, nullptr, 16);
    }
    return RGB565((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
}

static bool parseColor(JsonVariant v, const char* field,
                        uint16_t* out, char* errOut, size_t errLen) {
    if (v.isNull()) {
        snprintf(errOut, errLen, "required field \"%s\" (color) is missing", field);
        return false;
    }
    if (v.is<const char*>()) {
        const char* s = v.as<const char*>();
        if (!validateColorString(s, errOut, errLen)) return false;
        *out = hexToColor565(s); return true;
    }
    if (v.is<int>()) { *out = (uint16_t)v.as<int>(); return true; }
    snprintf(errOut, errLen, "field \"%s\" must be a color string or uint16 int", field);
    return false;
}

static bool parseColorOpt(JsonVariant v, const char* field,
                           uint16_t def, uint16_t* out,
                           char* errOut, size_t errLen) {
    if (v.isNull()) { *out = def; return true; }
    return parseColor(v, field, out, errOut, errLen);
}

static bool parseCoord(JsonVariant v, const char* field, int16_t maxVal,
                        int16_t* out, char* errOut, size_t errLen) {
    if (v.isNull()) {
        snprintf(errOut, errLen, "required field \"%s\" (coord) is missing", field);
        return false;
    }
    if (!v.is<int>()) {
        snprintf(errOut, errLen, "field \"%s\" must be an integer [0, %d]",
                 field, (int)maxVal - 1);
        return false;
    }
    int val = v.as<int>();
    if (val < 0 || val >= (int)maxVal) {
        snprintf(errOut, errLen, "field \"%s\"=%d outside bounds [0, %d]",
                 field, val, (int)maxVal - 1);
        return false;
    }
    *out = (int16_t)val; return true;
}

static bool parseDim(JsonVariant v, const char* field,
                      int16_t* out, char* errOut, size_t errLen) {
    if (v.isNull()) {
        snprintf(errOut, errLen, "required field \"%s\" (dim > 0) is missing", field);
        return false;
    }
    if (!v.is<int>()) {
        snprintf(errOut, errLen, "field \"%s\" must be a positive integer", field);
        return false;
    }
    int val = v.as<int>();
    if (val <= 0) {
        snprintf(errOut, errLen, "field \"%s\"=%d must be > 0", field, val);
        return false;
    }
    *out = (int16_t)val; return true;
}

static bool parseFloat(JsonVariant v, const char* field,
                       float* out, char* errOut, size_t errLen) {
    if (v.isNull()) {
        snprintf(errOut, errLen, "required field \"%s\" (number) is missing", field);
        return false;
    }
    if (!v.is<float>() && !v.is<int>()) {
        snprintf(errOut, errLen, "field \"%s\" must be a number", field);
        return false;
    }
    *out = v.as<float>();
    return true;
}

// ═══════════════════════════════════════════════════════════════════════════
//  STATUS PUBLISHING
// ═══════════════════════════════════════════════════════════════════════════

static bool publishToChannel(const char* channel, const char* payload) {
    WiFiClient pub;
    if (!pub.connect(CHANNEL_BUFFER_HOST, CHANNEL_BUFFER_PORT)) {
        Serial.print(F("[PUB FAIL] ")); Serial.println(channel);
        return false;
    }

    pub.print(F("PUB "));
    pub.print(channel);
    pub.print('\n');
    pub.write((const uint8_t*)payload, strlen(payload));
    pub.flush();
    pub.stop();
    return true;
}

static void publishStatus(const char* json) {
    publishToChannel(CHANNEL_BUFFER_STATUS_CHANNEL, json);
    Serial.print(F("[STATUS] ")); Serial.println(json);
}

static void publishError(const char* msg) {
    char buf[160], safe[120];
    size_t j = 0;
    for (size_t i = 0; msg[i] && j < sizeof(safe) - 1; ++i)
        safe[j++] = (msg[i] == '"') ? '\'' : msg[i];
    safe[j] = '\0';
    snprintf(buf, sizeof(buf), "{\"event\":\"error\",\"msg\":\"%s\"}", safe);
    publishStatus(buf);
}

// ═══════════════════════════════════════════════════════════════════════════
//  DISPLAY COMMAND HANDLERS
//  Errors -> Serial + status channel.
// ═══════════════════════════════════════════════════════════════════════════

static void dispError(const char* msg) {
    Serial.print(F("[CMD ERR] ")); Serial.println(msg);
    publishError(msg);
}

// ── text ─────────────────────────────────────────────────────────────────
static void cmdText(JsonObject doc) {
    int16_t x, y; uint16_t color;
    if (!parseCoord(doc["x"], "x", DISP_W, &x, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseCoord(doc["y"], "y", DISP_H, &y, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    JsonVariant tv = doc["text"];
    if (tv.isNull())           { dispError("required field \"text\" is missing"); return; }
    if (!tv.is<const char*>()) { dispError("field \"text\" must be a string");    return; }
    const char* text = tv.as<const char*>();
    if (!text || strlen(text) == 0) { dispError("field \"text\" must not be empty"); return; }
    int sz = 1;
    JsonVariant sv = doc["size"];
    if (!sv.isNull()) {
        if (!sv.is<int>()) { dispError("field \"size\" must be an integer in [1,8]"); return; }
        sz = sv.as<int>();
        if (sz < 1 || sz > 8) {
            snprintf(errBuf, sizeof(errBuf), "field \"size\"=%d out of range [1,8]", sz);
            dispError(errBuf); return;
        }
    }
    if (!parseColorOpt(doc["color"], "color", COLOR_WHITE, &color, errBuf, sizeof(errBuf))) {
        dispError(errBuf); return;
    }
    tft.setCursor(x, y);
    tft.setTextColor(color);
    tft.setTextSize((uint8_t)sz);
    tft.setTextWrap(true);
    tft.print(text);
    DISP_COMMIT();
}

// ── clear / bg ────────────────────────────────────────────────────────────
static void cmdClear(JsonObject /*doc*/) {
    tft.fillScreen(bgColor);
    DISP_COMMIT();
}

static void cmdBg(JsonObject doc) {
    uint16_t color;
    if (!parseColor(doc["color"], "color", &color, errBuf, sizeof(errBuf))) {
        dispError(errBuf); return;
    }
    bgColor = color;
}

// ── rect helpers ──────────────────────────────────────────────────────────
static bool extractRect(JsonObject doc,
                         int16_t& x, int16_t& y, int16_t& w, int16_t& h,
                         uint16_t& color) {
    if (!parseCoord(doc["x"], "x", DISP_W, &x, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["y"], "y", DISP_H, &y, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["w"], "w",         &w, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["h"], "h",         &h, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseColor(doc["color"], "color", &color, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    return true;
}

static void cmdFillRect(JsonObject doc) {
    int16_t x, y, w, h; uint16_t c;
    if (!extractRect(doc, x, y, w, h, c)) return;
    tft.fillRect(x, y, w, h, c); DISP_COMMIT();
}

static void cmdRect(JsonObject doc) {
    int16_t x, y, w, h; uint16_t c;
    if (!extractRect(doc, x, y, w, h, c)) return;
    tft.drawRect(x, y, w, h, c); DISP_COMMIT();
}

// ── circle helpers ────────────────────────────────────────────────────────
static bool extractCircle(JsonObject doc,
                            int16_t& x, int16_t& y, int16_t& r, uint16_t& color) {
    if (!parseCoord(doc["x"], "x", DISP_W, &x, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["y"], "y", DISP_H, &y, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["r"], "r",         &r, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseColor(doc["color"], "color", &color, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    return true;
}

static void cmdFillCircle(JsonObject doc) {
    int16_t x, y, r; uint16_t c;
    if (!extractCircle(doc, x, y, r, c)) return;
    tft.fillCircle(x, y, r, c); DISP_COMMIT();
}

static void cmdCircle(JsonObject doc) {
    int16_t x, y, r; uint16_t c;
    if (!extractCircle(doc, x, y, r, c)) return;
    tft.drawCircle(x, y, r, c); DISP_COMMIT();
}

// ── ellipse / fill_ellipse ───────────────────────────────────────────────
static bool extractEllipse(JsonObject doc,
                           int16_t& x, int16_t& y,
                           int16_t& rx, int16_t& ry,
                           uint16_t& color) {
    if (!parseCoord(doc["x"], "x", DISP_W, &x, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["y"], "y", DISP_H, &y, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["rx"], "rx",       &rx, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["ry"], "ry",       &ry, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseColor(doc["color"], "color", &color, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    return true;
}

static void cmdEllipse(JsonObject doc) {
    int16_t x, y, rx, ry; uint16_t c;
    if (!extractEllipse(doc, x, y, rx, ry, c)) return;
    tft.drawEllipse(x, y, rx, ry, c); DISP_COMMIT();
}

static void cmdFillEllipse(JsonObject doc) {
    int16_t x, y, rx, ry; uint16_t c;
    if (!extractEllipse(doc, x, y, rx, ry, c)) return;
    tft.fillEllipse(x, y, rx, ry, c); DISP_COMMIT();
}

// ── arc / fill_arc ───────────────────────────────────────────────────────
static bool extractArc(JsonObject doc,
                       int16_t& x, int16_t& y,
                       int16_t& r1, int16_t& r2,
                       float& start, float& end,
                       uint16_t& color) {
    if (!parseCoord(doc["x"], "x", DISP_W, &x, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["y"], "y", DISP_H, &y, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["r1"], "r1",       &r1, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["r2"], "r2",       &r2, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseFloat(doc["start"], "start", &start, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseFloat(doc["end"],   "end",   &end,   errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseColor(doc["color"], "color", &color, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    return true;
}

static void cmdArc(JsonObject doc) {
    int16_t x, y, r1, r2; float start, end; uint16_t c;
    if (!extractArc(doc, x, y, r1, r2, start, end, c)) return;
    tft.drawArc(x, y, r1, r2, start, end, c); DISP_COMMIT();
}

static void cmdFillArc(JsonObject doc) {
    int16_t x, y, r1, r2; float start, end; uint16_t c;
    if (!extractArc(doc, x, y, r1, r2, start, end, c)) return;
    tft.fillArc(x, y, r1, r2, start, end, c); DISP_COMMIT();
}

// ── line primitives ───────────────────────────────────────────────────────
static void cmdHLine(JsonObject doc) {
    int16_t x, y, len; uint16_t c;
    if (!parseCoord(doc["x"],   "x",   DISP_W, &x,   errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseCoord(doc["y"],   "y",   DISP_H, &y,   errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseDim  (doc["len"], "len",          &len, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseColor(doc["color"], "color", &c,  errBuf, sizeof(errBuf)))       { dispError(errBuf); return; }
    tft.drawFastHLine(x, y, len, c); DISP_COMMIT();
}

static void cmdVLine(JsonObject doc) {
    int16_t x, y, len; uint16_t c;
    if (!parseCoord(doc["x"],   "x",   DISP_W, &x,   errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseCoord(doc["y"],   "y",   DISP_H, &y,   errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseDim  (doc["len"], "len",          &len, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseColor(doc["color"], "color", &c,  errBuf, sizeof(errBuf)))       { dispError(errBuf); return; }
    tft.drawFastVLine(x, y, len, c); DISP_COMMIT();
}

static void cmdLine(JsonObject doc) {
    int16_t x0, y0, x1, y1; uint16_t c;
    if (!parseCoord(doc["x0"], "x0", DISP_W, &x0, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseCoord(doc["y0"], "y0", DISP_H, &y0, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseCoord(doc["x1"], "x1", DISP_W, &x1, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseCoord(doc["y1"], "y1", DISP_H, &y1, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseColor(doc["color"], "color", &c, errBuf, sizeof(errBuf)))     { dispError(errBuf); return; }
    tft.drawLine(x0, y0, x1, y1, c); DISP_COMMIT();
}

// ── fill_screen / rotation ────────────────────────────────────────────────
static void cmdFillScreen(JsonObject doc) {
    uint16_t c;
    if (!parseColor(doc["color"], "color", &c, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    tft.fillScreen(c); DISP_COMMIT();
}

static void cmdRotation(JsonObject doc) {
    JsonVariant rv = doc["r"];
    if (rv.isNull())   { dispError("field \"r\" (rotation) missing"); return; }
    if (!rv.is<int>()) { dispError("field \"r\" must be 0-3");        return; }
    int rot = rv.as<int>();
    if (rot < 0 || rot > 3) {
        snprintf(errBuf, sizeof(errBuf), "field \"r\"=%d invalid; must be 0-3", rot);
        dispError(errBuf); return;
    }
    tft.setRotation((uint8_t)rot);
    DISP_W = tft.width();
    DISP_H = tft.height();
    Serial.print(F("Rotation=")); Serial.print(rot);
    Serial.print(' '); Serial.print(DISP_W); Serial.print('x'); Serial.println(DISP_H);
    // Publish new dimensions on status topic (no TCP socket to reply on)
    char status[64];
    snprintf(status, sizeof(status),
             "{\"event\":\"rotation\",\"r\":%d,\"w\":%d,\"h\":%d}",
             rot, (int)DISP_W, (int)DISP_H);
    publishStatus(status);
}

// ── pixel ─────────────────────────────────────────────────────────────────
static void cmdPixel(JsonObject doc) {
    int16_t x, y; uint16_t c;
    if (!parseCoord(doc["x"],     "x",     DISP_W, &x, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseCoord(doc["y"],     "y",     DISP_H, &y, errBuf, sizeof(errBuf))) { dispError(errBuf); return; }
    if (!parseColor(doc["color"], "color", &c,      errBuf, sizeof(errBuf)))     { dispError(errBuf); return; }
    tft.drawPixel(x, y, c); DISP_COMMIT();
}

// ── triangle / fill_triangle ──────────────────────────────────────────────
static bool extractTriangle(JsonObject doc,
                              int16_t& x0, int16_t& y0,
                              int16_t& x1, int16_t& y1,
                              int16_t& x2, int16_t& y2,
                              uint16_t& color) {
    if (!parseCoord(doc["x0"], "x0", DISP_W, &x0, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["y0"], "y0", DISP_H, &y0, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["x1"], "x1", DISP_W, &x1, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["y1"], "y1", DISP_H, &y1, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["x2"], "x2", DISP_W, &x2, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["y2"], "y2", DISP_H, &y2, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseColor(doc["color"], "color", &color, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    return true;
}

static void cmdTriangle(JsonObject doc) {
    int16_t x0, y0, x1, y1, x2, y2; uint16_t c;
    if (!extractTriangle(doc, x0, y0, x1, y1, x2, y2, c)) return;
    tft.drawTriangle(x0, y0, x1, y1, x2, y2, c); DISP_COMMIT();
}

static void cmdFillTriangle(JsonObject doc) {
    int16_t x0, y0, x1, y1, x2, y2; uint16_t c;
    if (!extractTriangle(doc, x0, y0, x1, y1, x2, y2, c)) return;
    tft.fillTriangle(x0, y0, x1, y1, x2, y2, c); DISP_COMMIT();
}

// ── rounded_rect / fill_rounded_rect ─────────────────────────────────────
static bool extractRoundedRect(JsonObject doc,
                                 int16_t& x, int16_t& y,
                                 int16_t& w, int16_t& h,
                                 int16_t& r, uint16_t& color) {
    if (!parseCoord(doc["x"], "x", DISP_W, &x, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseCoord(doc["y"], "y", DISP_H, &y, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["w"], "w",         &w, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["h"], "h",         &h, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseDim  (doc["r"], "r",         &r, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    if (!parseColor(doc["color"], "color", &color, errBuf, sizeof(errBuf))) { dispError(errBuf); return false; }
    return true;
}

static void cmdRoundedRect(JsonObject doc) {
    int16_t x, y, w, h, r; uint16_t c;
    if (!extractRoundedRect(doc, x, y, w, h, r, c)) return;
    tft.drawRoundRect(x, y, w, h, r, c); DISP_COMMIT();
}

static void cmdFillRoundedRect(JsonObject doc) {
    int16_t x, y, w, h, r; uint16_t c;
    if (!extractRoundedRect(doc, x, y, w, h, r, c)) return;
    tft.fillRoundRect(x, y, w, h, r, c); DISP_COMMIT();
}

// ── brightness ────────────────────────────────────────────────────────────
static void cmdBrightness(JsonObject doc) {
#if TFT_BL_PIN < 0
    dispError("brightness: no backlight pin configured (TFT_BL_PIN is -1)");
#else
    JsonVariant vv = doc["v"];
    if (vv.isNull())   { dispError("required field \"v\" (0-255) is missing"); return; }
    if (!vv.is<int>()) { dispError("field \"v\" must be an integer in [0,255]"); return; }
    int val = vv.as<int>();
    if (val < 0 || val > 255) {
        snprintf(errBuf, sizeof(errBuf), "field \"v\"=%d out of range [0,255]", val);
        dispError(errBuf); return;
    }
    analogWrite(TFT_BL_PIN, val);
#endif
}

// ── ping — publishes pong on status topic ─────────────────────────────────
static void cmdPing(JsonObject /*doc*/) {
    char status[64];
    snprintf(status, sizeof(status),
             "{\"event\":\"pong\",\"uptime_ms\":%lu}", millis());
    publishStatus(status);
}

// ── query — publishes display state on status topic ───────────────────────
static void cmdQuery(JsonObject /*doc*/) {
    char status[128];
    snprintf(status, sizeof(status),
             "{\"event\":\"query\",\"w\":%d,\"h\":%d,\"rotation\":%d,"
             "\"bg\":%u,\"free_heap\":%u}",
             (int)DISP_W, (int)DISP_H, (int)tft.getRotation(),
             (unsigned)bgColor, (unsigned)ESP.getFreeHeap());
    publishStatus(status);
}

// ═══════════════════════════════════════════════════════════════════════════
//  DISPATCHER
// ═══════════════════════════════════════════════════════════════════════════

static void dispatchOne(JsonObject obj) {
    JsonVariant cmdv = obj["cmd"];
    if (cmdv.isNull())           { dispError("missing required field \"cmd\""); return; }
    if (!cmdv.is<const char*>()) { dispError("field \"cmd\" must be a string"); return; }
    const char* cmd = cmdv.as<const char*>();
    if (!cmd || !*cmd)           { dispError("field \"cmd\" must not be empty"); return; }

    if      (strcmp(cmd, "text")              == 0) cmdText(obj);
    else if (strcmp(cmd, "clear")             == 0) cmdClear(obj);
    else if (strcmp(cmd, "bg")                == 0) cmdBg(obj);
    else if (strcmp(cmd, "fill_rect")         == 0) cmdFillRect(obj);
    else if (strcmp(cmd, "rect")              == 0) cmdRect(obj);
    else if (strcmp(cmd, "fill_circle")       == 0) cmdFillCircle(obj);
    else if (strcmp(cmd, "circle")            == 0) cmdCircle(obj);
    else if (strcmp(cmd, "ellipse")           == 0) cmdEllipse(obj);
    else if (strcmp(cmd, "fill_ellipse")      == 0) cmdFillEllipse(obj);
    else if (strcmp(cmd, "arc")               == 0) cmdArc(obj);
    else if (strcmp(cmd, "fill_arc")          == 0) cmdFillArc(obj);
    else if (strcmp(cmd, "hline")             == 0) cmdHLine(obj);
    else if (strcmp(cmd, "vline")             == 0) cmdVLine(obj);
    else if (strcmp(cmd, "line")              == 0) cmdLine(obj);
    else if (strcmp(cmd, "fill_screen")       == 0) cmdFillScreen(obj);
    else if (strcmp(cmd, "rotation")          == 0) cmdRotation(obj);
    else if (strcmp(cmd, "pixel")             == 0) cmdPixel(obj);
    else if (strcmp(cmd, "triangle")          == 0) cmdTriangle(obj);
    else if (strcmp(cmd, "fill_triangle")     == 0) cmdFillTriangle(obj);
    else if (strcmp(cmd, "rounded_rect")      == 0) cmdRoundedRect(obj);
    else if (strcmp(cmd, "fill_rounded_rect") == 0) cmdFillRoundedRect(obj);
    else if (strcmp(cmd, "brightness")        == 0) cmdBrightness(obj);
    else if (strcmp(cmd, "ping")              == 0) cmdPing(obj);
    else if (strcmp(cmd, "query")             == 0) cmdQuery(obj);
    else {
        snprintf(errBuf, sizeof(errBuf),
                 "unknown cmd \"%s\"; valid: text|clear|bg|fill_rect|rect|"
                 "fill_circle|circle|ellipse|fill_ellipse|arc|fill_arc|"
                 "hline|vline|line|fill_screen|rotation|"
                 "pixel|triangle|fill_triangle|rounded_rect|fill_rounded_rect|"
                 "brightness|ping|query", cmd);
        dispError(errBuf);
    }
}

static void handleCommand(const char* payload, unsigned int length) {
    if (length >= MAX_PAYLOAD_LEN) {
        snprintf(errBuf, sizeof(errBuf),
                 "channel payload %u bytes exceeds MAX_PAYLOAD_LEN (%u) - ignored",
                 (unsigned)length, (unsigned)MAX_PAYLOAD_LEN);
        dispError(errBuf); return;
    }
    static char buf[MAX_PAYLOAD_LEN + 1];
    memcpy(buf, payload, length);
    buf[length] = '\0';

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, buf);
    if (err) {
        snprintf(errBuf, sizeof(errBuf), "JSON parse error: %s", err.c_str());
        dispError(errBuf); return;
    }

    if (doc.is<JsonObject>()) {
        dispatchOne(doc.as<JsonObject>());
    } else if (doc.is<JsonArray>()) {
        dispError("command arrays are not supported; send one JSON object per command");
    } else {
        dispError("payload must be one JSON command object {}");
    }
}

// ═══════════════════════════════════════════════════════════════════════════
//  CHANNEL MANAGEMENT  (unchanged from v1, DISP_COMMIT() added)
// ═══════════════════════════════════════════════════════════════════════════

static void showChannelSplash(const char* name) {
    tft.fillScreen(COLOR_BLACK);
    int16_t bannerY = DISP_H / 3;
    int16_t bannerH = DISP_H / 3;
    tft.fillRect(0, bannerY, DISP_W, bannerH, COLOR_CYAN);
    tft.setTextColor(COLOR_YELLOW);
    tft.setTextSize(1);
    tft.setCursor(4, bannerY - 12);
    tft.print(F("Active channel:"));
    tft.setTextSize(2);
    tft.setTextColor(COLOR_BLACK);
    int16_t tx = 4;
    int16_t nameW = (int16_t)(strlen(name) * 12);
    if (nameW < DISP_W - 8) tx = (DISP_W - nameW) / 2;
    tft.setCursor(tx, bannerY + (bannerH - 16) / 2);
    tft.print(name);
    tft.setTextSize(1);
    tft.setTextColor(COLOR_WHITE);
    tft.setCursor(4, bannerY + bannerH + 4);
    tft.print(F("ch ")); tft.print(activeChannel + 1);
    tft.print(F(" / ")); tft.print(channelCount);
    DISP_COMMIT();
    delay(SPLASH_MS);
    tft.fillScreen(bgColor);
    DISP_COMMIT();
}

static void resetChannelStream(ChannelBufferStream& stream, const char* channel) {
    strncpy(stream.channel, channel, MAX_TOPIC_LEN - 1);
    stream.channel[MAX_TOPIC_LEN - 1] = '\0';
    stream.length = 0;
    stream.lastByteMs = 0;
    stream.skippingGreeting = false;
    stream.jsonDepth = 0;
    stream.inString = false;
    stream.escapeNext = false;
}

static bool connectChannelStream(ChannelBufferStream& stream,
                                 const char* channel,
                                 const __FlashStringHelper* label) {
    stream.client.stop();
    resetChannelStream(stream, channel);

    Serial.print(F("Subscribing "));
    Serial.print(label);
    Serial.print(F(" channel: "));
    Serial.println(channel);

    if (!stream.client.connect(CHANNEL_BUFFER_HOST, CHANNEL_BUFFER_PORT)) {
        Serial.print(F("SUB connect failed: "));
        Serial.println(channel);
        return false;
    }

    stream.client.print(F("SUB "));
    stream.client.print(channel);
    stream.client.print('\n');
    return true;
}

static bool switchChannelStream(ChannelBufferStream& stream, const char* channel) {
    if (!stream.client.connected()) return false;

    Serial.print(F("Switching display stream to: "));
    Serial.println(channel);

    size_t written = 0;
    written += stream.client.print(F("SWITCH "));
    written += stream.client.print(channel);
    written += stream.client.print('\n');
    if (written != strlen(channel) + 8) return false;

    resetChannelStream(stream, channel);
    return stream.client.connected();
}

static void activateChannel(uint8_t idx) {
    if (idx >= channelCount) return;
    activeChannel = (int8_t)idx;
    const char* name = channels[activeChannel];
    Serial.print(F("Activating channel: ")); Serial.println(name);
    showChannelSplash(name);
    if (!switchChannelStream(commandStream, name)) {
        connectChannelStream(commandStream, name, F("display"));
    }
    char status[128];
    snprintf(status, sizeof(status),
             "{\"event\":\"channel\",\"name\":\"%s\",\"index\":%d}",
             name, (int)activeChannel);
    publishStatus(status);
}

static void loadDefaultChannels() {
    if (channelCount != 0) return;

    channelCount = 0;
    for (uint8_t i = 0; i < DEFAULT_CHANNEL_COUNT && i < MAX_CHANNELS; ++i) {
        strncpy(channels[channelCount], DEFAULT_CHANNELS[i], MAX_TOPIC_LEN - 1);
        channels[channelCount][MAX_TOPIC_LEN - 1] = '\0';
        ++channelCount;
    }

    char status[64];
    snprintf(status, sizeof(status),
             "{\"event\":\"channels\",\"count\":%u}", (unsigned)channelCount);
    publishStatus(status);
    activateChannel(0);
}

static void handleControlMessage(const char* payload, unsigned int length) {
    if (length >= 512) { publishError("control payload too large (>511 bytes)"); return; }
    static char buf[512];
    memcpy(buf, payload, length);
    buf[length] = '\0';
    Serial.print(F("[CTRL] ")); Serial.println(buf);

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, buf);
    if (err || !doc.is<JsonArray>()) {
        publishError("control payload must be a JSON array of channel name strings");
        return;
    }
    JsonArray arr = doc.as<JsonArray>();
    if (arr.size() == 0) { publishError("control channel list is empty"); return; }

    char currentName[MAX_TOPIC_LEN] = "";
    if (activeChannel >= 0 && activeChannel < (int8_t)channelCount)
        strncpy(currentName, channels[activeChannel], sizeof(currentName) - 1);

    channelCount = 0;
    for (JsonVariant v : arr) {
        if (!v.is<const char*>()) continue;
        const char* name = v.as<const char*>();
        if (!name || !*name) continue;
        if (strlen(name) >= MAX_TOPIC_LEN) {
            Serial.print(F("Channel name too long, skipped: ")); Serial.println(name); continue;
        }
        strncpy(channels[channelCount], name, MAX_TOPIC_LEN - 1);
        channels[channelCount][MAX_TOPIC_LEN - 1] = '\0';
        if (++channelCount >= MAX_CHANNELS) break;
    }
    if (channelCount == 0) { publishError("no valid channel names in control list"); return; }

    char status[64];
    snprintf(status, sizeof(status),
             "{\"event\":\"channels\",\"count\":%u}", (unsigned)channelCount);
    publishStatus(status);

    int8_t newIdx = 0;
    if (currentName[0] != '\0') {
        for (uint8_t i = 0; i < channelCount; ++i) {
            if (strcmp(channels[i], currentName) == 0) {
                newIdx = (int8_t)i;
                if (activeChannel == newIdx) return;  // already on this channel
                break;
            }
        }
    }
    activateChannel((uint8_t)newIdx);
}

static void dispatchReceivedPage(ChannelBufferStream& stream, bool isControl) {
    if (stream.length == 0) return;
    stream.payload[stream.length] = '\0';

    if (isControl) {
        handleControlMessage(stream.payload, stream.length);
    } else {
        handleCommand(stream.payload, stream.length);
    }

    stream.length = 0;
}

static void resetCommandParser(ChannelBufferStream& stream) {
    stream.length = 0;
    stream.jsonDepth = 0;
    stream.inString = false;
    stream.escapeNext = false;
}

static bool appendCommandByte(ChannelBufferStream& stream, char c) {
    if (stream.length >= MAX_PAYLOAD_LEN) {
        snprintf(errBuf, sizeof(errBuf),
                 "command exceeds MAX_PAYLOAD_LEN (%u) - dropped",
                 (unsigned)MAX_PAYLOAD_LEN);
        dispError(errBuf);
        resetCommandParser(stream);
        return false;
    }

    stream.payload[stream.length++] = c;
    return true;
}

static void processCommandByte(ChannelBufferStream& stream, char c) {
    if (stream.length == 0) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') return;
        if (c != '{') {
            if (c == '[') {
                dispError("command arrays are not supported; send one JSON object per command");
            } else {
                snprintf(errBuf, sizeof(errBuf),
                         "expected JSON command object starting with '{', got '%c'", c);
                dispError(errBuf);
            }
            return;
        }
        stream.jsonDepth = 1;
        stream.inString = false;
        stream.escapeNext = false;
        appendCommandByte(stream, c);
        return;
    }

    if (!appendCommandByte(stream, c)) return;

    if (stream.inString) {
        if (stream.escapeNext) {
            stream.escapeNext = false;
        } else if (c == '\\') {
            stream.escapeNext = true;
        } else if (c == '"') {
            stream.inString = false;
        }
        return;
    }

    if (c == '"') {
        stream.inString = true;
    } else if (c == '{') {
        ++stream.jsonDepth;
    } else if (c == '}') {
        --stream.jsonDepth;
        if (stream.jsonDepth == 0) {
            handleCommand(stream.payload, stream.length);
            resetCommandParser(stream);
        } else if (stream.jsonDepth < 0) {
            dispError("unexpected closing brace in command stream");
            resetCommandParser(stream);
        }
    }
}

static void processChannelStream(ChannelBufferStream& stream, bool isControl) {
    while (stream.client.connected() && stream.client.available()) {
        int b = stream.client.read();
        if (b < 0) break;
        char c = (char)b;

        if (stream.skippingGreeting) {
            if (c == '\n') stream.skippingGreeting = false;
            continue;
        }

        if (stream.length == 0) {
            if (c == 'O' || c == 'E') {
                stream.skippingGreeting = true;
                continue;
            }
            if (c == '\r' || c == '\n' || c == '\t' || c == ' ') continue;
        }

        if (!isControl) {
            processCommandByte(stream, c);
            continue;
        }

        if (stream.length >= MAX_PAYLOAD_LEN) {
            snprintf(errBuf, sizeof(errBuf),
                     "control payload exceeds MAX_PAYLOAD_LEN (%u) - dropped",
                     (unsigned)MAX_PAYLOAD_LEN);
            dispError(errBuf);
            stream.length = 0;
            continue;
        }

        stream.payload[stream.length++] = c;
        stream.lastByteMs = millis();
    }

    if (isControl &&
        stream.length > 0 &&
        (uint32_t)(millis() - stream.lastByteMs) >= CONTROL_PAGE_IDLE_MS) {
        dispatchReceivedPage(stream, isControl);
    }
}

// ═══════════════════════════════════════════════════════════════════════════
//  WIFI & CHANNEL BUFFER CONNECTION
// ═══════════════════════════════════════════════════════════════════════════

static void connectWiFi() {
    tft.fillScreen(COLOR_BLACK);
    tft.setTextColor(COLOR_CYAN); tft.setTextSize(1);
    tft.setCursor(2, 2); tft.print(F("Connecting WiFi..."));
    DISP_COMMIT();

    WiFi.mode(WIFI_STA);
    if (WIFI_HOSTNAME && *WIFI_HOSTNAME) WiFi.setHostname(WIFI_HOSTNAME);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    Serial.print(F("WiFi"));
    uint8_t dots = 0;
    while (WiFi.status() != WL_CONNECTED) {
        delay(500); Serial.print('.');
        tft.setCursor(2 + dots * 6, 12); tft.print('.');
        DISP_COMMIT();
        dots = (dots + 1) % (DISP_W / 6 - 1);
        yield();
    }
    Serial.println(F(" OK"));
    Serial.print(F("IP: ")); Serial.println(WiFi.localIP());

    tft.fillScreen(COLOR_BLACK); tft.setTextColor(COLOR_GREEN); tft.setTextSize(1);
    tft.setCursor(2,  2); tft.print(F("WiFi connected"));
    tft.setCursor(2, 12); tft.print(WiFi.localIP());
    tft.setCursor(2, 22); tft.print(WiFi.getHostname());
    DISP_COMMIT();
}

static void connectChannelBuffer() {
    uint8_t attempt = 0;
    while (!controlStream.client.connected()) {
        ++attempt;
        Serial.print(F("Channel buffer connect attempt ")); Serial.println(attempt);
        tft.fillScreen(COLOR_BLACK); tft.setTextColor(COLOR_YELLOW); tft.setTextSize(1);
        tft.setCursor(2,  2); tft.print(F("Buffer connecting..."));
        tft.setCursor(2, 12); tft.print(CHANNEL_BUFFER_HOST);
        tft.setCursor(2, 22); tft.print(F("Attempt: ")); tft.print(attempt);
        DISP_COMMIT();

        bool ok = connectChannelStream(controlStream, CHANNEL_BUFFER_CTRL_CHANNEL, F("control"));

        if (ok) {
            Serial.println(F("Channel buffer connected"));
            char status[128];
            snprintf(status, sizeof(status),
                     "{\"event\":\"boot\",\"ip\":\"%s\",\"hostname\":\"%s\"}",
                     WiFi.localIP().toString().c_str(), WiFi.getHostname());
            publishStatus(status);
            tft.fillScreen(COLOR_BLACK); tft.setTextColor(COLOR_CYAN); tft.setTextSize(1);
            tft.setCursor(2,  2); tft.print(F("Buffer ready"));
            tft.setCursor(2, 12); tft.print(CHANNEL_BUFFER_CTRL_CHANNEL);
            tft.setCursor(2, 30); tft.setTextColor(COLOR_WHITE);
            tft.print(F("Waiting for"));
            tft.setCursor(2, 40); tft.print(F("channel list..."));
            DISP_COMMIT();
            loadDefaultChannels();
        } else {
            uint32_t wait = min((uint32_t)attempt * 3000UL, 30000UL);
            tft.setCursor(2, 32); tft.setTextColor(COLOR_ORANGE);
            tft.print(F("Retry in ")); tft.print(wait / 1000); tft.print(F("s"));
            DISP_COMMIT();
            unsigned long start = millis();
            while (millis() - start < wait) yield();
        }
    }
}

// ═══════════════════════════════════════════════════════════════════════════
//  SWITCH HANDLING  (unchanged from v1)
// ═══════════════════════════════════════════════════════════════════════════

static bool switchPressed() {
    bool reading = digitalRead(SWITCH_PIN);
    if (reading != lastSwitchState) {
        lastDebounceTime = millis();
        lastSwitchState = reading;
    }

    if (millis() - lastDebounceTime <= DEBOUNCE_MS) return false;

    if (reading != stableSwitchState) {
        stableSwitchState = reading;
        return stableSwitchState == HIGH;
    }
    return false;
}

static void nextChannel() {
    if (channelCount == 0) return;
    activateChannel((uint8_t)((activeChannel + 1) % channelCount));
}

// ═══════════════════════════════════════════════════════════════════════════
//  ARDUINO SETUP
// ═══════════════════════════════════════════════════════════════════════════

void setup() {
    Serial.begin(115200);
    Serial.println(F("\r\nESP8266 Channel Buffer TFT Terminal v3 (Arduino_GFX ILI9341 / ST7796 / ST7735)"));

    pinMode(SWITCH_PIN, INPUT);

#if TFT_BL_PIN >= 0
    pinMode(TFT_BL_PIN, OUTPUT);
    analogWrite(TFT_BL_PIN, 255);   // full brightness on boot
    Serial.print(F("Backlight pin: ")); Serial.println(TFT_BL_PIN);
#endif

    DISP_BEGIN();
    DISP_POST_BEGIN();
    Serial.println(F("Driver: " DISP_NAME));

    tft.setRotation(TFT_ROTATION);
    DISP_W = tft.width();
    DISP_H = tft.height();
    Serial.print(F("Display: ")); Serial.print(DISP_W); Serial.print('x'); Serial.println(DISP_H);

    connectWiFi();

    connectChannelBuffer();
}

// ═══════════════════════════════════════════════════════════════════════════
//  ARDUINO LOOP
// ═══════════════════════════════════════════════════════════════════════════

void loop() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println(F("WiFi lost - reconnecting"));
        connectWiFi(); connectChannelBuffer(); return;
    }
    if (!controlStream.client.connected()) {
        Serial.println(F("Control channel lost - reconnecting"));
        connectChannelBuffer(); return;
    }
    if (activeChannel >= 0 &&
        activeChannel < (int8_t)channelCount &&
        !commandStream.client.connected()) {
        Serial.println(F("Display channel lost - reconnecting"));
        connectChannelStream(commandStream, channels[activeChannel], F("display"));
    }
    processChannelStream(controlStream, true);
    processChannelStream(commandStream, false);
    if (switchPressed()) { Serial.println(F("Switch pressed")); nextChannel(); }
    yield();
}
