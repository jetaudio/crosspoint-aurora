#pragma once

#include <cstdint>

// Where the device was when it last lost power.
//
// A battery power cut erases RAM and the RTC domain, and the console and SD
// card are already down on the way into sleep, so nothing the sleep or wake
// path does survives one. This keeps a single byte in NVS (flash) naming the
// last step reached. The next boot reads it back before writing its own first
// step and the BOOT row of battery.csv reports it in the `prev` column, so a
// cold boot (rst=1) says whether the cut came while running, during the sleep
// teardown, while asleep, or part-way through a wake boot.
namespace PowerTrace {

enum Stage : uint8_t {
  Unknown = 0,  // no trace stored yet
  Running = 1,  // setup finished; the device is awake

  // Going to sleep.
  SleepRequested = 10,   // enterDeepSleep() entered
  SleepScreenDone = 11,  // sleep screen painted, state saved
  SleepLatchHeld = 12,   // startDeepSleep(): storage unmounted, power latch held
  SleepRailsDown = 13,   // switched rails cut
  SleepArming = 14,      // about to arm the wake pin and stop the chip: asleep from here

  // Booting.
  BootStart = 20,       // first code of setup(), power latch asserted
  BootInputReady = 21,  // buttons, touch, charger up
  BootWakeJudged = 22,  // wake press classified
  BootStorageUp = 23,   // SD card mounted
  BootSettings = 24,    // settings loaded
  BootDisplay = 25,     // panel and fonts up
};

// Read the stage the previous session ended on, then record BootStart. Call
// once, first thing in setup().
void begin();
// Record a step. A repeat of the current stage writes nothing.
void mark(Stage stage);
// The stage the previous session ended on (Unknown before begin()).
uint8_t previous();

}  // namespace PowerTrace
