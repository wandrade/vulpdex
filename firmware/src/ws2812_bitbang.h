#pragma once

#include <Arduino.h>
#include <string.h>

// WS2812B transmitter that owns the wire for the whole frame.
//
// Adafruit_NeoPixel's RMT backend buffers one 48-symbol block and relies on an
// interrupt to refill it during the frame. A flash write or a long critical
// section delays that refill, the RMT output stops mid-frame and the strip
// latches partial data. This driver shifts every bit from IRAM with maskable
// interrupts off, so the frame cannot be cut.
class Ws2812Strip {
 public:
  static constexpr uint16_t kMaxPixels = 64;

  Ws2812Strip(uint16_t max_pixels, uint8_t pin)
      : max_pixels_(max_pixels > kMaxPixels ? kMaxPixels : max_pixels),
        pin_(pin) {}

  void updateLength(uint16_t count) {
    count_ = count > max_pixels_ ? max_pixels_ : count;
  }

  void begin() {
    pinMode(pin_, OUTPUT);
    digitalWrite(pin_, LOW);
    // start the machine cycle counter used for bit timing
    const uint32_t one = 1;
    asm volatile("csrw 0x7e0, %0" ::"r"(one));
    asm volatile("csrw 0x7e1, %0" ::"r"(one));
  }

  // the animation scales each pixel itself, the library brightness stays out
  void setBrightness(uint8_t) {}

  void clear() { memset(pixels_, 0, sizeof(pixels_)); }

  void setPixelColor(uint16_t index, uint8_t r, uint8_t g, uint8_t b) {
    if (index >= kMaxPixels) {
      return;
    }
    // WS2812 expects green, red, blue on the wire
    pixels_[index * 3 + 0] = g;
    pixels_[index * 3 + 1] = r;
    pixels_[index * 3 + 2] = b;
  }

  void show() IRAM_ATTR {
    const uint32_t mask = 1UL << pin_;
    portDISABLE_INTERRUPTS();
    for (uint16_t i = 0; i < count_; ++i) {
      const uint8_t* px = &pixels_[i * 3];
      for (uint8_t byte = 0; byte < 3; ++byte) {
        uint8_t value = px[byte];
        for (uint8_t bit = 0; bit < 8; ++bit) {
          if (value & 0x80) {
            GPIO.out_w1ts.val = mask;
            waitCycles(kOneHigh);
            GPIO.out_w1tc.val = mask;
            waitCycles(kOneLow);
          } else {
            GPIO.out_w1ts.val = mask;
            waitCycles(kZeroHigh);
            GPIO.out_w1tc.val = mask;
            waitCycles(kZeroLow);
          }
          value <<= 1;
        }
      }
    }
    portENABLE_INTERRUPTS();
  }

 private:
  // 160 MHz: one cycle is 6.25 ns. WS2812B wants 400/850 ns for a zero and
  // 800/450 ns for a one. Each constant is short of the target by the measured
  // entry and exit cost of the wait loop.
  static constexpr uint32_t kZeroHigh = 56;
  static constexpr uint32_t kZeroLow = 128;
  static constexpr uint32_t kOneHigh = 120;
  static constexpr uint32_t kOneLow = 64;

  static inline IRAM_ATTR uint32_t ccount() {
    uint32_t value;
    asm volatile("csrr %0, 0x7e2" : "=r"(value));
    return value;
  }

  static inline __attribute__((always_inline)) IRAM_ATTR void waitCycles(
      uint32_t cycles) {
    const uint32_t start = ccount();
    while (static_cast<uint32_t>(ccount() - start) < cycles) {
    }
  }

  uint8_t pixels_[kMaxPixels * 3] = {};
  uint16_t max_pixels_ = 0;
  uint16_t count_ = 0;
  uint8_t pin_ = 0;
};
