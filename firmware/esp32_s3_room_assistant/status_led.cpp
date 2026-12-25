#include "status_led.h"

namespace {

constexpr uint8_t LEVEL = 24;  // the LED is bright; keep it soft
constexpr unsigned long FLASH_MS = 400;
constexpr unsigned long BLINK_PERIOD_MS = 2000;
constexpr unsigned long BLINK_ON_MS = 120;

LedMode mode = LedMode::Asleep;
unsigned long flashUntil = 0;
uint32_t shown = 0xFFFFFFFF;  // forces the first write

void show(uint8_t r, uint8_t g, uint8_t b) {
  const uint32_t color = (static_cast<uint32_t>(r) << 16) | (g << 8) | b;
  if (color != shown) {
    shown = color;
    rgbLedWrite(RGB_BUILTIN, r, g, b);
  }
}

}  // namespace

void ledSetMode(LedMode newMode) {
  mode = newMode;
  ledUpdate(false);
}

void ledFlashCommand() {
  flashUntil = millis() + FLASH_MS;
  show(0, LEVEL, 0);
}

void ledUpdate(bool offline) {
  const unsigned long now = millis();
  if (static_cast<long>(flashUntil - now) > 0) {
    return;  // the green flash is showing
  }
  if (offline && now % BLINK_PERIOD_MS < BLINK_ON_MS) {
    show(LEVEL, 0, 0);
    return;
  }
  switch (mode) {
    case LedMode::Asleep: show(0, 0, 0); break;
    case LedMode::Awake: show(0, 0, LEVEL); break;
    case LedMode::Thinking: show(LEVEL, LEVEL / 2, 0); break;
  }
}
