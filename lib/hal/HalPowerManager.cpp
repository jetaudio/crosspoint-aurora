#include "HalPowerManager.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <PowerManager.h>
#include <WiFi.h>
#include <esp_sleep.h>
#include <soc/soc_caps.h>

#include <cassert>

#include "HalFrontlight.h"
#include "HalGPIO.h"
#include "HalStorage.h"

#if FREEINK_DEVICE_EEGO_A4 || FREEINK_DEVICE_PICCO
#include <HalFrontlight.h>
#endif

#if FREEINK_DEVICE_PICCO
#include <driver/gpio.h>
#endif

#if FREEINK_DEVICE_PAPERMONO
#include <M5Pm1.h>
#endif

HalPowerManager powerManager;  // Singleton instance

// GPIO13 controls the X4 battery latch and the X3 SD power rail on the C3
// Xteink boards. Other boards use it for unrelated signals, including the
// X4 Pro display chip select.
static constexpr gpio_num_t XTEINK_C3_GPIO13 = GPIO_NUM_13;

// The plain active-low GPIO keys of a DigitalButtons board. On the T5 S3 one of
// them can be wired to the BQ25896's /QON, in parallel with the PWR button, and
// bound to Power off -- so the key that asks for ship mode is the very line the
// charger watches to leave it again.
static uint64_t directKeyMask() {
  const auto& b = BoardConfig::ACTIVE;
  if (b.inputStyle != BoardConfig::InputStyle::DigitalButtons) return 0;
  uint64_t mask = 0;
  for (const int8_t pin : {b.input.back, b.input.confirm, b.input.left, b.input.right, b.input.up, b.input.down}) {
    if (pin >= 0) mask |= 1ULL << pin;
  }
  return mask;
}

// Waits until every key in `mask` has read released for KEY_RELEASE_STABLE_MS in
// a row. False if one is still down after maxMs.
static bool waitForKeysReleased(const uint64_t mask, const uint32_t maxMs) {
  constexpr uint32_t KEY_RELEASE_STABLE_MS = 100;
  for (int pin = 0; pin < 64; ++pin) {
    if (mask & (1ULL << pin)) pinMode(pin, INPUT_PULLUP);
  }
  const uint32_t start = millis();
  uint32_t releasedAt = start;
  while (true) {
    bool anyDown = false;
    for (int pin = 0; pin < 64 && !anyDown; ++pin) {
      if ((mask & (1ULL << pin)) && digitalRead(pin) == LOW) anyDown = true;
    }
    const uint32_t now = millis();
    if (anyDown) {
      releasedAt = now;
    } else if (now - releasedAt >= KEY_RELEASE_STABLE_MS) {
      return true;
    }
    if (now - start >= maxMs) return false;
    delay(10);
  }
}

void HalPowerManager::begin() {
  if (BoardConfig::ACTIVE.batteryAdc >= 0) {
    pinMode(BoardConfig::ACTIVE.batteryAdc, INPUT);
  }
  // Board charger setup (Picco SGM41562: stock charge voltage and limits); a
  // no-op on boards without a configurable charger.
  if (BatteryMonitor::configureCharger()) LOG_INF("PWR", "Charger configured");
  normalFreq = getCpuFrequencyMhz();
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
}

void HalPowerManager::setPowerSaving(bool enabled) {
  if (normalFreq <= 0) {
    return;  // invalid state
  }

  auto wifiMode = WiFi.getMode();
  if (wifiMode != WIFI_MODE_NULL) {
    // Wifi is active, force disabling power saving
    enabled = false;
  }

  // Held across the check and the switch: a Lock taken in between would find full speed, do
  // nothing, and then run at LOW_POWER_FREQ until the next key press.
  xSemaphoreTake(modeMutex, portMAX_DELAY);
  const LockMode mode = currentLockMode;

  if (mode == None && enabled && !isLowPower) {
    LOG_DBG("PWR", "Going to low-power mode");
    if (!setCpuFrequencyMhz(LOW_POWER_FREQ)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", LOW_POWER_FREQ);
      xSemaphoreGive(modeMutex);
      return;
    }
    isLowPower = true;

  } else if ((!enabled || mode != None) && isLowPower) {
    LOG_DBG("PWR", "Restoring normal CPU frequency");
    if (!setCpuFrequencyMhz(normalFreq)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", normalFreq);
      xSemaphoreGive(modeMutex);
      return;
    }
    isLowPower = false;
  }

  // Otherwise, no change needed
  xSemaphoreGive(modeMutex);
}

void HalPowerManager::startDeepSleep(HalGPIO& gpio, const bool powerOff, const bool wakeOnHeldButton) const {
  // Unmount the card while it is still powered and its bus is still up. Every
  // sleep write is already done by the time we get here (enterDeepSleep()'s last
  // one is the Quick Resume frame). Must precede BOTH the Xteink GPIO13 drop
  // below and powerDownRailsForSleep(), each of which pulls power out from under
  // the card — and on boards with no SD rail this is the only thing that leaves
  // it idle rather than mounted-and-powered all through sleep.
  Storage.prepareForSleep();

  // Stop the frontlight PWM and latch its pin at the LED's off level. Every
  // caller reaches sleep through here (the reader's sleep gesture, the idle
  // timeout, and setup()'s "woke on USB power, go straight back to sleep"
  // path), and a lit frontlight is the largest single load a sleeping reader
  // can carry, so it is driven off explicitly instead of being left to the pad
  // isolation in deepSleep(). Inert on boards with no frontlight.
  Frontlight.prepareForDeepSleep();
#if FREEINK_DEVICE_EEGO_A4 || FREEINK_DEVICE_PICCO
  // Turn the I2C frontlight off before touch releases the bus.
  Frontlight.setOn(false);
  gpio.prepareForDeepSleep();
#endif

#ifdef ENABLE_SERIAL_LOG
  // Tear down HWCDC so the host sees a clean disconnect and the peripheral
  // doesn't hold power domains that interfere with USB-powered GPIO wake.
  // logSerial is the raw HWCDC reference; Serial is the MySerialImpl proxy
  // (which doesn't expose end()).
  logSerial.end();
#endif

#if !SOC_PM_SUPPORT_EXT1_WAKEUP
  if (gpio.isXteinkDevice()) {
    // GPIO13 gates the battery MOSFET on both Xteink C3 boards; driving it low
    // is the battery power-off (the SDK wake source still handles USB power).
    // Release any surviving pad hold first: hold_en survives deep sleep via
    // the SDK's deepSleep() (esp_sleep_config_gpio_isolate +
    // gpio_deep_sleep_hold_en), and a held pad silently ignores the drive.
    gpio_hold_dis(XTEINK_C3_GPIO13);
    gpio_set_direction(XTEINK_C3_GPIO13, GPIO_MODE_OUTPUT);
    gpio_set_level(XTEINK_C3_GPIO13, 0);
    gpio_hold_en(XTEINK_C3_GPIO13);
  }
#endif

  // Hold every configured power-latch pin HIGH through deep sleep. These are
  // keep-alive enables (the X4 Pro's master peripheral rail on GPIO1, the
  // Sticky's PWR_HOLD/PWR_LOCK): deepSleep() isolates all pads
  // (esp_sleep_config_gpio_isolate), so a latch without an armed hold loses its
  // output driver and floats — on the X4 Pro the latch drops as soon as
  // external power leaves (serial/pogo adapter unplugged), and the next power-
  // button press cold-boots instead of fast-waking. holdPowerRails() asserted
  // the latches at boot but arms no sleep hold; arm it here instead. Skips
  // XTEINK_C3_GPIO13: it IS power.latch0 on the C3 Xteink boards, where the
  // block above drives it LOW on purpose (battery power-off).
  for (const int8_t pin : {BoardConfig::ACTIVE.power.latch0, BoardConfig::ACTIVE.power.latch1}) {
    if (pin < 0 || static_cast<gpio_num_t>(pin) == XTEINK_C3_GPIO13) continue;
    const auto g = static_cast<gpio_num_t>(pin);
    // Release any surviving pad hold first: a held pad silently ignores the
    // drive below (same trap as the GPIO13 block above).
    gpio_hold_dis(g);
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);
    gpio_hold_en(g);
  }

  // Cut the gated peripheral rails (touch/SD/EPD on boards like the Sticky) and
  // hold the enables off through deep sleep — otherwise the GT911 and SD card
  // stay powered all through "off" and drain the battery. No-op on boards with
  // no switched rails (X4/X3). Trade-off: no touch-to-wake; wake is the power
  // button. Must run after display.deepSleep() so the panel controller gets its
  // deep-sleep command while its rail is still up (enterDeepSleep() in main.cpp
  // guarantees that ordering).
  freeink::PowerManager::powerDownRailsForSleep();

#if FREEINK_DEVICE_PAPERMONO
  // Its power button is behind the M5PM1 PMIC rather than an ESP GPIO, so
  // normal GPIO deep sleep would have no wake source. Ask the PMIC to shut the
  // device down; a button click then restarts it through a cold boot.
  if (freeink::m5pm1::requestShutdown()) {
    delay(1000);  // allow the PMIC firmware time to drop power
  }
#endif
#if FREEINK_DEVICE_METALIO_EINK4
  // Deep sleep leaves the board, 4G modem and audio module powered, so cut
  // power instead; the button cold-boots it. Returns only on USB power.
  freeink::metalio::powerOff();
#endif

  if (powerOff) {
    // Everything above has already parked the panel, the card and the rails, so
    // the state on the pack side is the same one a sleep would leave. On
    // battery the write below is the last thing this boot executes. The delay
    // covers the BATFET turn-off time; if we are still here after it the board
    // is on USB (or has no such charger) and sleeps normally instead.
    //
    // Never open the BATFET while a key is down. A key wired to /QON (T5 S3,
    // next to the PWR button) that is released mid-teardown and pressed again
    // would be LOW at the moment of the write: the charger counts that press
    // toward its ship-mode exit and closes the BATFET again a fraction of a
    // second later. The rail dips instead of dying, and the ESP either rides
    // through it into a deep sleep only BOOT can wake, or comes out of the dip
    // without a clean reset -- either way it looks hung until RST.
    const uint64_t keys = directKeyMask();
    const bool keysReleased = waitForKeysReleased(keys, SHIP_MODE_KEY_WAIT_MS);
    if (keysReleased && gpio.enterChargerShipMode()) {
      delay(500);
    }
    // Still alive: USB power, no charger, a key held throughout, or the charger
    // left ship mode on its own. Let the keys wake this sleep as well as BOOT,
    // so the button that just asked for "off" can also bring the board back --
    // but only once released, or a held key would wake it on the spot.
    if (keysReleased) freeink::PowerManager::setExtraWakePins(keys);
  }

  if (wakeOnHeldButton) {
    freeink::PowerManager::armPowerButtonWakeup();
    freeink::PowerManager::deepSleep();
  }
  // Waits for the power button to be physically released (so holding it doesn't
  // immediately wake the device again), then arms the wake source and sleeps.
  freeink::PowerManager::deepSleepUntilPowerButton();
}

#if FREEINK_DEVICE_PICCO
// ponytail: 30 s poll; the SGM41562 status is I2C-only, so USB unplug and
// charge progress are only seen when the timer fires.
static constexpr uint64_t USB_HOLD_POLL_US = 30ULL * 1000 * 1000;

bool HalPowerManager::holdWhileUsbPowered(HalGPIO& gpio, void (*onStatus)(bool charging, uint16_t percent)) const {
  if (!gpio.isUsbConnected()) return false;
  LOG_DBG("PWR", "USB power present, holding in light sleep");
  const auto powerPin = static_cast<gpio_num_t>(BoardConfig::ACTIVE.input.power);
  // The press that requested sleep may still be down; it must not end the hold.
  while (digitalRead(powerPin) == LOW) delay(10);  // Picco power button is active-low
  const BatteryMonitor battery;
  int lastCharging = -1;
  int lastPercent = -1;
  while (gpio.isUsbConnected()) {
    const bool charging = battery.isCharging();
    const uint16_t percent = getBatteryPercentage();
    if (static_cast<int>(charging) != lastCharging || percent != lastPercent) {
      lastCharging = charging;
      lastPercent = percent;
      onStatus(charging, percent);
    }
    esp_sleep_enable_timer_wakeup(USB_HOLD_POLL_US);
    gpio_wakeup_enable(powerPin, GPIO_INTR_LOW_LEVEL);
    esp_sleep_enable_gpio_wakeup();
    esp_light_sleep_start();
    gpio_wakeup_disable(powerPin);
    // gpio_wakeup_disable() keeps the LOW_LEVEL type, and a later pinMode() would
    // enable it as an interrupt that storms while the button is held.
    gpio_set_intr_type(powerPin, GPIO_INTR_DISABLE);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    if (digitalRead(powerPin) == LOW) return true;
  }
  return false;
}
#endif

uint16_t HalPowerManager::getBatteryPercentage() const {
  static const BatteryMonitor battery;

  // A BQ27220 derives its percentage from RemainingCapacity / FullChargeCapacity,
  // and FullChargeCapacity is only corrected by a qualifying learning cycle. On a
  // pack that has never run one the divisor stays at the DESIGN capacity, so a
  // fully charged battery lands a couple of points short and the reader can never
  // display 100%. Measured on the LilyGo T5 S3: RemainingCapacity 1462 mAh against
  // a FullChargeCapacity of 1500 mAh = 97.5%, reported as 98% -- with the charger
  // simultaneously reporting charge termination, i.e. the pack IS full.
  //
  // Trust the charger over the gauge's arithmetic for that one case: when the
  // charge controller says it has terminated, the battery is full by the only
  // definition the hardware has.
  if (gpio.isChargeComplete()) {
    return 100;
  }

  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    const unsigned long now = millis();
    if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
      return _batteryCachedPercent;
    }

    _batteryLastPollMs = now;
    uint16_t percent = 0;
    if (!battery.readPercentageChecked(percent)) {
      return _batteryCachedPercent;
    }
    _batteryCachedPercent = percent;
    return _batteryCachedPercent;
  }

  // smooth the battery %.
  if (_batteryCachedPercent == 0) {
    _batteryCachedPercent = 10 * battery.readPercentage();
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + battery.readPercentage() * 10) / 10;
  }
  return _batteryCachedPercent / 10;
}

uint16_t HalPowerManager::getBatteryMillivolts() const {
  static const BatteryMonitor battery;
  const unsigned long now = millis();
  if (_millivoltsLastPollMs != 0 && (now - _millivoltsLastPollMs) < BATTERY_POLL_MS) {
    return _batteryCachedMillivolts;
  }
  _millivoltsLastPollMs = now;
  const auto status = battery.readStatus();
  if (status.millivoltsKnown) {
    _batteryCachedMillivolts = status.millivolts;
  }
  return _batteryCachedMillivolts;
}

HalPowerManager::Lock::Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  // Current limitation: only one lock at a time
  if (powerManager.currentLockMode != None) {
    LOG_ERR("PWR", "Lock already held, ignore");
    valid = false;
  } else {
    powerManager.currentLockMode = NormalSpeed;
    valid = true;
  }
  xSemaphoreGive(powerManager.modeMutex);
  if (valid) {
    // Immediately restore normal CPU frequency if currently in low-power mode
    powerManager.setPowerSaving(false);
  }
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  if (valid) {
    powerManager.currentLockMode = None;
  }
  xSemaphoreGive(powerManager.modeMutex);
}
