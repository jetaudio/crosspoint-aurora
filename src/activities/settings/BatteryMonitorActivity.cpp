#include "BatteryMonitorActivity.h"

#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <HalPowerManager.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>

#include "MappedInputManager.h"
#include "components/UITheme.h"

namespace fui = freeink::ui;

namespace {

// Attribution coefficients.
//
// Nothing on this board can measure a single component, so these are not
// measurements this screen makes: they come from the bench probe (CMD:PWRPROF)
// and from the least-squares fit in scripts/analyze_battery_log.py over real
// logs. Two of them are well conditioned and the rest are educated — which is
// exactly why the residual row exists. If these were quietly scaled to make the
// columns sum to the measured total, a wrong coefficient would look like a
// correct one forever.
constexpr float SYSTEM_AWAKE_MA = 40.0f;       // CPU/system floor + the always-on GT911
constexpr float LIGHT_SLEEP_MA = 13.0f;        // fitted; the best-conditioned term in the model
constexpr float DEEP_SLEEP_MA = 1.2f;          // best clean sleep measured on this pack
constexpr float CPU_BOOST_EXTRA_MA = 12.0f;    // 240 MHz over the 80 MHz idle clock
constexpr float FRONTLIGHT_MA_PER_PCT = 1.0f;  // 2 mA at 2%
constexpr float WIFI_MA = 80.0f;               // radio up, not necessarily transmitting
constexpr float MAH_PER_REFRESH = 0.028f;      // fitted, +-0.009
// A sleep that stalls on the power-button poll leaves the CPU idling with every
// peripheral already down. Costed separately from "awake" because it is a fault,
// not use, and a reader looking at this screen should see it named.
constexpr float SLEEP_STALL_MA = 25.0f;

// Picco coefficients. NOT measured on this board: ESP32-S3 datasheet and
// LilyGo-bench figures carried over. On the Picco only their RATIOS matter,
// because the split divides the measured percent between the loads in
// proportion to them; the section title says the split is uncalibrated.
constexpr float PICCO_AWAKE_MA = 35.0f;
constexpr float PICCO_LIGHT_SLEEP_MA = 6.0f;
constexpr float PICCO_DEEP_SLEEP_MA = 0.4f;
constexpr float PICCO_CPU_BOOST_EXTRA_MA = 15.0f;
constexpr float PICCO_FRONTLIGHT_MA_PER_PCT = 0.6f;
constexpr float PICCO_WIFI_MA = 80.0f;
constexpr float PICCO_MAH_PER_REFRESH = 0.03f;

float mahFromMs(const uint32_t ms, const float mA) { return static_cast<float>(ms) / 3600000.0f * mA; }

std::string formatDuration(const uint32_t seconds) {
  char buf[32];
  const uint32_t h = seconds / 3600;
  const uint32_t m = (seconds % 3600) / 60;
  if (h > 0) {
    snprintf(buf, sizeof(buf), "%luh %02lum", static_cast<unsigned long>(h), static_cast<unsigned long>(m));
  } else {
    snprintf(buf, sizeof(buf), "%lum", static_cast<unsigned long>(m));
  }
  return buf;
}

// A span and its share of the whole, e.g. "1h 20m  26%".
std::string durationShare(const uint32_t ms, const uint32_t totalS) {
  std::string out = formatDuration(ms / 1000);
  if (totalS > 0) {
    char buf[16];
    snprintf(buf, sizeof(buf), "  %d%%", static_cast<int>(static_cast<float>(ms) / 10.0f / totalS + 0.5f));
    out += buf;
  }
  return out;
}

// One bucket of the estimated split.
struct Bucket {
  StrId label;
  float mah;
};

}  // namespace

BatteryMonitorActivity::BatteryMonitorActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("BatteryMonitor", renderer, mappedInput) {}

void BatteryMonitorActivity::onEnter() {
  UiListActivity::onEnter();
  rebuildPending_ = true;
}

const char* BatteryMonitorActivity::headerTitle() const { return backHeader(StrId::STR_CAT_SYSTEM); }

void BatteryMonitorActivity::addRow(const char* label, std::string value, const bool isHeader) {
  rowLabels_.emplace_back(label);
  rowValues_.push_back(std::move(value));
  fui::ListItem item;
  item.actionValue = static_cast<int16_t>(rowItems_.size());
  item.isHeader = isHeader;
  item.enabled = !isHeader;
  rowItems_.push_back(item);
}

void BatteryMonitorActivity::rebuildRows() {
  rowLabels_.clear();
  rowValues_.clear();
  rowItems_.clear();

  if (BoardConfig::isPicco()) {
    rebuildPiccoRows();
    return;
  }

  usage_ = BatteryLog::usage();
  addRow(tr(STR_BATT_SINCE_CHARGE), "", /*isHeader=*/true);

  if (!usage_.valid || usage_.onCharger) {
    // On the cable the span is pinned to zero by design, so there is nothing to
    // report yet. Say that rather than showing a table of noughts.
    addRow(tr(STR_BATT_NO_DATA), "");
    return;
  }

  // The one measured number on this screen. Everything below is derived.
  const int usedMah = static_cast<int>(usage_.startRemCapMah) - static_cast<int>(usage_.remCapMah);
  const float used = usedMah > 0 ? static_cast<float>(usedMah) : 0.0f;
  char buf[48];

  if (usage_.fccMah > 0) {
    snprintf(buf, sizeof(buf), "%d mAh  %d%%", usedMah, static_cast<int>(used * 100.0f / usage_.fccMah + 0.5f));
  } else {
    snprintf(buf, sizeof(buf), "%d mAh", usedMah);
  }
  addRow(tr(STR_BATT_USED), buf);
  addRow(tr(STR_BATT_ELAPSED), formatDuration(usage_.elapsedS));

  if (usage_.elapsedS > 60) {
    snprintf(buf, sizeof(buf), "%.1f mA", used * 3600.0f / static_cast<float>(usage_.elapsedS));
    addRow(tr(STR_BATT_AVERAGE), buf);
  }

  // The CPU is halted during light sleep, so those milliseconds are not awake
  // time even though the wall clock ran through them. Subtracting keeps the two
  // rates from being charged for the same span.
  const uint32_t awakeMs = usage_.runMs > usage_.lightSleepMs ? usage_.runMs - usage_.lightSleepMs : 0;

  Bucket buckets[] = {
      {StrId::STR_BATT_DEEP_SLEEP, mahFromMs(usage_.deepSleepMs, DEEP_SLEEP_MA)},
      {StrId::STR_BATT_AWAKE, mahFromMs(awakeMs, SYSTEM_AWAKE_MA)},
      {StrId::STR_BATT_LIGHT_SLEEP, mahFromMs(usage_.lightSleepMs, LIGHT_SLEEP_MA)},
      {StrId::STR_BATT_LIGHT, mahFromMs(usage_.frontlightPctMs, FRONTLIGHT_MA_PER_PCT)},
      {StrId::STR_BATT_CPU_BOOST, mahFromMs(usage_.hiClockMs, CPU_BOOST_EXTRA_MA)},
      {StrId::STR_BATT_WIFI_USE, mahFromMs(usage_.wifiMs, WIFI_MA)},
      {StrId::STR_BATT_SCREEN_REFRESH, static_cast<float>(usage_.refreshes) * MAH_PER_REFRESH},
      {StrId::STR_BATT_SLEEP_STALL, mahFromMs(usage_.sleepStallMs, SLEEP_STALL_MA)},
  };

  float attributed = 0.0f;
  for (const auto& b : buckets) attributed += b.mah;

  addRow(tr(STR_BATT_ESTIMATE_NOTE), "", /*isHeader=*/true);

  // Largest first: the point of the screen is which load dominates, and that
  // question should not need reading the whole list.
  std::sort(std::begin(buckets), std::end(buckets), [](const Bucket& a, const Bucket& b) { return a.mah > b.mah; });

  const auto share = [&](const float mah) {
    if (used <= 0.0f) return std::string();
    snprintf(buf, sizeof(buf), "%.0f mAh  %d%%", mah, static_cast<int>(mah * 100.0f / used + 0.5f));
    return std::string(buf);
  };

  for (const auto& b : buckets) {
    // Below half a milliamp-hour a row says nothing but "this was not it".
    if (b.mah < 0.5f) continue;
    addRow(I18N.get(b.label), share(b.mah));
  }

  // Signed on purpose. Positive means something drew charge that none of the
  // coefficients above knows about — which is precisely the shape of the fault
  // this instrumentation went in to find. Negative means the coefficients are
  // too generous for how this pack is actually being used.
  const float residual = used - attributed;
  snprintf(buf, sizeof(buf), "%+.0f mAh", residual);
  addRow(tr(STR_BATT_UNACCOUNTED), buf);

  if (usage_.sleepStalls > 0) {
    snprintf(buf, sizeof(buf), "%lu x", static_cast<unsigned long>(usage_.sleepStalls));
    addRow(tr(STR_BATT_SLEEP_STALL), buf);
  }
  if (!usage_.lastParkOk) {
    addRow(tr(STR_BATT_PARK_FAILED), "");
  }
}

void BatteryMonitorActivity::activateIndex(const int index) {
  (void)index;
  // Nothing here is settable; Select re-reads the gauge instead, which is the
  // only interaction the screen has any use for. The re-read itself happens on
  // the render task (see rebuildRows()); this only asks for it.
  app.clearTapFlash();
  rebuildPending_ = true;
  requestUpdate();
}

void BatteryMonitorActivity::buildScreen(UiScreen& screen) {
  if (rebuildPending_) {
    rebuildPending_ = false;
    rebuildRows();
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  screen.setContentMargin(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                      static_cast<int16_t>(metrics.buttonHintsHeight), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  // Pointers are re-bound on every build rather than in rebuildRows(): a
  // std::string that grows reallocates, and the list holds these as raw char*.
  for (size_t i = 0; i < rowItems_.size(); i++) {
    rowItems_[i].label = rowLabels_[i].c_str();
    rowItems_[i].value = rowValues_[i].empty() ? nullptr : rowValues_[i].c_str();
  }

  fui::ListProps props;
  props.items = rowItems_.data();
  props.count = static_cast<uint16_t>(rowItems_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.valueInset = 8;
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 2;  // also the explicitly-set marker, see SettingsActivity
  syncListViewport(screen, props);
  screen.list(props);
}

void BatteryMonitorActivity::rebuildPiccoRows() {
#if FREEINK_DEVICE_PICCO
  char buf[48];
  const auto status = powerManager.getPiccoBatteryStatus();

  addRow(tr(STR_BATT_NOW), "", /*isHeader=*/true);
  if (status.percentageKnown && status.millivoltsKnown) {
    snprintf(buf, sizeof(buf), "%u%% \xc2\xb7 %u mV", static_cast<unsigned>(status.percentage),
             static_cast<unsigned>(status.millivolts));
  } else if (status.percentageKnown) {
    snprintf(buf, sizeof(buf), "%u%%", static_cast<unsigned>(status.percentage));
  } else {
    snprintf(buf, sizeof(buf), "\xe2\x80\x94");
  }
  addRow(tr(STR_BATTERY), buf);
  const char* source = "\xe2\x80\x94";
  if (status.externalPowerKnown) {
    source = status.chargeComplete  ? tr(STR_CHARGED)
             : status.charging      ? tr(STR_CHARGING)
             : status.externalPower ? tr(STR_PICCO_BATTERY_USB)
                                    : tr(STR_PICCO_BATTERY_DISCHARGING);
  }
  addRow(tr(STR_PICCO_BATTERY_POWER_SOURCE), source);

  usage_ = BatteryLog::usage();
  addRow(tr(STR_BATT_SINCE_CHARGE), "", /*isHeader=*/true);
  if (!usage_.valid || usage_.onCharger) {
    addRow(tr(STR_BATT_NO_DATA), "");
    return;
  }

  // The one measured number: percent dropped since the first reading on battery.
  const int usedPct = usage_.pctKnown ? std::max(0, static_cast<int>(usage_.startPct) - usage_.nowPct) : -1;
  if (usedPct >= 0) {
    snprintf(buf, sizeof(buf), "%d%%  (%u%% \xe2\x86\x92 %u%%)", usedPct, static_cast<unsigned>(usage_.startPct),
             static_cast<unsigned>(usage_.nowPct));
    addRow(tr(STR_BATT_USED), buf);
  }
  addRow(tr(STR_BATT_ELAPSED), formatDuration(usage_.elapsedS));

  // Rates need a span long enough for the 1% steps of a voltage reading to
  // mean something; below that they are mostly quantisation.
  const float hours = static_cast<float>(usage_.elapsedS) / 3600.0f;
  if (usedPct >= 2 && hours >= 0.25f) {
    const float perHour = static_cast<float>(usedPct) / hours;
    snprintf(buf, sizeof(buf), "%.1f%%/h", perHour);
    addRow(tr(STR_BATT_DRAIN_RATE), buf);
    addRow(tr(STR_BATT_TIME_LEFT),
           "~" + formatDuration(static_cast<uint32_t>(static_cast<float>(usage_.nowPct) / perHour * 3600.0f)));
  }
  if (usage_.pageTurns > 0) {
    if (usedPct >= 2 && usage_.pageTurns >= 50) {
      snprintf(buf, sizeof(buf), "%lu  (%.1f%%/100)", static_cast<unsigned long>(usage_.pageTurns),
               static_cast<float>(usedPct) * 100.0f / static_cast<float>(usage_.pageTurns));
    } else {
      snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(usage_.pageTurns));
    }
    addRow(tr(STR_BATT_PAGE_TURNS), buf);
  }

  // Where the time went: measured, no coefficients involved.
  const uint32_t awakeMs = usage_.runMs > usage_.lightSleepMs ? usage_.runMs - usage_.lightSleepMs : 0;
  const uint32_t totalS = usage_.elapsedS;
  addRow(tr(STR_BATT_TIME_SPLIT), "", /*isHeader=*/true);
  addRow(tr(STR_BATT_AWAKE), durationShare(awakeMs, totalS));
  addRow(tr(STR_BATT_LIGHT_SLEEP), durationShare(usage_.lightSleepMs, totalS));
  addRow(tr(STR_BATT_DEEP_SLEEP), durationShare(usage_.deepSleepMs, totalS));
  if (usage_.hiClockMs >= 60000) addRow(tr(STR_BATT_CPU_BOOST), durationShare(usage_.hiClockMs, totalS));
  if (usage_.wifiMs >= 60000) addRow(tr(STR_BATT_WIFI_USE), durationShare(usage_.wifiMs, totalS));
  if (usage_.frontlightOnMs >= 60000) {
    const std::string light = durationShare(usage_.frontlightOnMs, totalS);
    snprintf(buf, sizeof(buf), "  @%lu%%",
             static_cast<unsigned long>(usage_.frontlightPctMs / std::max<uint32_t>(usage_.frontlightOnMs, 1)));
    addRow(tr(STR_BATT_LIGHT), light + buf);
  }
  snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(usage_.refreshes));
  addRow(tr(STR_BATT_SCREEN_REFRESH), buf);

  // What ate it: the measured percent divided between the loads in proportion
  // to their (uncalibrated) costs. Without a gauge there is no independent
  // total to check the split against, so unlike the LilyGo screen there is no
  // residual row -- which is why the title calls it uncalibrated.
  Bucket buckets[] = {
      {StrId::STR_BATT_AWAKE, mahFromMs(awakeMs, PICCO_AWAKE_MA)},
      {StrId::STR_BATT_LIGHT_SLEEP, mahFromMs(usage_.lightSleepMs, PICCO_LIGHT_SLEEP_MA)},
      {StrId::STR_BATT_DEEP_SLEEP, mahFromMs(usage_.deepSleepMs, PICCO_DEEP_SLEEP_MA)},
      {StrId::STR_BATT_CPU_BOOST, mahFromMs(usage_.hiClockMs, PICCO_CPU_BOOST_EXTRA_MA)},
      {StrId::STR_BATT_LIGHT, mahFromMs(usage_.frontlightPctMs, PICCO_FRONTLIGHT_MA_PER_PCT)},
      {StrId::STR_BATT_WIFI_USE, mahFromMs(usage_.wifiMs, PICCO_WIFI_MA)},
      {StrId::STR_BATT_SCREEN_REFRESH, static_cast<float>(usage_.refreshes) * PICCO_MAH_PER_REFRESH},
      {StrId::STR_BATT_SLEEP_STALL, mahFromMs(usage_.sleepStallMs, SLEEP_STALL_MA)},
  };
  float weightTotal = 0.0f;
  for (const auto& b : buckets) weightTotal += b.mah;
  if (weightTotal > 0.0f) {
    addRow(tr(STR_BATT_ESTIMATE_UNCALIBRATED), "", /*isHeader=*/true);
    std::sort(std::begin(buckets), std::end(buckets), [](const Bucket& a, const Bucket& b) { return a.mah > b.mah; });
    for (const auto& b : buckets) {
      const float share = b.mah / weightTotal;
      if (share < 0.01f) continue;
      if (usedPct > 0) {
        snprintf(buf, sizeof(buf), "~%.1f%%  (%d%%)", share * static_cast<float>(usedPct),
                 static_cast<int>(share * 100.0f + 0.5f));
      } else {
        snprintf(buf, sizeof(buf), "%d%%", static_cast<int>(share * 100.0f + 0.5f));
      }
      addRow(I18N.get(b.label), buf);
    }
  }
  if (usage_.sleepStalls > 0) {
    snprintf(buf, sizeof(buf), "%lu x", static_cast<unsigned long>(usage_.sleepStalls));
    addRow(tr(STR_BATT_SLEEP_STALL), buf);
  }
#endif
}
