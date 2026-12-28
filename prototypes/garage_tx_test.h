#pragma once
// Bus timing monitor for prototypes/garage-doors-txtest.yaml.
//
// Fed with raw RX pulse widths (us; positive = bus low, negative = bus high),
// it finds Security+ 2.0 packets, measures how far their bits are off 104 us,
// undoes that shift, decodes them, and sorts them into "ours" (the echo of
// what this board sent) and "theirs" (opener or wall control).

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdlib>
#include <vector>

// From gdolib's secplus.c, which the secplus_gdo component links in.
extern "C" int8_t decode_wireline(const uint8_t *packet, uint32_t *rolling, uint64_t *fixed, uint32_t *data);

namespace gdo_tx_test {

static constexpr float BIT_US = 1e6f / 9600;
static constexpr int BREAK_MIN_US = 1100;  // longer than 9 stretched bits
static constexpr size_t PACKET_BYTES = 19;

struct Packet {
  bool ok{false};
  float shift{0};  // us added to every bus-low pulse (negative = shortened)
  uint32_t client{0};
  uint16_t cmd{0};
};

struct Tally {
  uint32_t count{0};
  float shift_sum{0};
  float shift_min{1e9f};
  float shift_max{-1e9f};
  void add(float s) {
    count++;
    shift_sum += s;
    shift_min = std::min(shift_min, s);
    shift_max = std::max(shift_max, s);
  }
  float mean() const { return count ? shift_sum / count : 0; }
};

// `t` holds alternating low/high widths starting with the first start bit
// after a break. The 0x55 preamble makes the first four lows one bit each.
inline Packet decode(const std::vector<int32_t> &t) {
  Packet p;
  if (t.size() < 20)
    return p;
  p.shift = (t[0] + t[2] + t[4] + t[6]) / 4.0f - BIT_US;

  std::vector<float> start(t.size());
  float now = 0;
  for (size_t i = 0; i < t.size(); i++) {
    start[i] = now;
    now += std::abs(t[i]) + (t[i] > 0 ? -p.shift : p.shift);
  }
  auto level = [&](float at) {
    size_t i = std::upper_bound(start.begin(), start.end(), at) - start.begin();
    return at >= now || i == 0 || t[i - 1] < 0;
  };

  uint8_t bytes[PACKET_BYTES];
  float pos = 0;
  for (size_t n = 0; n < PACKET_BYTES; n++) {
    if (n > 0) {
      size_t i = 0;
      while (i < t.size() && (t[i] < 0 || start[i] < pos + 9.3f * BIT_US))
        i++;
      if (i == t.size())
        return p;
      pos = start[i];
    }
    if (level(pos + BIT_US / 2))
      return p;
    bytes[n] = 0;
    for (int b = 0; b < 8; b++)
      bytes[n] |= level(pos + BIT_US * (1.5f + b)) << b;
  }
  if (bytes[0] != 0x55 || bytes[1] != 0x01 || bytes[2] != 0x00)
    return p;
  uint32_t rolling = 0, data = 0;
  uint64_t fixed = 0;
  if (decode_wireline(bytes, &rolling, &fixed, &data) != 0)
    return p;
  p.ok = true;
  p.client = (uint32_t) fixed;
  p.cmd = ((fixed >> 24) & 0xf00) | (data & 0xff);
  return p;
}

// Splits a capture on breaks and decodes what follows each one.
template<typename F> void for_each_packet(const std::vector<int32_t> &raw, F &&fn) {
  size_t i = 0;
  while (i < raw.size()) {
    if (raw[i] < BREAK_MIN_US) {
      i++;
      continue;
    }
    i += 2;  // the break and the gap after it
    std::vector<int32_t> body;
    while (i < raw.size() && raw[i] < BREAK_MIN_US)
      body.push_back(raw[i++]);
    fn(decode(body), body);
  }
}

}  // namespace gdo_tx_test

#ifdef USE_ESP32
#include "driver/gpio.h"
#include "esp_attr.h"
#include "hal/gpio_ll.h"
#include "gdo.h"
#include "esphome/core/log.h"

namespace gdo_tx_test {

class Monitor {
 public:
  Monitor(const char *name) : name_(name) {}

  // Counts falling edges on an output pin without disturbing the output.
  void watch_tx(gpio_num_t pin) {
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)  // INVALID_STATE = already installed
      ESP_LOGE("txtest", "%s: no GPIO interrupts: %s", this->name_, esp_err_to_name(err));
    gpio_ll_input_enable(&GPIO, pin);
    gpio_set_intr_type(pin, GPIO_INTR_NEGEDGE);
    err = gpio_isr_handler_add(pin, &Monitor::on_edge_, this);
    if (err != ESP_OK)
      ESP_LOGE("txtest", "%s: can't watch the TX pin: %s", this->name_, esp_err_to_name(err));
  }

  void feed(const std::vector<int32_t> &raw, gdo_handle_t gdo) {
    this->bursts_++;
    gdo_status_t status{};
    if (gdo != nullptr)
      gdo_get_status(gdo, &status);
    bool found = false;
    for_each_packet(raw, [&](const Packet &p, const std::vector<int32_t> &body) {
      found = true;
      if (!p.ok) {
        this->bad_++;
        this->log_raw_(body);
      } else if (p.client == (status.client_id & 0xffffffff)) {
        this->ours_.add(p.shift);
      } else {
        this->theirs_.add(p.shift);
        this->last_cmd_ = p.cmd;
      }
    });
    if (!found) {
      this->bad_++;
      this->log_raw_(raw);
    }
  }

  void report(gdo_handle_t gdo) {
    gdo_status_t status{};
    if (gdo != nullptr)
      gdo_get_status(gdo, &status);
    ESP_LOGI("txtest", "%s: synced=%s tx pin edges=%" PRIu32 " bursts=%" PRIu32 " ours=%" PRIu32 " theirs=%" PRIu32 " (last cmd %03x) undecoded=%" PRIu32,
             this->name_, status.synced ? "yes" : "no", (uint32_t) this->tx_edges_, this->bursts_, this->ours_.count, this->theirs_.count,
             this->last_cmd_, this->bad_);
    if (this->ours_.count)
      ESP_LOGI("txtest", "%s:   our echo:  lows off by %+.0f us (%+.0f..%+.0f)", this->name_, this->ours_.mean(),
               this->ours_.shift_min, this->ours_.shift_max);
    if (this->theirs_.count)
      ESP_LOGI("txtest", "%s:   received:  lows off by %+.0f us (%+.0f..%+.0f)", this->name_, this->theirs_.mean(),
               this->theirs_.shift_min, this->theirs_.shift_max);
    if (this->ours_.count && this->theirs_.count)
      ESP_LOGI("txtest", "%s:   so our lows on the bus are about %+.0f us off", this->name_,
               this->ours_.mean() - this->theirs_.mean());
  }

 protected:
  static void IRAM_ATTR on_edge_(void *arg) {
    auto *self = static_cast<Monitor *>(arg);
    self->tx_edges_ = self->tx_edges_ + 1;
  }

  // The first few undecodable bursts since boot, first 24 widths only.
  void log_raw_(const std::vector<int32_t> &t) {
    if (this->bad_ > 5)
      return;
    char buf[200];
    size_t len = 0;
    buf[0] = 0;
    for (size_t i = 0; i < t.size() && i < 24 && len < sizeof(buf) - 10; i++)
      len += snprintf(buf + len, sizeof(buf) - len, "%d ", (int) t[i]);
    ESP_LOGI("txtest", "%s: undecoded, %u pulses: %s", this->name_, (unsigned) t.size(), buf);
  }

  const char *name_;
  volatile uint32_t tx_edges_{0};
  uint32_t bursts_{0};
  uint32_t bad_{0};
  uint16_t last_cmd_{0};
  Tally ours_;
  Tally theirs_;
};

inline Monitor door1("door 1 (Jeep)");
inline Monitor door2("door 2 (Van)");
inline Monitor door3("door 3 (Toy)");

}  // namespace gdo_tx_test
#endif
