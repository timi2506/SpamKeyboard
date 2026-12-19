#include <Adafruit_NeoPixel.h>
#include <Arduino.h>
#include <ArduinoJson.h>
#include <EEPROM.h>
#include <FatFS.h>
#include <FatFSUSB.h>
#include <Keyboard.h>
#include <stdlib.h>

struct Config {
  uint32_t intervalMs = 150;
  uint32_t charDelayMs = 0;
  uint32_t initialDelayMs = 1000;
  bool startRunning = true;
  bool pressEnter = false;
  uint32_t repeatCount = 0;
  bool pushMode = false;
  bool light = true;
  String keyboardLayout = "en_US";
};

struct PersistentState {
  uint32_t magic;
  uint8_t active;
  uint8_t lastConfigStartRunning;
  uint16_t reserved;
};

enum TypingPhase {
  PHASE_INITIAL_DELAY,
  PHASE_TYPING,
  PHASE_INLINE_DELAY,
  PHASE_PRESS_ENTER,
  PHASE_INTERVAL_WAIT
};

static const char *PAYLOAD_PATH = "/payload.txt";
static const char *CONFIG_PATH = "/config.json";
static const char *EXAMPLE_CONFIG_PATH = "/config.example.json";
static const char *DEFAULT_PAYLOAD = "UwU ";
static const uint32_t STATE_MAGIC = 0x53504B31UL;
static const size_t EEPROM_SIZE = 256;
static const uint32_t DEBOUNCE_MS = 50;
static const uint32_t BOOTSEL_POLL_MS = 5;
static const uint8_t LED_PIN = 16;
static const uint8_t LED_BRIGHTNESS = 40;

static Adafruit_NeoPixel statusLed(1, LED_PIN, NEO_RGB + NEO_KHZ800);
static bool ledInitialized = false;
static uint32_t lastLedColor = 0xFFFFFFFFUL;

static Config config;
static String payloadText = DEFAULT_PAYLOAD;
static const uint8_t *activeLayout = KeyboardLayout_en_US;
static bool configParseError = false;

static volatile bool fsBusy = false;
static volatile bool driveConnected = false;
static volatile bool needsReload = false;

static bool running = true;
static TypingPhase phase = PHASE_INITIAL_DELAY;
static uint32_t phaseStartMs = 0;
static uint32_t inlineDelayMs = 0;
static uint32_t lastActionMs = 0;
static size_t payloadIndex = 0;
static uint32_t completedRepeats = 0;
static bool sentTokenInRepeat = false;

static bool stableBootsel = false;
static uint32_t lastBootselChangeMs = 0;
static uint32_t lastBootselPollMs = 0;

static void onUsbPlug(uint32_t data) {
  (void)data;
  driveConnected = true;
  FatFS.end();
}

static void onUsbUnplug(uint32_t data) {
  (void)data;
  driveConnected = false;
  needsReload = true;
  FatFS.begin();
}

static bool onDriveReady(uint32_t data) {
  (void)data;
  return !fsBusy;
}

static void updateStatusLed() {
  uint8_t r = 0;
  uint8_t g = 0;
  uint8_t b = 0;
  if (config.light) {
    if (configParseError) {
      r = 255;
      g = 0;
      b = 0;
    } else if (running) {
      r = 0;
      g = 255;
      b = 0;
    } else {
      r = 0;
      g = 60;
      b = 255;
    }
  }
  uint32_t packed = (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
  if (!ledInitialized || (packed != lastLedColor)) {
    statusLed.setPixelColor(0, r, g, b);
    statusLed.show();
    lastLedColor = packed;
    ledInitialized = true;
  }
}

static bool readBoolField(JsonVariantConst value, bool fallback) {
  if (value.is<bool>()) {
    return value.as<bool>();
  }
  if (value.is<int>()) {
    return value.as<int>() != 0;
  }
  if (value.is<const char *>()) {
    String s = value.as<const char *>();
    s.trim();
    s.toLowerCase();
    if ((s == "true") || (s == "1") || (s == "yes") || (s == "on")) {
      return true;
    }
    if ((s == "false") || (s == "0") || (s == "no") || (s == "off")) {
      return false;
    }
  }
  return fallback;
}

static uint32_t readUintField(JsonVariantConst value, uint32_t fallback) {
  if (value.is<uint32_t>()) {
    return value.as<uint32_t>();
  }
  if (value.is<int>()) {
    int v = value.as<int>();
    return (v >= 0) ? static_cast<uint32_t>(v) : fallback;
  }
  return fallback;
}

static const uint8_t *resolveLayout(const String &name) {
  String s = name;
  s.trim();
  s.toLowerCase();
  if ((s == "de") || (s == "de_de") || (s == "de-de")) {
    return KeyboardLayout_de_DE;
  }
  if ((s == "fr") || (s == "fr_fr") || (s == "fr-fr")) {
    return KeyboardLayout_fr_FR;
  }
  if ((s == "es") || (s == "es_es") || (s == "es-es")) {
    return KeyboardLayout_es_ES;
  }
  if ((s == "it") || (s == "it_it") || (s == "it-it")) {
    return KeyboardLayout_it_IT;
  }
  if ((s == "pt") || (s == "pt_pt") || (s == "pt-pt")) {
    return KeyboardLayout_pt_PT;
  }
  if ((s == "sv") || (s == "sv_se") || (s == "sv-se")) {
    return KeyboardLayout_sv_SE;
  }
  if ((s == "da") || (s == "da_dk") || (s == "da-dk")) {
    return KeyboardLayout_da_DK;
  }
  return KeyboardLayout_en_US;
}

static void saveActiveState(bool active) {
  PersistentState state;
  EEPROM.get(0, state);
  state.magic = STATE_MAGIC;
  state.active = active ? 1 : 0;
  state.lastConfigStartRunning = config.startRunning ? 1 : 0;
  state.reserved = 0;
  EEPROM.put(0, state);
  EEPROM.commit();
}

static void syncRunningStateFromStorage() {
  if (config.pushMode) {
    running = false;
    return;
  }
  PersistentState state;
  EEPROM.get(0, state);
  uint8_t cfgStart = config.startRunning ? 1 : 0;
  if (state.magic != STATE_MAGIC) {
    running = config.startRunning;
    saveActiveState(running);
    return;
  }
  if (state.lastConfigStartRunning != cfgStart) {
    running = config.startRunning;
    saveActiveState(running);
    return;
  }
  running = (state.active != 0);
}

static void writeConfigTemplate(const char *path, bool examplePushMode) {
  File file = FatFS.open(path, "w");
  if (!file) {
    return;
  }
  JsonDocument doc;
  doc["interval_ms"] = 150;
  doc["char_delay_ms"] = 0;
  doc["initial_delay_ms"] = 1000;
  doc["start_running"] = !examplePushMode;
  doc["press_enter"] = false;
  doc["repeat_count"] = 0;
  doc["pushMode"] = examplePushMode;
  doc["light"] = true;
  doc["keyboard_layout"] = "en_US";
  serializeJsonPretty(doc, file);
  file.println();
  file.flush();
  file.close();
}

static void ensureDefaultFiles() {
  if (!FatFS.exists(PAYLOAD_PATH)) {
    File file = FatFS.open(PAYLOAD_PATH, "w");
    if (file) {
      file.print(DEFAULT_PAYLOAD);
      file.flush();
      file.close();
    }
  }
  if (!FatFS.exists(CONFIG_PATH)) {
    writeConfigTemplate(CONFIG_PATH, false);
  }
  if (!FatFS.exists(EXAMPLE_CONFIG_PATH)) {
    writeConfigTemplate(EXAMPLE_CONFIG_PATH, true);
  }
}

static void loadConfig() {
  config = Config();
  configParseError = false;
  File file = FatFS.open(CONFIG_PATH, "r");
  if (!file) {
    return;
  }
  String raw = "";
  size_t len = file.size();
  if (len > 0) {
    raw.reserve(len);
    while (file.available()) {
      int b = file.read();
      if (b < 0) {
        break;
      }
      raw += static_cast<char>(b);
    }
  }
  file.close();

  if ((raw.length() >= 3) &&
      (static_cast<uint8_t>(raw.charAt(0)) == 0xEF) &&
      (static_cast<uint8_t>(raw.charAt(1)) == 0xBB) &&
      (static_cast<uint8_t>(raw.charAt(2)) == 0xBF)) {
    raw = raw.substring(3);
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, raw);
  if (err || !doc.is<JsonObject>()) {
    configParseError = true;
    return;
  }

  JsonObjectConst obj = doc.as<JsonObjectConst>();
  for (JsonPairConst kv : obj) {
    String key = kv.key().c_str();
    key.trim();
    key.toLowerCase();
    JsonVariantConst val = kv.value();
    if ((key == "interval_ms") || (key == "intervalms")) {
      config.intervalMs = readUintField(val, config.intervalMs);
    } else if ((key == "char_delay_ms") || (key == "chardelayms")) {
      config.charDelayMs = readUintField(val, config.charDelayMs);
    } else if ((key == "initial_delay_ms") || (key == "initialdelayms")) {
      config.initialDelayMs = readUintField(val, config.initialDelayMs);
    } else if ((key == "start_running") || (key == "startrunning")) {
      config.startRunning = readBoolField(val, config.startRunning);
    } else if ((key == "press_enter") || (key == "pressenter")) {
      config.pressEnter = readBoolField(val, config.pressEnter);
    } else if ((key == "repeat_count") || (key == "repeatcount")) {
      config.repeatCount = readUintField(val, config.repeatCount);
    } else if ((key == "pushmode") || (key == "push_mode")) {
      config.pushMode = readBoolField(val, config.pushMode);
    } else if ((key == "light") || (key == "led")) {
      config.light = readBoolField(val, config.light);
    } else if ((key == "keyboard_layout") || (key == "keyboardlayout") || (key == "layout")) {
      if (val.is<const char *>()) {
        config.keyboardLayout = val.as<const char *>();
      }
    }
  }
}

static void loadPayload() {
  payloadText = DEFAULT_PAYLOAD;
  File file = FatFS.open(PAYLOAD_PATH, "r");
  if (!file) {
    return;
  }
  size_t len = file.size();
  payloadText = "";
  if (len > 0) {
    payloadText.reserve(len);
    while (file.available()) {
      int b = file.read();
      if (b < 0) {
        break;
      }
      payloadText += static_cast<char>(b);
    }
  }
  file.close();
}

static void resetTypingState(uint32_t now, bool applyInitialDelay) {
  Keyboard.releaseAll();
  completedRepeats = 0;
  payloadIndex = 0;
  sentTokenInRepeat = false;
  inlineDelayMs = 0;
  phaseStartMs = now;
  lastActionMs = now;
  phase = applyInitialDelay ? PHASE_INITIAL_DELAY : PHASE_TYPING;
}

static void startPushTrigger(uint32_t now) {
  if (running) {
    return;
  }
  running = true;
  completedRepeats = 0;
  payloadIndex = 0;
  sentTokenInRepeat = false;
  inlineDelayMs = 0;
  phase = PHASE_TYPING;
  phaseStartMs = now;
  lastActionMs = now;
  updateStatusLed();
}

static void toggleRunning(uint32_t now) {
  if (running) {
    running = false;
    saveActiveState(false);
    Keyboard.releaseAll();
    payloadIndex = 0;
    sentTokenInRepeat = false;
    inlineDelayMs = 0;
  } else {
    running = true;
    saveActiveState(true);
    completedRepeats = 0;
    payloadIndex = 0;
    sentTokenInRepeat = false;
    inlineDelayMs = 0;
    phase = PHASE_TYPING;
    phaseStartMs = now;
    lastActionMs = now;
  }
  updateStatusLed();
}

static void updateBootsel(uint32_t now) {
  if ((now - lastBootselPollMs) < BOOTSEL_POLL_MS) {
    return;
  }
  lastBootselPollMs = now;
  if ((now - lastBootselChangeMs) < DEBOUNCE_MS) {
    return;
  }
  bool reading = BOOTSEL;
  if (reading != stableBootsel) {
    stableBootsel = reading;
    lastBootselChangeMs = now;
    if (config.pushMode) {
      if (stableBootsel) {
        startPushTrigger(now);
      } else if (running && (phase == PHASE_INTERVAL_WAIT)) {
        running = false;
        updateStatusLed();
      }
    } else if (stableBootsel) {
      toggleRunning(now);
    }
  }
}

static void handleUsbReload(uint32_t now) {
  if (!needsReload || driveConnected) {
    return;
  }
  fsBusy = true;
  FatFS.end();
  if (FatFS.begin()) {
    ensureDefaultFiles();
    loadConfig();
    loadPayload();
    const uint8_t *newLayout = resolveLayout(config.keyboardLayout);
    if (newLayout != activeLayout) {
      activeLayout = newLayout;
      Keyboard.end();
      Keyboard.begin(activeLayout);
    }
    syncRunningStateFromStorage();
    resetTypingState(now, true);
    updateStatusLed();
  }
  needsReload = false;
  fsBusy = false;
}

static bool resolveConsumerCode(const String &rawToken, uint16_t &outCode) {
  String u = rawToken;
  u.trim();
  u.toUpperCase();
  if ((u == "VOLUP") || (u == "VOLUMEUP") || (u == "VOLUME_UP")) {
    outCode = KEY_VOLUME_INCREMENT;
    return true;
  }
  if ((u == "VOLDOWN") || (u == "VOLUMEDOWN") || (u == "VOLUME_DOWN")) {
    outCode = KEY_VOLUME_DECREMENT;
    return true;
  }
  if (u == "MUTE") {
    outCode = KEY_MUTE;
    return true;
  }
  if ((u == "PLAY") || (u == "PLAYPAUSE") || (u == "PLAY_PAUSE")) {
    outCode = KEY_PLAY_PAUSE;
    return true;
  }
  if ((u == "NEXT") || (u == "NEXTTRACK") || (u == "NEXT_TRACK")) {
    outCode = KEY_SCAN_NEXT;
    return true;
  }
  if ((u == "PREV") || (u == "PREVTRACK") || (u == "PREV_TRACK")) {
    outCode = KEY_SCAN_PREVIOUS;
    return true;
  }
  if (u == "STOP") {
    outCode = KEY_STOP;
    return true;
  }
  if ((u == "BRIGHTUP") || (u == "BRIGHTNESS_UP")) {
    outCode = KEY_BRIGHTNESS_INCREMENT;
    return true;
  }
  if ((u == "BRIGHTDOWN") || (u == "BRIGHTNESS_DOWN")) {
    outCode = KEY_BRIGHTNESS_DECREMENT;
    return true;
  }
  return false;
}

static bool resolveKeyCode(const String &rawToken, bool inCombo, uint8_t &outKey) {
  String t = rawToken;
  t.trim();
  if (t.length() == 0) {
    return false;
  }
  String u = t;
  u.toUpperCase();

  if ((u == "SUPER") || (u == "GUI") || (u == "WIN") || (u == "META") || (u == "CMD") || (u == "LSUPER") || (u == "LGUI") || (u == "LWIN") || (u == "LCMD")) {
    outKey = KEY_LEFT_GUI;
    return true;
  }
  if ((u == "RSUPER") || (u == "RGUI") || (u == "RWIN") || (u == "RMETA") || (u == "RCMD")) {
    outKey = KEY_RIGHT_GUI;
    return true;
  }
  if ((u == "CTRL") || (u == "CONTROL") || (u == "LCTRL")) {
    outKey = KEY_LEFT_CTRL;
    return true;
  }
  if ((u == "RCTRL") || (u == "RCONTROL")) {
    outKey = KEY_RIGHT_CTRL;
    return true;
  }
  if ((u == "SHIFT") || (u == "LSHIFT")) {
    outKey = KEY_LEFT_SHIFT;
    return true;
  }
  if (u == "RSHIFT") {
    outKey = KEY_RIGHT_SHIFT;
    return true;
  }
  if ((u == "ALT") || (u == "LALT") || (u == "OPTION")) {
    outKey = KEY_LEFT_ALT;
    return true;
  }
  if ((u == "RALT") || (u == "ALTGR") || (u == "ROPTION")) {
    outKey = KEY_RIGHT_ALT;
    return true;
  }
  if ((u == "ENTER") || (u == "RETURN")) {
    outKey = KEY_RETURN;
    return true;
  }
  if (u == "TAB") {
    outKey = KEY_TAB;
    return true;
  }
  if (u == "SPACE") {
    outKey = static_cast<uint8_t>(' ');
    return true;
  }
  if ((u == "ESC") || (u == "ESCAPE")) {
    outKey = KEY_ESC;
    return true;
  }
  if ((u == "BACKSPACE") || (u == "BS") || (u == "BKSP")) {
    outKey = KEY_BACKSPACE;
    return true;
  }
  if ((u == "DELETE") || (u == "DEL")) {
    outKey = KEY_DELETE;
    return true;
  }
  if ((u == "INSERT") || (u == "INS")) {
    outKey = KEY_INSERT;
    return true;
  }
  if ((u == "UP") || (u == "UPARROW")) {
    outKey = KEY_UP_ARROW;
    return true;
  }
  if ((u == "DOWN") || (u == "DOWNARROW")) {
    outKey = KEY_DOWN_ARROW;
    return true;
  }
  if ((u == "LEFT") || (u == "LEFTARROW")) {
    outKey = KEY_LEFT_ARROW;
    return true;
  }
  if ((u == "RIGHT") || (u == "RIGHTARROW")) {
    outKey = KEY_RIGHT_ARROW;
    return true;
  }
  if (u == "HOME") {
    outKey = KEY_HOME;
    return true;
  }
  if (u == "END") {
    outKey = KEY_END;
    return true;
  }
  if ((u == "PAGEUP") || (u == "PGUP")) {
    outKey = KEY_PAGE_UP;
    return true;
  }
  if ((u == "PAGEDOWN") || (u == "PGDN")) {
    outKey = KEY_PAGE_DOWN;
    return true;
  }
  if ((u == "CAPSLOCK") || (u == "CAPS")) {
    outKey = KEY_CAPS_LOCK;
    return true;
  }
  if (u == "NUMLOCK") {
    outKey = KEY_NUM_LOCK;
    return true;
  }
  if (u == "SCROLLLOCK") {
    outKey = KEY_SCROLL_LOCK;
    return true;
  }
  if ((u == "PRINTSCREEN") || (u == "PRTSC") || (u == "PRINT")) {
    outKey = KEY_PRINT_SCREEN;
    return true;
  }
  if ((u == "PAUSE") || (u == "BREAK")) {
    outKey = KEY_PAUSE;
    return true;
  }
  if ((u == "MENU") || (u == "APP") || (u == "APPS")) {
    outKey = KEY_MENU;
    return true;
  }
  if (u == "PLUS") {
    outKey = static_cast<uint8_t>('+');
    return true;
  }
  if (u == "MINUS") {
    outKey = static_cast<uint8_t>('-');
    return true;
  }
  if (u == "LBRACE") {
    outKey = static_cast<uint8_t>('{');
    return true;
  }
  if (u == "RBRACE") {
    outKey = static_cast<uint8_t>('}');
    return true;
  }
  if ((u.length() >= 2) && (u.charAt(0) == 'F')) {
    bool allDigits = true;
    for (size_t i = 1; i < u.length(); i++) {
      if ((u.charAt(i) < '0') || (u.charAt(i) > '9')) {
        allDigits = false;
        break;
      }
    }
    if (allDigits) {
      int fnum = u.substring(1).toInt();
      if ((fnum >= 1) && (fnum <= 12)) {
        outKey = static_cast<uint8_t>(KEY_F1 + (fnum - 1));
        return true;
      }
      if ((fnum >= 13) && (fnum <= 24)) {
        outKey = static_cast<uint8_t>(KEY_F13 + (fnum - 13));
        return true;
      }
    }
  }
  if (u == "KP0") {
    outKey = KEY_KP_0;
    return true;
  }
  if ((u.length() == 3) && u.startsWith("KP") && (u.charAt(2) >= '1') && (u.charAt(2) <= '9')) {
    outKey = static_cast<uint8_t>(KEY_KP_1 + (u.charAt(2) - '1'));
    return true;
  }
  if (u == "KPENTER") {
    outKey = KEY_KP_ENTER;
    return true;
  }
  if (u == "KPPLUS") {
    outKey = KEY_KP_PLUS;
    return true;
  }
  if (u == "KPMINUS") {
    outKey = KEY_KP_MINUS;
    return true;
  }
  if (u == "KPMUL") {
    outKey = KEY_KP_ASTERISK;
    return true;
  }
  if (u == "KPDIV") {
    outKey = KEY_KP_SLASH;
    return true;
  }
  if (u == "KPDOT") {
    outKey = KEY_KP_DOT;
    return true;
  }

  if (t.length() == 1) {
    char c = t.charAt(0);
    if ((c >= 0x20) && (c <= 0x7E)) {
      if (inCombo && (c >= 'A') && (c <= 'Z')) {
        c = static_cast<char>(c - 'A' + 'a');
      }
      outKey = static_cast<uint8_t>(c);
      return true;
    }
  }

  return false;
}

static bool isAllDigits(const String &s) {
  if (s.length() == 0) {
    return false;
  }
  for (size_t i = 0; i < s.length(); i++) {
    if ((s.charAt(i) < '0') || (s.charAt(i) > '9')) {
      return false;
    }
  }
  return true;
}

static bool executeTag(const String &rawTag, uint32_t &outInlineDelayMs) {
  outInlineDelayMs = 0;
  String tag = rawTag;
  tag.trim();
  if (tag.length() == 0) {
    return false;
  }

  int sp = tag.indexOf(' ');
  if (sp > 0) {
    String cmd = tag.substring(0, sp);
    cmd.toUpperCase();
    String arg = tag.substring(sp + 1);
    arg.trim();
    if ((cmd == "DELAY") || (cmd == "SLEEP") || (cmd == "WAIT")) {
      if (!isAllDigits(arg)) {
        return false;
      }
      outInlineDelayMs = static_cast<uint32_t>(strtoul(arg.c_str(), nullptr, 10));
      return true;
    }
    if ((cmd == "HOLD") || (cmd == "DOWN")) {
      uint8_t key = 0;
      if (!resolveKeyCode(arg, false, key)) {
        return false;
      }
      Keyboard.press(key);
      return true;
    }
    if ((cmd == "RELEASE") || (cmd == "UP")) {
      uint8_t key = 0;
      if (!resolveKeyCode(arg, false, key)) {
        return false;
      }
      Keyboard.release(key);
      return true;
    }
  }

  String upper = tag;
  upper.toUpperCase();
  if ((upper == "RELEASEALL") || (upper == "RELEASE_ALL")) {
    Keyboard.releaseAll();
    return true;
  }

  if (tag.indexOf('+') < 0) {
    uint16_t consumerCode = 0;
    if (resolveConsumerCode(tag, consumerCode)) {
      Keyboard.consumerPress(consumerCode);
      delay(25);
      Keyboard.consumerRelease();
      delay(10);
      return true;
    }
  }

  uint8_t keys[8];
  size_t count = 0;
  size_t start = 0;
  bool isCombo = (tag.indexOf('+') >= 0);

  while (start <= tag.length()) {
    int plusPos = tag.indexOf('+', static_cast<unsigned int>(start));
    String part = (plusPos < 0) ? tag.substring(start) : tag.substring(start, plusPos);
    if (count >= 8) {
      return false;
    }
    uint8_t key = 0;
    if (!resolveKeyCode(part, isCombo, key)) {
      return false;
    }
    keys[count++] = key;
    if (plusPos < 0) {
      break;
    }
    start = static_cast<size_t>(plusPos + 1);
  }

  if (count == 0) {
    return false;
  }

  for (size_t i = 0; i < count; i++) {
    Keyboard.press(keys[i]);
    if (isCombo && ((i + 1) < count)) {
      delay(5);
    }
  }
  delay(25);
  for (size_t i = count; i > 0; i--) {
    Keyboard.release(keys[i - 1]);
  }
  delay(10);
  return true;
}

static void finishRepetition() {
  Keyboard.releaseAll();
  completedRepeats++;
  if ((config.repeatCount > 0) && (completedRepeats >= config.repeatCount)) {
    running = false;
    updateStatusLed();
    return;
  }
  if (config.pushMode && !stableBootsel) {
    running = false;
    updateStatusLed();
    return;
  }
  phase = PHASE_INTERVAL_WAIT;
  phaseStartMs = millis();
}

static void updateTyping(uint32_t now) {
  if (!running) {
    return;
  }
  if ((config.repeatCount > 0) && (completedRepeats >= config.repeatCount)) {
    running = false;
    updateStatusLed();
    return;
  }
  if ((payloadText.length() == 0) && !config.pressEnter) {
    return;
  }

  switch (phase) {
    case PHASE_INITIAL_DELAY:
      if ((now - phaseStartMs) >= config.initialDelayMs) {
        phase = PHASE_TYPING;
        payloadIndex = 0;
        sentTokenInRepeat = false;
        lastActionMs = now;
      }
      break;

    case PHASE_INLINE_DELAY:
      if ((now - phaseStartMs) >= inlineDelayMs) {
        phase = PHASE_TYPING;
        sentTokenInRepeat = false;
        lastActionMs = now;
      }
      break;

    case PHASE_TYPING:
      while ((payloadIndex < payloadText.length()) && (payloadText.charAt(payloadIndex) == '\r')) {
        payloadIndex++;
      }
      if (payloadIndex < payloadText.length()) {
        if (!sentTokenInRepeat || (config.charDelayMs == 0) || ((now - lastActionMs) >= config.charDelayMs)) {
          char c = payloadText.charAt(payloadIndex);
          if ((c == '{') && ((payloadIndex + 1) < payloadText.length()) && (payloadText.charAt(payloadIndex + 1) == '{')) {
            Keyboard.write('{');
            payloadIndex += 2;
            sentTokenInRepeat = true;
            lastActionMs = millis();
          } else if ((c == '}') && ((payloadIndex + 1) < payloadText.length()) && (payloadText.charAt(payloadIndex + 1) == '}')) {
            Keyboard.write('}');
            payloadIndex += 2;
            sentTokenInRepeat = true;
            lastActionMs = millis();
          } else if (c == '{') {
            int closeIdx = payloadText.indexOf('}', static_cast<unsigned int>(payloadIndex + 1));
            uint32_t delayVal = 0;
            if ((closeIdx > static_cast<int>(payloadIndex + 1)) && executeTag(payloadText.substring(payloadIndex + 1, closeIdx), delayVal)) {
              payloadIndex = static_cast<size_t>(closeIdx + 1);
              sentTokenInRepeat = true;
              lastActionMs = millis();
              if (delayVal > 0) {
                inlineDelayMs = delayVal;
                phaseStartMs = lastActionMs;
                phase = PHASE_INLINE_DELAY;
              }
            } else {
              Keyboard.write('{');
              payloadIndex++;
              sentTokenInRepeat = true;
              lastActionMs = millis();
            }
          } else {
            uint8_t ch = static_cast<uint8_t>(c);
            if (ch == '\n') {
              Keyboard.write(KEY_RETURN);
            } else {
              Keyboard.write(ch);
            }
            payloadIndex++;
            sentTokenInRepeat = true;
            lastActionMs = millis();
          }
        }
      } else if (config.pressEnter) {
        phase = PHASE_PRESS_ENTER;
      } else {
        finishRepetition();
      }
      break;

    case PHASE_PRESS_ENTER:
      if (!sentTokenInRepeat || (config.charDelayMs == 0) || ((now - lastActionMs) >= config.charDelayMs)) {
        Keyboard.write(KEY_RETURN);
        finishRepetition();
      }
      break;

    case PHASE_INTERVAL_WAIT:
      if (config.pushMode && !stableBootsel) {
        running = false;
        updateStatusLed();
        break;
      }
      if ((now - phaseStartMs) >= config.intervalMs) {
        payloadIndex = 0;
        sentTokenInRepeat = false;
        phase = PHASE_TYPING;
        lastActionMs = now;
      }
      break;
  }
}

void setup() {
  statusLed.begin();
  statusLed.setBrightness(LED_BRIGHTNESS);
  statusLed.clear();
  statusLed.show();

  EEPROM.begin(EEPROM_SIZE);

  fsBusy = true;
  if (!FatFS.begin()) {
    FatFS.format();
    FatFS.begin();
  }
  ensureDefaultFiles();
  loadConfig();
  loadPayload();
  fsBusy = false;

  syncRunningStateFromStorage();

  FatFSUSB.onUnplug(onUsbUnplug);
  FatFSUSB.onPlug(onUsbPlug);
  FatFSUSB.driveReady(onDriveReady);

  activeLayout = resolveLayout(config.keyboardLayout);
  Keyboard.begin(activeLayout);
  FatFSUSB.begin();

  uint32_t now = millis();
  lastBootselPollMs = now;
  lastBootselChangeMs = now - DEBOUNCE_MS;
  stableBootsel = false;
  resetTypingState(now, true);
  updateStatusLed();
}

void loop() {
  uint32_t now = millis();
  handleUsbReload(now);
  updateBootsel(now);
  updateTyping(now);
  updateStatusLed();
}
