/*
 * HexPad (Concorso) - XIAO RP2040 firmware  (v4: USB keyboard / macropad + 81 LED effects)
 *
 * USB KEYBOARD: the 9 keys now TYPE on the PC (the board is a USB HID keyboard
 * + serial port). Arduino IDE: Tools > USB Stack must be "Pico SDK" (default).
 *   - 4 layers (Edit / Media / Numpad / F-keys), edit the KEYMAP table below
 *   - the dial = volume (layer 3: arrow keys, layer 4: F22/F23)
 *   - change layer / dial function / typing on-off in the settings page 2/2
 *   - key 9 (bottom right) types on RELEASE (a long press opens the settings)
 *   - media keys use USB HID when the core supports it, otherwise the PC
 *     bridge (concorso_pc.py) presses them (MEDIA|code|1/0 on the serial port)
 *
 * Hardware from concorso.kicad_sch:
 *   OLED SSD1306 128x32 I2C: D4/SDA, D5/SCL
 *   SK6812MINI-E chain: D6, 9 LEDs (3x3 grid, row-major: index = row*3 + col)
 *   Key matrix rows: D0, D1, D2
 *   Key matrix columns: D3, D7, D8
 *   Rotary encoder: D9 (A), D10 (B), common to GND
 *
 * PC -> board (115200 baud, one '\n' terminated line every few hundred ms):
 *   STATUS|title|artist|elapsed_seconds|duration_seconds|playing[|level]
 *     - fields may be empty, they must not contain '|'
 *     - level (optional, 0..255) = audio level of the PC; if missing the
 *       VU / Spectrum / Beat effects use a simulated beat
 *   DEMO|1  /  DEMO|0   -> demo song for testing the encoder and the effects
 *
 * Controls
 *   Encoder rotation        : previous / next LED effect
 *   Key 9 (bottom right)    : hold for 0.7 s to open the SETTINGS page
 *   Settings page key map   :  [ SPEED- ][ SPEED+ ][ AUTO    ]
 *                              [ LIGHT- ][ LIGHT+ ][ PALETTE ]
 *                              [ HUE-   ][ HUE+   ][ EXIT    ]
 *   (hold a -/+ key to repeat; the page closes by itself after 20 s)
 *   AUTO = automatic cycling of the (non key-reactive) effects every 12 s.
 *   Speed, brightness, hue, palette, effect and AUTO are saved to flash.
 *
 * KEY / LED CALIBRATION (fixes "I press a key and another LED lights up")
 *   Start it with "concorso_pc.py --calibrate" (serial line CAL|1) or by holding
 *   any key while plugging in the USB cable.
 *     step 1: press the 9 keys in reading order (top-left first, then right/down)
 *     step 2: the LEDs light one at a time: press the key above the lit LED
 *   The mapping is saved to flash. CAL|0 restores the default mapping.
 *   Turning the encoder cancels the calibration.
 */

#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <FastLED.h>
#include <Wire.h>

#if defined(ARDUINO_ARCH_RP2040) && !defined(ARDUINO_ARCH_MBED)
#include <EEPROM.h>
#define HAS_EEPROM 1
#else
#define HAS_EEPROM 0
#endif

#if __has_include(<Keyboard.h>)
#include <Keyboard.h>
#define HAS_HID 1
#else
#define HAS_HID 0
#endif

#define KEYBOARD_LAYOUT_IT 0       // 1 = type with the Italian layout (needs KeyboardLayout_it_IT)
#define LAYER_COUNT 4

// key codes (Arduino Keyboard API) in case the core does not define them
#ifndef KEY_LEFT_CTRL
#define KEY_LEFT_CTRL 0x80
#endif
#ifndef KEY_LEFT_SHIFT
#define KEY_LEFT_SHIFT 0x81
#endif
#ifndef KEY_LEFT_ALT
#define KEY_LEFT_ALT 0x82
#endif
#ifndef KEY_LEFT_GUI
#define KEY_LEFT_GUI 0x83
#endif
#ifndef KEY_TAB
#define KEY_TAB 0xB3
#endif
#ifndef KEY_UP_ARROW
#define KEY_UP_ARROW 0xDA
#endif
#ifndef KEY_DOWN_ARROW
#define KEY_DOWN_ARROW 0xD9
#endif
#ifndef KEY_F13
#define KEY_F13 0xF0
#endif
#ifndef KEY_F14
#define KEY_F14 0xF1
#endif
#ifndef KEY_F15
#define KEY_F15 0xF2
#endif
#ifndef KEY_F16
#define KEY_F16 0xF3
#endif
#ifndef KEY_F17
#define KEY_F17 0xF4
#endif
#ifndef KEY_F18
#define KEY_F18 0xF5
#endif
#ifndef KEY_F19
#define KEY_F19 0xF6
#endif
#ifndef KEY_F20
#define KEY_F20 0xF7
#endif
#ifndef KEY_F21
#define KEY_F21 0xF8
#endif
#ifndef KEY_F22
#define KEY_F22 0xF9
#endif
#ifndef KEY_F23
#define KEY_F23 0xFA
#endif

#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 32
#define OLED_RESET -1
#define OLED_ADDRESS 0x3C

#define LED_PIN D6
#define LED_COUNT 9
#define LED_MAX_MILLIAMPS 450      // USB safety limit (9 x SK6812 can pull ~540 mA)
#define LED_SERPENTINE false       // true if the 3x3 LED chain zig-zags (row 1 reversed)
#define LED_FRAME_MS 16            // ~60 fps LED refresh
#define DISPLAY_FRAME_MS 50        // 20 fps OLED refresh
#define TEXT_AREA_W 104            // width of the title/artist area on the OLED
#define SCREENSAVER_MS 25000UL     // idle time before the OLED screensaver starts

const uint8_t ROW_PINS[] = {D0, D1, D2};
const uint8_t COL_PINS[] = {D3, D7, D8};
const uint8_t ENCODER_A = D9;
const uint8_t ENCODER_B = D10;

// 400 kHz both while and after transfers (the library default drops back to 100 kHz)
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET, 400000UL, 400000UL);
CRGB leds[LED_COUNT];
bool displayOk = false;

// ------------------------------------------------------------------ types
struct Settings {
  uint8_t effect, speed, bright, palette, hue, autoCycle;
};

struct Effect {
  const char *name;
  void (*run)();
  bool autoOk;  // part of the AUTO cycle (key-reactive effects are not)
};

struct Star {  // OLED starfield screensaver (must be declared before any function using it)
  uint8_t angle;
  uint16_t r;  // distance from the centre, 1/16 px
};

enum : uint8_t { ACT_NONE, ACT_KEY, ACT_MEDIA, ACT_TEXT };

struct Action {  // what a key / the dial does on the PC
  uint8_t type;
  uint8_t mods;       // PMOD_* bit mask (ACT_KEY)
  uint16_t key;       // Arduino key code (ACT_KEY) or HID consumer usage (ACT_MEDIA)
  const char *text;   // ACT_TEXT: string typed on press
  const char *label;  // shown on the OLED when used
};

struct Ripple {
  bool active;
  int16_t cx, cy;       // centre, 128 units = one LED pitch
  uint32_t start;
  CRGB color;
  uint16_t speed, life;  // units/second, milliseconds
};

// --------------------------------------------------------------- settings
const uint16_t SPEED_PCT[] = {25, 40, 55, 70, 100, 130, 170, 220, 290, 400};
constexpr uint8_t SPEED_LEVELS = sizeof(SPEED_PCT) / sizeof(SPEED_PCT[0]);
const uint8_t BRIGHT_LEVELS[] = {10, 20, 35, 55, 85, 130, 190, 255};
constexpr uint8_t BRIGHT_COUNT = sizeof(BRIGHT_LEVELS) / sizeof(BRIGHT_LEVELS[0]);

enum : uint8_t {
  PAL_RAINBOW, PAL_LAVA, PAL_OCEAN, PAL_FOREST, PAL_PARTY, PAL_HEAT,
  PAL_CLOUD, PAL_SUNSET, PAL_NEON, PAL_ICE, PAL_AURORA, PAL_CANDY,
  PALETTE_COUNT
};
const char *const PALETTE_NAMES[PALETTE_COUNT] = {
  "Rainbow", "Lava", "Ocean", "Forest", "Party", "Heat",
  "Cloud", "Sunset", "Neon", "Ice", "Aurora", "Candy"
};
CRGBPalette16 palettes[PALETTE_COUNT];

Settings settings = {0, 4, 3, 0, 0, 0};
bool settingsDirty = false;
uint32_t settingsSaveAt = 0;
const uint16_t SETTINGS_MAGIC = 0xC0DE;

// ------------------------------------------------------------- song state
char songTitle[96] = "USB song bridge";
char songArtist[96] = "Waiting for PC";
uint32_t songElapsed = 0;
uint32_t songDuration = 0;
bool songPlaying = false;
bool demoMode = false;
uint32_t lastStatusMillis = 0;
uint32_t lastSongTick = 0;
uint32_t scrollEpoch = 0;
uint8_t levelPC = 0;
uint32_t lastLevelMillis = 0;
uint8_t levelNow = 0;  // smoothed audio level (PC or simulated)

char serialLine[320];
uint16_t serialLength = 0;
bool serialOverflow = false;

// ------------------------------------------------------------------ input
volatile int16_t encCount = 0;
volatile uint8_t encPrev = 0;

bool keyDown[9] = {};            // debounced state, indexed by CELL
bool rawDown[9] = {};            // debounced state, indexed by matrix key
bool keyRaw[9] = {};
uint16_t rawEvents = 0;          // presses by matrix key (used by the calibration)
uint32_t keyRawSince[9] = {};
uint32_t keyDownSince[9] = {};
uint16_t keyEvents = 0;          // key presses for the effects (consumed every LED frame)
uint16_t settingsKeyEvents = 0;  // key presses while the settings page is open
bool settingsMode = false;
uint32_t settingsUntil = 0;
bool longPressHandled = false;
uint32_t lastScan = 0;
uint32_t lastRepeat = 0;
uint32_t lastActivity = 0;
uint32_t menuVisibleUntil = 0;
uint32_t menuAnimStart = 0;   // effect-name slide animation
int8_t menuDir = 1;
uint32_t lastAutoChange = 0;

// calibration state
uint8_t calPhase = 0;            // 0 = off, 1 = key order, 2 = LED order
uint8_t calStep = 0;
uint16_t calKeyUsed = 0;
uint16_t calCellUsed = 0;
uint8_t calKeyCell[9];
uint8_t calLedOfCell[9];
bool calWaitRelease = false;
uint32_t calLastInput = 0;
uint32_t calDoneUntil = 0;
const char *calDoneMsg = "MAP SAVED";
const char *calDoneSub = "Keys + LEDs mapped";

// macropad state
uint8_t padLayer = 0;
uint8_t encMode = 0;             // 0 = dial is a volume knob, 1 = dial changes the LED effect
uint8_t hidEnabled = 1;          // typing on/off
uint16_t padPress = 0;           // key presses / releases waiting to be typed (cell space)
uint16_t padRelease = 0;
bool key8Pending = false;        // key 9 types on release (long press = settings)
const Action *heldAction[9] = {};
const char *toastLabel = "";
uint32_t toastUntil = 0;
uint8_t settingsPage = 0;        // 0 = LED look, 1 = pad (layer / dial / typing / effect)

// ---------------------------------------------------------- effect engine
uint32_t fxTime = 0;   // effect clock (ms, scaled by the speed setting)
uint32_t fxDt = 0;     // scaled ms elapsed since the previous LED frame
uint32_t fxFrac = 0;
uint32_t lastLedMillis = 0;
uint32_t lastDisplayMillis = 0;

Ripple ripples[6];
uint8_t trail[9];
uint8_t trailHue[9];
uint8_t counts[9];
uint8_t fireHeat[3][3];
int16_t rainPos[3];
uint8_t rainSpd[3];
bool rainReady = false;
uint32_t lightNext = 0;
uint8_t lightFlash = 0;
uint16_t lightMask = 0;
uint8_t eqH[5] = {};
int16_t textSlide = 0;   // slide-in offset of the song text (px)

// ============================================================ LED helpers
// "Cell" = physical position, reading order (top-left = 0 ... bottom-right = 8).
//   ledOfCell[cell]  = index in the LED chain of the LED under that cell
//   keyCell[matrix]  = cell of a key-matrix key (matrix index = row*3 + col)
// Both are learned by the calibration procedure and stored in flash.
// Everything else (effects, key events, settings keys) works in cell space.
uint8_t ledOfCell[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};
uint8_t keyCell[9] = {0, 1, 2, 3, 4, 5, 6, 7, 8};

void defaultMaps() {
  for (uint8_t c = 0; c < 9; ++c) {
    keyCell[c] = c;
    uint8_t x = c % 3;
    if (LED_SERPENTINE && ((c / 3) & 1)) {
      x = 2 - x;
    }
    ledOfCell[c] = (c / 3) * 3 + x;
  }
}
inline uint8_t XY(uint8_t x, uint8_t y) { return ledOfCell[y * 3 + x]; }
inline uint8_t ledOfKey(uint8_t cell) { return ledOfCell[cell]; }

const uint8_t RING_X[8] = {0, 1, 2, 2, 2, 1, 0, 0};
const uint8_t RING_Y[8] = {0, 0, 0, 1, 2, 2, 2, 1};
inline uint8_t ringLed(uint8_t p) { p &= 7; return XY(RING_X[p], RING_Y[p]); }

const uint8_t SNAKE_X[9] = {0, 1, 2, 2, 1, 0, 0, 1, 2};
const uint8_t SNAKE_Y[9] = {0, 0, 0, 1, 1, 1, 2, 2, 2};
inline uint8_t snakeLed(uint8_t p) { return XY(SNAKE_X[p % 9], SNAKE_Y[p % 9]); }

// colour with the user hue shift applied
CRGB hueColor(uint8_t hue, uint8_t sat = 255, uint8_t val = 255) {
  CRGB c;
  hsv2rgb_rainbow(CHSV(hue + settings.hue, sat, val), c);
  return c;
}
// natural colour, hue shift ignored
CRGB hsvFixed(uint8_t hue, uint8_t sat = 255, uint8_t val = 255) {
  CRGB c;
  hsv2rgb_rainbow(CHSV(hue, sat, val), c);
  return c;
}
// colour from the selected palette (+ hue shift)
CRGB palColor(uint8_t idx, uint8_t bri = 255) {
  return ColorFromPalette(palettes[settings.palette], (uint8_t)(idx + settings.hue), bri, LINEARBLEND);
}
CRGB palFixed(uint8_t pal, uint8_t idx, uint8_t bri = 255) {
  return ColorFromPalette(palettes[pal], idx, bri, LINEARBLEND);
}

// perceptual dimming curve (own copy: newer FastLED moved dim8_video into namespace fl)
inline uint8_t dimVideo(uint8_t x) { return (uint8_t)((((uint16_t)x * x) >> 8) + (x ? 1 : 0)); }

// sine / triangle oscillators driven by the effect clock
uint8_t wave8(uint16_t periodMs, uint8_t lo = 0, uint8_t hi = 255) {
  const uint8_t phase = ((fxTime % periodMs) * 256UL) / periodMs;
  return lo + scale8(sin8(phase), hi - lo);
}
uint8_t tri8(uint16_t periodMs) {
  const uint8_t phase = ((fxTime % periodMs) * 256UL) / periodMs;
  return triwave8(phase);
}
uint8_t tri16(uint16_t p, uint16_t len, uint8_t peak) {
  const uint16_t half = len / 2;
  const uint16_t x = p < half ? p : len - p;
  return ((uint32_t)x * peak) / half;
}

uint16_t distApprox(int16_t dx, int16_t dy) {
  const uint16_t a = abs(dx);
  const uint16_t b = abs(dy);
  return a > b ? a + (b >> 1) : b + (a >> 1);
}

// soft round dot; position in 1/128 LED units (0..256 spans the whole 3x3 grid)
void blob(int16_t px, int16_t py, const CRGB &color, uint8_t radius = 150) {
  for (uint8_t y = 0; y < 3; ++y) {
    for (uint8_t x = 0; x < 3; ++x) {
      const uint16_t d = distApprox(x * 128 - px, y * 128 - py);
      if (d < radius) {
        uint8_t v = 255 - ((uint32_t)d * 255) / radius;
        v = scale8(v, v);
        CRGB c = color;
        c.nscale8(v);
        leds[XY(x, y)] += c;
      }
    }
  }
}

uint8_t scaledStep(uint8_t base) {
  const uint16_t s = ((uint16_t)base * SPEED_PCT[settings.speed]) / 100;
  return s < 1 ? 1 : (s > 255 ? 255 : s);
}
bool chance(uint8_t base) {
  const uint16_t p = ((uint16_t)base * SPEED_PCT[settings.speed]) / 100;
  return random8() < (p > 255 ? 255 : p);
}

void spawnRipple(int16_t cx, int16_t cy, const CRGB &color, uint16_t speed, uint16_t life) {
  uint8_t slot = 0;
  uint32_t oldest = 0xFFFFFFFF;
  for (uint8_t i = 0; i < 6; ++i) {
    if (!ripples[i].active) {
      slot = i;
      oldest = 0;
      break;
    }
    if (ripples[i].start < oldest) {
      oldest = ripples[i].start;
      slot = i;
    }
  }
  Ripple &r = ripples[slot];
  r.active = true;
  r.cx = cx;
  r.cy = cy;
  r.start = fxTime;
  r.color = color;
  r.speed = speed;
  r.life = life;
}

// adds all the active ripples on top of whatever is in leds[]
void drawRipples() {
  for (uint8_t i = 0; i < 6; ++i) {
    Ripple &r = ripples[i];
    if (!r.active) {
      continue;
    }
    const uint32_t age = fxTime - r.start;
    if (age >= r.life) {
      r.active = false;
      continue;
    }
    const int16_t radius = (age * r.speed) / 1000;
    const uint8_t amp = 255 - (age * 255UL) / r.life;
    for (uint8_t y = 0; y < 3; ++y) {
      for (uint8_t x = 0; x < 3; ++x) {
        const int16_t d = distApprox(x * 128 - r.cx, y * 128 - r.cy);
        const int16_t diff = abs(d - radius);
        if (diff < 80) {
          uint8_t v = 255 - (diff * 255) / 80;
          v = scale8(v, amp);
          CRGB c = r.color;
          c.nscale8(v);
          leds[XY(x, y)] += c;
        }
      }
    }
  }
}

void resetEffectState() {
  memset(trail, 0, sizeof(trail));
  memset(trailHue, 0, sizeof(trailHue));
  memset(counts, 0, sizeof(counts));
  memset(fireHeat, 0, sizeof(fireHeat));
  for (uint8_t i = 0; i < 6; ++i) {
    ripples[i].active = false;
  }
  rainReady = false;
  lightNext = 0;
  lightFlash = 0;
  lightMask = 0;
  fill_solid(leds, LED_COUNT, CRGB::Black);
}

// ============================================================ LED effects
// ---- rainbows & colours
void fxRainbowWave() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x)
      leds[XY(x, y)] = hueColor(fxTime / 10 + (x + y) * 42);
}
void fxSpiral() {
  for (uint8_t p = 0; p < 8; ++p) leds[ringLed(p)] = hueColor(fxTime / 8 + p * 32);
  leds[XY(1, 1)] = hueColor(fxTime / 4);
}
void fxRainbow() {
  for (uint8_t i = 0; i < LED_COUNT; ++i) leds[i] = hueColor(fxTime / 12 + i * 28);
}
void fxColorCycle() { fill_solid(leds, LED_COUNT, hueColor(fxTime / 18)); }
void fxColorShift() {
  fill_solid(leds, LED_COUNT, blend(palColor(0), palColor(100), wave8(5000)));
}
void fxPaletteFlow() {
  for (uint8_t i = 0; i < LED_COUNT; ++i) leds[i] = palColor(fxTime / 14 + i * 20);
}
void fxPaletteWave() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t idx = sin8(x * 50 + fxTime / 9) / 2 + sin8(y * 50 + fxTime / 11) / 2;
      leds[XY(x, y)] = palColor(idx + fxTime / 30);
    }
}
void fxRadial() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint16_t d = distApprox(x * 128 - 128, y * 128 - 128);
      leds[XY(x, y)] = palColor(fxTime / 12 - d);
    }
}
void fxPlasma() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint16_t v = sin8(x * 45 + fxTime / 7) + sin8(y * 55 - fxTime / 9) + sin8((x + y) * 35 + fxTime / 5);
      leds[XY(x, y)] = palColor(v / 3 + fxTime / 40);
    }
}
void fxNoise() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t n = inoise8(x * 70, y * 70, fxTime / 6);
      leds[XY(x, y)] = palColor(n + n / 4);
    }
}
void fxLavaLamp() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t n = inoise8(x * 45, y * 45, fxTime / 14);
      leds[XY(x, y)] = palFixed(PAL_LAVA, n + n / 3);
    }
}
void fxOcean() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t n = inoise8(x * 60 + fxTime / 9, y * 90, fxTime / 12);
      leds[XY(x, y)] = palFixed(PAL_OCEAN, n + n / 4);
    }
}
void fxAurora() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t n = inoise8(x * 40, y * 30 + fxTime / 10, fxTime / 16);
      leds[XY(x, y)] = palFixed(PAL_AURORA, n + y * 30, qadd8(40, scale8(n, 215)));
    }
}
void fxForest() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t n = inoise8(x * 60, y * 60 + fxTime / 8, fxTime / 10);
      leds[XY(x, y)] = palFixed(PAL_FOREST, n + n / 4);
    }
}
void fxSunset() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x)
      leds[XY(x, y)] = palFixed(PAL_SUNSET, y * 60 + x * 10 + wave8(8000, 0, 70));
}
void fxNebula() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t n1 = inoise8(x * 50, y * 50, fxTime / 8);
      const uint8_t n2 = inoise8(x * 90 + 100, y * 90, fxTime / 5 + 999);
      leds[XY(x, y)] = palFixed(PAL_PARTY, n1, qadd8(scale8(n2, 200), 55));
    }
}
void fxGradient() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) leds[XY(x, y)] = palColor(x * 50 + y * 30 + fxTime / 80);
}
void fxChecker() {
  const uint8_t m = wave8(3000);
  const CRGB a = palColor(0);
  const CRGB b = palColor(110);
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const bool odd = (x + y) & 1;
      leds[XY(x, y)] = odd ? blend(a, b, m) : blend(b, a, m);
    }
}

// ---- pulses
void fxBreathing() {
  fill_solid(leds, LED_COUNT, palColor(fxTime / 45, dimVideo(wave8(3600, 8, 255))));
}
void fxHeartbeat() {
  const uint16_t ph = fxTime % 1300;
  uint8_t v = 0;
  if (ph < 150) {
    v = tri16(ph, 150, 255);
  } else if (ph >= 230 && ph < 440) {
    v = tri16(ph - 230, 210, 180);
  }
  fill_solid(leds, LED_COUNT, hueColor(0, 255, qadd8(10, v)));
}
void fxRadarPulse() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint16_t d = distApprox(x * 128 - 128, y * 128 - 128);
      leds[XY(x, y)] = palColor(fxTime / 25 + d / 2, dimVideo(sin8(fxTime / 3 - d)));
    }
}
void fxPolice() {
  const uint8_t ph = (fxTime / 90) % 8;
  const bool red = (ph == 0 || ph == 2);
  const bool blue = (ph == 4 || ph == 6);
  fill_solid(leds, LED_COUNT, CRGB::Black);
  for (uint8_t y = 0; y < 3; ++y) {
    if (red) {
      leds[XY(0, y)] = hsvFixed(0);
      leds[XY(1, y)] = hsvFixed(0, 255, 90);
    }
    if (blue) {
      leds[XY(2, y)] = hsvFixed(165);
      leds[XY(1, y)] = hsvFixed(165, 255, 90);
    }
  }
}

// ---- motion
void fxComet() {
  fadeToBlackBy(leds, LED_COUNT, 30);
  leds[ringLed((fxTime / 95) % 8)] = palColor(fxTime / 30);
  leds[XY(1, 1)] = palColor(fxTime / 30 + 128, 60);
}
void fxDualChase() {
  fadeToBlackBy(leds, LED_COUNT, 32);
  const uint8_t p = (fxTime / 100) % 8;
  leds[ringLed(p)] += palColor(0);
  leds[ringLed(7 - p)] += palColor(128);
}
void fxTheater() {
  const CRGB c = palColor(fxTime / 40);
  for (uint8_t p = 0; p < 9; ++p) leds[snakeLed(p)] = ((p + fxTime / 130) % 3 == 0) ? c : CRGB(CRGB::Black);
}
void fxSnake() {
  fadeToBlackBy(leds, LED_COUNT, 60);
  const uint8_t head = (fxTime / 120) % 9;
  leds[snakeLed(head)] = palColor(head * 16 + fxTime / 20);
}
void fxColorWipe() {
  const uint32_t step = fxTime / 140;
  const uint8_t pos = step % 9;
  const uint32_t ci = step / 9;
  const CRGB newC = palColor(ci * 53);
  const CRGB oldC = palColor((ci - 1) * 53);
  for (uint8_t p = 0; p < 9; ++p) leds[snakeLed(p)] = (p <= pos) ? newC : oldC;
}
void visor(bool vertical, uint8_t hue) {
  const uint8_t pos = wave8(1800, 0, 254);
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const int16_t dx = abs((vertical ? y : x) * 127 - pos);
      const uint16_t sub = dx * 2;
      const uint8_t v = sub > 255 ? 0 : 255 - sub;
      leds[XY(x, y)] = hueColor(hue, 255, dimVideo(v));
    }
}
void fxVisor() { visor(false, 0); }
void fxVisorV() { visor(true, 130); }
void fxPingPong() {
  fadeToBlackBy(leds, LED_COUNT, 110);
  blob(tri8(2300), tri8(1700), palColor(fxTime / 25));
}
void fxOrbit() {
  fadeToBlackBy(leds, LED_COUNT, 100);
  const uint8_t a = fxTime / 5;
  blob(cos8(a), sin8(a), palColor(0));
  blob(255 - cos8(a), 255 - sin8(a), palColor(128));
}
void fxLissajous() {
  fadeToBlackBy(leds, LED_COUNT, 80);
  blob(sin8(fxTime / 6), sin8(fxTime / 9 + 64), palColor(fxTime / 20));
}
void fxMeteor() {
  static int16_t offs = 0;
  static uint16_t lastPh = 0;
  fadeToBlackBy(leds, LED_COUNT, 60);
  const uint16_t ph = (fxTime / 5) % 700;
  if (ph < lastPh) {
    offs = ((int16_t)random8(3) - 1) * 128;
  }
  lastPh = ph;
  const int16_t px = (int16_t)ph - 220;
  blob(px, px + offs, hueColor(150, 120, 255), 150);
}

// ---- nature
void fireEffect(bool blue) {
  static uint32_t lastStep = 0;
  if (fxTime - lastStep >= 45) {
    lastStep = fxTime;
    for (uint8_t x = 0; x < 3; ++x) {
      for (uint8_t y = 0; y < 3; ++y) fireHeat[x][y] = qsub8(fireHeat[x][y], random8(10, 60));
      fireHeat[x][0] = (fireHeat[x][0] + fireHeat[x][1]) / 2;
      fireHeat[x][1] = (fireHeat[x][1] + fireHeat[x][2]) / 2;
      if (random8() < 170) {
        fireHeat[x][2] = qadd8(fireHeat[x][2], random8(130, 255));
      }
    }
  }
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      CRGB c = HeatColor(fireHeat[x][y]);
      if (blue) {
        const uint8_t t = c.r;
        c.r = c.b;
        c.b = t;
      }
      leds[XY(x, y)] = c;
    }
}
void fxFire() { fireEffect(false); }
void fxBlueFlame() { fireEffect(true); }
void fxCandle() {
  for (uint8_t i = 0; i < LED_COUNT; ++i) {
    const uint8_t n = inoise8(i * 113, fxTime / 3);
    leds[i] = hsvFixed(10 + (n >> 5), 255, qadd8(70, scale8(n, 185)));
  }
}
void fxLightning() {
  for (uint8_t i = 0; i < LED_COUNT; ++i) leds[i] = hsvFixed(165, 255, 5 + (inoise8(i * 90, fxTime / 25) >> 4));
  if (fxTime >= lightNext) {
    lightFlash = 255;
    lightNext = fxTime + random16(1200, 5000);
    lightMask = random16(512) | (1u << random8(9));
  }
  if (lightFlash) {
    for (uint8_t i = 0; i < LED_COUNT; ++i) {
      if (lightFlash > 150 || ((lightMask >> i) & 1)) {
        CRGB c(210, 225, 255);
        c.nscale8(lightFlash);
        leds[i] += c;
      }
    }
    if (lightFlash < 90 && random8() < 10) {
      lightFlash = 210;
    } else {
      lightFlash = scale8(lightFlash, 205);
    }
  }
}
void fxTwinkle() {
  fadeToBlackBy(leds, LED_COUNT, 18);
  if (chance(36)) leds[random8(LED_COUNT)] = palColor(random8());
}
void fxSparkle() {
  const CRGB base = palColor(fxTime / 50, 40);
  for (uint8_t i = 0; i < LED_COUNT; ++i) nblend(leds[i], base, 48);
  if (chance(60)) leds[random8(LED_COUNT)] = CRGB::White;
}
void fxConfetti() {
  fadeToBlackBy(leds, LED_COUNT, 14);
  if (chance(50)) leds[random8(LED_COUNT)] += hueColor(random8(), 200, 255);
}
void fxFireflies() {
  for (uint8_t i = 0; i < LED_COUNT; ++i) {
    const uint8_t v = qsub8(inoise8(i * 180, fxTime / 5), 120);
    leds[i] = hueColor(70, 255, qadd8(v, qadd8(v, v >> 1)));
  }
}
void rainEffect(uint8_t hue, uint8_t sat, uint8_t minSpd, uint8_t maxSpd, uint8_t fade) {
  if (!rainReady) {
    for (uint8_t x = 0; x < 3; ++x) {
      rainPos[x] = -(int16_t)random16(0, 3000);
      rainSpd[x] = random8(minSpd, maxSpd + 1);
    }
    rainReady = true;
  }
  fadeToBlackBy(leds, LED_COUNT, fade);
  for (uint8_t x = 0; x < 3; ++x) {
    rainPos[x] += rainSpd[x] * (int16_t)fxDt;  // speed in cells/s -> thousandths of a cell
    if (rainPos[x] > 4200) {
      rainPos[x] = -(int16_t)random16(200, 2500);
      rainSpd[x] = random8(minSpd, maxSpd + 1);
    }
    if (rainPos[x] >= 0) {
      const int16_t row = rainPos[x] / 1000;
      if (row < 3) {
        leds[XY(x, row)] = hueColor(hue, sat, 255);
      }
    }
  }
}
void fxMatrixRain() { rainEffect(96, 255, 3, 6, 80); }
void fxSnow() { rainEffect(150, 40, 1, 2, 40); }
void fxWaterDrops() {
  fill_solid(leds, LED_COUNT, hueColor(160, 255, 12));
  if (chance(7)) {
    spawnRipple(random8(3) * 128, random8(3) * 128, hueColor(150 + random8(40), 200, 255), 260, 1500);
  }
  drawRipples();
}
void fxFireworks() {
  fill_solid(leds, LED_COUNT, CRGB::Black);
  if (chance(5)) {
    spawnRipple(random8(3) * 128, random8(3) * 128, hueColor(random8(), 255, 255), 420, 900);
  }
  drawRipples();
}
void fxDisco() {
  static uint32_t lastStep = 0;
  fadeToBlackBy(leds, LED_COUNT, 20);
  if (fxTime - lastStep > 160) {
    lastStep = fxTime;
    for (uint8_t i = 0; i < LED_COUNT; ++i)
      if (random8() < 90) leds[i] = hueColor(random8(), 255, 255);
  }
}
void fxSolid() { fill_solid(leds, LED_COUNT, palColor(0)); }

// ---- key reactive
void fxKeyLight() {
  for (uint8_t k = 0; k < 9; ++k)
    leds[ledOfKey(k)] = keyDown[k] ? CRGB(CRGB::White) : palColor(fxTime / 30 + k * 20, 40);
}
void reactFade(bool rainbow) {
  for (uint8_t k = 0; k < 9; ++k) {
    if (keyEvents & (1u << k)) {
      trail[k] = 255;
      trailHue[k] = rainbow ? (uint8_t)(fxTime / 5) : (uint8_t)(k * 28);
    }
    if (keyDown[k]) {
      trail[k] = 255;
    } else {
      trail[k] = qsub8(trail[k], scaledStep(4));
    }
    const uint8_t v = dimVideo(trail[k]);
    leds[ledOfKey(k)] = rainbow ? hueColor(trailHue[k], 255, v) : palColor(trailHue[k], v);
  }
}
void fxReactFade() { reactFade(false); }
void fxKeyRainbow() { reactFade(true); }
void fxKeyRipple() {
  fill_solid(leds, LED_COUNT, palColor(fxTime / 50, 14));
  for (uint8_t k = 0; k < 9; ++k)
    if (keyEvents & (1u << k)) spawnRipple((k % 3) * 128, (k / 3) * 128, palColor(k * 30 + fxTime / 20), 320, 1200);
  drawRipples();
}
void fxKeyCross() {
  for (uint8_t kp = 0; kp < 9; ++kp) {
    if (!(keyEvents & (1u << kp))) continue;
    for (uint8_t k = 0; k < 9; ++k) {
      if (k / 3 == kp / 3 || k % 3 == kp % 3) {
        const uint8_t v = (k == kp) ? 255 : 200;
        if (v > trail[k]) trail[k] = v;
        trailHue[k] = fxTime / 6 + kp * 20;
      }
    }
  }
  for (uint8_t k = 0; k < 9; ++k) {
    trail[k] = qsub8(trail[k], scaledStep(3));
    leds[ledOfKey(k)] = hueColor(trailHue[k], 255, dimVideo(trail[k]));
  }
}
void fxHeatmap() {
  static uint32_t lastCool = 0;
  for (uint8_t k = 0; k < 9; ++k) {
    if (keyEvents & (1u << k)) counts[k] = qadd8(counts[k], 45);
    if (keyDown[k]) counts[k] = qadd8(counts[k], 1);
  }
  if (fxTime - lastCool >= 220) {
    lastCool = fxTime;
    for (uint8_t k = 0; k < 9; ++k) counts[k] = qsub8(counts[k], 1);
  }
  for (uint8_t k = 0; k < 9; ++k)
    leds[ledOfKey(k)] = counts[k] ? HeatColor(qadd8(counts[k], 40)) : hsvFixed(160, 255, 8);
}
void fxWaveKeys() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t k = y * 3 + x;
      if (keyEvents & (1u << k)) {
        trail[k] = 255;
      }
      if (keyDown[k]) {
        trail[k] = 255;
      } else {
        trail[k] = qsub8(trail[k], scaledStep(5));
      }
      const uint8_t idx = sin8(x * 50 + fxTime / 9) / 2 + sin8(y * 50 + fxTime / 11) / 2;
      CRGB c = palColor(idx + fxTime / 40, 70);
      const uint8_t t = dimVideo(trail[k]);
      c += CRGB(t, t, t);
      leds[XY(x, y)] = c;
    }
}

// ---- music / song driven
void fxVuMeter() {
  const uint16_t scaled = (uint16_t)levelNow * 9;
  const uint8_t full = scaled / 255;
  const uint8_t frac = scaled % 255;
  for (uint8_t p = 0; p < 9; ++p) {
    uint8_t v = 0;
    if (p < full) {
      v = 255;
    } else if (p == full) {
      v = frac;
    }
    leds[snakeLed(p)] = hueColor(96 - p * 12, 255, v);
  }
}
void fxSpectrum() {
  const uint8_t cols[3] = {
    levelNow,
    scale8(levelNow, qadd8(110, inoise8(fxTime / 5, 11) >> 1)),
    scale8(levelNow, qadd8(70, inoise8(fxTime / 5, 777) >> 1))
  };
  for (uint8_t x = 0; x < 3; ++x)
    for (uint8_t r = 0; r < 3; ++r) {
      const int16_t v = constrain((int16_t)cols[x] * 3 - r * 255, 0, 255);
      leds[XY(x, 2 - r)] = hueColor(96 - r * 48, 255, v);
    }
}
void fxBeatPulse() {
  CRGB c = palColor(fxTime / 35);
  c.nscale8(qadd8(dimVideo(levelNow), 10));
  fill_solid(leds, LED_COUNT, c);
}
void fxProgress() {
  if (!songDuration) {
    fxBreathing();
    return;
  }
  const uint8_t bri = songPlaying ? 255 : 90;
  uint32_t elapsed = songElapsed > songDuration ? songDuration : songElapsed;
  const uint32_t scaled = (elapsed * 9UL * 255UL) / songDuration;
  const uint8_t full = scaled / 255;
  const uint8_t frac = scaled % 255;
  for (uint8_t p = 0; p < 9; ++p) {
    CRGB c;
    if (p < full) {
      c = palColor(p * 14, bri);
    } else if (p == full) {
      c = palColor(p * 14, scale8(bri, frac));
    } else {
      c = palColor(p * 14, 8);
    }
    leds[snakeLed(p)] = c;
  }
}
bool pcOnline() { return lastStatusMillis != 0 && millis() - lastStatusMillis <= 3000; }
void fxStatus() {
  const bool online = pcOnline() || demoMode;
  if (!online) {
    fadeToBlackBy(leds, LED_COUNT, 40);
    leds[ringLed((fxTime / 160) % 8)] = hsvFixed(0);
  } else if (songPlaying) {
    fill_solid(leds, LED_COUNT, hsvFixed(96, 255, qadd8(50, scale8(levelNow, 205))));
  } else {
    fill_solid(leds, LED_COUNT, hsvFixed(28, 255, dimVideo(wave8(3000, 30, 200))));
  }
}
void fxOff() { fill_solid(leds, LED_COUNT, CRGB::Black); }

// ============================================ more effects (v3)
void fxRainbowRain() { rainEffect(fxTime / 8, 255, 3, 6, 70); }

void fxRainbowComet() {
  fadeToBlackBy(leds, LED_COUNT, 28);
  leds[ringLed((fxTime / 85) % 8)] = hueColor(fxTime / 6);
  leds[XY(1, 1)] = hueColor(fxTime / 6 + 128, 255, 70);
}

void fxPinwheel() {
  const uint8_t step = (fxTime / 150) % 8;
  const CRGB a = palColor(fxTime / 60);
  const CRGB b = palColor(fxTime / 60 + 128);
  for (uint8_t p = 0; p < 8; ++p) leds[ringLed(p)] = (((p + step) & 7) < 4) ? a : b;
  leds[XY(1, 1)] = blend(a, b, wave8(1200));
}

void fxWindmill() {
  const uint8_t a = fxTime / 9;
  const int16_t dirX = (int16_t)cos8(a) - 128;
  const int16_t dirY = (int16_t)sin8(a) - 128;
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const int16_t dx = x * 128 - 128;
      const int16_t dy = y * 128 - 128;
      const int32_t cross = abs((int32_t)dx * dirY - (int32_t)dy * dirX);
      const int32_t v = 255 - cross / 50;
      leds[XY(x, y)] = palColor(a + x * 20, v < 0 ? 0 : (uint8_t)v);
    }
}

void fxDiagonal() {
  const int16_t pos = wave8(2400, 0, 255);
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const int16_t dd = abs((x + y) * 64 - pos);
      const int16_t v = 255 - dd * 2;
      leds[XY(x, y)] = palColor(fxTime / 30 + (x + y) * 20, v < 0 ? 0 : v);
    }
}

void fxRoulette() {
  const uint32_t cycle = fxTime % 7000;
  const uint32_t n = fxTime / 7000;
  fadeToBlackBy(leds, LED_COUNT, 50);
  const uint16_t p8 = cycle < 5000 ? (cycle * 255UL) / 5000 : 255;
  const uint16_t inv = 255 - p8;
  const uint16_t eased = 255 - (inv * inv) / 255;  // fast start, slow stop
  const uint16_t steps = ((uint32_t)eased * 40) / 255 + (n % 8);
  const CRGB c = palColor(n * 37);
  if (cycle < 5000) {
    leds[ringLed(steps % 8)] = c;
  } else {  // winner blinks
    leds[ringLed(steps % 8)] = ((cycle / 150) & 1) ? c : CRGB(CRGB::Black);
  }
}

void fxBounce() {
  fadeToBlackBy(leds, LED_COUNT, 110);
  for (uint8_t x = 0; x < 3; ++x) {
    const uint16_t period = 900 + x * 170;
    const uint8_t ph = (((fxTime + x * 400) % period) * 256UL) / period;
    const uint8_t inv = 255 - triwave8(ph);
    const uint8_t h = 255 - scale8(inv, inv);
    blob(x * 128, 256 - h, hueColor(x * 60 + fxTime / 20), 120);
  }
}

void fxMosaic() {
  for (uint8_t i = 0; i < LED_COUNT; ++i) {
    const uint8_t v = sin8(fxTime / (5 + i) + i * 37);
    leds[i] = palColor(i * 28 + fxTime / 30, dimVideo(v));
  }
}

bool lifeGrid[9];
uint8_t lifeAge[9];
uint32_t lifeLast = 0;
uint8_t lifeGen = 0;
void lifeSeed() {
  for (uint8_t i = 0; i < 9; ++i) {
    lifeGrid[i] = random8() < 110;
    lifeAge[i] = 0;
  }
  lifeGen = 0;
}
void fxLife() {  // Conway's Game of Life on the 3x3 grid
  if (fxTime - lifeLast >= 450) {
    lifeLast = fxTime;
    bool next[9];
    uint8_t alive = 0;
    bool changed = false;
    for (int8_t y = 0; y < 3; ++y)
      for (int8_t x = 0; x < 3; ++x) {
        uint8_t n = 0;
        for (int8_t dy = -1; dy <= 1; ++dy)
          for (int8_t dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const int8_t nx = x + dx;
            const int8_t ny = y + dy;
            if (nx >= 0 && nx < 3 && ny >= 0 && ny < 3 && lifeGrid[ny * 3 + nx]) ++n;
          }
        const bool cur = lifeGrid[y * 3 + x];
        const bool nv = cur ? (n == 2 || n == 3) : (n == 3);
        next[y * 3 + x] = nv;
        if (nv != cur) changed = true;
        if (nv) ++alive;
      }
    for (uint8_t i = 0; i < 9; ++i) lifeAge[i] = next[i] ? (lifeGrid[i] ? qadd8(lifeAge[i], 24) : 0) : 0;
    memcpy(lifeGrid, next, sizeof(lifeGrid));
    ++lifeGen;
    if (alive == 0 || !changed || lifeGen > 14) lifeSeed();
  }
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t i = y * 3 + x;
      leds[XY(x, y)] = lifeGrid[i] ? palColor(lifeAge[i] + i * 10) : hsvFixed(160, 255, 6);
    }
}

void fxTank() {
  const uint8_t level = wave8(6000, 0, 255);
  for (uint8_t r = 0; r < 3; ++r) {
    const int16_t v = constrain((int16_t)level * 3 - r * 255, 0, 255);
    for (uint8_t x = 0; x < 3; ++x) leds[XY(x, 2 - r)] = palColor(r * 45 + x * 12 + fxTime / 50, v);
  }
}

void fxSpotlight() {
  for (uint8_t i = 0; i < LED_COUNT; ++i) leds[i] = palColor(fxTime / 40 + i * 10, 22);
  blob(sin8(fxTime / 7), sin8(fxTime / 11 + 90), CRGB(255, 240, 200), 170);
}

void fxHelix() {
  fadeToBlackBy(leds, LED_COUNT, 90);
  for (uint8_t x = 0; x < 3; ++x) {
    const uint8_t p = sin8(fxTime / 5 + x * 70);
    blob(x * 128, p, palColor(0), 130);
    blob(x * 128, 255 - p, palColor(128), 130);
  }
}

void fxEmbers() {
  fadeToBlackBy(leds, LED_COUNT, 7);
  if (chance(28)) leds[random8(LED_COUNT)] = HeatColor(random8(110, 230));
}

void fxGlitch() {
  static uint32_t nextAt = 0;
  static uint32_t endAt = 0;
  static uint8_t row = 0;
  static CRGB color;
  fill_solid(leds, LED_COUNT, hueColor(160, 255, 8));
  if (fxTime >= nextAt) {
    nextAt = fxTime + random16(150, 900);
    endAt = fxTime + random8(50, 140);
    row = random8(3);
    color = hueColor(random8(), 255, 255);
    if (random8() < 80) color = CRGB(255, 255, 255);
  }
  if (fxTime < endAt) {
    for (uint8_t x = 0; x < 3; ++x) leds[XY(x, row)] = color;
  }
  if (chance(20)) leds[random8(LED_COUNT)] = hueColor(random8(), 255, 255);
}

void plasmaPal(uint8_t pal) {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint16_t v = sin8(x * 45 + fxTime / 7) + sin8(y * 55 - fxTime / 9) + sin8((x + y) * 35 + fxTime / 5);
      leds[XY(x, y)] = palFixed(pal, v / 3 + fxTime / 40);
    }
}
void fxNeonPlasma() { plasmaPal(PAL_NEON); }
void fxIceStorm() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t n = inoise8(x * 80 + fxTime / 6, y * 80, fxTime / 7);
      leds[XY(x, y)] = palFixed(PAL_ICE, n + n / 3);
    }
  if (chance(40)) leds[random8(LED_COUNT)] = CRGB(255, 255, 255);
}
void fxCandySwirl() {
  for (uint8_t p = 0; p < 8; ++p) leds[ringLed(p)] = palFixed(PAL_CANDY, fxTime / 12 + p * 32);
  leds[XY(1, 1)] = palFixed(PAL_CANDY, fxTime / 6);
}
void fxCloudDrift() {
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t n = inoise8(x * 50 + fxTime / 10, y * 50, fxTime / 14);
      leds[XY(x, y)] = palFixed(PAL_CLOUD, n + n / 4);
    }
}

// ---- key reactive (v3)
void fxKeyBurst() {
  for (uint8_t kp = 0; kp < 9; ++kp) {
    if (!(keyEvents & (1u << kp))) continue;
    trail[kp] = 255;
    trailHue[kp] = fxTime / 4;
    for (uint8_t k = 0; k < 9; ++k) {
      const int8_t dx = (int8_t)(k % 3) - (int8_t)(kp % 3);
      const int8_t dy = (int8_t)(k / 3) - (int8_t)(kp / 3);
      if (k != kp && abs(dx) <= 1 && abs(dy) <= 1 && random8() < 150) {
        trail[k] = 230;
        trailHue[k] = random8();
      }
    }
  }
  for (uint8_t k = 0; k < 9; ++k) {
    if (keyDown[k]) {
      trail[k] = 255;
    } else {
      trail[k] = qsub8(trail[k], scaledStep(4));
    }
    leds[ledOfKey(k)] = hueColor(trailHue[k], 255, dimVideo(trail[k]));
  }
}

// ---- music (v3)
void fxBeatRipple() {
  static uint8_t prev = 0;
  fill_solid(leds, LED_COUNT, palColor(fxTime / 50, 10));
  if (levelNow > 150 && prev <= 150) {
    spawnRipple(128, 128, palColor(fxTime / 20), 380, 900);
  }
  prev = levelNow;
  drawRipples();
}
void fxBloom() {
  static uint8_t hist[3] = {0, 0, 0};
  static uint32_t last = 0;
  if (fxTime - last >= 90) {
    last = fxTime;
    hist[2] = hist[1];
    hist[1] = hist[0];
    hist[0] = levelNow;
  }
  for (uint8_t y = 0; y < 3; ++y)
    for (uint8_t x = 0; x < 3; ++x) {
      const uint8_t d = abs((int)x - 1) + abs((int)y - 1);  // 0 centre, 1 edge, 2 corner
      const uint8_t lvl = d == 0 ? levelNow : (d == 1 ? hist[1] : hist[2]);
      leds[XY(x, y)] = palColor(d * 40 + fxTime / 45, qadd8(dimVideo(lvl), 6));
    }
}

const Effect EFFECTS[] = {
  {"Rainbow Wave", fxRainbowWave, true},
  {"Spiral", fxSpiral, true},
  {"Rainbow", fxRainbow, true},
  {"Color Cycle", fxColorCycle, true},
  {"Color Shift", fxColorShift, true},
  {"Palette Flow", fxPaletteFlow, true},
  {"Palette Wave", fxPaletteWave, true},
  {"Radial", fxRadial, true},
  {"Plasma", fxPlasma, true},
  {"Noise", fxNoise, true},
  {"Lava Lamp", fxLavaLamp, true},
  {"Ocean", fxOcean, true},
  {"Aurora", fxAurora, true},
  {"Forest", fxForest, true},
  {"Sunset", fxSunset, true},
  {"Nebula", fxNebula, true},
  {"Gradient", fxGradient, true},
  {"Checker", fxChecker, true},
  {"Breathing", fxBreathing, true},
  {"Heartbeat", fxHeartbeat, true},
  {"Radar Pulse", fxRadarPulse, true},
  {"Police", fxPolice, true},
  {"Comet", fxComet, true},
  {"Dual Chase", fxDualChase, true},
  {"Theater", fxTheater, true},
  {"Snake", fxSnake, true},
  {"Color Wipe", fxColorWipe, true},
  {"Visor", fxVisor, true},
  {"Visor V", fxVisorV, true},
  {"Ping Pong", fxPingPong, true},
  {"Orbit", fxOrbit, true},
  {"Lissajous", fxLissajous, true},
  {"Meteor", fxMeteor, true},
  {"Fire", fxFire, true},
  {"Blue Flame", fxBlueFlame, true},
  {"Candle", fxCandle, true},
  {"Lightning", fxLightning, true},
  {"Twinkle", fxTwinkle, true},
  {"Sparkle", fxSparkle, true},
  {"Confetti", fxConfetti, true},
  {"Fireflies", fxFireflies, true},
  {"Matrix Rain", fxMatrixRain, true},
  {"Snow", fxSnow, true},
  {"Water Drops", fxWaterDrops, true},
  {"Fireworks", fxFireworks, true},
  {"Disco", fxDisco, true},
  {"Rainbow Rain", fxRainbowRain, true},
  {"Rainbow Comet", fxRainbowComet, true},
  {"Pinwheel", fxPinwheel, true},
  {"Windmill", fxWindmill, true},
  {"Diagonal", fxDiagonal, true},
  {"Roulette", fxRoulette, true},
  {"Bounce", fxBounce, true},
  {"Mosaic", fxMosaic, true},
  {"Life", fxLife, true},
  {"Tank", fxTank, true},
  {"Spotlight", fxSpotlight, true},
  {"Helix", fxHelix, true},
  {"Embers", fxEmbers, true},
  {"Glitch", fxGlitch, true},
  {"Neon Plasma", fxNeonPlasma, true},
  {"Ice Storm", fxIceStorm, true},
  {"Candy Swirl", fxCandySwirl, true},
  {"Cloud Drift", fxCloudDrift, true},
  {"Solid", fxSolid, true},
  {"Key Light", fxKeyLight, false},
  {"React Fade", fxReactFade, false},
  {"Key Rainbow", fxKeyRainbow, false},
  {"Key Ripple", fxKeyRipple, false},
  {"Key Cross", fxKeyCross, false},
  {"Heatmap", fxHeatmap, false},
  {"Wave + Keys", fxWaveKeys, false},
  {"Key Burst", fxKeyBurst, false},
  {"VU Meter", fxVuMeter, true},
  {"Spectrum", fxSpectrum, true},
  {"Beat Ripple", fxBeatRipple, true},
  {"Bloom", fxBloom, true},
  {"Beat Pulse", fxBeatPulse, true},
  {"Progress", fxProgress, true},
  {"Status", fxStatus, false},
  {"Off", fxOff, false}
};
constexpr uint8_t EFFECT_COUNT = sizeof(EFFECTS) / sizeof(EFFECTS[0]);

// ===================================================== settings storage
void markDirty() {
  settingsDirty = true;
  settingsSaveAt = millis() + 3000;
}

struct SavedBlob {
  uint16_t magic;
  Settings s;
  uint8_t keyCell[9];
  uint8_t ledOfCell[9];
  uint8_t layer, encMode, hid;  // appended: older saves stay compatible
};

bool validPerm(const uint8_t *m) {
  uint16_t seen = 0;
  for (uint8_t i = 0; i < 9; ++i) {
    if (m[i] >= 9 || (seen & (1u << m[i]))) {
      return false;
    }
    seen |= (1u << m[i]);
  }
  return true;
}

void loadSettings() {
#if HAS_EEPROM
  SavedBlob b;
  EEPROM.begin(64);
  EEPROM.get(0, b);
  if (b.magic == SETTINGS_MAGIC && b.s.effect < EFFECT_COUNT && b.s.speed < SPEED_LEVELS &&
      b.s.bright < BRIGHT_COUNT && b.s.palette < PALETTE_COUNT) {
    settings = b.s;
    if (validPerm(b.keyCell) && validPerm(b.ledOfCell)) {
      memcpy(keyCell, b.keyCell, 9);
      memcpy(ledOfCell, b.ledOfCell, 9);
    }
    if (b.layer < LAYER_COUNT) padLayer = b.layer;
    if (b.encMode <= 1) encMode = b.encMode;
    if (b.hid <= 1) hidEnabled = b.hid;
  }
#endif
}

void saveSettings() {
#if HAS_EEPROM
  SavedBlob b;
  b.magic = SETTINGS_MAGIC;
  b.s = settings;
  memcpy(b.keyCell, keyCell, 9);
  memcpy(b.ledOfCell, ledOfCell, 9);
  b.layer = padLayer;
  b.encMode = encMode;
  b.hid = hidEnabled;
  EEPROM.put(0, b);
  EEPROM.commit();
#endif
  settingsDirty = false;
}

void initPalettes() {
  palettes[PAL_RAINBOW] = CRGBPalette16(RainbowColors_p);
  palettes[PAL_LAVA] = CRGBPalette16(LavaColors_p);
  palettes[PAL_OCEAN] = CRGBPalette16(OceanColors_p);
  palettes[PAL_FOREST] = CRGBPalette16(ForestColors_p);
  palettes[PAL_PARTY] = CRGBPalette16(PartyColors_p);
  palettes[PAL_HEAT] = CRGBPalette16(HeatColors_p);
  palettes[PAL_CLOUD] = CRGBPalette16(CloudColors_p);
  palettes[PAL_SUNSET] = CRGBPalette16(CRGB(20, 0, 60), CRGB(200, 20, 90), CRGB(255, 120, 10), CRGB(255, 210, 90));
  palettes[PAL_NEON] = CRGBPalette16(CRGB(255, 0, 180), CRGB(0, 255, 255), CRGB(120, 0, 255), CRGB(0, 255, 120));
  palettes[PAL_ICE] = CRGBPalette16(CRGB(0, 10, 60), CRGB(0, 90, 200), CRGB(120, 220, 255), CRGB(255, 255, 255));
  palettes[PAL_AURORA] = CRGBPalette16(CRGB(0, 40, 20), CRGB(0, 230, 110), CRGB(0, 110, 220), CRGB(150, 40, 230));
  palettes[PAL_CANDY] = CRGBPalette16(CRGB(255, 60, 150), CRGB(255, 170, 200), CRGB(90, 220, 255), CRGB(190, 120, 255));
}

// ============================================================ USB keyboard
#define PMOD_CTRL 1
#define PMOD_SHIFT 2
#define PMOD_ALT 4
#define PMOD_GUI 8

// HID consumer usages (media keys)
#define MEDIA_PLAY 0xCD
#define MEDIA_NEXT 0xB5
#define MEDIA_PREV 0xB6
#define MEDIA_STOP 0xB7
#define MEDIA_MUTE 0xE2
#define MEDIA_VOLUP 0xE9
#define MEDIA_VOLDOWN 0xEA

#define A_NONE {ACT_NONE, 0, 0, nullptr, ""}
#define A_KEY(k, lbl) {ACT_KEY, 0, (k), nullptr, lbl}
#define A_COMBO(m, k, lbl) {ACT_KEY, (m), (k), nullptr, lbl}
#define A_MEDIA(c, lbl) {ACT_MEDIA, 0, (c), nullptr, lbl}
#define A_TEXT(t, lbl) {ACT_TEXT, 0, 0, (t), lbl}

const char *const LAYER_NAMES[LAYER_COUNT] = {"Edit", "Media", "Numpad", "F-keys"};

// KEYMAP[layer][cell]  -  cells are in reading order (top-left first).  EDIT HERE.
const Action KEYMAP[LAYER_COUNT][9] = {
  {  // layer 1: Edit
    A_COMBO(PMOD_CTRL, 'c', "Copy"), A_COMBO(PMOD_CTRL, 'v', "Paste"), A_COMBO(PMOD_CTRL, 'x', "Cut"),
    A_COMBO(PMOD_CTRL, 'z', "Undo"), A_COMBO(PMOD_CTRL, 'y', "Redo"), A_COMBO(PMOD_CTRL, 's', "Save"),
    A_COMBO(PMOD_CTRL, 'a', "Select all"), A_COMBO(PMOD_CTRL, 'f', "Find"), A_COMBO(PMOD_GUI | PMOD_SHIFT, 's', "Snip")
  },
  {  // layer 2: Media
    A_MEDIA(MEDIA_PREV, "Prev"), A_MEDIA(MEDIA_PLAY, "Play/Pause"), A_MEDIA(MEDIA_NEXT, "Next"),
    A_MEDIA(MEDIA_VOLDOWN, "Vol -"), A_MEDIA(MEDIA_MUTE, "Mute"), A_MEDIA(MEDIA_VOLUP, "Vol +"),
    A_COMBO(PMOD_GUI, 'd', "Desktop"), A_COMBO(PMOD_GUI, 'e', "Explorer"), A_COMBO(PMOD_ALT, KEY_TAB, "Alt+Tab")
  },
  {  // layer 3: Numpad
    A_KEY('7', "7"), A_KEY('8', "8"), A_KEY('9', "9"),
    A_KEY('4', "4"), A_KEY('5', "5"), A_KEY('6', "6"),
    A_KEY('1', "1"), A_KEY('2', "2"), A_KEY('3', "3")
  },
  {  // layer 4: F13-F21 (bind them to anything with AutoHotkey / PowerToys)
    A_KEY(KEY_F13, "F13"), A_KEY(KEY_F14, "F14"), A_KEY(KEY_F15, "F15"),
    A_KEY(KEY_F16, "F16"), A_KEY(KEY_F17, "F17"), A_KEY(KEY_F18, "F18"),
    A_KEY(KEY_F19, "F19"), A_KEY(KEY_F20, "F20"), A_KEY(KEY_F21, "F21")
  }
};

// ENC_KEYMAP[layer][0 = clockwise, 1 = counter-clockwise]
const Action ENC_KEYMAP[LAYER_COUNT][2] = {
  {A_MEDIA(MEDIA_VOLUP, "Vol +"), A_MEDIA(MEDIA_VOLDOWN, "Vol -")},
  {A_MEDIA(MEDIA_VOLUP, "Vol +"), A_MEDIA(MEDIA_VOLDOWN, "Vol -")},
  {A_KEY(KEY_DOWN_ARROW, "Down"), A_KEY(KEY_UP_ARROW, "Up")},
  {A_KEY(KEY_F22, "F22"), A_KEY(KEY_F23, "F23")}
};

#if HAS_HID
// Not every core has consumer (media) keys in its Keyboard class: detect it at compile time.
template <typename T>
auto consumerPressImpl(T &kb, uint16_t c, int) -> decltype(kb.consumerPress(c), bool()) {
  kb.consumerPress(c);
  return true;
}
template <typename T>
bool consumerPressImpl(T &, uint16_t, ...) {
  return false;
}
template <typename T>
auto consumerReleaseImpl(T &kb, uint16_t, int) -> decltype(kb.consumerRelease(), bool()) {
  kb.consumerRelease();
  return true;
}
template <typename T>
auto consumerReleaseImpl(T &kb, uint16_t c, long) -> decltype(kb.consumerRelease(c), bool()) {
  kb.consumerRelease(c);
  return true;
}
template <typename T>
bool consumerReleaseImpl(T &, uint16_t, ...) {
  return false;
}
#endif

void mediaPress(uint16_t code) {
#if HAS_HID
  if (consumerPressImpl(Keyboard, code, 0)) {
    return;
  }
#endif
  if (pcOnline()) {  // fallback: the PC bridge presses the media key
    Serial.print("MEDIA|");
    Serial.print(code);
    Serial.print("|1\n");
  }
}

void mediaRelease(uint16_t code) {
#if HAS_HID
  if (consumerReleaseImpl(Keyboard, code, 0)) {
    return;
  }
#endif
  if (pcOnline()) {
    Serial.print("MEDIA|");
    Serial.print(code);
    Serial.print("|0\n");
  }
}

void executePress(const Action &a) {
  switch (a.type) {
    case ACT_KEY:
#if HAS_HID
      if (a.mods & PMOD_CTRL) Keyboard.press(KEY_LEFT_CTRL);
      if (a.mods & PMOD_SHIFT) Keyboard.press(KEY_LEFT_SHIFT);
      if (a.mods & PMOD_ALT) Keyboard.press(KEY_LEFT_ALT);
      if (a.mods & PMOD_GUI) Keyboard.press(KEY_LEFT_GUI);
      if (a.key) Keyboard.press((uint8_t)a.key);
#endif
      break;
    case ACT_MEDIA:
      mediaPress(a.key);
      break;
    case ACT_TEXT:
#if HAS_HID
      if (a.text) Keyboard.print(a.text);
#endif
      break;
    default:
      break;
  }
}

void executeRelease(const Action &a) {
  switch (a.type) {
    case ACT_KEY:
#if HAS_HID
      if (a.key) Keyboard.release((uint8_t)a.key);
      if (a.mods & PMOD_GUI) Keyboard.release(KEY_LEFT_GUI);
      if (a.mods & PMOD_ALT) Keyboard.release(KEY_LEFT_ALT);
      if (a.mods & PMOD_SHIFT) Keyboard.release(KEY_LEFT_SHIFT);
      if (a.mods & PMOD_CTRL) Keyboard.release(KEY_LEFT_CTRL);
#endif
      break;
    case ACT_MEDIA:
      mediaRelease(a.key);
      break;
    default:
      break;
  }
}

void showToast(const char *label) {
  if (label && label[0]) {
    toastLabel = label;
    toastUntil = millis() + 700;
  }
}

void padReleaseAll() {
  for (uint8_t k = 0; k < 9; ++k) {
    if (heldAction[k]) {
      executeRelease(*heldAction[k]);
      heldAction[k] = nullptr;
    }
  }
#if HAS_HID
  Keyboard.releaseAll();
#endif
  key8Pending = false;
}

void padKeyDown(uint8_t k) {
  if (!hidEnabled) {
    return;
  }
  const Action &a = KEYMAP[padLayer][k];
  if (a.type == ACT_NONE) {
    return;
  }
  if (heldAction[k]) {
    executeRelease(*heldAction[k]);
  }
  heldAction[k] = &a;
  executePress(a);
  showToast(a.label);
}

void padKeyUp(uint8_t k) {
  if (heldAction[k]) {
    executeRelease(*heldAction[k]);
    heldAction[k] = nullptr;
  }
}

void handlePad() {
  const uint16_t pr = padPress;
  const uint16_t rl = padRelease;
  padPress = 0;
  padRelease = 0;
  for (uint8_t k = 0; k < 9; ++k) {
    if (pr & (1u << k)) {
      if (k == 8) {
        key8Pending = true;  // may turn into a long press -> settings
      } else {
        padKeyDown(k);
      }
    }
    if (rl & (1u << k)) {
      if (k == 8) {
        if (key8Pending) {
          key8Pending = false;
          padKeyDown(8);
          delay(10);
          padKeyUp(8);
        }
      } else {
        padKeyUp(k);
      }
    }
  }
}

void padEncoder(int16_t steps) {
  if (!hidEnabled) {
    return;
  }
  int16_t n = abs(steps);
  if (n > 6) {
    n = 6;
  }
  const Action &a = ENC_KEYMAP[padLayer][steps > 0 ? 0 : 1];
  for (int16_t i = 0; i < n; ++i) {
    executePress(a);
    delay(8);
    executeRelease(a);
    delay(4);
  }
  showToast(a.label);
}

// ========================================================== calibration
void resyncKeys() {
  const uint32_t now = millis();
  memset(keyDown, 0, sizeof(keyDown));
  for (uint8_t k = 0; k < 9; ++k) {
    if (rawDown[k]) {
      keyDown[keyCell[k]] = true;
      keyDownSince[keyCell[k]] = now;
    }
  }
  keyEvents = 0;
  settingsKeyEvents = 0;
}

void startCalibration() {
  calPhase = 1;
  calStep = 0;
  calKeyUsed = 0;
  calCellUsed = 0;
  calWaitRelease = true;  // ignore a key that is still held (e.g. boot trigger)
  padReleaseAll();
  padPress = 0;
  padRelease = 0;
  calLastInput = millis();
  settingsMode = false;
  keyEvents = 0;
  settingsKeyEvents = 0;
  rawEvents = 0;
  fill_solid(leds, LED_COUNT, CRGB::Black);
}

void cancelCalibration() {
  calPhase = 0;
  menuVisibleUntil = 0;
  resetEffectState();
}

void finishCalibration() {
  memcpy(keyCell, calKeyCell, 9);
  memcpy(ledOfCell, calLedOfCell, 9);
  calPhase = 0;
  resyncKeys();
  resetEffectState();
  const uint32_t now = millis();
  calDoneMsg = "MAP SAVED";
  calDoneSub = "Keys + LEDs mapped";
  calDoneUntil = now + 2000;
  markDirty();
  settingsSaveAt = now;  // write to flash right away
}

void resetMaps() {
  defaultMaps();
  resyncKeys();
  resetEffectState();
  const uint32_t now = millis();
  calDoneMsg = "MAP RESET";
  calDoneSub = "Defaults restored";
  calDoneUntil = now + 2000;
  markDirty();
  settingsSaveAt = now;
}

void handleCalibration(uint32_t now) {
  if (!calPhase) {
    rawEvents = 0;
    return;
  }
  if (calWaitRelease) {
    rawEvents = 0;
    bool any = false;
    for (uint8_t k = 0; k < 9; ++k) {
      if (rawDown[k]) {
        any = true;
      }
    }
    if (!any) {
      calWaitRelease = false;
    }
    return;
  }
  if (now - calLastInput > 120000UL) {
    cancelCalibration();
    rawEvents = 0;
    return;
  }
  for (uint8_t k = 0; k < 9; ++k) {
    if (!(rawEvents & (1u << k))) {
      continue;
    }
    calLastInput = now;
    if (calPhase == 1) {
      if (calKeyUsed & (1u << k)) {
        continue;
      }
      calKeyUsed |= (1u << k);
      calKeyCell[k] = calStep++;
      if (calStep >= 9) {
        calPhase = 2;
        calStep = 0;
        break;
      }
    } else {
      const uint8_t cell = calKeyCell[k];
      if (calCellUsed & (1u << cell)) {
        continue;
      }
      calCellUsed |= (1u << cell);
      calLedOfCell[cell] = calStep++;
      if (calStep >= 9) {
        finishCalibration();
        break;
      }
    }
  }
  rawEvents = 0;
}

// ================================================================ serial
// Fonts only know ASCII: transliterate accents, quotes and dashes
const char LATIN1_MAP[] =
  "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTs"
  "aaaaaaaceeeeiiiidnooooo/ouuuuyty";

void copyField(char *destination, size_t destinationSize, const char *source) {
  size_t o = 0;
  if (source) {
    for (size_t i = 0; source[i] && o < destinationSize - 1; ++i) {
      const uint8_t c = (uint8_t)source[i];
      if (c < 0x80) {
        destination[o++] = c >= 32 ? (char)c : ' ';
      } else if (c == 0xC3 && (((uint8_t)source[i + 1]) & 0xC0) == 0x80) {
        destination[o++] = LATIN1_MAP[((uint8_t)source[++i]) - 0x80];
      } else if (c == 0xE2 && (uint8_t)source[i + 1] == 0x80 && source[i + 2]) {
        const uint8_t d = (uint8_t)source[i + 2];
        i += 2;
        if (d == 0x98 || d == 0x99) {
          destination[o++] = '\'';
        } else if (d == 0x9C || d == 0x9D) {
          destination[o++] = '"';
        } else if (d == 0x93 || d == 0x94) {
          destination[o++] = '-';
        } else {
          destination[o++] = '?';
        }
      } else {
        destination[o++] = '?';
        while (((uint8_t)source[i + 1] & 0xC0) == 0x80) {
          ++i;
        }
      }
    }
  }
  destination[o] = '\0';
}

void parseStatus(char *line) {
  const uint32_t now = millis();
  if (strncmp(line, "CAL|", 4) == 0) {
    if (atoi(line + 4)) {
      startCalibration();
    } else {
      resetMaps();
    }
    lastActivity = now;
    return;
  }
  if (strncmp(line, "DEMO|", 5) == 0) {
    demoMode = atoi(line + 5) != 0;
    if (demoMode) {
      copyField(songTitle, sizeof(songTitle), "Demo song");
      copyField(songArtist, sizeof(songArtist), "Encoder test");
      songElapsed = 0;
      songDuration = 180;
      songPlaying = true;
      lastStatusMillis = now;
      lastSongTick = now;
      scrollEpoch = now;
    }
    lastActivity = now;
    return;
  }

  // split on '|' keeping empty fields (strtok would swallow them)
  char *fields[8];
  uint8_t count = 0;
  fields[count++] = line;
  for (char *p = line; *p && count < 8; ++p) {
    if (*p == '|') {
      *p = '\0';
      fields[count++] = p + 1;
    }
  }
  if ((count != 6 && count != 7) || strcmp(fields[0], "STATUS") != 0) {
    return;
  }

  char title[sizeof(songTitle)];
  char artist[sizeof(songArtist)];
  copyField(title, sizeof(title), fields[1]);
  copyField(artist, sizeof(artist), fields[2]);
  if (strcmp(title, songTitle) != 0 || strcmp(artist, songArtist) != 0) {
    strcpy(songTitle, title);
    strcpy(songArtist, artist);
    scrollEpoch = now;
    lastActivity = now;
  }
  songElapsed = strtoul(fields[3], nullptr, 10);
  songDuration = strtoul(fields[4], nullptr, 10);
  songPlaying = atoi(fields[5]) != 0;
  if (count == 7 && fields[6][0]) {
    levelPC = (uint8_t)constrain(atoi(fields[6]), 0, 255);
    lastLevelMillis = now;
  }
  lastStatusMillis = now;
  lastSongTick = now;
}

void readSerial() {
  while (Serial.available()) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\n' || c == '\r') {
      if (serialLength > 0 && !serialOverflow) {
        serialLine[serialLength] = '\0';
        parseStatus(serialLine);
      }
      serialLength = 0;
      serialOverflow = false;
    } else if (serialLength < sizeof(serialLine) - 1) {
      serialLine[serialLength++] = c;
    } else {
      serialOverflow = true;  // drop the rest of this over-long line
    }
  }
}

void tickSong(uint32_t now) {
  if (songPlaying && songDuration &&
      (demoMode || (lastStatusMillis && now - lastStatusMillis < 2000)) &&
      now - lastSongTick >= 1000) {
    ++songElapsed;
    if (songElapsed >= songDuration) {
      songElapsed = demoMode ? 0 : songDuration;
    }
    lastSongTick = now;
  }
}

// ================================================================ input
void encoderISR() {
  static const int8_t table[16] = {
    0, -1, 1, 0, 1, 0, 0, -1,
    -1, 0, 0, 1, 0, 1, -1, 0
  };
  const uint8_t cur = (digitalRead(ENCODER_A) << 1) | digitalRead(ENCODER_B);
  encCount += table[(encPrev << 2) | cur];
  encPrev = cur;
}

void setEffect(uint8_t index, uint16_t menuMs) {
  settings.effect = index;
  resetEffectState();
  const uint32_t now = millis();
  menuVisibleUntil = now + menuMs;
  menuAnimStart = now;
  lastAutoChange = now;
  markDirty();
}

void handleEncoder(uint32_t now) {
  noInterrupts();
  const int16_t c = encCount;
  const int16_t steps = c / 4;
  encCount -= steps * 4;
  interrupts();
  if (steps != 0) {
    if (calPhase) {  // turning the encoder cancels the calibration
      cancelCalibration();
      return;
    }
    lastActivity = now;
    if (!settingsMode && !encMode) {  // normal use: the dial is a volume knob (see ENC_KEYMAP)
      padEncoder(steps);
      return;
    }
    int16_t e = ((int16_t)settings.effect + steps) % EFFECT_COUNT;
    if (e < 0) {
      e += EFFECT_COUNT;
    }
    lastActivity = now;
    menuDir = steps > 0 ? 1 : -1;
    setEffect(e, settingsMode ? 0 : 2500);
  }
}

void scanKeys(uint32_t now) {
  if (now - lastScan < 2) {
    return;
  }
  lastScan = now;
  for (uint8_t row = 0; row < 3; ++row) {
    for (uint8_t r = 0; r < 3; ++r) {
      pinMode(ROW_PINS[r], r == row ? OUTPUT : INPUT);
      if (r == row) {
        digitalWrite(ROW_PINS[r], HIGH);
      }
    }
    delayMicroseconds(30);
    for (uint8_t col = 0; col < 3; ++col) {
      const uint8_t k = row * 3 + col;  // matrix index
      const bool raw = digitalRead(COL_PINS[col]) == HIGH;
      if (raw != keyRaw[k]) {
        keyRaw[k] = raw;
        keyRawSince[k] = now;
      } else if (raw != rawDown[k] && now - keyRawSince[k] >= 8) {  // 8 ms debounce
        rawDown[k] = raw;
        const uint8_t cell = keyCell[k];
        keyDown[cell] = raw;
        if (raw) {
          keyDownSince[cell] = now;
          lastActivity = now;
          rawEvents |= (1u << k);
          if (calPhase) {
            // the calibration only looks at rawEvents
          } else if (settingsMode) {
            settingsKeyEvents |= (1u << cell);
          } else {
            keyEvents |= (1u << cell);
            padPress |= (1u << cell);
          }
        } else {
          if (!calPhase && !settingsMode) {
            padRelease |= (1u << cell);
          }
          if (cell == 8) {
            longPressHandled = false;
          }
        }
      }
    }
  }
  for (uint8_t row = 0; row < 3; ++row) {
    pinMode(ROW_PINS[row], INPUT);
  }
}

void applySettingKey(uint8_t k) {
  if (settingsPage == 1) {  // page 2/2: layer, dial, typing, effect
    switch (k) {
      case 0: padLayer = (padLayer + LAYER_COUNT - 1) % LAYER_COUNT; padReleaseAll(); break;
      case 1: padLayer = (padLayer + 1) % LAYER_COUNT; padReleaseAll(); break;
      case 2: encMode = encMode ? 0 : 1; break;
      case 3: setEffect((settings.effect + EFFECT_COUNT - 1) % EFFECT_COUNT, 0); break;
      case 4: setEffect((settings.effect + 1) % EFFECT_COUNT, 0); break;
      case 5:
        hidEnabled = hidEnabled ? 0 : 1;
        if (!hidEnabled) padReleaseAll();
        break;
      case 8:
        settingsMode = false;
        longPressHandled = true;  // key is still down: do not re-enter
        break;
      default: break;
    }
    markDirty();
    return;
  }
  switch (k) {
    case 0: if (settings.speed > 0) --settings.speed; break;
    case 1: if (settings.speed < SPEED_LEVELS - 1) ++settings.speed; break;
    case 2: settings.autoCycle = !settings.autoCycle; lastAutoChange = millis(); break;
    case 3: if (settings.bright > 0) --settings.bright; break;
    case 4: if (settings.bright < BRIGHT_COUNT - 1) ++settings.bright; break;
    case 5: settings.palette = (settings.palette + 1) % PALETTE_COUNT; break;
    case 6: settings.hue -= 8; break;
    case 7: settings.hue += 8; break;
    case 8:
      settingsPage = 1;  // next page
      break;
  }
  FastLED.setBrightness(BRIGHT_LEVELS[settings.bright]);
  markDirty();
}

void handleKeys(uint32_t now) {
  if (calPhase) {
    return;
  }
  if (!settingsMode) {
    if (keyDown[8] && !longPressHandled && now - keyDownSince[8] >= 700) {
      longPressHandled = true;
      settingsMode = true;
      settingsPage = 0;
      settingsUntil = now + 20000;
      keyEvents = 0;
      settingsKeyEvents = 0;
      lastRepeat = now;
      padPress = 0;
      padRelease = 0;
      padReleaseAll();  // nothing may stay pressed on the PC
    }
    return;
  }
  if (now > settingsUntil) {
    settingsMode = false;
    return;
  }
  for (uint8_t k = 0; k < 9; ++k) {
    if (settingsKeyEvents & (1u << k)) {
      applySettingKey(k);
      settingsUntil = now + 20000;
      lastRepeat = now;
    }
  }
  settingsKeyEvents = 0;
  if (settingsMode && now - lastRepeat >= 100) {
    static const uint8_t repeatKeys[] = {0, 1, 3, 4, 6, 7};
    for (uint8_t i = 0; i < sizeof(repeatKeys); ++i) {
      const uint8_t k = repeatKeys[i];
      if (settingsPage == 1 && k != 3 && k != 4) {
        continue;  // on the pad page only the effect keys repeat
      }
      if (keyDown[k] && now - keyDownSince[k] >= 450) {
        applySettingKey(k);
        settingsUntil = now + 20000;
        lastRepeat = now;
      }
    }
  }
}

void handleAutoCycle(uint32_t now) {
  if (!settings.autoCycle || settingsMode || calPhase || !EFFECTS[settings.effect].autoOk) {
    return;
  }
  if (now - lastAutoChange < 12000) {
    return;
  }
  for (uint8_t n = 1; n <= EFFECT_COUNT; ++n) {
    const uint8_t idx = (settings.effect + n) % EFFECT_COUNT;
    if (EFFECTS[idx].autoOk) {
      menuDir = 1;
      setEffect(idx, 1500);
      break;
    }
  }
  lastAutoChange = now;
}

// ============================================================ LED frame
void updateLevel(uint32_t now) {
  const bool online = pcOnline() || demoMode;
  uint8_t target = 0;
  if (online && songPlaying) {
    if (!demoMode && lastLevelMillis && now - lastLevelMillis < 700) {
      target = levelPC;
    } else {  // simulated 120 BPM kick + noise
      const uint8_t kick = qsub8(255, (now % 500) / 2);
      target = qadd8(scale8(kick, 170), inoise8(now / 7) / 3);
    }
  }
  if (target >= levelNow) {
    levelNow = target;
  } else {
    levelNow = qsub8(levelNow, 10);
  }
}

void renderLeds(uint32_t now) {
  uint32_t dt = now - lastLedMillis;
  lastLedMillis = now;
  if (dt > 100) {
    dt = 100;
  }
  fxFrac += dt * SPEED_PCT[settings.speed];
  fxDt = fxFrac / 100;
  fxFrac %= 100;
  fxTime += fxDt;
  if (calPhase) {
    if (calPhase == 1) {
      fill_solid(leds, LED_COUNT, hsvFixed(160, 255, 10 + sin8(now / 6) / 8));
    } else {
      fill_solid(leds, LED_COUNT, CRGB::Black);
      leds[calStep] = CRGB(255, 255, 255);  // raw chain index, no mapping
    }
    keyEvents = 0;
    FastLED.show();
    return;
  }
  updateLevel(now);
  EFFECTS[settings.effect].run();
  keyEvents = 0;
  FastLED.show();
}

// ================================================================ OLED
void printTime(uint32_t seconds, char *buffer, size_t bufferSize) {
  snprintf(buffer, bufferSize, "%lu:%02lu",
           static_cast<unsigned long>(seconds / 60),
           static_cast<unsigned long>(seconds % 60));
}

// 3x3 live preview of the LEDs (dithered grey levels), 32x32 px
void drawPreview(int16_t x0, int16_t y0) {
  static const uint8_t bayer[4] = {0, 2, 3, 1};
  for (uint8_t y = 0; y < 3; ++y) {
    for (uint8_t x = 0; x < 3; ++x) {
      const CRGB c = leds[XY(x, y)];
      const uint16_t lum = (c.r * 3 + c.g * 6 + c.b) / 10;
      const uint8_t level = (lum + 32) / 64;  // 0..4
      const int16_t cx = x0 + x * 11;
      const int16_t cy = y0 + y * 11;
      display.drawRoundRect(cx, cy, 10, 10, 2, SSD1306_WHITE);
      for (uint8_t j = 0; j < 8; ++j)
        for (uint8_t i = 0; i < 8; ++i)
          if (level > bayer[(j & 1) * 2 + (i & 1)]) display.drawPixel(cx + 1 + i, cy + 1 + j, SSD1306_WHITE);
    }
  }
}

// scrolling text; clipped to TEXT_AREA_W by blanking what lies to its right
void drawMarquee(const char *text, int16_t y, uint32_t now) {
  const int16_t textW = strlen(text) * 6;
  display.setTextSize(1);
  if (textW <= TEXT_AREA_W) {
    display.setCursor(textSlide, y);
    display.print(text);
    display.fillRect(TEXT_AREA_W, y, SCREEN_WIDTH - TEXT_AREA_W, 8, SSD1306_BLACK);
    return;
  }
  const int16_t gap = 28;
  const uint16_t pauseMs = 1500;
  const uint16_t msPerPx = 32;
  const uint32_t cycle = pauseMs + (uint32_t)(textW + gap) * msPerPx;
  const uint32_t t = (now - scrollEpoch) % cycle;
  const int16_t off = t < pauseMs ? 0 : (t - pauseMs) / msPerPx;
  display.setCursor(-off + textSlide, y);
  display.print(text);
  display.setCursor(-off + textW + gap + textSlide, y);
  display.print(text);
  display.fillRect(TEXT_AREA_W, y, SCREEN_WIDTH - TEXT_AREA_W, 8, SSD1306_BLACK);
}

void drawEqualizer(uint32_t now, bool active) {
  for (uint8_t i = 0; i < 5; ++i) {
    uint8_t target = 0;
    if (active) {
      const uint8_t n = inoise8(i * 70 + 10, now / 6);
      target = ((uint16_t)scale8(levelNow, qadd8(100, n >> 1)) * 16) / 255;
    }
    if (target >= eqH[i]) {
      eqH[i] = target;
    } else {
      eqH[i] = (eqH[i] > target + 1) ? eqH[i] - 2 : target;
    }
    display.fillRect(108 + i * 4, 16 - eqH[i], 3, eqH[i] + 1, SSD1306_WHITE);
  }
}

void drawProgress(uint32_t now) {
  const int16_t y = 21;
  if (songDuration) {
    const uint32_t elapsed = songElapsed > songDuration ? songDuration : songElapsed;
    const int16_t w = (elapsed * 126UL) / songDuration;
    display.fillRect(0, y - 1, w, 3, SSD1306_WHITE);
    for (int16_t x = w; x < SCREEN_WIDTH; x += 2) display.drawPixel(x, y, SSD1306_WHITE);
    display.fillCircle(constrain(w + 1, 2, 125), y, 2, SSD1306_WHITE);
  } else {  // unknown duration: indeterminate bar
    for (int16_t x = 0; x < SCREEN_WIDTH; x += 2) display.drawPixel(x, y, SSD1306_WHITE);
    const int16_t bx = (int16_t)((now / 12) % 160) - 20;
    display.fillRect(bx, y - 1, 20, 3, SSD1306_WHITE);
  }
}

void drawOffline(uint32_t now) {
  display.setTextSize(2);
  display.setCursor(0, 0);
  display.print("HexPad");
  display.setTextSize(1);
  display.setCursor(0, 18);
  display.print("Waiting PC");
  for (uint8_t i = 0; i < (now / 350) % 4; ++i) display.print('.');
  for (int16_t x = 0; x < 90; x += 3) display.drawPixel(x, 29, SSD1306_WHITE);
  const int16_t bx = (tri8(1400) * 72) / 255;
  display.fillRect(bx, 28, 18, 3, SSD1306_WHITE);
  drawPreview(96, 0);
}

void drawHexagon(int16_t cx, int16_t cy, int16_t r, uint8_t angle) {
  int16_t px = 0, py = 0, fx = 0, fy = 0;
  for (uint8_t i = 0; i < 6; ++i) {
    const uint8_t a = angle + (i * 256) / 6;
    const int16_t x = cx + ((int32_t)((int16_t)cos8(a) - 128) * r) / 127;
    const int16_t y = cy + ((int32_t)((int16_t)sin8(a) - 128) * r) / 127;
    if (i == 0) {
      fx = x;
      fy = y;
    } else {
      display.drawLine(px, py, x, y, SSD1306_WHITE);
    }
    px = x;
    py = y;
  }
  display.drawLine(px, py, fx, fy, SSD1306_WHITE);
}

Star stars[26];
bool starsInit = false;

void resetStar(Star &s, bool first) {
  s.angle = random8();
  s.r = first ? random16(16, 1400) : random16(16, 100);
}

void drawStarfield() {
  if (!starsInit) {
    for (uint8_t i = 0; i < 26; ++i) resetStar(stars[i], true);
    starsInit = true;
  }
  for (uint8_t i = 0; i < 26; ++i) {
    Star &s = stars[i];
    s.r += (s.r >> 3) + 6;
    if (s.r > 6000) {
      resetStar(s, false);
      continue;
    }
    const int32_t r = s.r >> 4;
    const int16_t x = 64 + ((int32_t)((int16_t)cos8(s.angle) - 128) * r) / 128;
    const int16_t y = 16 + ((int32_t)((int16_t)sin8(s.angle) - 128) * r) / 300;
    if (x < 0 || x > 127 || y < 0 || y > 31) {
      resetStar(s, false);
      continue;
    }
    display.drawPixel(x, y, SSD1306_WHITE);
    if (r > 45) display.drawPixel(x + 1, y, SSD1306_WHITE);
    if (r > 80) display.drawPixel(x, y + 1, SSD1306_WHITE);
  }
}

void drawHexScreensaver(uint32_t now) {
  const uint8_t a = now / 14;
  drawHexagon(64, 16, 15, a);
  drawHexagon(64, 16, 9, 255 - a);
  drawHexagon(64, 16, 3, a * 2);
  drawHexagon(24, 16, 8, a / 2);
  drawHexagon(104, 16, 8, 255 - a / 2);
}

void drawBounceLogo() {
  static int16_t x = 10, y = 4, vx = 2, vy = 1;
  x += vx;
  y += vy;
  if (x <= 0 || x >= SCREEN_WIDTH - 72) {
    vx = -vx;
    x += vx;
  }
  if (y <= 0 || y >= SCREEN_HEIGHT - 16) {
    vy = -vy;
    y += vy;
  }
  display.setTextSize(2);
  display.setCursor(x, y);
  display.print("HexPad");
  display.setTextSize(1);
}

// idle animations, they rotate every 12 s
void drawScreensaver(uint32_t now) {
  const uint32_t t = now - lastActivity - SCREENSAVER_MS;
  switch ((t / 12000) % 3) {
    case 0: drawHexScreensaver(now); break;
    case 1: drawStarfield(); break;
    default: drawBounceLogo(); break;
  }
}

void drawMain(uint32_t now) {
  const bool online = pcOnline() || demoMode;
  if (!(online && songPlaying) && now - lastActivity > SCREENSAVER_MS) {
    drawScreensaver(now);
    return;
  }
  if (!online) {
    drawOffline(now);
    return;
  }

  // new song: the text slides in from the right
  const uint32_t songAge = now - scrollEpoch;
  textSlide = 0;
  if (songAge < 300) {
    const int32_t d = 300 - songAge;
    textSlide = (d * d) / 2250;
  }
  display.setTextSize(1);
  drawMarquee(songTitle[0] ? songTitle : "No track", 0, now);
  drawMarquee(songArtist, 9, now);
  drawEqualizer(now, songPlaying);
  drawProgress(now);

  // play / pause icon
  if (songPlaying) {
    display.fillTriangle(0, 24, 0, 30, 5, 27, SSD1306_WHITE);
  } else {
    display.fillRect(0, 24, 2, 7, SSD1306_WHITE);
    display.fillRect(4, 24, 2, 7, SSD1306_WHITE);
  }

  char elapsedText[12];
  char durationText[12];
  char timeText[26];
  printTime(songElapsed, elapsedText, sizeof(elapsedText));
  if (songDuration) {
    printTime(songDuration, durationText, sizeof(durationText));
    snprintf(timeText, sizeof(timeText), "%s/%s", elapsedText, durationText);
  } else {
    snprintf(timeText, sizeof(timeText), "%s", elapsedText);
  }
  display.setCursor(10, 24);
  display.print(timeText);

  // effect name, right aligned, truncated to the room left
  const char *name = EFFECTS[settings.effect].name;
  const int16_t room = (SCREEN_WIDTH - 4 - (10 + (int16_t)strlen(timeText) * 6)) / 6;
  if (room >= 3) {
    int16_t n = strlen(name);
    if (n > room) {
      n = room;
    }
    display.setCursor(SCREEN_WIDTH - n * 6, 24);
    for (int16_t i = 0; i < n; ++i) display.print(name[i]);
  }
}

void drawEffectMenu(uint32_t now) {
  int16_t slide = 0;  // the name slides in when the effect changes
  const uint32_t age = now - menuAnimStart;
  if (age < 180) {
    const int32_t d = 180 - age;
    slide = (menuDir * d * d) / 900;
  }
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("EFFECT ");
  display.print(settings.effect + 1);
  display.print("/");
  display.print(EFFECT_COUNT);

  const char *name = EFFECTS[settings.effect].name;
  if (strlen(name) * 12 <= 92) {
    display.setTextSize(2);
    display.setCursor(slide, 10);
  } else {
    display.setTextSize(1);
    display.setCursor(slide, 14);
  }
  display.print(name);
  display.setTextSize(1);

  // position slider
  display.drawRoundRect(0, 27, 91, 5, 2, SSD1306_WHITE);
  const int16_t mx = 1 + ((int32_t)settings.effect * 83) / (EFFECT_COUNT - 1);
  display.fillRect(mx, 28, 6, 3, SSD1306_WHITE);

  display.fillRect(92, 0, 36, 32, SSD1306_BLACK);  // clear any sliding text under the preview
  drawPreview(96, 0);
}

void drawSettingsBar(int16_t y, uint8_t value, uint8_t maxValue) {
  display.drawRect(34, y + 1, 66, 6, SSD1306_WHITE);
  display.fillRect(36, y + 3, ((int32_t)value * 62) / maxValue, 2, SSD1306_WHITE);
}

void drawSettingsValue(int16_t y, const char *text) {
  display.setCursor(SCREEN_WIDTH - strlen(text) * 6, y);
  display.print(text);
}

void drawSettingsLed(uint32_t now) {
  (void)now;
  char buf[12];
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.print("Speed");
  drawSettingsBar(0, settings.speed + 1, SPEED_LEVELS);
  snprintf(buf, sizeof(buf), "%u%%", SPEED_PCT[settings.speed]);
  drawSettingsValue(0, buf);

  display.setCursor(0, 8);
  display.print("Light");
  drawSettingsBar(8, settings.bright + 1, BRIGHT_COUNT);
  snprintf(buf, sizeof(buf), "%u", settings.bright + 1);
  drawSettingsValue(8, buf);

  display.setCursor(0, 16);
  display.print("Hue");
  display.drawRect(34, 17, 66, 6, SSD1306_WHITE);
  display.fillRect(36 + ((int32_t)settings.hue * 56) / 255, 18, 4, 4, SSD1306_WHITE);
  snprintf(buf, sizeof(buf), "%u", settings.hue);
  drawSettingsValue(16, buf);

  display.setCursor(0, 24);
  display.print("Pal ");
  display.print(PALETTE_NAMES[settings.palette]);
  if (settings.autoCycle) {
    display.fillRoundRect(96, 23, 32, 9, 2, SSD1306_WHITE);
    display.setTextColor(SSD1306_BLACK);
  } else {
    display.drawRoundRect(96, 23, 32, 9, 2, SSD1306_WHITE);
  }
  display.setCursor(100, 24);
  display.print("AUTO");
  display.setTextColor(SSD1306_WHITE);
}

void drawSettingsPad(uint32_t now) {
  (void)now;
  char buf[40];
  display.setTextSize(1);
  snprintf(buf, sizeof(buf), "Layer %u/%u %s", padLayer + 1, LAYER_COUNT, LAYER_NAMES[padLayer]);
  display.setCursor(0, 0);
  display.print(buf);
  display.setCursor(0, 8);
  display.print("Dial: ");
  display.print(encMode ? "Effects" : "Volume");
  display.setCursor(0, 16);
#if HAS_HID
  display.print("Typing: ");
  display.print(hidEnabled ? "ON" : "OFF");
#else
  display.print("No USB HID core!");
#endif
  snprintf(buf, sizeof(buf), "FX %u/%u %s", settings.effect + 1, EFFECT_COUNT, EFFECTS[settings.effect].name);
  buf[21] = '\0';
  display.setCursor(0, 24);
  display.print(buf);
}

void drawSettings(uint32_t now) {
  if (settingsPage == 1) {
    drawSettingsPad(now);
  } else {
    drawSettingsLed(now);
  }
}

void drawToast() {
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("L");
  display.print(padLayer + 1);
  display.print(" ");
  display.print(LAYER_NAMES[padLayer]);
  const size_t n = strlen(toastLabel);
  const bool big = n <= 10;
  display.setTextSize(big ? 2 : 1);
  display.setCursor((SCREEN_WIDTH - (int16_t)n * (big ? 12 : 6)) / 2, big ? 13 : 18);
  display.print(toastLabel);
  display.setTextSize(1);
}

void drawCalibration(uint32_t now) {
  (void)now;
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print(calPhase == 1 ? "CALIBRATION 1/2" : "CALIBRATION 2/2");
  display.setCursor(0, 9);
  if (calWaitRelease) {
    display.print("Release all");
    display.setCursor(0, 17);
    display.print("keys");
  } else if (calPhase == 1) {
    display.print("Press keys in");
    display.setCursor(0, 17);
    display.print("reading order");
  } else {
    display.print("Press the key");
    display.setCursor(0, 17);
    display.print("under lit LED");
  }
  display.setCursor(0, 25);
  display.print("Step ");
  display.print(calStep + 1 > 9 ? 9 : calStep + 1);
  display.print("/9");

  // progress grid in reading order
  for (uint8_t c = 0; c < 9; ++c) {
    const int16_t x = 96 + (c % 3) * 11;
    const int16_t y = (c / 3) * 11;
    const bool done = (calPhase == 1) ? (c < calStep) : ((calCellUsed >> c) & 1);
    if (done) {
      display.fillRoundRect(x, y, 10, 10, 2, SSD1306_WHITE);
    } else {
      display.drawRoundRect(x, y, 10, 10, 2, SSD1306_WHITE);
    }
  }
}

void drawCalibrationDone() {
  display.setTextSize(2);
  display.setCursor(10, 2);
  display.print(calDoneMsg);
  display.setTextSize(1);
  display.setCursor((SCREEN_WIDTH - strlen(calDoneSub) * 6) / 2, 22);
  display.print(calDoneSub);
}

void drawDisplay(uint32_t now) {
  const bool online = pcOnline() || demoMode;
  const bool idle = (now - lastActivity > 60000UL) && !(online && songPlaying);
  static bool dimmed = false;
  if (idle != dimmed) {
    dimmed = idle;
    display.dim(dimmed);
  }

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  if (calPhase) {
    drawCalibration(now);
  } else if (now < calDoneUntil) {
    drawCalibrationDone();
  } else if (settingsMode) {
    drawSettings(now);
  } else if (now < toastUntil) {
    drawToast();
  } else if (now < menuVisibleUntil) {
    drawEffectMenu(now);
  } else {
    drawMain(now);
  }
  display.display();
}

void showSplash() {
  char buf[24];
  snprintf(buf, sizeof(buf), "%u LED EFFECTS", EFFECT_COUNT);
  for (uint8_t f = 0; f < 40; ++f) {
    fxTime += 35;
    fxRainbowWave();
    FastLED.show();
    if (displayOk) {
      display.clearDisplay();
      display.setTextColor(SSD1306_WHITE);
      display.setTextSize(2);
      display.setCursor(28, 2);  // "HexPad" = 6 chars x 12 px = 72 px, centred
      display.print("HexPad");
      const int16_t w = (f * 72) / 39;
      display.drawFastHLine(28 + (72 - w) / 2, 21, w, SSD1306_WHITE);
      drawHexagon(14, 16, 9, f * 6);
      drawHexagon(114, 16, 9, 255 - f * 6);
      if (f >= 16) {
        display.setTextSize(1);
        display.setCursor((SCREEN_WIDTH - strlen(buf) * 6) / 2, 24);
        display.print(buf);
      }
      display.display();
    }
    delay(15);
  }
}

// true if any key is pressed right now (used for the boot-time calibration trigger)
bool anyKeyHeldRaw() {
  bool any = false;
  for (uint8_t row = 0; row < 3; ++row) {
    for (uint8_t r = 0; r < 3; ++r) {
      pinMode(ROW_PINS[r], r == row ? OUTPUT : INPUT);
      if (r == row) {
        digitalWrite(ROW_PINS[r], HIGH);
      }
    }
    delayMicroseconds(30);
    for (uint8_t col = 0; col < 3; ++col) {
      if (digitalRead(COL_PINS[col]) == HIGH) {
        any = true;
      }
    }
  }
  for (uint8_t row = 0; row < 3; ++row) {
    pinMode(ROW_PINS[row], INPUT);
  }
  return any;
}

// ============================================================ setup/loop
void setup() {
  Serial.begin(115200);
#if HAS_HID
#if KEYBOARD_LAYOUT_IT
  Keyboard.begin(KeyboardLayout_it_IT);
#else
  Keyboard.begin();
#endif
#endif
  for (uint8_t col = 0; col < 3; ++col) {
    pinMode(COL_PINS[col], INPUT_PULLDOWN);
  }
  pinMode(ENCODER_A, INPUT_PULLUP);
  pinMode(ENCODER_B, INPUT_PULLUP);
  encPrev = (digitalRead(ENCODER_A) << 1) | digitalRead(ENCODER_B);
  attachInterrupt(digitalPinToInterrupt(ENCODER_A), encoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(ENCODER_B), encoderISR, CHANGE);

  random16_set_seed((uint16_t)micros());
  initPalettes();
  defaultMaps();
  loadSettings();

  FastLED.addLeds<SK6812, LED_PIN, GRB>(leds, LED_COUNT);
  FastLED.setMaxPowerInVoltsAndMilliamps(5, LED_MAX_MILLIAMPS);
  FastLED.setBrightness(BRIGHT_LEVELS[settings.bright]);
  FastLED.clear(true);

  displayOk = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS);
  if (displayOk) {
    display.setRotation(2);
    display.setTextWrap(false);
  }
  showSplash();

  resetEffectState();
  const uint32_t now = millis();
  lastActivity = now;
  lastAutoChange = now;
  lastLedMillis = now;
  if (anyKeyHeldRaw()) {  // key held while plugging in -> calibration
    startCalibration();
  }
}

void loop() {
  readSerial();
  const uint32_t now = millis();
  handleEncoder(now);
  scanKeys(now);
  handleCalibration(now);
  handleKeys(now);
  handlePad();
  tickSong(now);
  handleAutoCycle(now);

  if (now - lastLedMillis >= LED_FRAME_MS) {
    renderLeds(now);
  }
  if (displayOk && now - lastDisplayMillis >= DISPLAY_FRAME_MS) {
    drawDisplay(now);
    lastDisplayMillis = millis();
  }
  if (settingsDirty && now >= settingsSaveAt) {
    saveSettings();
  }
}
