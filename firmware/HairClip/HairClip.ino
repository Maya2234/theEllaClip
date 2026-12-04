/*
  ============================================================
   Digital Hair Clip — firmware v1
  ============================================================
   What it does
   - Shows one line of text, scrolling at any speed above 0
   - Your phone changes the text, color, speed, brightness over
     Bluetooth (no Wi-Fi needed)
   - Remembers up to 5 messages, even after power-off
   - BOOT button: tap = next message, hold 1.5 s = sleep / off

   How to talk to it (for testing: nRF Connect or LightBlue)
   - Connect to "HairClip-XXXX"
   - Open the "Nordic UART" service, write UTF-8 text to the
     RX characteristic (…0002). Replies come back on TX (…0003).
   - Plain text  -> becomes the message in the current slot
   - Commands start with "/":
       /color FF66CC    text color (hex)
       /bg 000000       background color (hex)
       /speed 3         scroll speed 0-10 (0 = don't scroll)
       /size 5          text size 1-8
       /bright 60       backlight 5-100 (%)
       /slot 2          switch to slot 0-4 (next text goes there)
       /clear           empty the current slot
       /flip            rotate the screen 180°
       /status          report slot, battery, settings
       /list            send back all 5 saved messages ("m0=..." to "m4=...")
       /screen off      screen dark, Bluetooth stays on (app can turn it back on)
       /screen on       screen back on
       /sleep           same as holding the button (deep sleep; wake with BOOT)

   Board settings in Arduino IDE (Tools menu)
   - Board: "ESP32S3 Dev Module"
   - USB CDC On Boot: Enabled
   - Flash Size: 16MB
   - Partition Scheme: "16M Flash (3MB APP/9.9MB FATFS)"
   - PSRAM: "OPI PSRAM"
   Libraries (Library Manager):
   - "GFX Library for Arduino" by moononournation
   - "NimBLE-Arduino" by h2zero (version 2.x)
  ============================================================
*/

// ============ 1. PICK YOUR BOARD (uncomment one) ============
#define BOARD_147B        // Waveshare ESP32-S3-LCD-1.47B (long bar)
// #define BOARD_169      // Waveshare ESP32-S3-Touch-LCD-1.69 (squarish)
// ============================================================

#include <Arduino_GFX_Library.h>
#include <Preferences.h>
#include <NimBLEDevice.h>   // library: "NimBLE-Arduino" by h2zero (v2.x)
#include "esp_sleep.h"

// ---------- Board-specific pins ----------
#if defined(BOARD_147B)
  #define PIN_LCD_DC     41
  #define PIN_LCD_CS     42
  #define PIN_LCD_SCK    40
  #define PIN_LCD_MOSI   45
  #define PIN_LCD_RST    39
  #define PIN_LCD_BL     46
  #define LCD_W          172   // panel's native (portrait) size
  #define LCD_H          320
  #define LCD_COL_OFF    34    // this panel sits 34 px into the driver's memory
  #define LCD_ROW_OFF    0
  #define PIN_BAT_ADC    -1    // not confirmed for this board yet
  #define PIN_POWER_HOLD -1    // no power latch on this board
#elif defined(BOARD_169)
  #define PIN_LCD_DC     4
  #define PIN_LCD_CS     5
  #define PIN_LCD_SCK    6
  #define PIN_LCD_MOSI   7
  #define PIN_LCD_RST    8
  #define PIN_LCD_BL     15
  #define LCD_W          240
  #define LCD_H          280
  #define LCD_COL_OFF    0
  #define LCD_ROW_OFF    20
  #define PIN_BAT_ADC    1     // battery voltage = reading x 3
  #define PIN_POWER_HOLD 41    // SYS_EN: must stay HIGH or battery power cuts out
#else
  #error "Pick a board at the top of the file"
#endif

#define PIN_BUTTON 0           // BOOT button, LOW when pressed

// Landscape: screen is wider than tall
#define SCREEN_W LCD_H
#define SCREEN_H LCD_W

#define NUM_SLOTS   5
#define MAX_TEXT    200
#define SCROLL_GAP  40         // pixels of space between repeats when scrolling
#define FRAME_MS    20         // ~50 frames per second max

// Nordic UART Service UUIDs — testing apps recognize these automatically
#define UUID_SERVICE "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define UUID_RX      "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  // phone -> clip
#define UUID_TX      "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  // clip -> phone

// ---------- Display objects ----------
// bus = the SPI wires, panel = the screen chip, canvas = an off-screen
// image we draw into, then push all at once (no flicker).
Arduino_DataBus *bus = new Arduino_ESP32SPI(PIN_LCD_DC, PIN_LCD_CS, PIN_LCD_SCK, PIN_LCD_MOSI, GFX_NOT_DEFINED);
Arduino_ST7789  *panel = new Arduino_ST7789(bus, PIN_LCD_RST, 1 /*landscape*/, true /*IPS*/,
                                            LCD_W, LCD_H,
                                            LCD_COL_OFF, LCD_ROW_OFF, LCD_COL_OFF, LCD_ROW_OFF);
Arduino_Canvas  *canvas = new Arduino_Canvas(SCREEN_W, SCREEN_H, panel);

// ---------- Settings (saved in flash) ----------
Preferences prefs;
String   messages[NUM_SLOTS];
uint8_t  currentSlot = 0;
uint16_t textColor   = 0xFFFF;   // white
uint16_t bgColor     = 0x0000;   // black
uint8_t  scrollSpeed = 3;
uint8_t  textSize    = 5;
uint8_t  brightness  = 60;
bool     flipped     = false;
bool     screenOn    = true;     // /screen off turns this false (not saved: boots with screen on)

// ---------- Runtime state ----------
int16_t  scrollX = 0;
uint16_t textW = 0, textH = 0;
bool     needsRedraw = true;
uint32_t lastFrame = 0;

NimBLECharacteristic *txChar = nullptr;
volatile bool deviceConnected = false;
String bleName;

// Bluetooth writes arrive on a different task, so they go into a
// queue and get handled in loop() where it's safe to draw.
struct Cmd { char text[MAX_TEXT + 40]; };
QueueHandle_t cmdQueue;

// ============================================================
// Helpers
// ============================================================
uint16_t hexTo565(const String &hex) {
  String h = hex;
  h.replace("#", "");
  long v = strtol(h.c_str(), nullptr, 16);
  uint8_t r = (v >> 16) & 0xFF, g = (v >> 8) & 0xFF, b = v & 0xFF;
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

void setBacklight(uint8_t percent) {
  ledcWrite(PIN_LCD_BL, map(percent, 0, 100, 0, 255));
}

int batteryPercent() {
#if PIN_BAT_ADC >= 0
  int mv = (int)analogReadMilliVolts(PIN_BAT_ADC) * 3;
  int pct = (mv - 3300) * 100 / (4200 - 3300);   // 3.3V = empty, 4.2V = full
  return constrain(pct, 0, 100);
#else
  return -1;  // unknown on this board
#endif
}

void reply(const String &s) {
  Serial.println(s);
  if (deviceConnected && txChar) {
    txChar->setValue((uint8_t *)s.c_str(), s.length());
    txChar->notify();
  }
}

// 565 color back to "RRGGBB" (approximate — 565 drops the lowest bits)
String hexFrom565(uint16_t c) {
  char buf[7];
  snprintf(buf, sizeof(buf), "%02X%02X%02X",
           ((c >> 11) & 0x1F) << 3, ((c >> 5) & 0x3F) << 2, (c & 0x1F) << 3);
  return String(buf);
}

String statusString() {
  String s = "slot=" + String(currentSlot) + " speed=" + String(scrollSpeed) +
             " size=" + String(textSize) + " bright=" + String(brightness) +
             " fg=" + hexFrom565(textColor) + " bg=" + hexFrom565(bgColor) +
             " screen=" + String(screenOn ? "on" : "off");
  int b = batteryPercent();
  s += (b >= 0) ? " batt=" + String(b) + "%" : " batt=?";
  return s;
}

// ============================================================
// Saving / loading
// ============================================================
void saveSettings() {
  prefs.putUChar("slot", currentSlot);
  prefs.putUShort("fg", textColor);
  prefs.putUShort("bg", bgColor);
  prefs.putUChar("speed", scrollSpeed);
  prefs.putUChar("size", textSize);
  prefs.putUChar("bright", brightness);
  prefs.putBool("flip", flipped);
}

void saveMessage(uint8_t slot) {
  prefs.putString(("m" + String(slot)).c_str(), messages[slot]);
}

void loadAll() {
  for (int i = 0; i < NUM_SLOTS; i++) {
    messages[i] = prefs.getString(("m" + String(i)).c_str(), "");
  }
  if (messages[0].length() == 0) messages[0] = "hi :)";
  currentSlot = prefs.getUChar("slot", 0) % NUM_SLOTS;
  textColor   = prefs.getUShort("fg", 0xFFFF);
  bgColor     = prefs.getUShort("bg", 0x0000);
  scrollSpeed = prefs.getUChar("speed", 3);
  textSize    = prefs.getUChar("size", 5);
  brightness  = prefs.getUChar("bright", 60);
  flipped     = prefs.getBool("flip", false);
}

// ============================================================
// Drawing
// ============================================================
void measureText() {
  int16_t x1, y1;
  canvas->setTextSize(textSize);
  canvas->getTextBounds(messages[currentSlot], 0, 0, &x1, &y1, &textW, &textH);
  scrollX = SCREEN_W;           // start scrolling in from the right edge
  needsRedraw = true;
}

void showCentered(const String &s, uint8_t size, uint16_t color) {
  int16_t x1, y1; uint16_t w, h;
  canvas->fillScreen(bgColor);
  canvas->setTextSize(size);
  canvas->setTextColor(color);
  canvas->getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
  canvas->setCursor((SCREEN_W - (int)w) / 2, (SCREEN_H - (int)h) / 2);
  canvas->print(s);
  canvas->flush();
}

bool isScrolling() {
  return scrollSpeed > 0 && textW > 0;
}

int scrollPeriod() {
  return max((int)textW + SCROLL_GAP, (int)SCREEN_W);
}

void drawFrame() {
  const String &msg = messages[currentSlot];
  canvas->fillScreen(bgColor);
  canvas->setTextColor(textColor);
  canvas->setTextSize(textSize);
  int16_t y = (SCREEN_H - (int)textH) / 2;

  if (!isScrolling()) {
    // Speed 0: hold still. Centered if it fits, otherwise pinned to the left.
    bool fits = textW <= SCREEN_W;
    int16_t x = fits ? (SCREEN_W - (int)textW) / 2 : 4;
    canvas->setCursor(x, y);
    canvas->print(msg);
  } else {
    // Any speed > 0 scrolls, short messages included. One loop is the text
    // plus a gap, but never shorter than the screen, so a short word slides
    // all the way off the left before coming back in from the right.
    int period = scrollPeriod();
    for (int x = scrollX; x < SCREEN_W; x += period) {
      canvas->setCursor(x, y);
      canvas->print(msg);
    }
    scrollX -= scrollSpeed;
    if (scrollX <= -period) scrollX += period;
  }
  canvas->flush();
}

// ============================================================
// Actions
// ============================================================
void goToSlot(uint8_t slot) {
  currentSlot = slot % NUM_SLOTS;
  saveSettings();
  measureText();
}

void nextMessage() {
  // Skip empty slots
  for (int i = 1; i <= NUM_SLOTS; i++) {
    uint8_t s = (currentSlot + i) % NUM_SLOTS;
    if (messages[s].length() > 0) {
      goToSlot(s);
      reply("slot=" + String(currentSlot));   // tell the app, so its asterisk follows the button
      return;
    }
  }
}

void goToSleep() {
  showCentered("bye", 4, textColor);
  // Wait for the button to be released, or it would wake right back up
  while (digitalRead(PIN_BUTTON) == LOW) delay(10);
  delay(300);
  setBacklight(0);
  panel->displayOff();
#if PIN_POWER_HOLD >= 0
  // On battery, this cuts power completely. Press PWR to turn back on.
  digitalWrite(PIN_POWER_HOLD, LOW);
  delay(500);
  // Still running? Then USB is plugged in, so fall through to deep sleep.
#endif
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BUTTON, 0);  // wake on BOOT press
  esp_deep_sleep_start();
}

// Screen off = the closest to "off" that still lets the app wake it:
// backlight and panel off, no drawing, and the CPU slowed to 80 MHz
// (the lowest that Bluetooth still works at) to save battery.
void setScreen(bool on) {
  if (on == screenOn) return;
  screenOn = on;
  if (on) {
    setCpuFrequencyMhz(240);
    panel->displayOn();
    setBacklight(brightness);
    needsRedraw = true;
  } else {
    setBacklight(0);
    panel->displayOff();
    setCpuFrequencyMhz(80);
  }
}

void handleCommand(String cmd) {
  cmd.trim();
  if (cmd.length() == 0) return;

  // Plain text = new message
  if (cmd[0] != '/') {
    messages[currentSlot] = cmd.substring(0, MAX_TEXT);
    saveMessage(currentSlot);
    measureText();
    reply("ok text slot=" + String(currentSlot));
    return;
  }

  int sp = cmd.indexOf(' ');
  String name = (sp < 0) ? cmd.substring(1) : cmd.substring(1, sp);
  String arg  = (sp < 0) ? "" : cmd.substring(sp + 1);
  name.toLowerCase();
  arg.trim();

  if (name == "color") {
    textColor = hexTo565(arg); needsRedraw = true;
  } else if (name == "bg") {
    bgColor = hexTo565(arg); needsRedraw = true;
  } else if (name == "speed") {
    scrollSpeed = constrain(arg.toInt(), 0, 10); measureText();
  } else if (name == "size") {
    textSize = constrain(arg.toInt(), 1, 8); measureText();
  } else if (name == "bright") {
    brightness = constrain(arg.toInt(), 5, 100);
    if (screenOn) setBacklight(brightness);   // screen off: remember it for later
  } else if (name == "slot") {
    goToSlot(constrain(arg.toInt(), 0, NUM_SLOTS - 1));
  } else if (name == "clear") {
    messages[currentSlot] = ""; saveMessage(currentSlot); measureText();
  } else if (name == "flip") {
    flipped = !flipped; panel->setRotation(flipped ? 3 : 1); needsRedraw = true;
  } else if (name == "status") {
    reply(statusString()); return;
  } else if (name == "list") {
    // One reply per slot, e.g. "m2=hello". The app uses this on connect so it
    // shows what's really saved on the clip.
    for (int i = 0; i < NUM_SLOTS; i++) {
      reply("m" + String(i) + "=" + messages[i]);
      delay(15);   // small gap so the phone doesn't drop back-to-back notifications
    }
    return;
  } else if (name == "screen") {
    arg.toLowerCase();
    setScreen(arg != "off");
    reply("ok screen=" + String(screenOn ? "on" : "off")); return;
  } else if (name == "sleep") {
    reply("ok sleep");
    delay(100);           // let the reply reach the phone before Bluetooth goes down
    setScreen(true);      // so "bye" is visible even if the screen was off
    goToSleep();
  } else {
    reply("unknown: /" + name); return;
  }
  saveSettings();
  reply("ok " + name);
}

// ============================================================
// Bluetooth
// ============================================================
class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer *s, NimBLEConnInfo &info) override { deviceConnected = true; }
  void onDisconnect(NimBLEServer *s, NimBLEConnInfo &info, int reason) override {
    deviceConnected = false;
    NimBLEDevice::startAdvertising();   // let the phone reconnect
  }
};

class RxCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic *c, NimBLEConnInfo &info) override {
    String v = String(c->getValue().c_str());
    Cmd m;
    strncpy(m.text, v.c_str(), sizeof(m.text) - 1);
    m.text[sizeof(m.text) - 1] = '\0';
    xQueueSend(cmdQueue, &m, 0);
  }
};

void setupBLE() {
  // Unique name from the chip's ID, e.g. "HairClip-A3F2"
  uint64_t mac = ESP.getEfuseMac();
  char id[5];
  snprintf(id, sizeof(id), "%04X", (uint16_t)(mac >> 32));
  bleName = String("HairClip-") + id;

  NimBLEDevice::init(bleName.c_str());
  NimBLEDevice::setMTU(247);         // allows longer messages per write
  NimBLEServer *server = NimBLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());

  NimBLEService *service = server->createService(UUID_SERVICE);
  NimBLECharacteristic *rx = service->createCharacteristic(
      UUID_RX, NIMBLE_PROPERTY::WRITE | NIMBLE_PROPERTY::WRITE_NR);
  rx->setCallbacks(new RxCallbacks());
  txChar = service->createCharacteristic(UUID_TX, NIMBLE_PROPERTY::NOTIFY);
  service->start();

  NimBLEAdvertising *adv = NimBLEDevice::getAdvertising();
  adv->setName(bleName.c_str());
  adv->addServiceUUID(UUID_SERVICE);
  adv->enableScanResponse(true);
  NimBLEDevice::startAdvertising();
}

// ============================================================
// Button
// ============================================================
void checkButton() {
  static bool wasDown = false;
  static uint32_t downAt = 0;
  bool down = digitalRead(PIN_BUTTON) == LOW;

  if (down && !wasDown) downAt = millis();
  if (down && millis() - downAt > 1500) goToSleep();          // long hold
  if (!down && wasDown && millis() - downAt > 30) {             // tap
    if (!screenOn) {             // screen off: a tap just wakes it
      setScreen(true);
      reply("screen=on");
    } else {
      nextMessage();
    }
  }
  wasDown = down;
}

// ============================================================
// Setup & loop
// ============================================================
void setup() {
#if PIN_POWER_HOLD >= 0
  pinMode(PIN_POWER_HOLD, OUTPUT);
  digitalWrite(PIN_POWER_HOLD, HIGH);   // first thing: keep battery power on
#endif
  Serial.begin(115200);
  pinMode(PIN_BUTTON, INPUT_PULLUP);

  ledcAttach(PIN_LCD_BL, 5000, 8);
  setBacklight(0);

  prefs.begin("clip", false);
  loadAll();

  if (!canvas->begin()) {
    Serial.println("Display init failed");
  }
  panel->setRotation(flipped ? 3 : 1);
  canvas->setTextWrap(false);

  cmdQueue = xQueueCreate(8, sizeof(Cmd));
  setupBLE();

  // Splash: show the Bluetooth name so you know what to connect to
  setBacklight(brightness);
  showCentered(bleName, 2, 0x07FF);
  delay(2000);

  measureText();
  reply("ready " + statusString());
}

void loop() {
  Cmd m;
  while (xQueueReceive(cmdQueue, &m, 0) == pdTRUE) {
    handleCommand(String(m.text));
  }

  checkButton();

  uint32_t now = millis();
  if (screenOn && ((isScrolling() && now - lastFrame >= FRAME_MS) || needsRedraw)) {
    lastFrame = now;
    needsRedraw = false;
    drawFrame();
  }

  // Send a battery update every 30 s while connected
  static uint32_t lastStatus = 0;
  if (deviceConnected && now - lastStatus > 30000) {
    lastStatus = now;
    reply(statusString());
  }

  delay(1);
}
