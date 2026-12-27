// Decides when to send the next frame. The radio shows a new picture only when
// its LCD refreshes, so a frame that is sent early just waits there, and gets
// old. This sends each frame as late as it can still make the next refresh, with
// the newest picture there is at that moment.
//
// The radio reports when a frame was shown: that gives the time of its refreshes.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>

namespace app {

class Pacer
{
 public:
  static constexpr double LINK_RATE = 950 * 1024;  // bytes per second, measured
  static constexpr double COPY_TIME = 15.6e-6;      // per block, measured

  bool decodesWhileReceiving = false;  // the radio tells
  uint32_t missed = 0;                 // shown later than planned
  FILE* trace = nullptr;               // one line per frame, to look into delays

  double margin() const { return spare; }
  double refreshPeriod() const { return period; }

  // When to start making the next frame. All times are in seconds.
  double startTime(double now) const
  {
    // Nothing to line up with, or first change after a pause: go at once
    if (!locked || now - lastShown > 1) return now;
    if (queue.empty() && now - lastSent > 3 * period) return now;

    const double previous = queue.empty() ? lastShown : queue.back().shown;
    const double work = encodeTime + travel(previous, lastBytes, lastDecode);
    const double soonest =
        std::max(now + encodeTime, linkFree) + work - encodeTime;
    double target = previous + period;
    // Better a little late than a whole refresh later: the spare time, and what
    // the estimates are off by, may still save it.
    while (target + LATE < soonest) target += period;
    return target - work - spare;
  }

  // Follows slow ones at once, so that the next slow one is still on time
  void encoded(double seconds)
  {
    encodeTime += (seconds > encodeTime ? .5 : .03) * (seconds - encodeTime);
  }

  void sent(uint16_t seq, double now, uint32_t bytes, uint32_t blocks,
            uint32_t copied)
  {
    lastBytes = bytes;
    lastDecode = .0004 + blocks * blockTime;
    Frame f;
    f.seq = seq;
    f.blocks = blocks;
    f.sentAt = now;
    f.decode = lastDecode + copied * COPY_TIME;
    f.copy = copied * COPY_TIME;
    f.arrived = linkFree = std::max(now, linkFree) + bytes / LINK_RATE;
    f.started = f.arrived - bytes / LINK_RATE;
    const double previous = queue.empty() ? lastShown : queue.back().shown;
    plan(f, previous);
    // Just too late for the next refresh, and not because it is a big one
    if (locked && now - lastSent < 2 * period && f.shown > previous + 1.5 * period &&
        f.shown < previous + 2.5 * period && bytes / LINK_RATE < .95 * period &&
        f.decode < .85 * period)
      later();
    queue.push_back(f);
    lastSent = now;
  }

  // The radio has just shown this frame. `waited` is the part of `decode` that it
  // had nothing to do because the data was not there yet.
  void shown(uint16_t seq, double now, double decode, double waited)
  {
    while (!queue.empty() && queue.front().seq != seq) queue.pop_front();
    follow(now);
    if (!queue.empty()) {
      const Frame f = queue.front();
      queue.pop_front();
      if (trace)
        fprintf(trace, "%u sent %.2f arrived %.2f planned %.2f shown %.2f blocks %u copied %.0f estimated %.2f decode %.2f waited %.2f margin %.2f late %d\n",
                f.seq, f.sentAt * 1e3, f.arrived * 1e3, f.shown * 1e3, now * 1e3, f.blocks, f.copy / COPY_TIME, f.decode * 1e3, decode * 1e3, waited * 1e3, spare * 1e3, now > f.shown + period / 2);
      if (now > f.shown + period / 2) {
        later();
      } else {
        spare = std::max(spare - .000006, .001);
      }
      if (f.blocks > 200 && waited < .0005)
        blockTime += .1 * (std::clamp((decode - f.copy) / f.blocks, 2e-6, 2e-5) - blockTime);
    }
    lastShown = now;
    double previous = now;
    for (Frame& f : queue) {
      plan(f, previous);
      previous = f.shown;
    }
  }

  // The radio answered, but did not show it
  void dropped(uint16_t seq)
  {
    while (!queue.empty() && (int16_t)(queue.front().seq - seq) <= 0)
      queue.pop_front();
  }

  void reset()
  {
    queue.clear();
    locked = false;
    linkFree = 0;
  }

 private:
  void later()
  {
    missed++;
    spare = std::min(spare + .0005, .008);
  }

  struct Frame {
    uint16_t seq;
    uint32_t blocks;
    double decode, copy, started, arrived, shown, sentAt;
  };

  // Time from the start of sending until the picture is complete
  double travel(double, uint32_t bytes, double decode) const
  {
    const double link = bytes / LINK_RATE;
    if (decodesWhileReceiving) return std::max(link + TAIL, decode);
    return link + decode;
  }

  void plan(Frame& f, double previous) const
  {
    double ready;
    if (decodesWhileReceiving)
      ready = std::max(f.arrived + TAIL, std::max(f.started, previous) + f.decode);
    else
      ready = std::max(f.arrived, previous) + f.decode;
    f.shown = refreshAfter(std::max(ready, previous + period / 2));
  }

  double refreshAfter(double t) const
  {
    if (!locked) return t;
    return phase + std::ceil((t - phase) / period) * period;
  }

  // Answers arrive a little after the refresh, never before it: so follow early
  // ones quickly and late ones slowly.
  void follow(double now)
  {
    if (!locked) {
      locked = true;
      phase = firstPhase = now;
      refreshes = 0;
      return;
    }
    const double n = std::round((now - phase) / period);
    const double error = now - (phase + n * period);
    phase += n * period + error * (error < 0 ? .3 : .02);
    refreshes += n;
    if (refreshes > 200) {
      const double measured = (phase - firstPhase) / refreshes;
      if (std::abs(measured / NOMINAL_PERIOD - 1) < .01) period = measured;
    }
  }

  static constexpr double NOMINAL_PERIOD = 1 / 57.42;
  static constexpr double LATE = .002;
  static constexpr double TAIL = .0015;  // last strip, after the last byte

  std::deque<Frame> queue;  // sent, not answered yet
  bool locked = false;
  double period = NOMINAL_PERIOD, phase = 0, firstPhase = 0, refreshes = 0;
  double lastShown = 0, lastSent = 0, linkFree = 0;
  double encodeTime = .002, blockTime = 9.1e-6, spare = .002;
  uint32_t lastBytes = 4096;
  double lastDecode = .003;
};

}  // namespace app
