#include "PowerTrace.h"

#include <nvs.h>
#include <nvs_flash.h>

namespace PowerTrace {
namespace {
constexpr const char* NAMESPACE = "pwrtrace";
constexpr const char* KEY = "stage";

nvs_handle_t handle = 0;
bool opened = false;
uint8_t previousStage = Unknown;
uint8_t currentStage = Unknown;
}  // namespace

void begin() {
  if (opened) return;
  esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
  if (err == ESP_ERR_NVS_NOT_INITIALIZED) {
    // Arduino initialises NVS before setup(); cover a build where it has not.
    if (nvs_flash_init() == ESP_OK) err = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
  }
  if (err != ESP_OK) return;
  opened = true;
  uint8_t stored = Unknown;
  if (nvs_get_u8(handle, KEY, &stored) == ESP_OK) previousStage = stored;
  mark(BootStart);
}

void mark(const Stage stage) {
  if (!opened || stage == currentStage) return;
  currentStage = stage;
  if (nvs_set_u8(handle, KEY, stage) == ESP_OK) nvs_commit(handle);
}

uint8_t previous() { return previousStage; }

}  // namespace PowerTrace
