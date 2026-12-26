#include <Arduino.h>
#include <BatteryMonitor.h>
#include <BlePageTurner.h>
#include <BoardConfig.h>
#include <Wire.h>
#if FREEINK_DEVICE_LILYGO
#include <BoardT5S3.h>
#endif
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <Logging.h>
#include <PowerManager.h>
#include <Preferences.h>
#include <SPI.h>
#include <TrustedTime.h>
#include <VectorFontSupport.h>
#include <WiFi.h>
#include <XteinkDetect.h>
#ifdef CROSSPOINT_PACKED_BUILTIN_FONTS
#include <BuiltinFontsShared.generated.h>
#else
// Builds and runs, but without the shared tables and compact glyph records.
#warning "share_builtin_tables.py did not run; built-in fonts are unpacked and use more flash"
#include <builtinFonts/all.h>
#endif
#if FREEINK_CAP_TOUCH
#include <esp_sleep.h>
#include <esp_sntp.h>
#endif
#include <esp_heap_caps.h>
#include <esp_wifi.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include "BatteryLog.h"
#include "ConfigurableKeys.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "KOReaderCredentialStore.h"
#include "LcpPassphraseStore.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "OpdsTokenStore.h"
#include "PowerTrace.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SettingsList.h"
#include "SystemFont.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/CrossPointWebServer.h"
#include "platform/UsbSerialJtagHandoff.h"
#include "sync/SyncEngine.h"
#include "util/ButtonNavigator.h"
#include "util/PluginEvents.h"
#include "util/ScreenOrientation.h"
#include "util/ScreenshotUtil.h"
#include "util/SlideSwitch.h"
#include "util/TaskWatchdog.h"
#include "util/Timezones.h"

#if CROSSPOINT_VECTOR_FONTS
// Rendering (incl. FreeType TTF rasterization) runs on the Arduino loop task.
// The default 8 KB stack overflows inside FreeType's FT_Open_Face / variable-font
// parsing. This runtime override applies even with the prebuilt (dio_opi) core,
// where CONFIG_ARDUINO_LOOP_STACK_SIZE from sdkconfig is baked in and ignored.
// Vector-font boards only: without TTF the stock loop stack has always sufficed,
// and non-PSRAM boards need the 16KB back in DRAM.
SET_LOOP_TASK_STACK_SIZE(24 * 1024)
#endif

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getTtfFonts());
static unsigned long allowSleepAt = 0;

// Debug hook: CMD:WIFI:<ssid>:<password> over serial joins WiFi and starts
// the web server directly, bypassing on-device button navigation. Useful for
// exercising the web server (e.g. reproducing network-related bugs) without
// physical access to the device.
static bool debugWifiConnecting = false;
static unsigned long debugWifiStartedAt = 0;
// A join that has not finished by then is a bad network or credentials; the
// hook gives up so the device can return to its normal sleep behavior.
static constexpr unsigned long kWifiDebugConnectTimeoutMs = 30000;
static std::unique_ptr<CrossPointWebServer> debugWebServer;

// Fonts
#if !FREEINK_DEVICE_PICCO
EpdFont notosans14RegularFont(&notosans_14_regular);
EpdFont notosans14BoldFont(&notosans_14_bold);
EpdFont notosans14ItalicFont(&notosans_14_italic);
EpdFont notosans14BoldItalicFont(&notosans_14_bolditalic);
EpdFontFamily notosans14FontFamily(14, &notosans14RegularFont, &notosans14BoldFont, &notosans14ItalicFont,
                                   &notosans14BoldItalicFont);
#ifndef OMIT_FONTS
EpdFont notosans12RegularFont(&notosans_12_regular);
EpdFont notosans12BoldFont(&notosans_12_bold);
EpdFont notosans12ItalicFont(&notosans_12_italic);
EpdFont notosans12BoldItalicFont(&notosans_12_bolditalic);
EpdFontFamily notosans12FontFamily(12, &notosans12RegularFont, &notosans12BoldFont, &notosans12ItalicFont,
                                   &notosans12BoldItalicFont);
EpdFont notosans16RegularFont(&notosans_16_regular);
EpdFont notosans16BoldFont(&notosans_16_bold);
EpdFont notosans16ItalicFont(&notosans_16_italic);
EpdFont notosans16BoldItalicFont(&notosans_16_bolditalic);
EpdFontFamily notosans16FontFamily(16, &notosans16RegularFont, &notosans16BoldFont, &notosans16ItalicFont,
                                   &notosans16BoldItalicFont);
#endif  // OMIT_FONTS
#endif  // !FREEINK_DEVICE_PICCO
#ifndef OMIT_FONTS
EpdFont notosans18RegularFont(&notosans_18_regular);
EpdFont notosans18BoldFont(&notosans_18_bold);
EpdFont notosans18ItalicFont(&notosans_18_italic);
EpdFont notosans18BoldItalicFont(&notosans_18_bolditalic);
EpdFontFamily notosans18FontFamily(18, &notosans18RegularFont, &notosans18BoldFont, &notosans18ItalicFont,
                                   &notosans18BoldItalicFont);

#endif  // OMIT_FONTS

EpdFont smallFont(&ubuntu_8_regular);
EpdFontFamily smallFontFamily(8, &smallFont);

// System (UI) font faces. Two selectable cuts back the UI_*_FONT_ID slots used
// by every menu/status/home screen; applySystemUiFont() registers the one chosen
// by SETTINGS.systemFont. Size is fixed (10 / 12) — only the typeface changes.
//   Noto Sans  — the default Aurora look (notosansui_* + Hebrew fallback).
//   Ubuntu     — upstream's UI face (ubuntu_*_regular), whose fontstack
//                already carries the Vietnamese cut plus Hebrew and Arabic
//                fallbacks, so aurora no longer needs its own Ubuntu-VN build.
EpdFont uiNoto10RegularFont(&notosansui_10_regular);
EpdFont uiNoto10BoldFont(&notosansui_10_bold);
EpdFontFamily uiNoto10FontFamily(10, &uiNoto10RegularFont, &uiNoto10BoldFont);
EpdFont uiNoto12RegularFont(&notosansui_12_regular);
EpdFont uiNoto12BoldFont(&notosansui_12_bold);
EpdFontFamily uiNoto12FontFamily(12, &uiNoto12RegularFont, &uiNoto12BoldFont);

EpdFont uiUbuntu10RegularFont(&ubuntu_10_regular);
EpdFont uiUbuntu10BoldFont(&ubuntu_10_bold);
EpdFontFamily uiUbuntu10FontFamily(10, &uiUbuntu10RegularFont, &uiUbuntu10BoldFont);
EpdFont uiUbuntu12RegularFont(&ubuntu_12_regular);
EpdFont uiUbuntu12BoldFont(&ubuntu_12_bold);
EpdFontFamily uiUbuntu12FontFamily(12, &uiUbuntu12RegularFont, &uiUbuntu12BoldFont);

EpdFont uiGaramond10RegularFont(&ebgaramond_10_regular);
EpdFont uiGaramond10BoldFont(&ebgaramond_10_bold);
EpdFontFamily uiGaramond10FontFamily(10, &uiGaramond10RegularFont, &uiGaramond10BoldFont);
EpdFont uiGaramond12RegularFont(&ebgaramond_12_regular);
EpdFont uiGaramond12BoldFont(&ebgaramond_12_bold);
EpdFontFamily uiGaramond12FontFamily(12, &uiGaramond12RegularFont, &uiGaramond12BoldFont);

EpdFont uiGoudy10RegularFont(&sfugoudy_10_regular);
EpdFont uiGoudy10BoldFont(&sfugoudy_10_bold);
EpdFontFamily uiGoudy10FontFamily(10, &uiGoudy10RegularFont, &uiGoudy10BoldFont);
EpdFont uiGoudy12RegularFont(&sfugoudy_12_regular);
EpdFont uiGoudy12BoldFont(&sfugoudy_12_bold);
EpdFontFamily uiGoudy12FontFamily(12, &uiGoudy12RegularFont, &uiGoudy12BoldFont);

// Register the UI face selected by SETTINGS.systemFont into the UI_*_FONT_ID
// slots and drop cached glyphs so the swap is visible immediately. Called once
// at boot and again whenever the System Font setting changes.
void applySystemUiFont() {
  const EpdFontFamily* f10 = &uiNoto10FontFamily;
  const EpdFontFamily* f12 = &uiNoto12FontFamily;
  switch (SETTINGS.systemFont) {
    case CrossPointSettings::SYS_FONT_UBUNTU:
      f10 = &uiUbuntu10FontFamily;
      f12 = &uiUbuntu12FontFamily;
      break;
    case CrossPointSettings::SYS_FONT_EB_GARAMOND:
      f10 = &uiGaramond10FontFamily;
      f12 = &uiGaramond12FontFamily;
      break;
    case CrossPointSettings::SYS_FONT_SFU_GOUDY:
      f10 = &uiGoudy10FontFamily;
      f12 = &uiGoudy12FontFamily;
      break;
    default:
      break;
  }
  renderer.replaceFont(UI_10_FONT_ID, *f10);
  renderer.replaceFont(UI_12_FONT_ID, *f12);
  fontCacheManager.clearCache();
}

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
// Light-sleep probe results, in RTC memory rather than printed live. Entering
// light sleep kills the USB-Serial/JTAG console for good (the device keeps
// running fine -- only the console dies, until the cable is replugged), so the
// probe cannot report over the same channel it just switched off. RTC_NOINIT
// survives both a bare console loss and a reset, covering either recovery.
#define LSLEEP_RESULT_MAGIC 0x4C534C50u  // 'LSLP'
RTC_NOINIT_ATTR uint32_t lsleepMagic;
RTC_NOINIT_ATTR uint32_t lsleepIterations;
RTC_NOINIT_ATTR uint32_t lsleepElapsedMs;
RTC_NOINIT_ATTR uint32_t lsleepRemCapStart;
RTC_NOINIT_ATTR uint32_t lsleepRemCapEnd;
RTC_NOINIT_ATTR uint32_t lsleepTimerWakes;
RTC_NOINIT_ATTR uint32_t lsleepGpioWakes;
RTC_NOINIT_ATTR int32_t lsleepCurrentMa;
RTC_NOINIT_ATTR uint32_t lsleepReachedEnd;  // 0 until the loop actually finished

#if FREEINK_DEVICE_PICCO
constexpr uint32_t PICCO_USB_WAKE_MAGIC = 0x5043574B;
RTC_NOINIT_ATTR uint32_t piccoUsbWakeMagic;
#endif

RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
RTC_NOINIT_ATTR uint32_t silentRebootPayload;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;
constexpr uint32_t SILENT_REBOOT_TARGET_SETTINGS = 2;
constexpr uint32_t SILENT_REBOOT_TARGET_JOIN_NETWORK = 3;
constexpr uint32_t SILENT_REBOOT_TARGET_MAX = SILENT_REBOOT_TARGET_JOIN_NETWORK;
constexpr uint32_t SILENT_REBOOT_LIGHT_ON = 1U << 0;
constexpr uint32_t SILENT_REBOOT_SUPPRESS_POWER = 1U << 1;

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,          // cold boot, flash, panic, or plain reboot
  Silent,          // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  SplashlessWake,  // wake from deep sleep with the splash suppressed by the SD flag
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;
static unsigned long lastInputTime = 0;

// Screens that block auto-sleep can hold one static image for as long as they
// run. Once input stops, power the panel down as sleep does; the next paint wakes it.
// The EEGO A4 does this on every screen, as its stock firmware does: its panel
// fuzzes and shows earlier screens when left powered. Its driver times the
// power-off itself, 500 ms after the last refresh, whatever the input does.
static void idleDisplayWhileAwake() {
  if (!BoardConfig::isEegoA4() && (!activityManager.preventAutoSleep() || millis() - lastInputTime < 30000)) return;
  RenderLock lock(RenderLock::Mode::Try);
  if (lock.ownsLock()) display.controllerIdle();
}

// The inactivity clock. Lives here rather than inside loop() because two things
// besides the loop need it: the auto-sleep timeout and the idle light sleep both
// hang off it, and CMD:IDLE reports it. Anything that resets this suppresses
// BOTH sleeps, which is a lot of consequence for a line that used to be one
// unnamed condition in a six-term ||.
static unsigned long lastActivityTime = 0;
// Which of those six terms fired on the pass that last reset the clock. Purely
// diagnostic, and the reason this file now names them: a reader whose idle timer
// is being held open by a phantom input looks, from the outside, exactly like a
// reader whose light sleep setting is off.
static const char* lastActivitySource = "boot";

#if FREEINK_CAP_TOUCH
static bool finishWifiSessionWithoutRestart() {
  if (!BoardConfig::hasTouch()) return false;

  // A software reset does not cycle externally powered touch/frontlight rails.
  // Shut down the network stack in place so those peripherals retain state.
  if (esp_sntp_enabled()) {
    esp_sntp_stop();
  }
  WiFi.mode(WIFI_OFF);
  delay(100);
  LOG_DBG("MAIN", "WiFi stopped without restart on touch device");
  return true;
}
#endif

// A silent restart is internal maintenance, so the light must come back exactly
// as the user left it. SETTINGS.frontlightOn is the saved preference and
// legitimately diverges from the live state (a wake with Restore Light on Wake
// off leaves the light off while the saved "was on" preference is kept), so
// carry the live state across the reboot instead of re-deriving it from
// settings. Cleared with the magic in setup().
static void armSilentReboot(const uint32_t target) {
  silentRebootTarget = target;
  silentRebootPayload = Frontlight.isOn() ? SILENT_REBOOT_LIGHT_ON : 0;
  if (mappedInputManager.suppressPowerAfterRestart()) silentRebootPayload |= SILENT_REBOOT_SUPPRESS_POWER;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
}

// Returns instead of rebooting when sleep supersedes the reboot; callers keep
// running in that case.
static void silentRestartTo(const uint32_t target, const char* targetName) {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
#if FREEINK_CAP_TOUCH
  if (finishWifiSessionWithoutRestart()) return;
#endif
  armSilentReboot(target);
  LOG_DBG("MAIN", "Silent restart (target=%s)", targetName);
  // E-ink retains the previous frame until the target's first paint lands
  // (~2-3s). Without an overlay, users don't see the reboot and fire input
  // through to the new activity. On Home, Select on the default
  // selectorIndex=0 opens the most-recent book, looking like a trampoline back
  // to the reader they just exited.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestart() { silentRestartTo(SILENT_REBOOT_TARGET_HOME, "home"); }

void silentRestartToReader() { silentRestartTo(SILENT_REBOOT_TARGET_READER, "reader"); }

void silentRestartToSettings() { silentRestartTo(SILENT_REBOOT_TARGET_SETTINGS, "settings"); }

void silentRestartToJoinNetwork() {
  if (deepSleepInProgress) return;
#if FREEINK_CAP_TOUCH
  // A software reset would cycle touch/frontlight rails; those boards proceed
  // into Join Network without the fresh-heap reboot (return, don't stop WiFi —
  // this runs on the way *in*, unlike the exit-time silentRestart()).
  if (BoardConfig::hasTouch()) return;
#endif
  armSilentReboot(SILENT_REBOOT_TARGET_JOIN_NETWORK);
  LOG_DBG("MAIN", "Silent restart (target=join-network)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void restartToHomeAfterStorageHandoff() {
  if (deepSleepInProgress) return;  // sleeping supersedes the storage handoff reboot
  armSilentReboot(SILENT_REBOOT_TARGET_HOME);
  LOG_DBG("MAIN", "Restart after storage handoff (target=home)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}

void toggleFrontlight() {
  if (!Frontlight.present() || slideSwitchOwnsLight()) return;
  const bool lightOn = !Frontlight.isOn();
  Frontlight.setOn(lightOn);
  SETTINGS.frontlightOn = lightOn ? 1 : 0;
  SETTINGS.saveToFile();
  LOG_INF("LIGHT", "Frontlight toggled %s", lightOn ? "on" : "off");
}

// Applies the slide switch's position to the bound function at boot, on each
// change, and when its binding changes; the physical position stays the source
// of truth, as on stock.
void handleSlideSwitch() {
  static int appliedAction = -1;
  static int appliedOn = -1;
  if (!gpio.hasToggleSwitch()) return;
  // Compare the position, not the change edge: transfer loops poll input and
  // clear the edge before this runs.
  const bool on = gpio.isToggleSwitchOn();
  if (appliedAction == SETTINGS.slideSwitchAction && appliedOn == static_cast<int>(on)) return;
  appliedAction = SETTINGS.slideSwitchAction;
  appliedOn = on;
  switch (SETTINGS.slideSwitchAction) {
    case CrossPointSettings::SLIDE_SWITCH_NIGHT_MODE:
      if ((SETTINGS.screenInverted != 0) == on) return;
      SETTINGS.screenInverted = on ? 1 : 0;
      break;
    default:
      // Also compare the saved state: setup() lit the light from the switch
      // without updating it.
      if (!Frontlight.present() || (Frontlight.isOn() == on && (SETTINGS.frontlightOn != 0) == on)) return;
      Frontlight.setOn(on);
      SETTINGS.frontlightOn = on ? 1 : 0;
      break;
  }
  SETTINGS.saveToFile();
  activityManager.requestUpdate();
  LOG_INF("SWITCH", "Slide switch %s", on ? "on" : "off");
}

// Bluetooth page turner (lib/BlePageTurner): what the module may ask of this firmware. The module
// owns the radio; loop() tells it what is on screen, and the screen changes and sleep ask it to stop.
namespace pageturner {
std::atomic<bool> holdsCpu{false};

bleturner::Heap heap() {
  const auto h = HalMemory::getInternalHeap();
  return {h.freeBytes, h.largestBlockBytes};
}

// Runs on the radio's start task. Only TRIES the render lock: the render task can hold it through a
// chapter build that is waiting for this very radio.
bool releaseCaches() {
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) return false;
  fontCacheManager.releaseSdFontCaches();
  return true;
}

bool deliver(const bleturner::Action action) {
  switch (action) {
    case bleturner::Action::NextPage:
      return activityManager.remoteTurn(true, false);
    case bleturner::Action::PrevPage:
      return activityManager.remoteTurn(false, false);
    case bleturner::Action::NextChapter:
      return activityManager.remoteTurn(true, true);
    case bleturner::Action::PrevChapter:
      return activityManager.remoteTurn(false, true);
    case bleturner::Action::Confirm:
      return activityManager.remoteClick(RemoteButton::Confirm);
    case bleturner::Action::Back:
      return activityManager.remoteClick(RemoteButton::Back);
    case bleturner::Action::ReaderMenu:
      return activityManager.remoteShortcut(true);
    case bleturner::Action::SaveQuote:
      return activityManager.remoteShortcut(false);
    case bleturner::Action::None:
      return false;
  }
  return false;
}

bool yieldForRadio() { return true; }        // the reader keeps no parser alive between pages
bool fileTransferActive() { return false; }  // file transfer is a screen of its own: the radio is off there
void restartIntoBook() { silentRestartToReader(); }

// The radio needs a steady clock while it is up or changing state.
void holdFullSpeed(const bool hold) {
  holdsCpu.store(hold);
  if (hold) powerManager.setPowerSaving(false);
}

void log(const bool error, const char* format, va_list args) {
#ifdef ENABLE_SERIAL_LOG
  if (!error && LOG_LEVEL < 1) return;
  char line[160];
  vsnprintf(line, sizeof(line), format, args);
  logPrintf(error ? "ERR" : "INF", "BLE", "%s", line);
#else
  (void)error;
  (void)format;
  (void)args;
#endif
}

const bleturner::Host host{heap,          releaseCaches, deliver, yieldForRadio, fileTransferActive, restartIntoBook,
                           holdFullSpeed, log,           nullptr};
}  // namespace pageturner

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";

static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());
  file.close();
}

static bool loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);
  file.close();
  if (bytesRead != bufferSize) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);
  return true;
}

// Set while a sleep is in progress once its WiFi join has failed.
static bool sleepJoinFailed = false;

// The saved networks to try at sleep, best first, at most two. One saved
// network is tried directly. With several, a scan finds which are in range:
// the last-used one comes first, then the strongest. The scan costs a few
// seconds but avoids waiting out the join deadline on a network that is not there.
static std::vector<WifiCredential> pickSleepNetworks() {
  std::vector<WifiCredential> picked;
  if (WIFI_STORE.getCredentialCount() <= 1) {
    if (auto only = WIFI_STORE.getCredentialAt(0)) picked.push_back(std::move(*only));
    return picked;
  }
  const std::string last = WIFI_STORE.getLastConnectedSsid();
  std::vector<std::pair<int32_t, WifiCredential>> inRange;
  const int16_t found = WiFi.scanNetworks();
  for (int16_t i = 0; i < found; i++) {
    auto cred = WIFI_STORE.findCredential(WiFi.SSID(i).c_str());
    if (!cred) continue;
    // A network can be listed once per access point; keep its strongest entry.
    const int32_t rssi = cred->ssid == last ? INT32_MAX : WiFi.RSSI(i);
    const auto same = std::find_if(inRange.begin(), inRange.end(),
                                   [&](const auto& entry) { return entry.second.ssid == cred->ssid; });
    if (same == inRange.end()) {
      inRange.emplace_back(rssi, std::move(*cred));
    } else if (rssi > same->first) {
      same->first = rssi;
    }
  }
  WiFi.scanDelete();
  for (size_t i = 0; i < inRange.size() && i < 2; i++) {
    const auto best = std::max_element(inRange.begin(), inRange.end(),
                                       [](const auto& a, const auto& b) { return a.first < b.first; });
    picked.push_back(std::move(best->second));
    best->first = INT32_MIN;  // taken
  }
  return picked;
}

// Joins a saved network for work done on the way into sleep.
// Bounded by a 10-second deadline per network, two networks at most, and
// skipped below 20% battery; every reason
// for not connecting is logged, because sleep itself never reports a failure.
static bool joinWifiForSleep(const bool showPopup) {
  if (WiFi.status() == WL_CONNECTED) return true;
  // Plugin delivery and book sync both call this; a failed join is not repeated in the same sleep.
  if (sleepJoinFailed) return false;
  sleepJoinFailed = true;
  // A failed reading is not a low battery: only a known low level skips the join.
  uint16_t battery = 0;
  if (!powerManager.readBatteryPercentage(battery)) {
    LOG_INF("SLP", "Battery level unreadable; joining WiFi anyway");
  } else if (battery < 20) {
    LOG_INF("SLP", "Sleep WiFi join skipped: battery %u%% is below 20%%", battery);
    return false;
  }
  // Sleep can be the first WiFi use since boot or deep-sleep wake.
  WIFI_STORE.loadFromFile();
  if (showPopup) GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  WiFi.mode(WIFI_STA);
  const std::vector<WifiCredential> networks = pickSleepNetworks();
  if (networks.empty()) {
    LOG_INF("SLP", "Sleep WiFi join skipped: no saved network in range");
    return false;
  }
  // A network can be in range and still refuse the join (changed password, weak
  // signal), so a second saved network gets one attempt.
  // Same preparation as the WiFi screen's connect: no SDK-stored network, a
  // clean station state after the scan, and the strongest access point of a
  // network that has several.
  WiFi.persistent(false);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  for (const WifiCredential& network : networks) {
    LOG_INF("SLP", "Joining %s", network.ssid.c_str());
    WiFi.disconnect(true, true);
    delay(100);
    WiFi.begin(network.ssid.c_str(), network.password.c_str());
    const unsigned long joinDeadline = millis() + 10000;
    while (WiFi.status() != WL_CONNECTED && millis() < joinDeadline) {
      delay(100);
    }
    if (WiFi.status() == WL_CONNECTED) break;
    LOG_INF("SLP", "Join of %s timed out (status %d)", network.ssid.c_str(), static_cast<int>(WiFi.status()));
  }
  if (WiFi.status() != WL_CONNECTED) return false;
  // Modem sleep can stall requests for seconds; the radio is torn down right after this work.
  WiFi.setSleep(false);
  trustedtime::startSync();  // snap the clock floor while the network is up
  sleepJoinFailed = false;
  return true;
}

constexpr pluginevents::DrainLimits SLEEP_DRAIN_LIMITS{4, 15000};

// Plugin-event delivery on the way into deep sleep. sleep.enter is delivered
// now — over the live connection, or by bringing WiFi up when a plugin
// subscribes (e.g. fetching a fresh /sleep.bmp so THIS sleep shows it — the
// drain runs before goToSleep() renders the sleep screen). The connect path
// is skipped on low battery. After joining, the drain runs within
// SLEEP_DRAIN_LIMITS; blocking SDK DNS/TCP connect can exceed its deadline.
// A failed join or delivery keeps the previous image, and queued events retry
// on the next drain (at-least-once). The caller's WiFi shutdown tears the
// radio down either way. Deferrable events already queued (reader.exit) ride
// along in the same drain.
static void deliverSleepPluginEvents(const bool allowNetwork) {
  // Activity-owned state must be queued before sleep.enter and before this
  // same-sleep drain. The hook is idempotent with ordinary activity teardown.
  activityManager.prepareForSleep();

  // Sleeping straight out of a book is the common flow, but the reader's own
  // reader.exit only fires later, inside goToSleep() — after this drain. Carry
  // the book and progress on sleep.enter itself so a sync handler bound to it
  // pushes current progress on THIS connection, not the next one.
  pluginevents::Var vars[3];
  size_t varCount = 0;
  char percent[8];
  char endPercent[8];
  const ScreenshotInfo info = activityManager.getScreenshotInfo();
  if (info.readerType != ScreenshotInfo::ReaderType::None && !APP_STATE.openEpubPath.empty()) {
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    snprintf(endPercent, sizeof(endPercent), "%d", info.endProgressPercent);
    vars[varCount++] = {"book", APP_STATE.openEpubPath.c_str()};
    vars[varCount++] = {"percent", percent};
    vars[varCount++] = {"end_percent", endPercent};
  }
  pluginevents::emit(pluginevents::Event::SleepEnter, vars, varCount);
  if (!allowNetwork) {
    LOG_INF("SLP", "Sleep events not delivered: network not allowed");
    return;
  }
  if (WiFi.status() == WL_CONNECTED) {
    pluginevents::drain(&renderer, 4, SLEEP_DRAIN_LIMITS);
    return;
  }
  // Any connect-flagged queued event justifies the join, not only
  // sleep.enter: reader.session is queued while reading and delivered on this
  // same sleep, and a progress-sync plugin usually subscribes to it alone.
  if (!pluginevents::wantsConnectAny()) {
    LOG_INF("SLP", "Sleep events not delivered: no queued event asks for a connection");
    return;
  }
  if (joinWifiForSleep(true)) pluginevents::drain(&renderer, 4, SLEEP_DRAIN_LIMITS);
}

// Sync On Sleep: syncs the book the reader was showing. Runs after the sleep
// screen is up, so the reader's memory is free and nothing is drawn afterwards.
static void syncBookOnSleep(const bool allowNetwork) {
  if (!syncEngine::sleepSyncPending()) return;
  if (!allowNetwork) {
    LOG_INF("SLP", "Sync on sleep skipped: network not allowed");
    return;
  }
#if FREEINK_DEVICE_PICCO
  // The USB charge strip redraws from the framebuffer, which the sync borrows.
  if (gpio.isUsbConnected()) {
    LOG_INF("SLP", "Sync on sleep skipped on USB power");
    return;
  }
#endif
  if (!joinWifiForSleep(false)) return;
  {
    RenderLock lock;
    GfxRenderer::FrameBufferLoan loan(renderer);
    if (!syncEngine::prepareSleepSync()) return;
  }
  // Other boards run the network without the render lock, as the manual sync does.
#if defined(CONFIG_IDF_TARGET_ESP32C3) && CONFIG_IDF_TARGET_ESP32C3
  RenderLock lock;
  GfxRenderer::FrameBufferLoan loan(renderer);
#endif
  syncEngine::syncOnSleep();
}

#if FREEINK_DEVICE_PICCO
// Charge strip along the bottom of the retained sleep screen.
static void drawSleepChargeStrip(const BatteryMonitor::Status& status) {
  RenderLock lock;
  const int h = renderer.getLineHeight(SMALL_FONT_ID) + 12;
  const int y = renderer.getScreenHeight() - h;
  renderer.fillRect(0, y, renderer.getScreenWidth(), h, false);
  char text[48];
  const char* caption = status.chargeComplete ? tr(STR_CHARGED)
                        : status.charging     ? tr(STR_CHARGING)
                                              : tr(STR_PICCO_BATTERY_USB);
  if (status.percentageKnown) {
    snprintf(text, sizeof(text), "%s  %u%%", caption, status.percentage);
  } else {
    snprintf(text, sizeof(text), "%s", caption);
  }
  renderer.drawCenteredText(SMALL_FONT_ID, y + 6, text);
  if (!renderer.displayRetainedGrayscaleOverlay(0, y, renderer.getScreenWidth(), h)) {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  }
}

// Shows the charge strip while the power HAL holds sleep on USB power, and
// removes it again if USB goes away. Returns true when the power button ended
// the hold.
static bool holdSleepWhileUsbPowered() {
  if (!gpio.isUsbConnected()) return false;
  // Keep the sleep frame so unplugging can remove the strip. 48 KB of PSRAM,
  // freed when the hold ends.
  const size_t frameSize = renderer.getBufferSize();
  auto* const sleepFrame = static_cast<uint8_t*>(heap_caps_malloc(frameSize, MALLOC_CAP_SPIRAM));
  if (sleepFrame) memcpy(sleepFrame, renderer.getFrameBuffer(), frameSize);
  const bool holdToWake = SETTINGS.piccoPowerButtonMode == CrossPointSettings::PICCO_POWER_HOLD;
  const bool buttonPressed =
      powerManager.holdWhileUsbPowered(gpio, holdToWake, SETTINGS.getPowerButtonDuration(), drawSleepChargeStrip);
  if (buttonPressed) piccoUsbWakeMagic = PICCO_USB_WAKE_MAGIC;
  if (!buttonPressed) {
    RenderLock lock;
    if (sleepFrame) memcpy(renderer.getFrameBuffer(), sleepFrame, frameSize);
    const int h = renderer.getLineHeight(SMALL_FONT_ID) + 12;
    const int y = renderer.getScreenHeight() - h;
    if (!renderer.displayRetainedGrayscaleOverlay(0, y, renderer.getScreenWidth(), h, true) && sleepFrame) {
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    }
  }
  heap_caps_free(sleepFrame);
  return buttonPressed;
}
#endif

#if FREEINK_DEVICE_PAPERS3
// The side button cuts chip power for an instant instead of reaching a GPIO,
// so a click while running looks like a cold boot. This flash record tells the
// two apart: it stays non-zero unless the last session ended in a clean sleep.
enum class RunState : uint8_t { Asleep = 0, Running = 1, Reading = 2 };

RunState loadRunState() {
  Preferences prefs;
  if (!prefs.begin("cprun", true)) return RunState::Asleep;
  const uint8_t raw = prefs.getUChar("state", 0);
  prefs.end();
  return raw <= static_cast<uint8_t>(RunState::Reading) ? static_cast<RunState>(raw) : RunState::Asleep;
}

// Returns false when the record could not be written; the next call retries.
bool noteRunState(const RunState state) {
  static uint8_t stored = 0xFF;
  if (stored == static_cast<uint8_t>(state)) return true;
  Preferences prefs;
  if (!prefs.begin("cprun", false)) return false;
  const bool written = prefs.putUChar("state", static_cast<uint8_t>(state)) != 0;
  prefs.end();
  if (written) stored = static_cast<uint8_t>(state);
  return written;
}

// Quick Resume and the transparent sleep screens draw over the page on screen.
// A click cuts power and loses the framebuffer, so paint the page again first.
// Outside a book the last screen is not recorded; Home stands in for it.
void repaintForClickSleep() {
  if (SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME &&
      SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::TRANSPARENT_CUSTOM &&
      SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
    return;
  }
  if (APP_STATE.lastSleepFromReader && !APP_STATE.openEpubPath.empty()) {
    // Cleared in RAM only while the reader opens, so another power cut or a
    // failed paint does not forget the book. The panel shows this page: refresh fast.
    const auto path = std::exchange(APP_STATE.openEpubPath, {});
    activityManager.goToReader(path, true);
    activityManager.requestUpdateAndWait();
    APP_STATE.openEpubPath = path;
  } else {
    activityManager.goHome();
    activityManager.requestUpdateAndWait();
    activityManager.requestUpdateAndWait();  // the first paint can leave the cover-loading popup up
  }
}
#endif

// `reason` is recorded in the battery log's SLEEP row. The console dies with
// the CPU, so that row is the only evidence left of which path took the device
// down -- the timeout, a key bound to Sleep, the low-battery guard or a tile.
void enterDeepSleep(bool fromTimeout = false, const char* reason = "other", bool powerOff = false) {
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
  PowerTrace::mark(PowerTrace::SleepRequested);
#if FREEINK_DEVICE_PAPERS3
  noteRunState(RunState::Asleep);
#endif
  // Retire the render task first. Everything below runs on this task: the sleep
  // screen paints from SleepActivity::onEnter(), then the panel, the SD card and
  // the switched rails go down. A render arriving in the middle of that drives a
  // display whose power is being cut and hangs inside the driver's busy-wait
  // instead of returning — a lockup, not a crash with a backtrace. Sleep used to
  // be reached only from an idle power-button press; a control-center tile or a
  // key bound to "Sleep" can fire while the UI is still repainting.
  activityManager.stopRendering();
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();

  // Light off first: plugin delivery and Sync On Sleep below can hold the device
  // awake for a long time. SETTINGS.frontlightOn keeps the preference for wake.
  Frontlight.setOn(false);

  // Sleep may end in a power-off (battery death, latch); persist the clock
  // floor now so a later cold boot resumes from it.
  trustedtime::note();

  // Stop Bluetooth before plugin delivery can start WiFi; a timeout defers delivery.
  deepSleepInProgress = true;
  const bool bluetoothStopped = bleturner::beforeSleep(2000);
  if (!bluetoothStopped) LOG_ERR("SLP", "Bluetooth did not stop; deferring sleep-event delivery");
  sleepJoinFailed = false;
  deliverSleepPluginEvents(bluetoothStopped);

  const bool isQuickResumeSleep =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);
  // Every sleep mode leaves a complete retained frame on the e-ink panel. Keep
  // it visible until the first useful reader or home paint replaces it.
  APP_STATE.showBootScreen = false;

  APP_STATE.saveToFile();
  // Last row while the card is still mounted: startDeepSleep() unmounts it, and
  // RAM is about to be lost. Marks the start of a sleep gap in the log.
  char sleepEvent[24];
  snprintf(sleepEvent, sizeof(sleepEvent), "SLEEP:%s", reason);
  BatteryLog::flushNow(sleepEvent);
  // Stamp the wall clock too: millis() restarts at zero on the wake reset, so
  // this is the only record of how long the gap that starts here actually was.
  BatteryLog::noteSleepEntry();
  LOG_INF("SLP", "Deep sleep (%s)", reason);

  activityManager.goToSleep(fromTimeout, powerOff);

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  } else if (Storage.exists(SLEEP_FRAME_FILE)) {
    // A stale Quick Resume frame must not replace the selected sleep screen during wake.
    Storage.remove(SLEEP_FRAME_FILE);
  }

  syncBookOnSleep(bluetoothStopped);

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

#if FREEINK_DEVICE_PICCO
  const bool restartForUsbWake = holdSleepWhileUsbPowered();
#else
  const bool restartForUsbWake = false;
#endif

  PowerTrace::mark(PowerTrace::SleepScreenDone);
  halTiltSensor.deepSleep();
  display.deepSleep();
  Storage.prepareForDeepSleep();
  LOG_DBG("MAIN", powerOff ? "Entering ship mode" : "Entering deep sleep");

  // Picco's GPIO must stay powered in either mode for firmware to classify
  // the wake press. Cutting the charger BATFET delegates wake to the charger.
  powerManager.startDeepSleep(gpio, powerOff && !BoardConfig::isPicco(), restartForUsbWake);
}

// --- Configurable button actions ---------------------------------------------
// Every physical key the T5S3 class of board offers (BOOT, the expander user
// button labelled IO48, the capacitive Home key) has a user-chosen tap action
// and hold action, drawn from one shared list (CrossPointSettings::
// BUTTON_ACTION). Actions that already have a well-defined route through the
// input layer (Back, Home, reader menu, control center, page turns) are raised
// as frame-scoped requests so the owning activity handles them exactly as it
// handles the equivalent gesture; the rest act globally right here.

// Brief on-screen confirmation for an action with no visible surface of its
// own (the touch kill-switch). Deliberately blocking: the user just pressed a
// key and the panel needs long enough to be read.
// One-shot action the control center asks for on its way out (screenshot /
// sleep tiles): it must run only after the panel has closed and the screen
// underneath has repainted, which the panel itself can't wait for.
static int deferredPanelAction = 0;
void requestActionAfterPanelClose(const int action) { deferredPanelAction = action; }

static void runDeferredPanelAction() {
  const int action = deferredPanelAction;
  if (action == 0) return;
  deferredPanelAction = 0;
  // The panel's finish() queued the repaint of the activity below; wait for
  // it so the framebuffer holds that screen, not the sheet.
  activityManager.requestUpdateAndWait();
  if (action == 1) {
    RenderLock lock;
    ScreenshotUtil::takeScreenshot(renderer);
  } else if (action == 2) {
    enterDeepSleep(false, "panel-tile");
  }
}

static void showActionToast(const char* text) {
  {
    RenderLock lock;
    GUI.drawPopup(renderer, text);
  }
  delay(900);
  activityManager.requestUpdate();
}

// Returns true when the action consumed this input frame entirely.
static bool runButtonAction(const uint8_t action) {
  switch (action) {
    case CrossPointSettings::BTN_ACT_NONE:
      return false;
    case CrossPointSettings::BTN_ACT_PAGE_NEXT:
      MappedInputManager::requestPageNext();
      return false;  // the reader consumes it in its own loop()
    case CrossPointSettings::BTN_ACT_PAGE_PREV:
      MappedInputManager::requestPagePrev();
      return false;
    case CrossPointSettings::BTN_ACT_BACK:
      MappedInputManager::requestBackAction();
      return false;
    case CrossPointSettings::BTN_ACT_HOME:
      MappedInputManager::requestHomeAction();
      return false;
    case CrossPointSettings::BTN_ACT_READER_MENU:
      MappedInputManager::requestMenuAction();
      return false;
    case CrossPointSettings::BTN_ACT_CONTROL_CENTER:
      MappedInputManager::requestControlCenterAction();
      return false;
    case CrossPointSettings::BTN_ACT_NIGHT_MODE:
      if (slideSwitchOwns(CrossPointSettings::SLIDE_SWITCH_NIGHT_MODE)) return true;
      SETTINGS.screenInverted = SETTINGS.screenInverted ? 0 : 1;
      SETTINGS.saveToFile();
      // Night mode flips the panel's output polarity, so the whole frame is new
      // content: force the clean waveform rather than a differential update.
      activityManager.handleForcedRefresh();
      activityManager.requestUpdate();
      return true;
    case CrossPointSettings::BTN_ACT_REFRESH:
      if (!activityManager.handleForcedRefresh()) {
        RenderLock lock;
        renderer.displayBuffer(HalDisplay::HALF_REFRESH);
      }
      return true;
    case CrossPointSettings::BTN_ACT_FRONTLIGHT:
      toggleFrontlight();
      return true;
    case CrossPointSettings::BTN_ACT_TOUCH_TOGGLE: {
      // Toggles the reader's touch controls setting (same as the control center
      // tile), not a digitizer kill-switch: the UI stays tappable, only the
      // reader's page-turn taps/swipes go quiet for a palm on the glass.
      const bool enabled = SETTINGS.toggleTouchReaderControls();
      SETTINGS.saveToFile();
      LOG_INF("MAIN", "Touch reader controls %s by button action", enabled ? "enabled" : "disabled");
      showActionToast(enabled ? tr(STR_TOUCH_ENABLED) : tr(STR_TOUCH_DISABLED));
      return true;
    }
    case CrossPointSettings::BTN_ACT_SLEEP:
      if (millis() < allowSleepAt) return true;
      enterDeepSleep(false, "key-action");
      return true;
    case CrossPointSettings::BTN_ACT_POWER_OFF:
      // Same sleep screen and teardown as Sleep; the charger then opens the
      // pack instead of the ESP arming a wake. Back on with a held power button.
      if (millis() < allowSleepAt) return true;
      enterDeepSleep(false, "power-off", /*powerOff=*/true);
      return true;
    default:
      return false;
  }
}

// Raw edge tracking for one configurable button: fires the hold action once the
// hold threshold passes (while still down, like a phone's long press) and the
// tap action on a release that never reached the threshold.
struct ConfigurableButton {
  unsigned long pressedAt = 0;
  bool down = false;
  bool longFired = false;
};

static constexpr unsigned long BUTTON_LONG_PRESS_MS = 600;

// Raised whenever a key this dispatcher owns is down or has just been let go,
// whether or not its action consumed the frame. The inactivity timer reads it.
// These keys are invisible to the ordinary activity check: GPIO10 is read
// straight off the SoC, outside HalGPIO entirely. Reading a book with one of
// them therefore looked exactly like reading nothing at all, and the device
// deep-slept mid-page one full sleep-timeout after the last *touch* -- which is
// the "it slept while I was reading" report, and the battery log agreed:
// SLEEP:timeout-300s on a pass that had counted five page turns.
// dispatchConfigurableButtons() runs later in the pass than the check, so this
// is read one pass late; against a timer measured in minutes, that is nothing.
static bool configurableKeyActivity = false;

static bool serviceConfigurableButton(ConfigurableButton& state, const bool isDown, const bool releaseEdge,
                                      const uint8_t shortAction, const uint8_t longAction) {
  if (isDown || releaseEdge) configurableKeyActivity = true;
  if (isDown && !state.down) {
    state.down = true;
    state.longFired = false;
    state.pressedAt = millis();
  }
  if (state.down && !state.longFired && isDown && millis() - state.pressedAt >= BUTTON_LONG_PRESS_MS) {
    state.longFired = true;
    // Report only what the action itself consumed. Claiming the frame
    // unconditionally (the old `|| true`) broke every request-based action on
    // a hold: page turn / back / home / menu / control centre only raise a
    // request for the activity to pick up later in this same pass, and
    // returning true here makes loop() return before activityManager.loop()
    // runs -- the next pass then clears the request unseen. Frontlight and the
    // other act-now cases were unaffected, which is what made it look like a
    // page-turn bug. The trailing release is already swallowed by longFired.
    return runButtonAction(longAction);
  }
  if (releaseEdge || (state.down && !isDown)) {
    const bool wasLong = state.longFired;
    state.down = false;
    state.longFired = false;
    if (wasLong) return true;  // the hold already acted; the lift is not a tap
    return runButtonAction(shortAction);
  }
  return false;
}

static bool dispatchConfigurableButtons() {
  bool consumed = false;

  // The capacitive Home key is not dispatched here: MappedInputManager::update()
  // classifies its tap / double-tap / hold into a HomeButtonAction that the
  // mapped-input queries and loop() consume directly.

  // Every key the user gets to bind. They are ordinary board keys as far as the
  // HAL is concerned -- debounced, edge-detected, masked out of the normal
  // queries so they cannot scroll a list behind the user's back -- and this is
  // the only place their identity is read. Serial-injected presses arrive on
  // the same path, which is what makes them testable without the hardware.
  // std::array, not a C array: a board with no configurable keys leaves the
  // table empty, and a zero-length C array is not a thing the standard has.
  static std::array<ConfigurableButton, CONFIGURABLE_KEYS.size()> buttons;
  for (size_t i = 0; i < CONFIGURABLE_KEYS.size(); i++) {
    const ConfigurableKey& key = CONFIGURABLE_KEYS[i];
    consumed = serviceConfigurableButton(buttons[i], gpio.rawIsPressed(key.button), gpio.rawWasReleased(key.button),
                                         SETTINGS.*key.shortAction, SETTINGS.*key.longAction) ||
               consumed;
  }

  return consumed;
}

void setupDisplayAndFonts(bool seamless = false) {
#if !FREEINK_MCU_C3
  // C3 resolves its controller in HalGPIO::begin() before SPI claims the
  // display pins. X4 Pro skips that C3-only path, so probe here before
  // display.begin() selects and initializes its panel driver.
  static bool controllerResolved = false;
  if (!controllerResolved) {
    controllerResolved = true;
    if (freeink::applyXteinkDisplayController()) {
      LOG_DBG("MAIN", "Panel controller: UltraChip UC81xx variant detected");
    }
  }
#endif

  display.begin(seamless);
  {
    uint8_t levels[4];
    display.imageGrayLevels(levels);
    setPanelGrayLevels(levels);
  }
  renderer.begin();
  // Before the first frame: the screen orientation is a device setting, so a
  // device put down sideways comes back sideways from a reset or a deep sleep
  // rather than snapping to portrait until something turns it again.
  applyScreenOrientation(renderer);
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
#if !FREEINK_DEVICE_PICCO
  renderer.insertFont(NOTOSANS_14_FONT_ID, notosans14FontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(NOTOSANS_12_FONT_ID, notosans12FontFamily);
  renderer.insertFont(NOTOSANS_16_FONT_ID, notosans16FontFamily);
#endif
#endif
#ifndef OMIT_FONTS
  renderer.insertFont(NOTOSANS_18_FONT_ID, notosans18FontFamily);
#endif                  // OMIT_FONTS
  applySystemUiFont();  // registers UI_10/UI_12 with the face from SETTINGS.systemFont
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);

  sdFontSystem.begin(renderer);

  LOG_DBG("MAIN", "Fonts setup");
}

void setup() {
  BoardConfig::holdPowerRails();
#if FREEINK_DEVICE_PICCO
  // Keep the keep-alive latch held for as long as the device is on, not only
  // across deep sleep. The pad hold lives in the RTC domain, so it rides through
  // a software restart, a panic reboot or a watchdog reset; without it those
  // resets float the pin for a few hundred milliseconds, the latch drops, and on
  // battery the device powers off for good until the button is held.
  if (const int8_t latch = BoardConfig::ACTIVE.power.latch0; latch >= 0) {
    gpio_hold_en(static_cast<gpio_num_t>(latch));
  }
#endif
  PowerTrace::begin();
  HalPowerManager::setSleepStepHook(
      [](const uint8_t step) { PowerTrace::mark(static_cast<PowerTrace::Stage>(PowerTrace::SleepLatchHeld + step)); });

#ifdef ENABLE_SERIAL_LOG
#ifdef CROSSPOINT_WAIT_FOR_USB_SERIAL
  // Development builds preserve reliable early CDC logs; release builds let
  // enumeration proceed asynchronously so users do not pay this startup cost.
  delay(250);
#endif
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
#endif
#endif

  HalSystem::begin();

#if FREEINK_DEVICE_LILYGO
  // The T5 S3's shared buses are board-owned and nothing in the SDK brings them up:
  // I2C (PCA9535 expander, TPS65185 EPD PMIC, GT911, BQ27220/BQ25896) and the SD SPI
  // bus, plus parking LoRa/GPS and registering the expander button hook. Must run
  // before gpio.begin() (button hook) and Storage.begin() (SPI), and before the
  // display driver's power hooks touch the PCA9535.
  BoardT5S3::begin();
  // Every route into deep sleep runs this last, while I2C is still alive: the
  // panel PMIC hangs off the expander, and the expander's output latches outlive
  // the ESP's sleep AND its wake reset, so an unparked TPS65185 keeps drawing
  // for the whole sleep with nothing on screen to show for it. The display
  // driver's own power-down is guarded by a cached flag and cannot be relied on
  // — and the two early returns further down reach sleep before the driver has
  // even been initialised.
  freeink::PowerManager::setSleepParkHook([] { BoardT5S3::parkEpdPowerForSleep(); });
#endif

  // checkPanic() clears the watchdog capture marker after a successful SD
  // dump, so retain the boot classification for the later activity route.
  const bool rebootedFromPanic = HalSystem::isRebootFromPanic();

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_MAX) ? silentRebootTarget : 0;
  const bool silentRebootLightOn = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_LIGHT_ON) != 0;
  const bool suppressRestartPower = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_SUPPRESS_POWER) != 0;
  silentRebootMagic = 0;
  silentRebootTarget = 0;
  silentRebootPayload = 0;

  gpio.begin();
  // Hide every configurable key from the normal button queries so none of them
  // can scroll a list behind the user's back: dispatchConfigurableButtons()
  // owns them and turns each tap/hold into the configured action. Serial
  // injection bypasses the mask, so those presses still work for debugging.
  gpio.setMaskedButtons(configurableKeyMask());
  powerManager.begin();
  PowerTrace::mark(PowerTrace::BootInputReady);

  // Board TX-power ceiling. It can only be set once WiFi has started, so it is
  // applied on every STA/AP start rather than at each place that brings WiFi up.
  if (BoardConfig::ACTIVE.wifiMaxTxPower != 0) {
    const auto applyTxCap = [](arduino_event_id_t, arduino_event_info_t) {
      const esp_err_t err = esp_wifi_set_max_tx_power(static_cast<int8_t>(BoardConfig::ACTIVE.wifiMaxTxPower));
      if (err != ESP_OK) LOG_ERR("WIFI", "TX power cap failed: %d", err);
    };
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_STA_START);
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_AP_START);
  }

  auto wakeupReason = gpio.getWakeupReason();
#if FREEINK_DEVICE_PICCO
  const bool piccoUsbWake = esp_reset_reason() == ESP_RST_SW && piccoUsbWakeMagic == PICCO_USB_WAKE_MAGIC;
  piccoUsbWakeMagic = 0;
  if (piccoUsbWake) wakeupReason = HalGPIO::WakeupReason::PowerButton;
  const bool piccoBatteryButtonWake =
      !piccoUsbWake && wakeupReason == HalGPIO::WakeupReason::PowerButton && !gpio.isUsbConnected();
  // Qualify the physical wake before mounting SD. The settings select which
  // gesture is accepted after loading, even if the user has released by then.
  const bool piccoWakeHeld =
      piccoBatteryButtonWake && HalPowerManager::powerHeldThrough(gpio, SETTINGS.getPowerButtonDuration());
#endif
  // Sample the wake hold now — a click wake is released within milliseconds of
  // boot — but defer the sleep-or-boot decision until SETTINGS is loaded below:
  // click-to-wake is a setting, and an X4 battery power-off cuts all power, so
  // only SD state survives to the next boot.
  constexpr unsigned long WAKE_HOLD_MS = PowerButtonInput::LONG_PRESS_MS;
  const bool wakeHoldVerified =
      wakeupReason != HalGPIO::WakeupReason::PowerButton || gpio.verifyPowerButtonWakeup(WAKE_HOLD_MS);

  // Not a wake anyone asked for: the previous sleep found the power line still
  // asserted after the release poll timed out, so instead of spinning on it (the
  // old behaviour, ~25 mA for as long as it lasted) it parked on a retry timer.
  // Test the line again and go straight back down; there is no one in front of
  // the screen to show a boot to.
  if (freeink::PowerManager::wokeFromStuckRetry()) {
    powerManager.startDeepSleep(gpio);
  }

  PowerTrace::mark(PowerTrace::BootWakeJudged);

  // X4 Pro and X4 Classic both map BTN_UP to GPIO0 — an ESP32-S3 boot strap — so
  // gate recovery on the non-strap Down key (GPIO7) to avoid a stuck-in-recovery loop.
  const auto recoveryButton = (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? MappedInputManager::Button::Down
                                                                                     : MappedInputManager::Button::Up;
  // The Picco has no second app slot to flash into (partitions_picco.csv).
  const bool recoveryFirmwareMode = wakeupReason == HalGPIO::WakeupReason::PowerButton && !BoardConfig::isPaperMono() &&
                                    !BoardConfig::isPicco() && mappedInputManager.isPressed(recoveryButton);

  halTiltSensor.begin();
  halClock.begin();

#if FREEINK_DEVICE_X4 || FREEINK_DEVICE_X3
  LOG_INF("MAIN", "Hardware detect: %s", gpio.deviceIsX3() ? "X3" : "X4");
#else
  LOG_INF("MAIN", "Device: %s", BoardConfig::ACTIVE.name);
#endif

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }

  PowerTrace::mark(PowerTrace::BootStorageUp);
  HalSystem::checkPanic();

  // Touch boards default the reader menu to the toolbar overlay instead of the
  // full-screen list. Seeded before the load: fromJson() falls back to the
  // in-memory value only when the file carries no readerMenuStyle key, so a
  // user's saved choice (either style) still wins.
  if (gpio.hasTouch()) {
    SETTINGS.readerMenuStyle = CrossPointSettings::READER_MENU_TOOLBAR;
  }
  SETTINGS.loadFromFile();
  APP_STATE.loadFromFile();
#if FREEINK_DEVICE_PICCO
  const bool piccoHoldToWake = SETTINGS.piccoPowerButtonMode == CrossPointSettings::PICCO_POWER_HOLD;
  if (piccoBatteryButtonWake && piccoWakeHeld != piccoHoldToWake && !gpio.isUsbConnected()) {
    Storage.prepareForDeepSleep();
    powerManager.startDeepSleep(gpio);
  }
#endif
  PowerTrace::mark(PowerTrace::BootSettings);
  const bool isSleepWake = wakeupReason == HalGPIO::WakeupReason::PowerButton;
  const bool isPersistedSleepWake = isSleepWake && !APP_STATE.showBootScreen;

  if (recoveryFirmwareMode) {
    LOG_INF("MAIN", "Recovery firmware mode (%s + POWER held at boot)",
            (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? "DOWN" : "UP");
  }

  // Touch boards default the reader menu to the toolbar overlay instead of the
  // full-screen list. Seeded before the load: fromJson() falls back to the
  // in-memory value only when the file carries no readerMenuStyle key, so a
  // user's saved choice (either style) still wins.
  if (gpio.hasTouch()) {
    SETTINGS.readerMenuStyle = CrossPointSettings::READER_MENU_TOOLBAR;
  }
  SETTINGS.loadFromFile();
  // Push the saved timezone's POSIX rule into the clock (migrating the legacy
  // UTC-offset setting on first boot after the update).
  timezones::applyToClock();
  RECENT_BOOKS.loadFromFile();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
  KOREADER_STORE.loadFromFile();
  OPDS_STORE.loadFromFile();
  OPDS_TOKENS.loadFromFile();
  LCP_PASSPHRASES.loadFromFile();
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);
  pluginevents::refreshSubscriptions();
  // Seed the system clock from the battery-backed RTC: on RTC boards it is the
  // only real clock across power-off, and time() is what plugin event
  // timestamps, TLS and file dates read. Placed before trustedtime::init(),
  // whose floor restore vetoes a lagging RTC and restores the floor instead.
  struct tm rtcLocal;
  if (halClock.localTime(rtcLocal)) {
    // localTime() renders the RTC's UTC epoch under the TZ rule applied above,
    // so mktime() inverts it exactly (tm_isdst included).
    trustedtime::adopt(static_cast<int64_t>(mktime(&rtcLocal)));
    LOG_INF("CLK", "RTC clock read: %04d-%02d-%02d %02d:%02d", rtcLocal.tm_year + 1900, rtcLocal.tm_mon + 1,
            rtcLocal.tm_mday, rtcLocal.tm_hour, rtcLocal.tm_min);
  }
  // Restore the monotonic clock floor before anything reads time() (event
  // timestamps, loan-expiry checks).
  trustedtime::init();
  bleturner::begin(pageturner::host, SETTINGS.ble);

  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      // With Short Power Button Press = Sleep, a single click wakes on any
      // device; otherwise the button must remain held for a long press.
      // Picco: plugging in USB pulses the wake line; power on, as stock does.
      if (!wakeHoldVerified && SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::SLEEP &&
          !(FREEINK_DEVICE_PICCO && gpio.isUsbConnected())) {
        LOG_DBG("MAIN", "Power-button wake not held for %lu ms, sleeping", WAKE_HOLD_MS);
        Storage.prepareForDeepSleep();
        powerManager.startDeepSleep(gpio);
      }
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      // Most devices return to sleep after a USB-powered cold boot.
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
#if FREEINK_DEVICE_X4PRO || FREEINK_DEVICE_X4CLASSIC || FREEINK_DEVICE_PAPERMONO || FREEINK_DEVICE_EEGO_A4 || \
    FREEINK_DEVICE_METALIO_EINK4 || FREEINK_DEVICE_PICCO || FREEINK_DEVICE_WS397 || FREEINK_DEVICE_PAPERS3
      // X4 Pro must stay awake so USB Serial/JTAG remains available after leaving
      // USB Drive and reconnecting the cable. Paper Mono and PaperS3 have no
      // armable GPIO wake (the button is behind the PMIC or power latch).
      // Metalio also needs native USB available
      // after a USB-powered boot, as does the Picco. EEGO A4's post-flash reset reads as
      // POWERON (native-USB), so a flash would otherwise be misclassified as a
      // USB-power cold boot and sleep. The Waveshare 3.97 reads the same way (its
      // USB detect is a PMIC register, and charge termination reads as "no USB").
      // Sleeping any of these here would strand the device in a USB-replug boot
      // loop (or sleep right after a flash).
      break;
#else
      Storage.prepareForDeepSleep();
      powerManager.startDeepSleep(gpio);
      break;
#endif
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  // Restore the light only after accepting the wake, so rejected wakes stay dark.
  // Brightness and warmth are always restored. A normal wake starts with the
  // light off unless Restore Light on Wake is enabled; silent maintenance
  // reboots replay the live state captured at restart, so they neither go dark
  // nor light up against the user's wake preference. A slide switch bound to
  // the light decides it from its position instead.
  const bool restoreLightOn = isSilentReboot ? silentRebootLightOn
                              : slideSwitchOwnsLight()
                                  ? gpio.isToggleSwitchOn()
                                  : (SETTINGS.frontlightOn != 0 && SETTINGS.frontlightRestoreOnWake != 0);
  Frontlight.begin(SETTINGS.frontlightBrightness, SETTINGS.frontlightWarmth, restoreLightOn);
  // No light to toggle: drop the action so single clicks do not wait for a double click.
  if (!Frontlight.present() && SETTINGS.doublePwrBtn == CrossPointSettings::PWR_FRONTLIGHT) {
    SETTINGS.doublePwrBtn = CrossPointSettings::IGNORE;
  }

  LOG_DBG("MAIN", "Starting CrossPoint version " CROSSPOINT_VERSION);

  // Apply a switch moved during sleep before the first paint, so the wake
  // screen does not draw in the old night mode and then repaint.
  handleSlideSwitch();

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  // Only a verified deep-sleep wake may use the one-shot persisted flag.
  // Otherwise a stale flag could suppress the splash on a cold boot.
  const BootResume resume = isSilentReboot         ? BootResume::Silent
                            : isPersistedSleepWake ? BootResume::SplashlessWake
                                                   : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;
  bool cleanInitialHome = false;

  setupDisplayAndFonts(resume != BootResume::Splash);

#if FREEINK_DEVICE_PAPERS3
  // A power-on that follows a running session is a button click: show the
  // sleep screen and power off, since the button cannot be read while running.
  // Power lost mid-session reads the same and costs one extra click. The record
  // is cleared first: if that write fails, boot normally instead of sleeping on
  // every power-on.
  if (const RunState lastRun = loadRunState(); lastRun != RunState::Asleep && esp_reset_reason() == ESP_RST_POWERON &&
                                               !recoveryFirmwareMode && noteRunState(RunState::Asleep)) {
    LOG_INF("MAIN", "Power button clicked while running, sleeping");
    APP_STATE.lastSleepFromReader = lastRun == RunState::Reading;
    // The power cut skipped the reader's exit, which clears this load guard.
    // A saved path means the book did open.
    if (APP_STATE.lastSleepFromReader && !APP_STATE.openEpubPath.empty()) APP_STATE.readerActivityLoadCount = 0;
    APP_STATE.saveToFile();
    repaintForClickSleep();
    bleturner::beforeSleep(2000);
    activityManager.goToSleep(false);
    display.deepSleep();
    Storage.prepareForDeepSleep();
    powerManager.startDeepSleep(gpio);
  }
#endif

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::SplashlessWake:
      // One-shot flag: re-arm the splash for the next ordinary boot. Save
      // before any painting so a hang in the blocking paint path can't strand
      // us in a splashless-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (Storage.exists(SLEEP_FRAME_FILE) && loadSleepFrameBuffer()) {
        if (gpio.deviceIsX3()) {
          // begin() clears the X3 controller RAM, so restore the saved frame as
          // the baseline for the first reader paint without refreshing the panel.
          renderer.cleanupGrayscaleWithFrameBuffer();
          allowFastInitialReaderRefresh = true;
        }
      } else {
        // With the fading fix the X3 wake refresh is not promoted to HALF, and
        // controller RAM is white; clean the retained sleep image on the first Home paint.
        cleanInitialHome = true;
      }
      break;
    case BootResume::Splash:
      // Boot splash removed for speed: setupDisplayAndFonts() above already ran the
      // panel-clearing pass for a clean screen, so skip painting the splash frame and
      // let the routing block below paint the target activity (home/reader) directly.
      break;
  }

  // Output polarity is resolved per render by ActivityManager (night mode
  // inverts only the reading surfaces), so nothing to restore here.

  const bool isSharedBackPower = (BoardConfig::ACTIVE.input.back == BoardConfig::ACTIVE.input.power &&
                                  BoardConfig::ACTIVE.input.back != BoardConfig::PIN_UNASSIGNED);
  if (recoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivity(
        std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
  } else if (rebootedFromPanic) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_JOIN_NETWORK) {
    // Rebooted on the way *into* File Transfer > Join Network for a fresh heap;
    // resume that flow directly instead of landing on home.
    activityManager.goToJoinNetwork();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_SETTINGS) {
    // Back out of the WiFi rows and the user is where they left off, not on Home.
    activityManager.goToSettings(SettingsSection::Network);
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             (!isSharedBackPower && mappedInputManager.isPressed(MappedInputManager::Button::Back)) ||
             APP_STATE.readerActivityLoadCount > 0) {
    // Boot to home screen if no book is open, last sleep was not from reader, back button is held, or reader activity
    // crashed (indicated by readerActivityLoadCount > 0)
    activityManager.goHome(HomeMenuItem::NONE, cleanInitialHome);
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    activityManager.goToReader(path, allowFastInitialReaderRefresh);
  }

  if (resume == BootResume::Silent) {
    // Wait for the first paint before dispatching input. A boot-time
    // confirm edge could otherwise open the most recent book before Home is visible.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
  } else if (wakeupReason == HalGPIO::WakeupReason::PowerButton) {
    // A normal sleep wake retains the wallpaper until the first activity
    // physically refreshes the panel. Complete that paint before setup exits
    // so the screen cannot remain on the retained sleep frame.
    activityManager.requestUpdateAndWait();
  }

  PowerTrace::mark(PowerTrace::BootDisplay);
  BatteryLog::begin();
  PowerTrace::mark(PowerTrace::Running);

  allowSleepAt = millis() + 2000;
  mappedInputManager.beginPowerInput(!isSilentReboot || suppressRestartPower, mappedInputManager.isPowerHeld());
  allowSleepAt = millis() + (isSilentReboot ? 0 : 2000);
}

// --- Power-draw instrumentation (CMD:PWR / CMD:HIZ) ---------------------------
// Measuring idle consumption is the only way to tell whether a power change is
// worth its risk, and the board already carries the meter: a BQ27220 fuel gauge
// (0x55) plus a BQ25896 charger (0x6B) on the shared I2C bus. BatteryMonitor
// reads three of the gauge's registers but exposes no current, so these two
// commands go straight to the silicon.
//
// The catch: with USB attached, VBUS feeds SYS and the gauge sees only the
// CHARGE current, never the system load — so a naive reading over the serial
// cable is meaningless. CMD:HIZ works around it. Setting the BQ25896's EN_HIZ
// bit disconnects the charger's input stage from VBUS, so SYS is drawn entirely
// from the battery while the USB DATA lines stay up and the serial console
// survives. Current() then reports true system draw. Clear it to resume
// charging.
//
// Register maps are deliberately NOT hardcoded beyond the three the codebase has
// already proven on hardware (Voltage 0x08, Current 0x0C, StateOfCharge 0x2C in
// BatteryMonitor.cpp). The rest of the standard command space is dumped raw so
// the coulomb counter can be identified from real values rather than from a
// datasheet transcription that may not match this part.
namespace {

// The gauge's I2C controller, mirroring BatteryMonitor::gaugeWire().
TwoWire& debugGaugeWire() {
#if SOC_I2C_NUM > 1
  if (BoardConfig::ACTIVE.batteryGauge.i2cBus == 1) return Wire1;
#endif
  return Wire;
}

// Gauge commands are 16-bit little-endian; charger registers are single bytes.
bool debugReadReg16(uint8_t addr, uint8_t reg, uint16_t& out) {
  if (addr == 0) return false;
  TwoWire& bus = debugGaugeWire();
  bus.beginTransmission(addr);
  bus.write(reg);
  if (bus.endTransmission(false) != 0) return false;
  if (bus.requestFrom(static_cast<int>(addr), 2) != 2) return false;
  const uint8_t lo = bus.read();
  const uint8_t hi = bus.read();
  out = static_cast<uint16_t>(lo | (hi << 8));
  return true;
}

bool debugReadReg8(uint8_t addr, uint8_t reg, uint8_t& out) {
  if (addr == 0) return false;
  TwoWire& bus = debugGaugeWire();
  bus.beginTransmission(addr);
  bus.write(reg);
  if (bus.endTransmission(false) != 0) return false;
  if (bus.requestFrom(static_cast<int>(addr), 1) != 1) return false;
  out = bus.read();
  return true;
}

bool debugWriteReg8(uint8_t addr, uint8_t reg, uint8_t value) {
  if (addr == 0) return false;
  TwoWire& bus = debugGaugeWire();
  bus.beginTransmission(addr);
  bus.write(reg);
  bus.write(value);
  return bus.endTransmission() == 0;
}

// Dump everything the power block can tell us. Decoded values first (the three
// registers BatteryMonitor already trusts), then raw blocks.
void dumpPowerTelemetry() {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.gaugeAddr == 0) {
    logSerial.printf("PWR_ERR:no_gauge\n");
    return;
  }

  // Bring the bus up the same way a normal battery read would, so this works
  // even if nothing has polled the gauge yet this boot.
  static const BatteryMonitor debugBattery;
  const auto st = debugBattery.readStatus();

#if FREEINK_DEVICE_LILYGO
  // The T5S3's I2C bus is shared with the PCA9535, the EPD PMIC and the
  // digitizer; take the board mutex so a refresh in flight cannot interleave.
  BoardT5S3::ScopedI2CLock lock;
#endif

  uint16_t mv = 0, cur = 0, soc = 0;
  const bool mvOk = debugReadReg16(g.gaugeAddr, 0x08, mv);
  const bool curOk = debugReadReg16(g.gaugeAddr, 0x0C, cur);
  const bool socOk = debugReadReg16(g.gaugeAddr, 0x2C, soc);
  // Current() is signed: negative = discharging (this is what we want to read),
  // positive = charging.
  const int16_t curMa = static_cast<int16_t>(cur);
  logSerial.printf("PWR: mv=%u(ok=%d) current_ma=%d(ok=%d) soc=%u(ok=%d) charging=%d ext=%d ms=%lu\n", mv, mvOk, curMa,
                   curOk, soc, socOk, st.charging, st.externalPower, millis());

  // Raw standard-command space, 8 words per line: small writes so HWCDC's TX
  // ring never overruns (see the SCREENSHOT dump for the same constraint).
  for (uint8_t base = 0x00; base < 0x40; base += 0x10) {
    char line[128];
    int n = snprintf(line, sizeof(line), "PWR_GAUGE:%02X:", base);
    for (uint8_t off = 0; off < 0x10 && n > 0 && n < static_cast<int>(sizeof(line)); off += 2) {
      uint16_t w = 0;
      const bool ok = debugReadReg16(g.gaugeAddr, static_cast<uint8_t>(base + off), w);
      n += snprintf(line + n, sizeof(line) - n, ok ? " %04X" : " ----", w);
    }
    logSerial.printf("%s\n", line);
    logSerial.flush();
  }

  if (g.chargerAddr != 0) {
    char line[160];
    int n = snprintf(line, sizeof(line), "PWR_CHG:");
    for (uint8_t reg = 0x00; reg <= 0x14 && n > 0 && n < static_cast<int>(sizeof(line)); ++reg) {
      uint8_t v = 0;
      const bool ok = debugReadReg8(g.chargerAddr, reg, v);
      n += snprintf(line + n, sizeof(line) - n, ok ? " %02X" : " --", v);
    }
    logSerial.printf("%s\n", line);
    uint8_t reg00 = 0;
    if (debugReadReg8(g.chargerAddr, 0x00, reg00)) {
      logSerial.printf("PWR_HIZ:%d\n", (reg00 & 0x80) ? 1 : 0);
    }
  }
  logSerial.flush();
}

// Profile where the current actually goes, one load at a time.
//
// Order matters and it is the opposite of intuition: measure the BIG loads
// first. The frontlight and the GT911 are tens of mA and single-digit mA, both
// far above the gauge's noise floor, so Current() reads them directly in
// seconds. Only the CPU's own idle draw is small enough to need the slow
// coulomb-counting method -- so it is measured last, against a floor that is
// by then already known. Optimising the CPU before knowing what the peripherals
// cost would be optimising the wrong thing.
//
// Ends in a restart: holding the GT911 in reset is easy, but bringing it back
// needs the SDK's private beginGt911() and its address-selection timing. A
// reboot restores it deterministically, and the results are in RTC memory.
void setChargerHiz(bool enable);  // defined below; the profiles run entirely on battery

// Sweep the frontlight and measure each step, because its cost is NOT linear in
// the percentage the user sets. FrontlightManager maps percent -> duty through a
// gamma 1.6554 table, and the PT4103 boost adds a fixed per-PWM-cycle overhead
// that does not shrink with duty. The honest model is affine in DUTY,
// I = a*duty + b, which needs at least two points -- one of them at low duty or
// `b` is ill-conditioned.
//
// Sweeping beats inferring here: at 2% the draw is ~2 mA, sitting on a +-1 mA
// noise floor, so the dim end is the part least worth trusting to a single
// measurement. Measure the bright steps accurately and let the dim end be
// predicted by the fit rather than measured badly.
void runFrontlightSweep() {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  constexpr uint8_t BQ27220_CURRENT = 0x0C;
  if (g.gaugeAddr == 0 || !Frontlight.present()) {
    logSerial.printf("FLSWEEP_ERR:no_gauge_or_frontlight\n");
    return;
  }

  const bool wasOn = Frontlight.isOn();
  const uint8_t wasBrightness = Frontlight.brightness();

  setChargerHiz(true);
  Frontlight.setOn(false);
  delay(3000);
  long dark = 0;
  for (int i = 0; i < 4; ++i) {
    uint16_t raw = 0;
    debugReadReg16(g.gaugeAddr, BQ27220_CURRENT, raw);
    dark += static_cast<int16_t>(raw);
    delay(1000);
  }
  dark /= 4;
  logSerial.printf("FLSWEEP:off ma=%ld\n", dark);

  static const uint8_t STEPS[] = {1, 5, 10, 25, 50, 75, 100};
  Frontlight.setOn(true);
  for (uint8_t pct : STEPS) {
    Frontlight.setBrightness(pct);
    delay(3000);
    long sum = 0;
    for (int i = 0; i < 4; ++i) {
      uint16_t raw = 0;
      debugReadReg16(g.gaugeAddr, BQ27220_CURRENT, raw);
      sum += static_cast<int16_t>(raw);
      delay(1000);
    }
    const long mean = sum / 4;
    // Report the delta against the dark floor: that is the frontlight's own
    // cost, with the rest of the board subtracted out.
    logSerial.printf("FLSWEEP:pct=%u ma=%ld light_ma=%ld\n", pct, mean, dark - mean);
    logSerial.flush();
  }

  Frontlight.setBrightness(wasBrightness);
  Frontlight.setOn(wasOn);
  setChargerHiz(false);
  logSerial.printf("FLSWEEP_DONE:restored on=%d pct=%u\n", wasOn, wasBrightness);
  logSerial.flush();
}

void runPowerProfile() {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  constexpr uint8_t BQ27220_CURRENT = 0x0C;
  if (g.gaugeAddr == 0 || g.chargerAddr == 0) {
    logSerial.printf("PROF_ERR:no_gauge_or_charger\n");
    return;
  }

  // Averaged because Current() is a ~1 Hz conversion and jitters by a mA or two;
  // min/max come out too so a noisy step is visible rather than hidden.
  auto sample = [&](const char* label) {
    delay(4000);  // let the gauge's averaging window clear the change
    long sum = 0;
    int lo = 32767, hi = -32768;
    for (int i = 0; i < 5; ++i) {
      uint16_t raw = 0;
      debugReadReg16(g.gaugeAddr, BQ27220_CURRENT, raw);
      const int ma = static_cast<int16_t>(raw);
      sum += ma;
      if (ma < lo) lo = ma;
      if (ma > hi) hi = ma;
      delay(1000);
    }
    const long mean = sum / 5;
    logSerial.printf("PROF:%s mean_ma=%ld min=%d max=%d\n", label, mean, lo, hi);
    logSerial.flush();
    return mean;
  };

  // Everything below is measured on battery: with VBUS feeding SYS the gauge
  // would report charge current instead of load. Set here rather than left to
  // the caller so a forgotten CMD:HIZ:1 cannot silently invalidate a run.
  setChargerHiz(true);

  const bool frontlightWasOn = Frontlight.isOn();
  const uint8_t frontlightBrightness = Frontlight.brightness();
  logSerial.printf("PROF_START:frontlight_on=%d brightness=%u\n", frontlightWasOn, frontlightBrightness);

  if (!frontlightWasOn) {
    Frontlight.setOn(true);
    Frontlight.setBrightness(frontlightBrightness);
  }
  const long withLight = sample("frontlight_on");

  Frontlight.setOn(false);
  const long noLight = sample("frontlight_off");

  // Park the digitizer the way the deep-sleep path does (TouchConfig::
  // holdResetInSleep): nothing gates its power on this board, so reset is the
  // only off switch it has.
  const auto& t = BoardConfig::ACTIVE.touch;
  if (t.reset >= 0) {
    gpio_hold_dis(static_cast<gpio_num_t>(t.reset));
    pinMode(t.reset, OUTPUT);
    digitalWrite(t.reset, LOW);
  }
  const long noTouch = sample("touch_off");

  setChargerHiz(false);

  logSerial.printf("PROF_SUMMARY:frontlight_ma=%ld gt911_ma=%ld floor_ma=%ld\n", withLight - noLight, noLight - noTouch,
                   noTouch);
  logSerial.printf("PROF_NOTE:restarting to restore the digitizer\n");
  logSerial.flush();
  delay(500);
  esp_restart();
}

// Spend `seconds` in light sleep and report what it cost, so the saving can be
// measured before deciding whether to build it into the main loop.
//
// Measuring this needs care. The gauge cannot be read while the CPU is halted,
// and Current() at a few mA sits near the BQ27220's noise floor anyway, so the
// real number comes from the coulomb counter: RemainingCapacity before and
// after, over a window long enough to move a whole mAh (at ~2 mA that is about
// 30 minutes). Current() is still sampled immediately on wake as a rough
// cross-check -- its conversion window will have been mostly asleep.
//
// Run it with CMD:HIZ:1 or the numbers describe the charger, not the board.
void runLightSleepProbe(uint32_t seconds, bool useLightSleep) {  // NOLINT(readability-function-size)
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  constexpr uint8_t BQ27220_REMAINING_CAPACITY = 0x10;
  constexpr uint8_t BQ27220_CURRENT = 0x0C;
  if (g.gaugeAddr == 0 || seconds == 0) {
    logSerial.printf("LSLEEP_ERR:no_gauge_or_zero\n");
    return;
  }
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    logSerial.printf("LSLEEP_ERR:wifi_active\n");
    return;
  }

  uint16_t remCapStart = 0;
  debugReadReg16(g.gaugeAddr, BQ27220_REMAINING_CAPACITY, remCapStart);
  // The frontlight is the largest single load on this board -- tens of mA, far
  // more than anything the CPU does at idle. Leaving it on would swamp the very
  // difference being measured, so park it and restore it afterwards.
  // Own the battery-isolation switch rather than trusting the caller to have set
  // it: this probe deliberately kills the USB console partway through, so a
  // forgotten CMD:HIZ:0 afterwards would leave the board running off its battery
  // with no way to notice. The loop is known to return (verified: finished=1),
  // so clearing it at the end is reliable.
  setChargerHiz(true);

  const bool frontlightWasOn = Frontlight.isOn();
  if (frontlightWasOn) Frontlight.setOn(false);

  logSerial.printf("LSLEEP_START:secs=%lu mode=%s remcap=%u frontlight_was=%d\n", static_cast<unsigned long>(seconds),
                   useLightSleep ? "lightsleep" : "baseline", remCapStart, frontlightWasOn);
  // Stamp the slot BEFORE sleeping and clear reachedEnd: if the loop never
  // returns, the next boot sees a valid magic with reachedEnd == 0, which
  // distinguishes 'light sleep killed it' from 'probe never ran'.
  lsleepMagic = LSLEEP_RESULT_MAGIC;
  lsleepReachedEnd = 0;
  lsleepIterations = seconds;
  lsleepRemCapStart = remCapStart;
  lsleepRemCapEnd = 0;
  lsleepElapsedMs = 0;
  lsleepTimerWakes = 0;
  lsleepGpioWakes = 0;
  lsleepCurrentMa = 0;

  logSerial.flush();
  delay(50);  // let the console drain before the peripheral loses its clock

  // The framebuffer and the page cache live in PSRAM; its rail must stay up or
  // the screen comes back as noise.
  esp_sleep_pd_config(ESP_PD_DOMAIN_VDDSDIO, ESP_PD_OPTION_ON);

  // Wake on the page-turn button as well as the timer, so the probe stays
  // interruptible and the GPIO path gets exercised at the same time.
#if FREEINK_DEVICE_LILYGO
  gpio_wakeup_enable(static_cast<gpio_num_t>(T5S3_BOOT_BTN), GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
#endif

  // Bound the loop by ITERATION COUNT, not by a millis() deadline. Whether
  // millis() advances across light sleep is exactly the thing under test, and
  // when it does not, a `while (millis() - start < target)` loop never
  // terminates -- it needs that many milliseconds of AWAKE time, which at one
  // second of sleep per iteration is hours. That hung the first version.
  const unsigned long startMs = millis();
  uint32_t timerWakes = 0, gpioWakes = 0, otherWakes = 0;
  for (uint32_t i = 0; i < seconds; ++i) {
    if (!useLightSleep) {
      // Baseline: reproduce what the idle main loop does today -- reduced clock,
      // 50 ms delays -- for the same wall time, measured the same way. Without
      // an A/B measured through one instrument, the light-sleep number has
      // nothing trustworthy to be compared against.
      powerManager.setPowerSaving(true);
      for (int j = 0; j < 20; ++j) delay(50);
      ++timerWakes;
      if ((i % 10) == 9) {
        logSerial.printf("LSLEEP_TICK:%lu/%lu ms=%lu\n", static_cast<unsigned long>(i + 1),
                         static_cast<unsigned long>(seconds), millis());
        logSerial.flush();
      }
      continue;
    }
    esp_sleep_enable_timer_wakeup(1000000ULL);  // 1 s chunks, so the probe stays interruptible
    esp_light_sleep_start();
    switch (esp_sleep_get_wakeup_cause()) {
      case ESP_SLEEP_WAKEUP_TIMER:
        ++timerWakes;
        break;
      case ESP_SLEEP_WAKEUP_GPIO:
        ++gpioWakes;
        break;
      default:
        ++otherWakes;
        break;
    }
    // Heartbeat, so a run that loses the console still proves it was cycling.
    if ((i % 10) == 9) {
      logSerial.printf("LSLEEP_TICK:%lu/%lu ms=%lu\n", static_cast<unsigned long>(i + 1),
                       static_cast<unsigned long>(seconds), millis());
      logSerial.flush();
    }
  }
  // Reported, not trusted: comparing this against `seconds` is how we learn
  // whether the system clock is corrected for time spent asleep.
  const unsigned long elapsedMs = millis() - startMs;

  // Read Current() first: its averaging window is the one that just ended.
  uint16_t curRaw = 0, remCapEnd = 0;
  debugReadReg16(g.gaugeAddr, BQ27220_CURRENT, curRaw);
  debugReadReg16(g.gaugeAddr, BQ27220_REMAINING_CAPACITY, remCapEnd);

#if FREEINK_DEVICE_LILYGO
  gpio_wakeup_disable(static_cast<gpio_num_t>(T5S3_BOOT_BTN));
#endif
  if (frontlightWasOn) Frontlight.setOn(true);
  setChargerHiz(false);

  lsleepElapsedMs = elapsedMs;
  lsleepRemCapEnd = remCapEnd;
  lsleepTimerWakes = timerWakes;
  lsleepGpioWakes = gpioWakes;
  lsleepCurrentMa = static_cast<int16_t>(curRaw);
  lsleepReachedEnd = 1;

  const int deltaMah = static_cast<int>(remCapStart) - static_cast<int>(remCapEnd);
  // mAh over hours = mA. Integer maths, so scale before dividing.
  const long avgMa = elapsedMs > 0 ? (deltaMah * 3600000L) / static_cast<long>(elapsedMs) : 0;
  logSerial.printf("LSLEEP_DONE:elapsed_ms=%lu remcap=%u->%u delta_mah=%d avg_ma=%ld current_ma=%d\n", elapsedMs,
                   remCapStart, remCapEnd, deltaMah, avgMa, static_cast<int16_t>(curRaw));
  logSerial.printf("LSLEEP_WAKES:timer=%lu gpio=%lu other=%lu\n", static_cast<unsigned long>(timerWakes),
                   static_cast<unsigned long>(gpioWakes), static_cast<unsigned long>(otherWakes));
  logSerial.flush();
}

// Print whatever the last probe stored. Safe to call at any time, including
// from a fresh boot after the console came back.
void dumpLightSleepResult() {
  if (lsleepMagic != LSLEEP_RESULT_MAGIC) {
    logSerial.printf("LSLEEP_RESULT:none\n");
    return;
  }
  const int deltaMah = static_cast<int>(lsleepRemCapStart) - static_cast<int>(lsleepRemCapEnd);
  const long avgMa =
      lsleepElapsedMs > 0 ? (static_cast<long>(deltaMah) * 3600000L) / static_cast<long>(lsleepElapsedMs) : 0;
  logSerial.printf("LSLEEP_RESULT:finished=%lu iters=%lu elapsed_ms=%lu remcap=%lu->%lu delta_mah=%d avg_ma=%ld\n",
                   static_cast<unsigned long>(lsleepReachedEnd), static_cast<unsigned long>(lsleepIterations),
                   static_cast<unsigned long>(lsleepElapsedMs), static_cast<unsigned long>(lsleepRemCapStart),
                   static_cast<unsigned long>(lsleepRemCapEnd), deltaMah, avgMa);
  logSerial.printf("LSLEEP_RESULT_WAKES:timer=%lu gpio=%lu current_ma=%ld\n",
                   static_cast<unsigned long>(lsleepTimerWakes), static_cast<unsigned long>(lsleepGpioWakes),
                   static_cast<long>(lsleepCurrentMa));
  logSerial.flush();
}

// Toggle BQ25896 EN_HIZ (REG00 bit 7). Read back so the caller sees what the
// charger actually latched rather than what we asked for.
void setChargerHiz(bool enable) {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.chargerAddr == 0) {
    logSerial.printf("HIZ_ERR:no_charger\n");
    return;
  }
#if FREEINK_DEVICE_LILYGO
  BoardT5S3::ScopedI2CLock lock;
#endif
  uint8_t reg00 = 0;
  if (!debugReadReg8(g.chargerAddr, 0x00, reg00)) {
    logSerial.printf("HIZ_ERR:read\n");
    return;
  }
  const uint8_t updated = enable ? static_cast<uint8_t>(reg00 | 0x80) : static_cast<uint8_t>(reg00 & 0x7F);
  if (!debugWriteReg8(g.chargerAddr, 0x00, updated)) {
    logSerial.printf("HIZ_ERR:write\n");
    return;
  }
  uint8_t verify = 0;
  debugReadReg8(g.chargerAddr, 0x00, verify);
  logSerial.printf("HIZ_OK:%d reg00=%02X->%02X\n", (verify & 0x80) ? 1 : 0, reg00, verify);
}

}  // namespace

// --- Low-battery protection ---------------------------------------------------
// Nothing in the firmware used to watch the battery: getBatteryPercentage() fed
// the status-bar glyph and nothing else, so the reader ran flat out until the
// hardware cut power mid-page. Reading position survives that (saveProgress()
// runs on every page change), but the reader dying without warning does not
// make for a device you trust on a trip.
//
// Phone-shaped policy: warn once, warn harder, then put itself away safely
// rather than being switched off by physics.
namespace {
constexpr uint16_t BATTERY_WARN_PCT = 15;     // first notice
constexpr uint16_t BATTERY_CRITICAL_PCT = 5;  // last notice
constexpr uint16_t BATTERY_SHUTDOWN_PCT = 2;  // save and sleep
// Voltage backstop, and NOT redundant with the percentage above. The gauge's
// scale is calibrated to its own terminate voltage, while this board browns out
// when the 3.3 V regulator runs out of headroom -- which happens at a HIGHER
// voltage, i.e. while the gauge still reports several percent left. Without
// this rule the 2% shutdown could simply never be reached. 3.40 V is a loaded
// Li-ion pack with very little usable charge left, and comfortably above any
// plausible regulator dropout.
constexpr uint16_t BATTERY_SHUTDOWN_MV = 3400;
// Re-arm each warning only after a clear recovery, so a percentage dithering
// across the threshold cannot pop the same toast every few seconds.
constexpr uint16_t BATTERY_REARM_MARGIN_PCT = 3;

bool warnedLowBattery = false;
bool warnedCriticalBattery = false;

#ifdef ENABLE_SERIAL_LOG
// CMD:BATTSIM:<pct>[:<mv>] overrides the readings so the thresholds below can be
// exercised on a full battery -- the one code path you cannot afford to ship
// untested is the one that only ever runs when the device is nearly dead.
// CMD:BATTSIM:-1 returns to the real gauge.
int simBatteryPct = -1;
int simBatteryMv = -1;
#endif

// Returns true when it has taken over the frame (a toast was shown, or the
// device is on its way to sleep and the caller must not keep running).
bool checkLowBattery() {
#ifdef ENABLE_SERIAL_LOG
  // An override also has to bypass the charging gate below, or the feature
  // stays untestable: the only way to hold a serial console is over the same
  // cable that makes isCharging() true.
  const bool simulating = simBatteryPct >= 0;
#else
  constexpr bool simulating = false;
#endif

#if FREEINK_DEVICE_PICCO
  const auto status = powerManager.getPiccoBatteryStatus();
  if (!simulating && !status.externalPowerKnown) return false;
  const bool onExternalPower = status.externalPower;
#else
  const bool onExternalPower = gpio.isCharging();
#endif
  // On the cable there is nothing to protect against. Clear the latches so
  // unplugging starts fresh.
  if (!simulating && onExternalPower) {
    warnedLowBattery = false;
    warnedCriticalBattery = false;
    return false;
  }

#if FREEINK_DEVICE_PICCO
  if (!simulating && !status.millivoltsKnown) return false;
  uint16_t pct = status.percentage;
  uint16_t mv = status.millivoltsKnown ? status.millivolts : 0;
#else
  uint16_t pct = powerManager.getBatteryPercentage();
  uint16_t mv = powerManager.getBatteryMillivolts();
#endif
#ifdef ENABLE_SERIAL_LOG
  if (simBatteryPct >= 0) pct = static_cast<uint16_t>(simBatteryPct);
  if (simBatteryMv >= 0) mv = static_cast<uint16_t>(simBatteryMv);
#endif

  // A board with no battery telemetry at all reports 0% forever; that must not
  // read as "empty" and sleep the device on every boot.
  if (pct == 0 && mv == 0) {
    return false;
  }

  const bool voltageCritical = mv != 0 && mv <= BATTERY_SHUTDOWN_MV;
  if (pct <= BATTERY_SHUTDOWN_PCT || voltageCritical) {
    LOG_INF("BATT", "Low-battery shutdown: %u%%, %u mV", pct, mv);
    {
      RenderLock lock;
      GUI.drawPopup(renderer, tr(STR_BATTERY_SHUTDOWN));
    }
    delay(2000);  // long enough to read before the panel retains the sleep frame
#if FREEINK_DEVICE_PICCO
    // The two-second warning also lets USB power avert the shutdown.
    if (!simulating && gpio.isUsbConnected()) {
      activityManager.requestUpdate();
      return true;
    }
#endif
    enterDeepSleep(false, "low-battery");
    return true;
  }

  if (pct <= BATTERY_CRITICAL_PCT) {
    if (!warnedCriticalBattery) {
      warnedCriticalBattery = true;
      LOG_INF("BATT", "Critical-battery warning: %u%%, %u mV", pct, mv);
      showActionToast(tr(STR_BATTERY_CRITICAL));
      return true;
    }
    return false;
  }
  if (pct > BATTERY_CRITICAL_PCT + BATTERY_REARM_MARGIN_PCT) {
    warnedCriticalBattery = false;
  }

  if (pct <= BATTERY_WARN_PCT) {
    if (!warnedLowBattery) {
      warnedLowBattery = true;
      LOG_INF("BATT", "Low-battery warning: %u%%, %u mV", pct, mv);
      showActionToast(tr(STR_BATTERY_LOW));
      return true;
    }
    return false;
  }
  if (pct > BATTERY_WARN_PCT + BATTERY_REARM_MARGIN_PCT) {
    warnedLowBattery = false;
  }
  return false;
}
}  // namespace

// --- Idle light sleep ---------------------------------------------------------
// Between page turns the reader used to spin: delay(50) at a reduced clock,
// burning 40 mA to display a page that is already on the panel and needs no
// power to stay there. Measured, light sleep takes that to 8 mA -- and since the
// e-paper holds its image and the user reads for a minute at a time, almost all
// of a reading session is spent in exactly this state.
//
// Deep sleep cannot be used here: waking from it is a cold boot, one to two
// seconds, which is unacceptable for a button press. Light sleep resumes in
// about a millisecond.
namespace {

// How long the device must be idle before it is worth sleeping. Short enough
// that a page being read is nearly all sleep, long enough that flicking through
// several pages in a row never pays sleep/wake overhead.
constexpr unsigned long LIGHT_SLEEP_IDLE_MS = 3000;

// Backstop wake. The page-forward button is the expander key, which can only be
// read over I2C -- so unlike BOOT and the touch IRQ it cannot be sampled by a
// sleeping CPU at all, only woken from by the PCA9535 INT line on GPIO38. That
// pin sits outside the RTC bank, and while light-sleep GPIO wakeup goes through
// the always-powered digital GPIO peripheral and should work, "should" is not
// good enough for the button the user presses most. A short timer means the
// worst case is a polled button, not a dead one.
constexpr uint64_t LIGHT_SLEEP_TIMER_US = 150000;  // 150 ms

bool lightSleepArmed = false;

#ifdef ENABLE_SERIAL_LOG
// CMD:LSFORCE:1 overrides the "not while on the cable" guard below. Without it
// the feature is untestable: it only ever engages unplugged, which is exactly
// when there is no console to observe it from.
bool lightSleepForced = false;
#endif

// Level-triggered LOW, because all three lines are active-low with pull-ups.
void armLightSleepWakeSources() {
  if (lightSleepArmed) return;
  lightSleepArmed = true;

  // Framebuffer and page cache live in octal PSRAM; its rail must stay up or the
  // screen comes back as noise.
  esp_sleep_pd_config(ESP_PD_DOMAIN_VDDSDIO, ESP_PD_OPTION_ON);

  const auto arm = [](const int pin, const bool wake = true) {
    if (pin < 0) return;
    const auto gpioNum = static_cast<gpio_num_t>(pin);
    // Keep the awake pin configuration through sleep. The S3 otherwise applies a
    // SEPARATE sleep-time configuration on sleep entry, which drops the pull-up
    // and leaves these active-low lines floating -- the same documented gotcha
    // the SDK calls out for the frontlight's LEDC pads. On the GT911 INT line
    // that shows up as a sensitivity fault rather than an obvious failure: a
    // brief, weak pulse from a fingertip no longer pulls a floating line low
    // cleanly, so only broad firm contact registers.
    gpio_sleep_sel_dis(gpioNum);
    gpio_pullup_en(gpioNum);
    if (wake) gpio_wakeup_enable(gpioNum, GPIO_INTR_LOW_LEVEL);
  };
  // Every key the board has a pin for. A key that cannot wake the CPU is not
  // read until the 150 ms timer does, and a debounce then needs a second sample
  // after that -- which is how a tap came to want ~600 ms of holding before the
  // pins moved into BoardConfig. Unwired pins are safe to arm: the HAL holds
  // them pulled up, so an empty pad sits HIGH rather than waking on noise.
  const auto& input = BoardConfig::ACTIVE.input;
  for (const int8_t pin : {input.back, input.confirm, input.left, input.right, input.up, input.down, input.power}) {
    arm(pin);
  }
#if FREEINK_DEVICE_LILYGO
  arm(T5S3_PCA9535_INT);  // the expander key, which has no pin of its own
#endif
  // Touch and the capacitive home key. A latched line is armed around each sleep.
  arm(BoardConfig::ACTIVE.touch.irq, !gpio.touchEdgeLatched());
  esp_sleep_enable_gpio_wakeup();
}

// Why light sleep is not being entered, or nullptr when nothing is in the way.
//
// This used to be a chain of bare `return false`s inside tryIdleLightSleep().
// Every one of them is a correct reason to stay awake and none of them left a
// trace, so when light sleep silently stopped happening for a week the log could
// only show the absence -- lsleep_ms flat while page turns kept climbing -- and
// not the cause. Naming each rejection costs a string constant.
const char* lightSleepBlocker(unsigned long idleForMs) {
  if (!SETTINGS.lightSleepIdle) return "setting-off";
  if (idleForMs < LIGHT_SLEEP_IDLE_MS) return "not-idle-yet";

  // Between page turns and nowhere else. A page held on screen mid-book is the
  // only state that is genuinely idle for minutes at a time; the home screen,
  // the reader menu and every settings page expect input to be acted on
  // promptly, and the saving there would be worth far less than the risk.
  if (!activityManager.isReaderOnTop()) return "not-reader";

  // Anything with work in flight must keep its clocks: light sleep halts BOTH
  // cores, not just this task.
  if (activityManager.skipLoopDelay()) return "busy-loop";  // webserver / OTA
  if (WiFi.getMode() != WIFI_MODE_NULL) return "wifi-up";   // radio needs its clocks
  if (deepSleepInProgress) return "deep-sleeping";
  if (activityManager.isRenderBusy()) return "render-busy";  // would freeze it mid-draw

  // A held button would re-trigger a level wake instantly, spinning instead of
  // sleeping -- and both hold actions (power off, touch toggle) time their hold
  // in the main loop, so the loop has to keep running while a key is down.
  if (gpio.isPressed(HalGPIO::BTN_POWER)) return "power-held";
  if (gpio.rawIsPressed(HalGPIO::BTN_DOWN)) return "userkey-held";

#ifdef ENABLE_SERIAL_LOG
  // Light sleep kills the USB-Serial/JTAG console for good (verified: the device
  // keeps running, the console does not come back until the cable is replugged).
  // On the cable there is nothing to save anyway, so keep the console usable.
  if (!lightSleepForced && gpio.isCharging()) return "on-cable";
#endif
  return nullptr;
}

// Most recent answer from the above, plus how often the sleep itself was refused
// by the SDK. Reported by CMD:IDLE.
const char* lastLightSleepBlocker = "never-tried";
uint32_t lightSleepEntries = 0;
uint32_t lightSleepRejects = 0;

// True when the frame was spent asleep and the caller should skip its own delay.
bool tryIdleLightSleep(unsigned long idleForMs) {
  const char* blocker = lightSleepBlocker(idleForMs);
  if (blocker != nullptr) {
    // "not-idle-yet" is the normal state of a device someone is reading on, so
    // recording it would overwrite the answer the caller actually wants.
    if (strcmp(blocker, "not-idle-yet") != 0) lastLightSleepBlocker = blocker;
    return false;
  }

  // Last, because it can block: a deferred panel refresh may still be running
  // after the render task has let go of its lock, and the panel must be idle
  // before both cores stop. No-op when nothing is pending. Placed after every
  // cheap guard so a frame that will not sleep never waits here.
  display.waitRefreshComplete();

  armLightSleepWakeSources();
  esp_sleep_enable_timer_wakeup(LIGHT_SLEEP_TIMER_US);

  // Rejection is normal and frequent -- a pending interrupt, or a peripheral
  // holding a sleep lock. Measured at roughly one call in three during the
  // bench probe. Report it so the caller falls back to its ordinary delay
  // rather than busy-looping through a sleep that never happens.
  const unsigned long before = millis();
  gpio.armTouchSleepWake();
  const bool slept = esp_light_sleep_start() == ESP_OK;
  gpio.disarmTouchSleepWake();
  if (slept) {
    ++lightSleepEntries;
    lastLightSleepBlocker = "none";
  } else {
    ++lightSleepRejects;
    lastLightSleepBlocker = "sdk-refused";
  }
  // millis() runs off the RTC timer, which keeps counting while the CPU is
  // halted, so this delta is the time the telemetry would otherwise miss
  // entirely (BatteryLog::accumulate only runs between sleeps).
  if (slept) BatteryLog::noteLightSleep(static_cast<uint32_t>(millis() - before));
  return slept;
}

}  // namespace

#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
static bool parseSerialNumber(const char* start, const char* end, long& value) {
  char* next;
  errno = 0;
  value = strtol(start, &next, 10);
  return next != start && next == end && errno != ERANGE && value >= 0;
}
#endif

void loop() {
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  // Button-action requests live for one input frame: cleared here, raised by
  // dispatchConfigurableButtons() below, consumed by the activity's loop().
  MappedInputManager::clearFrameActionRequests();
  mappedInputManager.update();

  // Bluetooth page turner, before the USB drive's early return: a card handed to USB stops the radio
  // before anything else.
  bleturner::Scene scene{};
  // Home counts only for builds whose radio may start there (the S3 profile, RadioPolicy.h).
  const bool homeShown = activityManager.isForegroundHomeShown();
  const bool remoteContext = activityManager.isRemoteReaderContext();
  scene.where = remoteContext ? bleturner::Where::Reader
                : homeShown   ? bleturner::Where::Home
                              : bleturner::Where::Elsewhere;
  scene.visit = activityManager.visit();
  scene.pageShown = homeShown || remoteContext;
  scene.storageBusy = activityManager.requiresExclusiveStorageLoop();
  scene.wifiOn = WiFi.getMode() != WIFI_MODE_NULL;
  bool remoteActed = bleturner::tick(scene);

  if (activityManager.requiresExclusiveStorageLoop()) {
    // USB Drive handed the raw SD card to the host. Do not run screenshots,
    // sleep, shortcuts, or normal navigation while its filesystem is detached.
    activityManager.loop();
    if (gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() || remoteActed) {
      lastInputTime = millis();
    }
    idleDisplayWhileAwake();
    if (activityManager.preventAutoSleep()) {
      powerManager.setPowerSaving(false);
      delay(10);
    } else {
      // No host is active, so a slower loop is safe. The activity itself times
      // out the raw-storage handoff rather than entering deep sleep detached.
      powerManager.setPowerSaving(true);
      delay(50);
    }
    return;
  }

  // After the exclusive-storage return: it saves settings to the SD card.
  handleSlideSwitch();
  halTiltSensor.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity());

  // Under the render lock, so a step never overlaps the themes' gauge reads.
  static bool gaugeCapacityPending = true;
  if (gaugeCapacityPending) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) gaugeCapacityPending = BatteryMonitor::loadDesignCapacity();
  }

  renderer.setGlyphWeight(SETTINGS.textStrokeWeight);
  renderer.setFadingFix(SETTINGS.fadingFix && CrossPointSettings::fadingFixSupported());

#if FREEINK_DEVICE_PAPERS3
  noteRunState(activityManager.isReaderActivity() ? RunState::Reading : RunState::Running);
#endif

  // The ROM console does not depend on Arduino USB CDC's connection state.
  if ((Serial || FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF) && millis() - lastMemPrint >= 10000) {
    const auto heap = HalMemory::getInternalHeap();
    LOG_INF("MEM", "Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes", heap.freeBytes,
            heap.totalBytes, heap.minFreeBytes, heap.largestBlockBytes);
#ifdef BOARD_HAS_PSRAM
    const auto psram = HalMemory::getPsramHeap();
    LOG_INF("MEM", "PSRAM: Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes",
            psram.freeBytes, psram.totalBytes, psram.minFreeBytes, psram.largestBlockBytes);
#endif
    lastMemPrint = millis();
  }

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  if (logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        logSerial.printf("SCREENSHOT_DIM:%dx%d\n", renderer.getDisplayWidth(), renderer.getDisplayHeight());
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        uint8_t* buf = display.getFrameBuffer();
        // HWCDC drops the tail of a large write once its 256-byte TX ring
        // overruns the host's drain rate (a timeout flips its internal
        // "connected" flag and the rest is discarded). Pace the dump to the
        // USB drain rate: small chunks, flush between them, give up only if
        // the host stops draining entirely.
        uint32_t stalls = 0;
        for (uint32_t off = 0; off < bufferSize && stalls < 400;) {
          const uint32_t n = bufferSize - off < 256 ? bufferSize - off : 256;
          const size_t w = logSerial.write(buf + off, n);
          logSerial.flush();
          if (w == 0) {
            ++stalls;
            delay(5);
          } else {
            stalls = 0;
            off += w;
          }
        }
        logSerial.printf("SCREENSHOT_END\n");
      } else if (cmd.startsWith("KEY:")) {
        // CMD:KEY:<NAME>[:<holdMs>] — fake a button press (see HalGPIO::injectButton)
        String name = cmd.substring(4);
        unsigned long holdMs = 0;
        const int colon = name.indexOf(':');
        if (colon >= 0) {
          holdMs = name.substring(colon + 1).toInt();
          name = name.substring(0, colon);
        }
        int idx = -1;
        if (name == "BACK")
          idx = HalGPIO::BTN_BACK;
        else if (name == "CONFIRM")
          idx = HalGPIO::BTN_CONFIRM;
        else if (name == "LEFT")
          idx = HalGPIO::BTN_LEFT;
        else if (name == "RIGHT")
          idx = HalGPIO::BTN_RIGHT;
        else if (name == "UP")
          idx = HalGPIO::BTN_UP;
        else if (name == "DOWN")
          idx = HalGPIO::BTN_DOWN;
        else if (name == "POWER")
          idx = HalGPIO::BTN_POWER;
        if (idx >= 0) {
          gpio.injectButton(static_cast<uint8_t>(idx), holdMs);
          logSerial.printf("KEY_OK:%s:%lu\n", name.c_str(), holdMs);
        } else {
          logSerial.printf("KEY_ERR:%s\n", name.c_str());
        }
      } else if (cmd.startsWith("TAP:") || cmd.startsWith("LONG:") || cmd.startsWith("SWIPE:")) {
        // CMD:TAP:x:y / CMD:LONG:x:y / CMD:SWIPE:x1:y1:x2:y2 — coordinates in
        // the LOGICAL frame (what a screenshot of the current orientation
        // shows). Inverse of GfxRenderer::tapToLogical back to the normalized
        // native-panel space the touch controller reports in.
        const int pW = renderer.getDisplayWidth();
        const int pH = renderer.getDisplayHeight();
        auto toNorm = [&](int lx, int ly, float& nx, float& ny) {
          int phyX = 0, phyY = 0;
          switch (renderer.getOrientation()) {
            case GfxRenderer::Orientation::Portrait:
              phyX = ly;
              phyY = pH - 1 - lx;
              break;
            case GfxRenderer::Orientation::PortraitInverted:
              phyX = pW - 1 - ly;
              phyY = lx;
              break;
            case GfxRenderer::Orientation::LandscapeClockwise:
              phyX = pW - 1 - lx;
              phyY = pH - 1 - ly;
              break;
            case GfxRenderer::Orientation::LandscapeCounterClockwise:
            default:
              phyX = lx;
              phyY = ly;
              break;
          }
          nx = (phyX + 0.5f) / pW;
          ny = (phyY + 0.5f) / pH;
        };
        int v[4] = {0, 0, 0, 0};
        int nVals = 0;
        {
          String rest = cmd.substring(cmd.indexOf(':') + 1);
          while (nVals < 4 && rest.length() > 0) {
            const int colon = rest.indexOf(':');
            v[nVals++] = (colon >= 0 ? rest.substring(0, colon) : rest).toInt();
            if (colon < 0) break;
            rest = rest.substring(colon + 1);
          }
        }
        float nx1, ny1;
        toNorm(v[0], v[1], nx1, ny1);
        if (cmd.startsWith("SWIPE:") && nVals == 4) {
          float nx2, ny2;
          toNorm(v[2], v[3], nx2, ny2);
          gpio.injectSwipe(nx1, ny1, nx2, ny2);
          logSerial.printf("TOUCH_OK:SWIPE:%d:%d:%d:%d\n", v[0], v[1], v[2], v[3]);
        } else if (cmd.startsWith("LONG:") && nVals == 2) {
          gpio.injectTouchLongPress(nx1, ny1);
          logSerial.printf("TOUCH_OK:LONG:%d:%d\n", v[0], v[1]);
        } else if (cmd.startsWith("TAP:") && nVals == 2) {
          gpio.injectTouchTap(nx1, ny1);
          logSerial.printf("TOUCH_OK:TAP:%d:%d\n", v[0], v[1]);
        } else {
          logSerial.printf("TOUCH_ERR:%s\n", cmd.c_str());
        }
      } else if (cmd == "BATT") {
        // Fuel-gauge diagnostics: raw SOC/voltage/charging as the gauge
        // reports them (e.g. to tell a "98% ceiling" gauge-sync issue from a
        // firmware display bug).
        static const BatteryMonitor debugBattery;
        const auto st = debugBattery.readStatus();
        logSerial.printf("BATT: pct=%u(known=%d) mv=%u(known=%d) charging=%d(known=%d) ext=%d(known=%d)\n",
                         st.percentage, st.percentageKnown, st.millivolts, st.millivoltsKnown, st.charging,
                         st.chargingKnown, st.externalPower, st.externalPowerKnown);
      } else if (cmd == "PWR") {
        // Power-draw snapshot. Pair with CMD:HIZ:1 or the current reading is
        // the charge current, not the system load.
        dumpPowerTelemetry();
      } else if (cmd == "FLSWEEP") {
        runFrontlightSweep();
      } else if (cmd == "BATTLOG") {
        // Dump the battery CSV over the wire, so reading a couple of days of
        // telemetry does not mean pulling the SD card out of the device.
        // Paced like the SCREENSHOT dump: HWCDC silently drops the tail of a
        // large write once its 256-byte TX ring overruns.
        HalFile logFile = Storage.open("/.crosspoint/battery.csv", O_RDONLY);
        if (!logFile) {
          logSerial.printf("BATTLOG_ERR:not_found\n");
        } else {
          const size_t total = logFile.fileSize();
          logSerial.printf("BATTLOG_START:%u\n", static_cast<unsigned>(total));
          uint8_t chunk[192];
          uint32_t stalls = 0;
          for (;;) {
            const int got = logFile.read(chunk, sizeof(chunk));
            if (got <= 0) break;
            // Retry the chunk in place rather than re-reading it: seeking back
            // on every stall is one more thing to get subtly wrong.
            int sent = 0;
            while (sent < got && stalls < 400) {
              const size_t w = logSerial.write(chunk + sent, got - sent);
              if (w == 0) {
                ++stalls;
                delay(5);
              } else {
                stalls = 0;
                sent += static_cast<int>(w);
                logSerial.flush();
              }
            }
            // Breathe between chunks. HWCDC can drop a chunk silently once the
            // host falls behind -- a first dump came back 874 of 1001 bytes with
            // no error anywhere, and a re-dump was complete.
            delay(2);
            if (stalls >= 400) break;  // host stopped draining entirely
          }
          logFile.close();
          logSerial.printf("\nBATTLOG_END\n");
        }
        logSerial.flush();
      } else if (cmd == "PWRPROF") {
        runPowerProfile();
      } else if (cmd == "LSLEEPRESULT") {
        dumpLightSleepResult();
      } else if (cmd.startsWith("LSLEEP:")) {
        runLightSleepProbe(static_cast<uint32_t>(cmd.substring(7).toInt()), true);
      } else if (cmd.startsWith("BASE:")) {
        runLightSleepProbe(static_cast<uint32_t>(cmd.substring(5).toInt()), false);
      } else if (cmd.startsWith("DSLEEP:")) {
#ifdef ENABLE_SERIAL_LOG
        // CMD:DSLEEP:<seconds> -- take the real deep-sleep path and come back
        // on a timer. The one thing a bench cannot otherwise do: a physical
        // button is the only way in and out, and the console does not survive
        // the trip, so a fault here (the panel PMIC left live, a release poll
        // that never returns, a reset instead of a sleep) has until now only
        // been visible as a hole in the battery log the morning after.
        // CMD:DSLEEP:<seconds>[:held|:leak]
        //
        // :held makes the release poll believe the power line never came back
        // up, which is the branch that decides between parking on a retry timer
        // and waking straight back up into a full boot.
        //
        // :leak arms a 150 ms timer wake first, exactly as the idle light sleep
        // does, and then sleeps. It reproduces on a bench what previously needed
        // a book, an unplugged device and a page turn: if wake sources leak into
        // deep sleep the device comes back in 150 ms, and if they are cleared it
        // comes back on the <seconds> timer instead. The two are impossible to
        // confuse in the log -- dsleep_ms moves by ~0 or by ~<seconds>.
        String rest = cmd.substring(7);
        bool simulateHeld = false;
        bool leakTimer = false;
        const int optSep = rest.indexOf(':');
        if (optSep >= 0) {
          const String opt = rest.substring(optSep + 1);
          simulateHeld = opt == "held";
          leakTimer = opt == "leak";
          rest = rest.substring(0, optSep);
        }
        const uint32_t secs = static_cast<uint32_t>(rest.toInt());
        logSerial.printf("DSLEEP_OK:%lu held=%d leak=%d\n", static_cast<unsigned long>(secs), simulateHeld ? 1 : 0,
                         leakTimer ? 1 : 0);
        logSerial.flush();
        if (leakTimer) esp_sleep_enable_timer_wakeup(LIGHT_SLEEP_TIMER_US);
        freeink::PowerManager::armDebugTimerWake(secs > 0 ? secs : 20, simulateHeld);
        enterDeepSleep(false, simulateHeld ? "debug-held" : (leakTimer ? "debug-leak" : "debug-timer"));
#endif
      } else if (cmd == "IDLE") {
#ifdef ENABLE_SERIAL_LOG
        // CMD:IDLE -- why the device is not saving power right now. Answers the
        // two questions the battery log cannot: what keeps resetting the
        // inactivity clock, and which guard is turning light sleep down.
        const unsigned long idleMs = millis() - lastActivityTime;
        logSerial.printf("IDLE:ms=%lu src=%s ls=%s entries=%lu rejects=%lu now=%s\n", idleMs, lastActivitySource,
                         lastLightSleepBlocker, static_cast<unsigned long>(lightSleepEntries),
                         static_cast<unsigned long>(lightSleepRejects),
                         lightSleepBlocker(idleMs) ? lightSleepBlocker(idleMs) : "clear");
        // src=key says a bound key is down, not which one. On a board where one
        // of them is an expander bit and four are bare solder pads, that is the
        // whole question.
        const auto& in = BoardConfig::ACTIVE.input;
        const int8_t keyPins[] = {in.back, in.confirm, in.left, in.right, in.up, in.down, in.power};
        for (const ConfigurableKey& key : CONFIGURABLE_KEYS) {
          const int8_t pin = key.button < 7 ? keyPins[key.button] : -1;
          // Both answers, because they can disagree: the pin is what the pad
          // reads right now, down= is what the debounced input layer believes.
          logSerial.printf("IDLE_KEY:btn=%u pin=%d level=%d down=%d\n", key.button, pin,
                           pin >= 0 ? digitalRead(pin) : -1, gpio.rawIsPressed(key.button) ? 1 : 0);
        }
        logSerial.flush();
#endif
      } else if (cmd.startsWith("LSFORCE:")) {
#ifdef ENABLE_SERIAL_LOG
        lightSleepForced = cmd.substring(8).toInt() != 0;
        logSerial.printf("LSFORCE_OK:%d\n", lightSleepForced ? 1 : 0);
        logSerial.flush();
#endif
      } else if (cmd.startsWith("BATTSIM:")) {
#ifdef ENABLE_SERIAL_LOG
        // CMD:BATTSIM:<pct>[:<mv>] -- see simBatteryPct.
        String rest = cmd.substring(8);
        const int colon = rest.indexOf(':');
        if (colon >= 0) {
          simBatteryMv = rest.substring(colon + 1).toInt();
          rest = rest.substring(0, colon);
        }
        simBatteryPct = rest.toInt();
        if (simBatteryPct < 0) simBatteryMv = -1;  // one switch turns the whole override off
        warnedLowBattery = false;
        warnedCriticalBattery = false;
        logSerial.printf("BATTSIM_OK:pct=%d mv=%d\n", simBatteryPct, simBatteryMv);
#endif
      } else if (cmd.startsWith("HIZ:")) {
        // CMD:HIZ:1 runs the board off its battery with USB still attached, so
        // the gauge measures real consumption; CMD:HIZ:0 restores charging.
        setChargerHiz(cmd.substring(4).toInt() != 0);
      } else if (cmd.startsWith("SET:") || cmd.startsWith("GET:")) {
        // CMD:SET:<jsonKey>:<value> / CMD:GET:<jsonKey> -- read or write any
        // uint8 setting by the same key the JSON API uses, so bringing up a
        // feature does not mean walking its screens by hand. Writes go through
        // saveToFile() like the UI does.
        const bool writing = cmd.startsWith("SET:");
        String rest = cmd.substring(4);
        int value = 0;
        if (writing) {
          const int colon = rest.lastIndexOf(':');
          if (colon < 0) {
            logSerial.printf("SET_ERR:need_key:value\n");
            logSerial.flush();
            return;
          }
          value = rest.substring(colon + 1).toInt();
          rest = rest.substring(0, colon);
        }
        const SettingInfo* found = nullptr;
        for (const auto& info : getSettingsList(&sdFontSystem.registry())) {
          if (info.key != nullptr && rest == info.key) {
            static SettingInfo copy;
            copy = info;
            found = &copy;
            break;
          }
        }
        if (found == nullptr || found->valuePtr == nullptr) {
          logSerial.printf("%s_ERR:unknown_key:%s\n", writing ? "SET" : "GET", rest.c_str());
        } else if (writing) {
          SETTINGS.*(found->valuePtr) = static_cast<uint8_t>(value);
          SETTINGS.saveToFile();
          logSerial.printf("SET_OK:%s=%u\n", rest.c_str(), SETTINGS.*(found->valuePtr));
        } else {
          logSerial.printf("GET:%s=%u\n", rest.c_str(), SETTINGS.*(found->valuePtr));
        }
        logSerial.flush();
      } else if (cmd.startsWith("GPIO:")) {
        // CMD:GPIO:<pin>[:<watchMs>] -- read a pin from the console, for
        // bringing up a wire before there is any firmware that uses it.
        // Configured INPUT_PULLUP, so a switch to GND reads 1 idle / 0 pressed;
        // with watchMs it polls and reports every change over that window.
        String rest = cmd.substring(5);
        unsigned long watchMs = 0;
        const int colon = rest.indexOf(':');
        if (colon >= 0) {
          watchMs = static_cast<unsigned long>(rest.substring(colon + 1).toInt());
          rest = rest.substring(0, colon);
        }
        const int pin = rest.toInt();
        if (pin < 0 || pin > 48) {
          logSerial.printf("GPIO_ERR:pin_out_of_range\n");
        } else {
          pinMode(pin, INPUT_PULLUP);
          delayMicroseconds(50);  // let the pull settle before the first sample
          int level = digitalRead(pin);
          logSerial.printf("GPIO:%d=%d (pullup; a switch to GND reads 0 when pressed)\n", pin, level);
          const unsigned long until = millis() + (watchMs > 30000 ? 30000 : watchMs);
          unsigned long changes = 0;
          while (millis() < until) {
            const int now = digitalRead(pin);
            if (now != level) {
              level = now;
              ++changes;
              logSerial.printf("GPIO:%d=%d t=%lums\n", pin, level, millis());
              logSerial.flush();
            }
            delay(5);
          }
          if (watchMs > 0) logSerial.printf("GPIO_DONE:%d changes=%lu\n", pin, changes);
          // Back to a plain input: INPUT_PULLUP on a pin the board drives (the
          // T5 S3's GPIO10 is the LoRa IRQ) is not a state to walk away from.
          pinMode(pin, INPUT);
        }
        logSerial.flush();
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
      } else if (cmd.startsWith("KEY ")) {
        // CMD:KEY CONFIRM|BACK|HOME|NEXT|PREV: one click, as from a page turner.
        String key = cmd.substring(4);
        key.trim();
        key.toUpperCase();
        const RemoteButton button = key == "CONFIRM" ? RemoteButton::Confirm
                                    : key == "BACK"  ? RemoteButton::Back
                                    : key == "HOME"  ? RemoteButton::Home
                                    : key == "NEXT"  ? RemoteButton::Next
                                    : key == "PREV"  ? RemoteButton::Previous
                                                     : RemoteButton::None;
        const bool accepted = mappedInputManager.injectRemoteClick(button);
        remoteActed |= accepted;
        logSerial.print(accepted ? "KEY_OK\n" : "KEY_ERR\n");
      } else if (cmd == "LIGHT" || cmd.startsWith("LIGHT ")) {
        // CMD:LIGHT percent: frontlight brightness, 0 = off. Not saved.
        long percent;
        if (Frontlight.present() && parseSerialNumber(cmd.c_str() + 5, cmd.c_str() + cmd.length(), percent) &&
            percent <= 100) {
          if (percent > 0) Frontlight.setBrightness(static_cast<uint8_t>(percent));
          Frontlight.setOn(percent > 0);
          logSerial.print("LIGHT_OK\n");
        } else {
          logSerial.print("LIGHT_ERR\n");
        }
      } else if (cmd == "TAP" || cmd.startsWith("TAP ")) {
        // CMD:TAP fx fy [ms]: touch at a fraction (0..1) of the screen as it is shown, from the
        // top left, held ms milliseconds (default: lifted on the next loop pass).
        float fx = -1.0f;
        float fy = -1.0f;
        long holdMs = 0;
        int afterX = 0, afterY = 0;
        const char* args = cmd.c_str() + 3;
        const char* end = cmd.c_str() + cmd.length();
        if (sscanf(args, "%f%n %f%n", &fx, &afterX, &fy, &afterY) == 2 &&
            isspace(static_cast<unsigned char>(args[afterX])) && fx >= 0 && fx <= 1 && fy >= 0 && fy <= 1 &&
            (args + afterY == end ||
             (isspace(static_cast<unsigned char>(args[afterY])) && parseSerialNumber(args + afterY, end, holdMs)))) {
          // Inverse of GfxRenderer::tapToLogical's orientation mapping.
          float nx = fx;
          float ny = fy;
          switch (renderer.getOrientation()) {
            case GfxRenderer::Portrait:
              nx = fy;
              ny = 1.0f - fx;
              break;
            case GfxRenderer::PortraitInverted:
              nx = 1.0f - fy;
              ny = fx;
              break;
            case GfxRenderer::LandscapeClockwise:
              nx = 1.0f - fx;
              ny = 1.0f - fy;
              break;
            default:
              break;
          }
          logSerial.print(gpio.injectTap(nx, ny, holdMs) ? "TAP_OK\n" : "TAP_ERR\n");
        } else {
          logSerial.print("TAP_ERR\n");
        }
      } else if (cmd.startsWith("WIFI:")) {
        const String rest = cmd.substring(5);
        const int sep = rest.indexOf(':');
        if (sep < 0) {
          LOG_ERR("DEBUGHOOK", "Usage: CMD:WIFI:<ssid>:<password>");
        } else {
          const String ssid = rest.substring(0, sep);
          const String password = rest.substring(sep + 1);
          LOG_INF("DEBUGHOOK", "Connecting to WiFi SSID '%s'", ssid.c_str());
          powerManager.setPowerSaving(false);  // avoid WiFi init during clock-scaled low-power mode
          WiFi.mode(WIFI_STA);
          WiFi.begin(ssid.c_str(), password.c_str());
          debugWifiConnecting = true;
          debugWifiStartedAt = millis();
        }
#endif
      }
    }
  }

  // Debug hook: poll WiFi connection state and start the web server once
  // joined, then pump handleClient() every loop tick.
  if (debugWifiConnecting) {
    if (WiFi.status() == WL_CONNECTED) {
      debugWifiConnecting = false;
      LOG_INF("DEBUGHOOK", "WiFi connected, IP=%s", WiFi.localIP().toString().c_str());
      debugWebServer.reset(new CrossPointWebServer());
      debugWebServer->begin(renderer);
      LOG_INF("DEBUGHOOK", "Web server running: %d", debugWebServer->isRunning());
    } else if (millis() - debugWifiStartedAt > kWifiDebugConnectTimeoutMs) {
      // Invalid credentials must not hold the device awake indefinitely.
      debugWifiConnecting = false;
      WiFi.mode(WIFI_OFF);
      LOG_ERR("DEBUGHOOK", "WiFi connect timed out after %lu ms", kWifiDebugConnectTimeoutMs);
    } else {
      static unsigned long lastWifiLog = 0;
      if (millis() - lastWifiLog > 2000) {
        lastWifiLog = millis();
        LOG_DBG("DEBUGHOOK", "WiFi status: %d", WiFi.status());
      }
    }
  }
  if (debugWebServer && debugWebServer->isRunning()) {
    // Mirror CrossPointWebServerActivity::loop()'s watchdog-safe burst
    // handling so this debug hook doesn't trip the watchdog on its own.
    resetTaskWatchdogIfSubscribed();
    for (int i = 0; i < 500 && debugWebServer->isRunning(); i++) {
      debugWebServer->handleClient();
      if ((i & 0x1F) == 0x1F) resetTaskWatchdogIfSubscribed();
      if ((i & 0x3F) == 0x3F) yield();
    }
  }

  // Check for any user activity (button press or release) or active background work
  if (lastActivityTime == 0) lastActivityTime = millis();
  // Read and clear unconditionally: leaving it set behind a short-circuited ||
  // would hand the next pass an activity it did not have.
  const bool keyActivity = configurableKeyActivity;
  configurableKeyActivity = false;
  // Evaluated separately rather than as one || so the winner can be named. A
  // single term stuck true here silently disables both the auto-sleep timeout
  // and the idle light sleep, and the device just quietly stops saving power.
  const char* activitySource = nullptr;
  if (keyActivity) {
    activitySource = "key";
  } else if (gpio.wasAnyPressed() || gpio.wasAnyReleased()) {
    activitySource = "button";
  } else if (gpio.wasTouchActivity()) {
    activitySource = "touch";
  } else if (halTiltSensor.hadActivity()) {
    activitySource = "tilt";
  } else if (activityManager.preventAutoSleep()) {
    activitySource = "activity-holds";
  }
  const bool userInput = keyActivity || gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() ||
                         halTiltSensor.hadActivity();
  if (remoteActed) activitySource = "bluetooth";
  if (userInput || remoteActed) lastInputTime = millis();
  idleDisplayWhileAwake();
  if (activitySource == nullptr && (debugWifiConnecting || (debugWebServer && debugWebServer->isRunning()))) {
    activitySource = "debug-wifi";
  }
  if (activitySource != nullptr) {
    lastActivitySource = activitySource;
    lastActivityTime = millis();         // Reset inactivity timer
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity
  }

  // Plugging or unplugging is someone handling the device, and it also changes
  // which rules apply: the inactivity timer is suspended on the cable, so the
  // idle clock can be minutes past the timeout by the time the cable comes out.
  // Without this the device slept the instant it was unplugged mid-page.
  {
    static bool wasCharging = gpio.isCharging();
    const bool charging = gpio.isCharging();
    if (charging != wasCharging) {
      wasCharging = charging;
      lastActivityTime = millis();
      LOG_DBG("SLP", "USB %s: idle timer restarted", charging ? "connected" : "disconnected");
    }
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  // raw: the user button is masked out of the normal queries (it drives
  // configurable actions), but the screenshot chord still wants its real state.
  if (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.rawIsPressed(HalGPIO::BTN_DOWN)) {
    mappedInputManager.resetPowerButtonInput();
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      mappedInputManager.consumePowerGesture();
      {
        RenderLock lock;
        ScreenshotUtil::takeScreenshot(renderer);
      }
    }
    return;
  }
  if (screenshotComboActive) {
    mappedInputManager.resetPowerButtonInput();
    if (gpio.isPressed(HalGPIO::BTN_POWER)) return;
    if (gpio.wasReleased(HalGPIO::BTN_POWER)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  if (mappedInputManager.wasPowerReleaseConsumed()) {
    mappedInputManager.resetPowerButtonInput();
    if (!mappedInputManager.powerSleepRequested()) return;
  }

  // Configurable buttons: the capacitive Home key and the board's user button
  // (IO48 on the LilyGo T5S3, behind the PCA9535 expander) each run a
  // user-chosen action on tap and on hold.
  if (dispatchConfigurableButtons()) {
    return;
  }
  if (loopStartTime < allowSleepAt && BoardConfig::isPaperMono()) {
    // The PMIC wake click can arrive after setup. Drop it before it can outlast the sleep guard.
    mappedInputManager.resetPowerButtonInput();
  } else if (mappedInputManager.powerSleepClick()) {
    enterDeepSleep(false, BoardConfig::isPicco() ? "power-off" : "other", BoardConfig::isPicco());
    return;
  }
  const bool powerDoubleClickEnabled = mappedInputManager.powerDoubleClickEnabled();

  // Sits with the other sleep guards, and after them: a device that is already
  // going to sleep for its own reasons does not need a battery toast first.
  if (millis() >= allowSleepAt && checkLowBattery()) {
    return;
  }

#if defined(CROSSPOINT_NO_AUTO_SLEEP) && CROSSPOINT_NO_AUTO_SLEEP
  // CROSSPOINT_NO_AUTO_SLEEP=1 keeps the device awake on a test bench; the power key still sleeps it.
  const unsigned long sleepTimeoutMs = 0;
#else
  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
#endif
  // Not while the cable is in. Deep sleep on USB is all cost and no saving:
  // the charger is feeding SYS anyway, waking needs a button press, and the
  // console (and any serial tooling on it) dies with the CPU. A power-button
  // press still sleeps the device deliberately -- this only skips the
  // inactivity timer.
  //
  // isCharging(), not isUsbConnected(): the latter reads a dedicated detect
  // GPIO, which the T5 S3 does not have (usbDetect is PIN_UNASSIGNED there, so
  // it answers false with the cable plugged in -- the device still slept).
  // isCharging() falls back to the charger's PG_STAT, which stays set for as
  // long as external power is present, including after the pack tops off.
  if (sleepTimeoutMs > 0 && !gpio.isCharging() && millis() - lastActivityTime >= sleepTimeoutMs) {
    char why[24];
    snprintf(why, sizeof(why), "timeout-%lus", (millis() - lastActivityTime) / 1000UL);
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", millis() - lastActivityTime);
    enterDeepSleep(true, why, SETTINGS.sleepTimeoutAction == CrossPointSettings::TIMEOUT_ACT_POWER_OFF);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  const bool awaitingClickWindow = powerDoubleClickEnabled &&
                                   SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP &&
                                   gpio.getPowerButtonHeldTime() <= PowerButtonClickInput::MAX_CLICK_HOLD_MS;
  if (!awaitingClickWindow && millis() >= allowSleepAt && mappedInputManager.powerSleepRequested()) {
    if (gpio.rawIsPressed(HalGPIO::BTN_DOWN)) return;
    mappedInputManager.consumePowerGesture();
    if (!BoardConfig::isPicco() || SETTINGS.piccoPowerButtonMode == CrossPointSettings::PICCO_POWER_HOLD) {
      runButtonAction(SETTINGS.pwrBtnLongAction);
    }
    return;
  }

  // A completed long hold stays consumed even when sleep is temporarily blocked.
  if (mappedInputManager.wasPowerReleaseConsumed()) return;

#if FREEINK_DEVICE_PAPERMONO
  // Paper Mono reports the PMIC power button as a one-tick click, so the held
  // path above cannot fire. With the default Ignore action, retain the normal
  // power-button meaning and shut down; explicit alternate bindings still win.
  if ((SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP ||
       SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::IGNORE) &&
      loopStartTime >= allowSleepAt && mappedInputManager.wasPowerSingleClick()) {
    enterDeepSleep();
    return;
  }
#endif

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleFrontlight) {
    toggleFrontlight();
  }
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::Refresh ||
      (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
       mappedInputManager.wasPowerSingleClick())) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    if (!activityManager.handleForcedRefresh()) {
      RenderLock lock;
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  // Not while reading: there a repaint is a full page re-render (visible
  // flash, the AA pass re-running, and a frontlight dip under the refresh
  // load); the reader's status bar picks the charging state up on the next
  // page turn instead.
  if (gpio.wasUsbStateChanged() && !activityManager.isReaderActivity()) {
    activityManager.requestUpdate();
  }

  BatteryLog::tick();

  const unsigned long activityStartTime = millis();
  activityManager.loop();
  runDeferredPanelAction();
  const unsigned long activityDuration = millis() - activityStartTime;
  // Time blocked in the activity (e.g. a synchronous download) is not idle
  // time, so it is not counted toward auto-sleep.
  lastActivityTime += activityDuration;

  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  bool skipLoopDelay = false;
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      // Let rendering advance without treating lock contention as idle.
      delay(10);
      return;
    }
    skipLoopDelay = activityManager.skipLoopDelay();
  }

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (skipLoopDelay) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    yield();                             // Give FreeRTOS a chance to run tasks, but return immediately
  } else {
    if (millis() - lastActivityTime >= HalPowerManager::IDLE_POWER_SAVING_MS && !pageturner::holdsCpu.load()) {
      // If we've been inactive for a while, increase the delay to save power
      powerManager.setPowerSaving(true);  // Lower CPU frequency after extended inactivity
      // Sleeping already consumed the idle time; falling through to a delay as
      // well would just add latency to the next button press. When light sleep
      // is unavailable, sleep in short slices and wake the poll as soon as a
      // button contact closes or the touch controller reports a contact: InputManager commits a press only when two
      // consecutive polls agree, so a press shorter than one 50 ms sleep could
      // land in a single sample and be lost.
      if (!tryIdleLightSleep(millis() - lastActivityTime)) {
        const unsigned long idleStart = millis();
        while (millis() - idleStart < 50) {
          delay(10);
          if (gpio.rawInputActive() || gpio.consumeTouchEdge()) break;
        }
      }
    } else {
      // Short delay to prevent tight loop while still being responsive
      delay(10);
    }
  }
}
