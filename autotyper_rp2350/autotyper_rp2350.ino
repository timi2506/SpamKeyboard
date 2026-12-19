#include <Arduino.h>
#include <ArduinoJson.h>
#include <FatFS.h>
#include <FatFSUSB.h>
#include <Keyboard.h>

struct Config {
  uint32_t intervalMs = 150;
  uint32_t charDelayMs = 0;
  uint32_t initialDelayMs = 1000;
  bool startRunning = true;
  bool pressEnter = false;
  uint32_t repeatCount = 0;
};

enum TypingPhase {
  PHASE_INITIAL_DELAY,
  PHASE_TYPING_CHARS,
  PHASE_PRESS_ENTER,
  PHASE_INTERVAL_WAIT
};

static const char *PAYLOAD_PATH = "/payload.txt";
static const char *CONFIG_PATH = "/config.json";
static const char *DEFAULT_PAYLOAD = "UwU ";
static const uint32_t DEBOUNCE_MS = 50;
static const uint32_t BOOTSEL_POLL_MS = 10;

static Config config;
static String payloadText = DEFAULT_PAYLOAD;

static volatile bool fsBusy = false;
static volatile bool driveConnected = false;
static volatile bool needsReload = false;

static bool running = true;
static TypingPhase phase = PHASE_INITIAL_DELAY;
static uint32_t phaseStartMs = 0;
static uint32_t lastCharMs = 0;
static size_t charIndex = 0;
static uint32_t completedRepeats = 0;
static bool sentCharInRepeat = false;

static bool lastRawBootsel = false;
static bool stableBootsel = false;
static uint32_t lastDebounceMs = 0;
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
    File file = FatFS.open(CONFIG_PATH, "w");
    if (file) {
      JsonDocument doc;
      doc["interval_ms"] = 150;
      doc["char_delay_ms"] = 0;
      doc["initial_delay_ms"] = 1000;
      doc["start_running"] = true;
      doc["press_enter"] = false;
      doc["repeat_count"] = 0;
      serializeJsonPretty(doc, file);
      file.println();
      file.flush();
      file.close();
    }
  }
}

static void loadConfig() {
  config = Config();
  File file = FatFS.open(CONFIG_PATH, "r");
  if (!file) {
    return;
  }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, file);
  file.close();
  if (err) {
    return;
  }
  config.intervalMs = doc["interval_ms"] | config.intervalMs;
  config.charDelayMs = doc["char_delay_ms"] | config.charDelayMs;
  config.initialDelayMs = doc["initial_delay_ms"] | config.initialDelayMs;
  config.startRunning = doc["start_running"] | config.startRunning;
  config.pressEnter = doc["press_enter"] | config.pressEnter;
  config.repeatCount = doc["repeat_count"] | config.repeatCount;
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
  running = config.startRunning;
  completedRepeats = 0;
  charIndex = 0;
  sentCharInRepeat = false;
  phaseStartMs = now;
  lastCharMs = now;
  phase = applyInitialDelay ? PHASE_INITIAL_DELAY : PHASE_TYPING_CHARS;
}

static void toggleRunning(uint32_t now) {
  if (running) {
    running = false;
    Keyboard.releaseAll();
    charIndex = 0;
    sentCharInRepeat = false;
  } else {
    running = true;
    completedRepeats = 0;
    charIndex = 0;
    sentCharInRepeat = false;
    phase = PHASE_TYPING_CHARS;
    phaseStartMs = now;
    lastCharMs = now;
  }
}

static void updateBootsel(uint32_t now) {
  if ((now - lastBootselPollMs) < BOOTSEL_POLL_MS) {
    return;
  }
  lastBootselPollMs = now;
  bool reading = BOOTSEL;
  if (reading != lastRawBootsel) {
    lastDebounceMs = now;
    lastRawBootsel = reading;
  }
  if ((now - lastDebounceMs) >= DEBOUNCE_MS) {
    if (reading != stableBootsel) {
      stableBootsel = reading;
      if (stableBootsel) {
        toggleRunning(now);
      }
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
    resetTypingState(now, true);
  }
  needsReload = false;
  fsBusy = false;
}

static void finishRepetition() {
  completedRepeats++;
  if ((config.repeatCount > 0) && (completedRepeats >= config.repeatCount)) {
    running = false;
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
    return;
  }
  if ((payloadText.length() == 0) && !config.pressEnter) {
    return;
  }

  switch (phase) {
    case PHASE_INITIAL_DELAY:
      if ((now - phaseStartMs) >= config.initialDelayMs) {
        phase = PHASE_TYPING_CHARS;
        charIndex = 0;
        sentCharInRepeat = false;
        lastCharMs = now;
      }
      break;

    case PHASE_TYPING_CHARS:
      while ((charIndex < payloadText.length()) && (payloadText.charAt(charIndex) == '\r')) {
        charIndex++;
      }
      if (charIndex < payloadText.length()) {
        if (!sentCharInRepeat || (config.charDelayMs == 0) || ((now - lastCharMs) >= config.charDelayMs)) {
          uint8_t ch = static_cast<uint8_t>(payloadText.charAt(charIndex));
          if (ch == '\n') {
            Keyboard.write(KEY_RETURN);
          } else {
            Keyboard.write(ch);
          }
          charIndex++;
          sentCharInRepeat = true;
          lastCharMs = millis();
        }
      } else if (config.pressEnter) {
        phase = PHASE_PRESS_ENTER;
      } else {
        finishRepetition();
      }
      break;

    case PHASE_PRESS_ENTER:
      if (!sentCharInRepeat || (config.charDelayMs == 0) || ((now - lastCharMs) >= config.charDelayMs)) {
        Keyboard.write(KEY_RETURN);
        finishRepetition();
      }
      break;

    case PHASE_INTERVAL_WAIT:
      if ((now - phaseStartMs) >= config.intervalMs) {
        charIndex = 0;
        sentCharInRepeat = false;
        phase = PHASE_TYPING_CHARS;
        lastCharMs = now;
      }
      break;
  }
}

void setup() {
  fsBusy = true;
  if (!FatFS.begin()) {
    FatFS.format();
    FatFS.begin();
  }
  ensureDefaultFiles();
  loadConfig();
  loadPayload();
  fsBusy = false;

  FatFSUSB.onUnplug(onUsbUnplug);
  FatFSUSB.onPlug(onUsbPlug);
  FatFSUSB.driveReady(onDriveReady);

  Keyboard.begin();
  FatFSUSB.begin();

  uint32_t now = millis();
  lastBootselPollMs = now;
  lastDebounceMs = now;
  lastRawBootsel = false;
  stableBootsel = false;
  resetTypingState(now, true);
}

void loop() {
  uint32_t now = millis();
  handleUsbReload(now);
  updateBootsel(now);
  updateTyping(now);
}
