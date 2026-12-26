#pragma once

#include <Arduino.h>
#include <BatteryMonitor.h>
#include <InputManager.h>
#include <Logging.h>
#include <freertos/semphr.h>

#include <cassert>

#include "HalGPIO.h"

class HalPowerManager;
extern HalPowerManager powerManager;  // Singleton

class HalPowerManager {
  int normalFreq = 0;  // MHz
  bool isLowPower = false;

  mutable int _batteryCachedPercent = 0;            // Last read battery percentage (0-100)
  mutable unsigned long _batteryLastPollMs = 0;     // Timestamp of last battery read in milliseconds
  mutable uint16_t _batteryCachedMillivolts = 0;    // Last read pack voltage, 0 = never read
  mutable unsigned long _millivoltsLastPollMs = 0;  // Its own timestamp: the two reads are independent
  mutable bool _batteryWasCharging = false;         // Charge state the smoothed ADC percentage was built under

#if FREEINK_DEVICE_PICCO
  mutable BatteryMonitor::Status piccoBatteryStatus_;
  mutable unsigned long piccoBatteryPollMs_ = 0;
  mutable bool piccoBatteryPolled_ = false;
  SemaphoreHandle_t piccoBatteryMutex_ = nullptr;
#endif

  enum LockMode { None, NormalSpeed };
  LockMode currentLockMode = None;
  SemaphoreHandle_t modeMutex = nullptr;  // Protect access to currentLockMode

 public:
#if BOARD_HAS_PSRAM
  static constexpr int LOW_POWER_FREQ = 80;  // MHz
#else
  static constexpr int LOW_POWER_FREQ = 10;  // MHz
#endif
  static constexpr unsigned long IDLE_POWER_SAVING_MS = 3000;  // ms
  static constexpr unsigned long BATTERY_POLL_MS = 1500;       // ms
  // Longest a power-off waits for the keys to come up before giving up on ship
  // mode and sleeping instead.
  static constexpr uint32_t SHIP_MODE_KEY_WAIT_MS = 5000;  // ms

  void begin();

  // Control CPU frequency for power saving
  void setPowerSaving(bool enabled);

  // Setup wake up GPIO and enter deep sleep
  // Should be called inside main loop() to handle the currentLockMode.
  // powerOff: after the same teardown, put the charger into ship mode so the
  // pack is disconnected outright (see HalGPIO::enterChargerShipMode). If the
  // board is still alive afterwards -- no such charger, or running from USB --
  // it continues into ordinary deep sleep.
  // restartForUsbWake: a validated USB wake restarts after normal teardown.
  void startDeepSleep(HalGPIO& gpio, bool powerOff = false, bool restartForUsbWake = false) const;

  // Called at each step of startDeepSleep() with 0 (power latch held), 1
  // (switched rails cut) and 2 (about to arm the wake pin and stop the chip),
  // so the application can leave a trace that survives a power cut.
  using SleepStepHook = void (*)(uint8_t step);
  static void setSleepStepHook(SleepStepHook hook);

#if FREEINK_DEVICE_PICCO
  // While USB powers the device, light-sleep instead of deep sleep (deep sleep
  // cannot observe the charger), calling onStatus whenever the charging state
  // or percentage changes. Returns true when the power button ended the hold,
  // false when USB went away or was never present.
  static bool powerHeldThrough(HalGPIO& gpio, uint16_t durationMs);
  bool holdWhileUsbPowered(HalGPIO& gpio, bool holdToWake, uint16_t thresholdMs,
                           void (*onStatus)(const BatteryMonitor::Status&)) const;
  BatteryMonitor::Status getPiccoBatteryStatus() const;
#endif

  // Get battery percentage (range 0-100)
  uint16_t getBatteryPercentage() const;

  // Pack voltage in millivolts, 0 when the board cannot report one. Needed
  // alongside the percentage because the two disagree near empty: the gauge's
  // 0% is calibrated to its own terminate voltage, while the board browns out
  // when the 3.3 V regulator runs out of headroom -- a higher voltage, and so a
  // NON-zero percentage. Voltage is the quantity that actually predicts the
  // cutoff, so the low-battery shutdown watches both.
  uint16_t getBatteryMillivolts() const;
  // One fresh reading. False when the battery cannot be read, which
  // getBatteryPercentage() reports as its last value or 0.
  bool readBatteryPercentage(uint16_t& percent) const;

  // RAII helper class to manage power saving locks
  // Usage: create an instance of Lock in a scope to disable power saving, for example when running a task that needs
  // full performance. When the Lock instance is destroyed (goes out of scope), power saving will be re-enabled.
  class Lock {
    friend class HalPowerManager;
    bool valid = false;

   public:
    explicit Lock();
    ~Lock();

    // Non-copyable and non-movable
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    Lock(Lock&&) = delete;
    Lock& operator=(Lock&&) = delete;
  };
};
