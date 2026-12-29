#pragma once
#include <Arduino.h>
#include "driver/gpio.h"
#include "driver/rmt_rx.h"
#include "freertos/queue.h"

// One passive RMT DMA channel, selected between existing RX/TX pads.
// It records digital pulse lengths; it never transmits test data or changes UART routing.
class WaveCapture {
 public:
  static constexpr uint32_t RESOLUTION = 40000000;  // 25 ns duration ticks
  static constexpr size_t SYMBOLS = 256;
  bool begin() { queue_ = xQueueCreate(1, sizeof(size_t)); return queue_ != nullptr; }
  bool busy() const { return busy_; }
  bool arm(int pin, uint32_t baud) {
    if (busy_ || !queue_ || (pin != 17 && pin != 18)) return false;
    const uint32_t resolution = baud >= 115200 ? RESOLUTION : 1000000;
    if (channel_ && (pin != pin_ || resolution != resolution_)) { rmt_del_channel(channel_); channel_ = nullptr; }
    if (!channel_) {
      rmt_rx_channel_config_t config{};
      config.gpio_num = static_cast<gpio_num_t>(pin);
      config.clk_src = RMT_CLK_SRC_DEFAULT;
      config.resolution_hz = resolution;
      config.mem_block_symbols = 256;
      config.flags.with_dma = true;
      // GPIO18 already drives UART TX. Preserve that output, and only observe it.
      // GPIO17 stays input-only; never enable its output driver.
      config.flags.io_loop_back = pin == 18;
      const esp_err_t result = rmt_new_rx_channel(&config, &channel_);
      if (result != ESP_OK) { error_ = esp_err_to_name(result); state_ = "error"; return false; }
      rmt_rx_event_callbacks_t callbacks{};
      callbacks.on_recv_done = completed;
      rmt_rx_register_event_callbacks(channel_, &callbacks, this);
    }
    pin_ = pin;
    resolution_ = resolution;
    count_ = 0;
    idle_ = gpio_get_level(static_cast<gpio_num_t>(pin));
    error_ = "";
    xQueueReset(queue_);
    esp_err_t result = rmt_enable(channel_);
    if (result != ESP_OK) { error_ = esp_err_to_name(result); state_ = "error"; return false; }
    receive_ = {};
    receive_.signal_range_min_ns = resolution == RESOLUTION ? 100 : 1000;
    receive_.signal_range_max_ns = std::max<uint32_t>(500000, 12000000000ULL / baud);
    receive_.flags.en_partial_rx = true;
    captured_ = false;
    startedTick_ = xTaskGetTickCount();
    result = rmt_receive(channel_, buffer_, sizeof(buffer_), &receive_);
    if (result != ESP_OK) { rmt_disable(channel_); error_ = esp_err_to_name(result); state_ = "error"; return false; }
    busy_ = true; state_ = "armed"; started_ = millis(); ++id_;
    return true;
  }
  void poll() {
    if (!busy_) return;
    size_t count;
    if (xQueueReceive(queue_, &count, 0) == pdTRUE) {
      count_ = std::min(count, SYMBOLS);
      rmt_disable(channel_); busy_ = false; state_ = count_ ? "complete" : "no_activity";
    } else if (millis() - started_ >= 250) {
      rmt_disable(channel_); busy_ = false; state_ = "no_activity";
    }
  }
  String json() const {
    String result; result.reserve(6500);
    result = "{\"state\":\""; result += state_;
    result += "\",\"error\":\""; result += error_;
    result += "\",\"id\":"; result += id_;
    result += ",\"pin\":"; result += pin_;
    result += ",\"resolution_hz\":"; result += resolution_;
    result += ",\"idle_ns\":"; result += receive_.signal_range_max_ns;
    result += ",\"idle_level\":"; result += idle_;
    result += ",\"full\":"; result += count_ >= SYMBOLS ? "true" : "false";
    result += ",\"pulses\":[";
    bool first = true;
    if (!busy_) for (size_t i = 0; i < count_; ++i) {
      const auto &s = snapshot_[i];
      if (s.duration0) { if (!first) result += ','; result += s.level0; result += ','; result += s.duration0; first = false; }
      if (s.duration1) { if (!first) result += ','; result += s.level1; result += ','; result += s.duration1; first = false; }
    }
    result += "]}";
    return result;
  }
 private:
  static bool IRAM_ATTR completed(rmt_channel_handle_t, const rmt_rx_done_event_data_t *, void *);
  rmt_channel_handle_t channel_ = nullptr;
  QueueHandle_t queue_ = nullptr;
  alignas(4) rmt_symbol_word_t buffer_[SYMBOLS]{};
  rmt_symbol_word_t snapshot_[SYMBOLS]{};
  rmt_receive_config_t receive_{};
  volatile bool captured_ = false;
  TickType_t startedTick_ = 0;
  bool busy_ = false;
  int pin_ = 17, idle_ = 1;
  size_t count_ = 0;
  uint32_t id_ = 0, started_ = 0;
  uint32_t resolution_ = RESOLUTION;
  const char *state_ = "idle", *error_ = "";
};

bool IRAM_ATTR WaveCapture::completed(rmt_channel_handle_t, const rmt_rx_done_event_data_t *event, void *context) {
    auto *self = static_cast<WaveCapture *>(context);
    if (self->captured_) return false;
    size_t count = std::min(event->num_symbols, SYMBOLS);
    bool activity = false;
    int previous = -1;
    for (size_t i = 0; i < count; ++i) {
      const auto &s = event->received_symbols[i];
      if (s.duration0) { if (previous >= 0 && previous != s.level0) activity = true; previous = s.level0; }
      if (s.duration1) { if (previous >= 0 && previous != s.level1) activity = true; previous = s.level1; }
    }
    // Wait for transitions, rearming quiet captures within the bounded trigger wait.
    if (!activity && xTaskGetTickCountFromISR() - self->startedTick_ < pdMS_TO_TICKS(250)) {
      if (rmt_receive(self->channel_, self->buffer_, sizeof(self->buffer_), &self->receive_) == ESP_OK) return false;
    }
    if (activity) memcpy(self->snapshot_, event->received_symbols, count * sizeof(rmt_symbol_word_t));
    else count = 0;
    self->captured_ = true;
    BaseType_t woke = pdFALSE;
    xQueueSendFromISR(self->queue_, &count, &woke);
    return woke == pdTRUE;
  }
