// Keeps the LCD of the radio in step with the computer's screen ("generator lock").
//
// With two screens that refresh at different speeds, a new picture has to wait for
// the LCD: between nothing and a whole refresh, and that changes all the time. Here
// the LCD runs just as fast as the computer's screen, and each of its refreshes
// starts as soon as a new picture can be there.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "pc_screen_beam.h"

namespace app {
using namespace pcscreen;

class Genlock
{
 public:
  static constexpr uint32_t NOMINAL = 60 * SCAN_LINES * CLOCKS_PER_LINE;  // 60 Hz
  // Without a lock. Not quite 60 Hz: with pictures that are close to that, the LCD
  // could stay at the worst moment for a long time.
  static constexpr uint32_t FREE = NOMINAL / 1000 * 1004;

  // A new picture: when the computer shows it, and when we got it (often earlier)
  void picture(double onScreen, double delivered)
  {
    // Screens with 120 Hz show pictures at every second refresh as well as at
    // each one, so follow half periods. They are extremely regular.
    if (!steps) phase = onScreen;
    const int64_t n = std::llround((onScreen - phase) / half);
    const double error = onScreen - phase - n * half;
    regular += .05 * ((std::abs(error) < .0005) - regular);
    phase += n * half + .1 * error;
    if (n > 0 && n < 60) half = std::clamp(half + .01 * error / n, .995 / 120, 1.005 / 120);
    steps += n;
    if (!steps) steps = 2;

    // Which half they come at, for screens with 60 Hz and films with 60 fps
    odd += .05 * ((steps & 1) - odd);
    if (odd > .8) useOdd = true;
    if (odd < .2) useOdd = false;

    const double late = delivered - onScreen;
    if (recent.size() < 300) recent.push_back(late);
    else recent[next++ % 300] = late;
    if (++count % 30 == 1) {  // when 99 of 100 are there
      sorted = recent;
      auto it = sorted.begin() + (sorted.size() - 1) * 99 / 100;
      std::nth_element(sorted.begin(), it, sorted.end());
      arrives = *it;
    }
  }

  // Other screens (75 Hz, 144 Hz) have nothing to lock on to
  bool locked() const { return count > 30 && regular > .7; }

  // The clock that brings the LCD closer to where it should be. `top` is when one
  // of its refreshes starts, `work` how long before that a picture has to be there.
  uint32_t clock(double top, double work)
  {
    if (!locked()) {
      off = 0;
      return FREE;
    }
    const double period = 2 * half;
    const double wanted = phase + ((steps & 1) != useOdd ? half : 0) + arrives + SLACK + work;
    off = wanted - top;
    off -= std::round(off / period) * period;
    const double hz = SCAN_LINES * CLOCKS_PER_LINE / (period + GAIN * off);
    return (uint32_t)std::clamp(hz, (double)CLOCK_MIN, (double)CLOCK_MAX);
  }

  double error() const { return off; }  // how much later the LCD should start

 private:
  static constexpr double SLACK = .0002;  // for waking up
  static constexpr double GAIN = .04;     // of the error, corrected in one refresh

  double half = 1. / 120, phase = 0;
  int64_t steps = 0;
  double regular = 0, odd = 0;
  bool useOdd = false;
  std::vector<double> recent, sorted;
  uint32_t next = 0, count = 0;
  double arrives = 0, off = 0;
};

}  // namespace app
