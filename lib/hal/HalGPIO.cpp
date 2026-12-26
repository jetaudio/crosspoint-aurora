#include <BatteryMonitor.h>
#include <HalGPIO.h>
#include <Logging.h>
#include <PowerManager.h>
#include <Preferences.h>
#include <SPI.h>
#include <Wire.h>
#include <XteinkDetect.h>
#include <driver/gpio.h>
#include <esp_sleep.h>

#if FREEINK_DEVICE_PICCO
#include "HalPowerManager.h"
#endif
#include <atomic>

#if FREEINK_DEVICE_LILYGO
#include <BoardT5S3.h>
#endif

// Global HalGPIO instance
HalGPIO gpio;

namespace {
constexpr char HW_NAMESPACE[] = "cphw";
constexpr char NVS_KEY_DEV_OVERRIDE[] = "dev_ovr";  // 0=auto, 1=x4, 2=x3
constexpr char NVS_KEY_DEV_CACHED[] = "dev_det";    // 0=unknown, 1=x4, 2=x3

enum class NvsDeviceValue : uint8_t { Unknown = 0, X4 = 1, X3 = 2 };

NvsDeviceValue readNvsDeviceValue(const char* key, NvsDeviceValue defaultValue) {
  Preferences prefs;
  if (!prefs.begin(HW_NAMESPACE, true)) {
    return defaultValue;
  }
  const uint8_t raw = prefs.getUChar(key, static_cast<uint8_t>(defaultValue));
  prefs.end();
  if (raw > static_cast<uint8_t>(NvsDeviceValue::X3)) {
    return defaultValue;
  }
  return static_cast<NvsDeviceValue>(raw);
}

void writeNvsDeviceValue(const char* key, NvsDeviceValue value) {
  Preferences prefs;
  if (!prefs.begin(HW_NAMESPACE, false)) {
    return;
  }
  prefs.putUChar(key, static_cast<uint8_t>(value));
  prefs.end();
}

HalGPIO::DeviceType nvsToDeviceType(NvsDeviceValue value) {
  return value == NvsDeviceValue::X3 ? HalGPIO::DeviceType::X3 : HalGPIO::DeviceType::X4;
}

HalGPIO::DeviceType detectDeviceTypeWithFingerprint() {
  // Explicit override for recovery/support:
  // 0 = auto, 1 = force X4, 2 = force X3
  const NvsDeviceValue overrideValue = readNvsDeviceValue(NVS_KEY_DEV_OVERRIDE, NvsDeviceValue::Unknown);
  if (overrideValue == NvsDeviceValue::X3 || overrideValue == NvsDeviceValue::X4) {
    LOG_INF("HW", "Device override active: %s", overrideValue == NvsDeviceValue::X3 ? "X3" : "X4");
    return nvsToDeviceType(overrideValue);
  }

  const NvsDeviceValue cachedValue = readNvsDeviceValue(NVS_KEY_DEV_CACHED, NvsDeviceValue::Unknown);
  if (cachedValue == NvsDeviceValue::X3 || cachedValue == NvsDeviceValue::X4) {
    LOG_INF("HW", "Using cached device type: %s", cachedValue == NvsDeviceValue::X3 ? "X3" : "X4");
    return nvsToDeviceType(cachedValue);
  }

  // No cache yet: use FreeInk's canonical two-pass X3 fingerprint and persist
  // only confirmed results. Inconclusive probes deliberately remain uncached.
  uint8_t score1 = 0;
  uint8_t score2 = 0;
  const freeink::XteinkVerdict verdict = freeink::detectXteinkVerdict(&score1, &score2);
  LOG_INF("HW", "Xteink probe scores: pass1=%u pass2=%u verdict=%u", score1, score2, static_cast<unsigned>(verdict));

  if (verdict == freeink::XteinkVerdict::X3Confirmed) {
    writeNvsDeviceValue(NVS_KEY_DEV_CACHED, NvsDeviceValue::X3);
    return HalGPIO::DeviceType::X3;
  }

  if (verdict == freeink::XteinkVerdict::X4Confirmed) {
    writeNvsDeviceValue(NVS_KEY_DEV_CACHED, NvsDeviceValue::X4);
    return HalGPIO::DeviceType::X4;
  }

  // Conservative fallback for first boot with inconclusive probes.
  return HalGPIO::DeviceType::X4;
}

}  // namespace

// Touch controllers whose INT pulses while a report is pending: GT911 (unless the
// INT-wake build owns the pin as a level wake source) and the Picco TMA525C.
#define CROSSPOINT_TOUCH_EDGE_LATCH ((FREEINK_TOUCH_GT911 && !FREEINK_GT911_INT_WAKE) || FREEINK_TOUCH_TMA525C)

#if CROSSPOINT_TOUCH_EDGE_LATCH
namespace {
// Set by the ISR, cleared by consumeTouchEdge() in one atomic exchange so an
// edge arriving between the read and the clear is never lost.
std::atomic<bool> s_touchEdge{false};
bool s_touchEdgeAttached = false;
void IRAM_ATTR onTouchEdge() { s_touchEdge.store(true, std::memory_order_relaxed); }
}  // namespace
#endif

bool HalGPIO::consumeTouchEdge() {
#if CROSSPOINT_TOUCH_EDGE_LATCH
  return s_touchEdge.exchange(false, std::memory_order_relaxed);
#else
  return false;
#endif
}

bool HalGPIO::touchEdgeLatched() const {
#if CROSSPOINT_TOUCH_EDGE_LATCH
  return s_touchEdgeAttached;
#else
  return false;
#endif
}

#if CROSSPOINT_TOUCH_EDGE_LATCH
void HalGPIO::armTouchSleepWake() {
  if (!touchEdgeLatched()) return;
  const auto pin = static_cast<gpio_num_t>(BoardConfig::ACTIVE.touch.irq);
  gpio_intr_disable(pin);
  gpio_wakeup_enable(pin, GPIO_INTR_LOW_LEVEL);
}

void HalGPIO::disarmTouchSleepWake() {
  if (!touchEdgeLatched()) return;
  const auto pin = static_cast<gpio_num_t>(BoardConfig::ACTIVE.touch.irq);
  gpio_wakeup_disable(pin);
  gpio_set_intr_type(pin, GPIO_INTR_ANYEDGE);
  gpio_intr_enable(pin);
  // A report that arrived meanwhile holds INT low and brings no further edge.
  if (gpio_get_level(pin) == 0) s_touchEdge.store(true, std::memory_order_relaxed);
}
#else
void HalGPIO::armTouchSleepWake() {}
void HalGPIO::disarmTouchSleepWake() {}
#endif

void HalGPIO::begin() {
#if FREEINK_MCU_C3
  _deviceType = detectDeviceTypeWithFingerprint();
  BoardConfig::selectDevice(deviceIsX3() ? BoardConfig::Board::XteinkX3 : BoardConfig::Board::XteinkX4);

  // Resolve the per-batch controller before SPI owns the display pins. FreeInk
  // checks the OEM hw_calib/screenType value first, then falls back to its
  // two-pass display-bus probe. X3's facade keys panel selection off the sibling
  // board profile, so preserve a detected UC8279 through setDisplayX3().
  freeink::applyXteinkDisplayController();
  if (deviceIsX3() && BoardConfig::ACTIVE.displayController == BoardConfig::DisplayController::UC8279) {
    BoardConfig::selectDevice(BoardConfig::Board::XteinkX3Uc8279);
  }

  SPI.begin(EPD_SCLK, SPI_MISO, EPD_MOSI, EPD_CS);

  if (deviceIsX4()) {
    pinMode(BAT_GPIO0, INPUT);
    pinMode(UART0_RXD, INPUT);
  }
#else
  _deviceType = DeviceType::X4;
#endif
  if (BoardConfig::ACTIVE.usbDetect >= 0 && !BoardConfig::ACTIVE.usbDetectActiveHigh) {
    pinMode(BoardConfig::ACTIVE.usbDetect, INPUT_PULLUP);
  }
  inputMgr.begin();
#if CROSSPOINT_TOUCH_EDGE_LATCH
  // Latch the touch INT edge so the idle loop can end its sleep slice on a
  // touch (consumeTouchEdge), as it does on a button.
  {
    const auto controller = BoardConfig::ACTIVE.touch.controller;
    bool latch = false;
#if FREEINK_TOUCH_GT911 && !FREEINK_GT911_INT_WAKE
    latch |= controller == BoardConfig::TouchController::Gt911;
#endif
#if FREEINK_TOUCH_TMA525C
    latch |= controller == BoardConfig::TouchController::Tma525c;
#endif
    if (latch && inputMgr.hasTouch() && BoardConfig::ACTIVE.touch.irq >= 0) {
      attachInterrupt(digitalPinToInterrupt(BoardConfig::ACTIVE.touch.irq), onTouchEdge, CHANGE);
      s_touchEdgeAttached = true;
    }
  }
#endif
#if FREEINK_DEVICE_LILYGO
  // T5S3 IO48 key sits behind the PCA9535 expander. Mirrors BoardT5S3::begin(), which also
  // re-inits I2C/SPI and is unsafe to call here. inputMgr.begin() has started Wire.
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3) {
    BoardT5S3::setPca9535PinMode(PCA9535_IO12_BUTTON, INPUT);
    InputManager::setButtonHook(
        []() -> uint8_t { return BoardT5S3::readButton() ? static_cast<uint8_t>(1U << InputManager::BTN_DOWN) : 0; });
  }
#endif
}

void HalGPIO::update() {
  inputMgr.update();
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
  tapPressEdge = false;
  if (tapPhase == 2) {
    tapPhase = 0;
  } else if (tapPhase == 1 && millis() - tapDownMs >= tapHoldMs) {
    tapPhase = 2;
  }
#endif

  // Serial-injected buttons: edges live for exactly one update() frame, and a
  // press never starts in the frame its predecessor releases in, so activities
  // see the same press → hold → release cadence real buttons produce.
  injectPressEdge = false;
  injectReleaseEdge = false;
  if (injectActive) {
    if (millis() - injectedPressStart >= injectedHoldMs) {
      injectActive = false;
      injectReleaseEdge = true;
    }
  } else if (pendingInjectButton != 0xFF) {
    injectedButton = pendingInjectButton;
    injectedHoldMs = pendingInjectHoldMs;
    pendingInjectButton = 0xFF;
    injectedPressStart = millis();
    injectActive = true;
    injectPressEdge = true;
  }

  // Injected touch gestures fire for exactly one update() frame.
  activeTouch = pendingTouch;
  pendingTouch = InjectTouch::None;

  const uint8_t pageButtons = inputMgr.capacitivePageButtonMask();
  capacitivePagePressed = (pageButtons & ~previousCapacitivePageButtons) != 0;
  previousCapacitivePageButtons = pageButtons;

  // Track the CHARGING state, not the raw detect pin: boards with no usbDetect
  // GPIO would otherwise never report an edge, and main.cpp uses this edge to
  // repaint the battery icon when the cable goes in or out.
  const bool connected = isCharging();
  usbStateChanged = (connected != lastUsbConnected);
  lastUsbConnected = connected;
}

void HalGPIO::injectButton(uint8_t buttonIndex, unsigned long holdMs) {
  pendingInjectButton = buttonIndex;
  pendingInjectHoldMs = holdMs;
}

void HalGPIO::injectTouchTap(float nx, float ny) {
  pendingTouch = InjectTouch::Tap;
  injTouchX1 = nx;
  injTouchY1 = ny;
}

void HalGPIO::injectTouchLongPress(float nx, float ny) {
  pendingTouch = InjectTouch::LongPress;
  injTouchX1 = nx;
  injTouchY1 = ny;
}

void HalGPIO::injectSwipe(float nx1, float ny1, float nx2, float ny2) {
  pendingTouch = InjectTouch::Swipe;
  injTouchX1 = nx1;
  injTouchY1 = ny1;
  injTouchX2 = nx2;
  injTouchY2 = ny2;
}

bool HalGPIO::wasUsbStateChanged() const { return usbStateChanged; }

// A masked button is invisible to the normal queries — injection included, so a
// serial-injected press of that button exercises the same dispatcher path the
// real key does instead of a route the hardware no longer has.
bool HalGPIO::isPressed(uint8_t buttonIndex) const {
  if (masked(buttonIndex)) return false;
  return inputMgr.isPressed(buttonIndex) || (injectActive && injectedButton == buttonIndex);
}

void HalGPIO::prepareForDeepSleep() {
  if (!inputMgr.prepareForDeepSleep()) LOG_ERR("GPIO", "Failed to put touch controller to sleep");
}

bool HalGPIO::wasPressed(uint8_t buttonIndex) const {
  if (masked(buttonIndex)) return false;
  return inputMgr.wasPressed(buttonIndex) || (injectPressEdge && injectedButton == buttonIndex);
}

bool HalGPIO::wasAnyPressed() const { return inputMgr.wasAnyPressed() || injectPressEdge; }

bool HalGPIO::wasReleased(uint8_t buttonIndex) const {
  if (masked(buttonIndex)) return false;
  return inputMgr.wasReleased(buttonIndex) || (injectReleaseEdge && injectedButton == buttonIndex);
}

bool HalGPIO::wasAnyReleased() const { return inputMgr.wasAnyReleased() || injectReleaseEdge; }

// Raw (unmasked) accessors for the configurable-button dispatcher: it owns the
// masked button's edges, physical or injected.
bool HalGPIO::rawIsPressed(uint8_t buttonIndex) const {
  return inputMgr.isPressed(buttonIndex) || (injectActive && injectedButton == buttonIndex);
}

bool HalGPIO::rawWasPressed(uint8_t buttonIndex) const {
  return inputMgr.wasPressed(buttonIndex) || (injectPressEdge && injectedButton == buttonIndex);
}

bool HalGPIO::rawWasReleased(uint8_t buttonIndex) const {
  return inputMgr.wasReleased(buttonIndex) || (injectReleaseEdge && injectedButton == buttonIndex);
}

unsigned long HalGPIO::getHeldTime() const {
  const unsigned long real = inputMgr.getHeldTime();
  if (!injectActive && !injectReleaseEdge) return real;
  const unsigned long injected = millis() - injectedPressStart;
  return injected > real ? injected : real;
}

bool HalGPIO::rawInputActive() {
  if (inputMgr.isPowerButtonPhysicallyPressed()) return true;
#if FREEINK_DEVICE_LILYGO
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3 && BoardT5S3::readButton()) return true;
#endif
  // XteinkAdcLadder profiles hold ladder button numbers in these fields, not GPIOs.
  if (BoardConfig::ACTIVE.inputStyle != BoardConfig::InputStyle::XteinkAdcLadder) {
    const int8_t pins[] = {BoardConfig::ACTIVE.input.back, BoardConfig::ACTIVE.input.confirm,
                           BoardConfig::ACTIVE.input.left, BoardConfig::ACTIVE.input.right,
                           BoardConfig::ACTIVE.input.up,   BoardConfig::ACTIVE.input.down};
    for (const int8_t pin : pins) {
      if (pin >= 0 && digitalRead(pin) == LOW) return true;
    }
  }
  return inputMgr.isAdcLadderPhysicallyPressed();
}

unsigned long HalGPIO::getPowerButtonHeldTime() const { return inputMgr.getPowerButtonHeldTime(); }

bool HalGPIO::hasHomeKey() const { return BoardConfig::hasHomeKey(); }

bool HalGPIO::wasHomeKeyPressed() const { return inputMgr.wasHomeKeyPressed(); }

bool HalGPIO::wasHomeKeyTapped() const { return inputMgr.wasHomeKeyTapped(); }

bool HalGPIO::hasToggleSwitch() const { return inputMgr.hasToggleSwitch(); }

bool HalGPIO::isToggleSwitchOn() const { return inputMgr.isToggleSwitchOn(); }

bool HalGPIO::wasHomeKeyLongPressed() const { return inputMgr.wasHomeKeyLongPressed(); }

bool HalGPIO::wasTouchTap(float& nx, float& ny) const {
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
  if (tapPhase == 2) {
    nx = tapNx;
    ny = tapNy;
    return true;
  }
#endif
  if (activeTouch == InjectTouch::Tap) {
    nx = injTouchX1;
    ny = injTouchY1;
    return true;
  }
  return inputMgr.wasTouchTap(nx, ny);
}

bool HalGPIO::wasTouchDown(float& nx, float& ny) const {
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
  if (tapPressEdge) {
    nx = tapNx;
    ny = tapNy;
    return true;
  }
#endif
  return inputMgr.wasTouchPressedAt(nx, ny);
}

bool HalGPIO::wasTouchReleased() const {
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
  if (tapPhase != 0) return tapPhase == 2;
#endif
  // An injected tap is a full contact: report its release edge too.
  return (inputMgr.wasTouchReleased()) || activeTouch == InjectTouch::Tap;
}

bool HalGPIO::isTouchTapCandidate(float& nx, float& ny, unsigned long& heldMs) const {
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
  if (tapPhase == 1) {
    nx = tapNx;
    ny = tapNy;
    heldMs = millis() - tapDownMs;
    return true;
  }
#endif
  return inputMgr.isTouchTapCandidate(nx, ny, heldMs);
}

bool HalGPIO::isTouchHeldAt(float& nx, float& ny) const {
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
  if (tapPhase == 1) {
    nx = tapNx;
    ny = tapNy;
    return true;
  }
#endif
  return inputMgr.isTouchHeldAt(nx, ny);
}

bool HalGPIO::wasTouchLongPress(float& nx, float& ny) const {
  if (activeTouch == InjectTouch::LongPress) {
    nx = injTouchX1;
    ny = injTouchY1;
    return true;
  }
  return inputMgr.wasTouchLongPress(nx, ny);
}

void HalGPIO::suppressTouchContact() {
  inputMgr.suppressTouchContact();
  activeTouch = InjectTouch::None;  // an injected gesture is consumed the same way
}

unsigned long HalGPIO::lastTouchHeldMs() const {
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
  if (tapPhase == 2) return tapHoldMs;
#endif
  return inputMgr.lastTouchHeldMs();
}

bool HalGPIO::wasSwipe(float& nxStart, float& nyStart, float& nxEnd, float& nyEnd) const {
  if (activeTouch == InjectTouch::Swipe) {
    nxStart = injTouchX1;
    nyStart = injTouchY1;
    nxEnd = injTouchX2;
    nyEnd = injTouchY2;
    return true;
  }
  return inputMgr.wasSwipe(nxStart, nyStart, nxEnd, nyEnd);
}

bool HalGPIO::wasTouchActivity() const {
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
  if (tapPhase != 0) return true;
#endif
  // Touch injected over the serial debug channel is still someone driving the device.
  return activeTouch != InjectTouch::None || inputMgr.wasTouchActivity();
}

void HalGPIO::setSharedConfirmPowerShortPressEmitsPower(const bool enabled) {
  InputManager::setSharedConfirmPowerShortPressEmitsPower(enabled);
}

bool HalGPIO::hasEdgeSideButtons() const {
  return BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3Uc8279 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4Pro ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4Classic;
}

bool HalGPIO::isXteinkDevice() const {
  return BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3Uc8279 ||
         BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4;
}

bool HalGPIO::verifyPowerButtonWakeup(const unsigned long minimumHoldMs) {
  // M5Paper v1.1: the classic ESP32's reset-to-setup() latency exceeds a normal
  // wheel click, so a click wake is always released before this samples and
  // verification would re-sleep on every wake. Its wheel has hard external
  // pull-ups, so the ghost-wake debounce this implements is not needed.
  if (BoardConfig::isPaperMono() || BoardConfig::isM5PaperV11() || BoardConfig::isMetalioEInk4() ||
      BoardConfig::ACTIVE.input.power < 0) {
    return true;
  }

  constexpr unsigned long POWER_WAKE_STABILITY_MS = 10;
  const bool heldAtFirstSample = inputMgr.isPowerButtonPhysicallyPressed();
  const unsigned long sampleStart = millis();
  inputMgr.update();
  while (millis() - sampleStart < POWER_WAKE_STABILITY_MS || inputMgr.isDebouncePending()) {
    delay(1);
    inputMgr.update();
  }
  if (!heldAtFirstSample || !inputMgr.isPowerButtonPhysicallyPressed()) return false;

  while (millis() < minimumHoldMs && inputMgr.isPowerButtonPhysicallyPressed()) delay(5);
  return inputMgr.isPowerButtonPhysicallyPressed();
}

namespace {
// Cached BQ25896 status register (REG0B). Both charging questions below come
// from this one byte, so it is read once per interval rather than once per
// question -- this is I2C on a bus shared with the panel PMIC.
#if !FREEINK_DEVICE_PICCO
bool readChargerStatusCached(uint8_t& out) {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.chargerAddr == 0) return false;

  static unsigned long lastPollMs = 0;
  static uint8_t cachedStatus = 0;
  static bool cachedOk = false;

  const unsigned long now = millis();
  if (lastPollMs != 0 && now - lastPollMs < HalGPIO::CHARGE_POLL_MS) {
    out = cachedStatus;
    return cachedOk;
  }
  lastPollMs = now;

  constexpr uint8_t BQ25896_REG_STATUS = 0x0B;
  TwoWire& bus =
#if SOC_I2C_NUM > 1
      (g.i2cBus == 1) ? Wire1 :
#endif
                      Wire;
  bus.beginTransmission(g.chargerAddr);
  bus.write(BQ25896_REG_STATUS);
  cachedOk = bus.endTransmission(false) == 0 && bus.requestFrom(static_cast<int>(g.chargerAddr), 1) == 1;
  if (cachedOk) cachedStatus = bus.read();
  out = cachedStatus;
  return cachedOk;
}

#endif
}  // namespace

bool HalGPIO::isCharging() const {
#if FREEINK_DEVICE_PICCO
  return powerManager.getPiccoBatteryStatus().externalPower;
#else
  // A dedicated detect pin is instant and authoritative wherever a board has one.
  if (BoardConfig::ACTIVE.usbDetect >= 0) {
    return digitalRead(BoardConfig::ACTIVE.usbDetect) == HIGH;
  }

  // Prefer PG_STAT (power good) over the charger's CHRG_STAT. The question the
  // battery icon answers is "am I on the cable?", and CHRG_STAT cannot answer
  // it: once the pack tops off, the charger moves to 0b11 (termination done)
  // and BatteryMonitor::isCharging() -- which only accepts pre-charge (0b01) or
  // fast-charge (0b10) -- goes false while the cable is still plugged in. On
  // this board that is the NORMAL resting state, so the icon would spend most
  // of its plugged-in life looking exactly like an unplugged one. PG_STAT stays
  // set for as long as valid external power is present (verified on hardware:
  // it survives even an EN_HIZ input disconnect), which is what a phone's
  // charging glyph reports too.
  constexpr uint8_t BQ25896_PG_STAT = 1u << 2;
  uint8_t status = 0;
  if (readChargerStatusCached(status)) {
    return (status & BQ25896_PG_STAT) != 0;
  }

  // No charger IC (or the read failed): fall back to the gauge's own view.
  static const BatteryMonitor chargeMonitor;
  return chargeMonitor.isCharging();
#endif
}

bool HalGPIO::enterChargerShipMode() const {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.chargerAddr == 0) return false;
  if (g.chargerType == BoardConfig::ChargerType::Sgm41562) return BatteryMonitor::enterShipMode();
  // REG09: bit 5 BATFET_DIS (ship mode), bit 3 BATFET_DLY (wait tSM_DLY ~10 s
  // before opening -- cleared so the cut is immediate), bit 2 BATFET_RST_EN
  // (left as-is). Read-modify-write so the ICO / timer bits survive.
  constexpr uint8_t BQ25896_REG_CTRL = 0x09;
  constexpr uint8_t BQ25896_BATFET_DIS = 1u << 5;
  constexpr uint8_t BQ25896_BATFET_DLY = 1u << 3;
  TwoWire& bus =
#if SOC_I2C_NUM > 1
      (g.i2cBus == 1) ? Wire1 :
#endif
                      Wire;
  bus.beginTransmission(g.chargerAddr);
  bus.write(BQ25896_REG_CTRL);
  if (bus.endTransmission(false) != 0 || bus.requestFrom(static_cast<int>(g.chargerAddr), 1) != 1) {
    LOG_ERR("PWR", "Ship mode: charger REG09 read failed");
    return false;
  }
  uint8_t reg09 = bus.read();
  reg09 = static_cast<uint8_t>((reg09 | BQ25896_BATFET_DIS) & ~BQ25896_BATFET_DLY);
  bus.beginTransmission(g.chargerAddr);
  bus.write(BQ25896_REG_CTRL);
  bus.write(reg09);
  if (bus.endTransmission() != 0) {
    LOG_ERR("PWR", "Ship mode: charger REG09 write failed");
    return false;
  }
  return true;
}

bool HalGPIO::isChargeComplete() const {
#if FREEINK_DEVICE_PICCO
  return powerManager.getPiccoBatteryStatus().chargeComplete;
#else
  constexpr uint8_t BQ25896_PG_STAT = 1u << 2;
  constexpr uint8_t BQ25896_CHRG_DONE = 0x03;  // CHRG_STAT bits [4:3]
  uint8_t status = 0;
  if (!readChargerStatusCached(status)) return false;
  return (status & BQ25896_PG_STAT) != 0 && ((status >> 3) & 0x03) == BQ25896_CHRG_DONE;
#endif
}

bool HalGPIO::isUsbConnected() const {
#if FREEINK_DEVICE_PICCO
  return powerManager.getPiccoBatteryStatus().externalPower;
#else
  if (!deviceIsX3() && BoardConfig::ACTIVE.usbDetect >= 0) {
    return digitalRead(BoardConfig::ACTIVE.usbDetect) == (BoardConfig::ACTIVE.usbDetectActiveHigh ? HIGH : LOW);
  }
  // X3 uses GPIO20 for I2C, not USB detection. Boards without a digital
  // USB-detect line (e.g. Sticky, whose PWR_IN_VOLT is an analog
  // divider): infer external power from charging state instead. BatteryMonitor
  // picks the board's best source — charger IC status, gauge Current() sign, or
  // a /STAT pin — and reports false on boards with no battery telemetry at all.
  // A charger IC that reports its input rail (BQ25896, SGM41562, M5 PMIC)
  // answers directly; otherwise infer from charging state, where charge
  // termination at 100% reads as "not connected".
  static const BatteryMonitor battery;
  bool known = false;
  const bool present = battery.isExternalPowerPresent(&known);
  if (known) return present;
  return battery.isCharging();
#endif
}

bool HalGPIO::coldBootImpliesPowerButton() const {
  // Xteink-style power topology: the power button energizes the rail until
  // firmware latches it, so a no-USB POWERON can only be a still-held button
  // boot, and plugging USB into an off device should charge-sleep, not boot.
  // Everything else boots on any cold boot: boards with no USB detection at
  // all (M5Paper v1.1, PaperColor, Murphy, de-link) would misread USB and
  // post-flash boots as battery button boots, and STAT-only boards like the
  // EEGO A4 misread them the same way once the charger terminates at 100%
  // (STAT inactive reads as "no USB").
  // The Metalio sleeps powered off and only its button turns it back on.
  return isXteinkDevice() || BoardConfig::isPaperMono() || BoardConfig::isSticky() || BoardConfig::isMetalioEInk4();
}

HalGPIO::WakeupReason HalGPIO::getWakeupReason() const {
  const auto wakeupCause = esp_sleep_get_wakeup_cause();
  const auto resetReason = esp_reset_reason();

  const bool usbConnected = isUsbConnected();

  if (resetReason == ESP_RST_DEEPSLEEP &&
      (wakeupCause == ESP_SLEEP_WAKEUP_GPIO || wakeupCause == ESP_SLEEP_WAKEUP_EXT1)) {
    return WakeupReason::PowerButton;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && !usbConnected &&
      coldBootImpliesPowerButton()) {
    return WakeupReason::PowerButton;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_UNKNOWN && usbConnected) {
    return WakeupReason::AfterFlash;
  }
  if (wakeupCause == ESP_SLEEP_WAKEUP_UNDEFINED && resetReason == ESP_RST_POWERON && usbConnected) {
    return WakeupReason::AfterUSBPower;
  }
  return WakeupReason::Other;
}
