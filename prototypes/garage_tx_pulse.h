#pragma once
// Pulses one carrier TX pin so its average levels can be read with a meter.
// See prototypes/garage-doors-txpulse.yaml.
//
// Low for 1 ms, high for 1 ms, for 30 s. A normal Security+ 2.0 break already
// holds the bus low for 1.3 ms, so no single low is longer than the opener
// sees every day, and there is never a steady short that could look like a
// push button. The pin is an input (released by the 10k pull-up) at all other
// times, including at boot and after a crash.

#include "driver/gpio.h"
#include "esp_timer.h"
#include "esphome/core/log.h"

namespace gdo_tx_pulse {

static constexpr int64_t HALF_PERIOD_US = 1000;
static constexpr uint32_t RUN_HALF_PERIODS = 30000;  // 30 s

inline esp_timer_handle_t timer = nullptr;
inline gpio_num_t active_pin = GPIO_NUM_NC;
inline volatile uint32_t remaining = 0;

inline void release() {
  if (active_pin == GPIO_NUM_NC)
    return;
  gpio_set_level(active_pin, 1);
  gpio_set_direction(active_pin, GPIO_MODE_INPUT);
}

inline void tick(void *) {
  if (remaining == 0) {
    esp_timer_stop(timer);
    release();
    return;
  }
  remaining = remaining - 1;
  gpio_set_level(active_pin, remaining & 1 ? 0 : 1);
}

inline void stop() {
  if (timer != nullptr)
    esp_timer_stop(timer);
  remaining = 0;
  release();
}

inline void start(gpio_num_t pin) {
  stop();
  if (timer == nullptr) {
    esp_timer_create_args_t args = {};
    args.callback = &tick;
    args.name = "tx_pulse";
    esp_err_t err = esp_timer_create(&args, &timer);
    if (err != ESP_OK) {
      ESP_LOGE("txpulse", "Can't create the timer: %s", esp_err_to_name(err));
      return;
    }
  }
  active_pin = pin;
  gpio_set_level(pin, 1);  // released before the pin becomes an output
  gpio_set_direction(pin, GPIO_MODE_OUTPUT);
  remaining = RUN_HALF_PERIODS;
  esp_timer_start_periodic(timer, HALF_PERIOD_US);
}

}  // namespace gdo_tx_pulse
