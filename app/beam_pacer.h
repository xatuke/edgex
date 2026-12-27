// Decides when to send the next frame while the radio draws in front of the beam
// of its LCD (see pc_screen_beam.h). The top of a frame has to be drawn just
// before the beam gets there; the rest of it can still be on its way then.
//
// The radio tells for each frame where the beam was, and how close it came. That
// gives the time of each scan, and how much spare time is really needed.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>

#include "encoder.h"
#include "pc_screen_beam.h"

namespace app {

class BeamPacer
{
 public:
  static constexpr double LINK_RATE = LINK_SPEED;

  uint32_t missed = 0;    // shown one scan later than planned
  uint32_t torn = 0;      // the beam overtook the drawing
  FILE* trace = nullptr;  // one line per frame, to look into delays
  double extra = 0;       // more time in front of the beam, in seconds, to compare

  double margin() const { return spare; }

  // For Genlock: when a refresh of the LCD starts, and how long before that the
  // picture for it has to be there
  double top() const { return phase; }
  // for 19 of 20 frames: a single slow one is not worth more delay for all others
  double work() const
  {
    std::vector<double> sorted = works;
    if (sorted.empty()) return lead + spare + extra + encodeTime;
    auto it = sorted.begin() + (sorted.size() - 1) * 19 / 20;
    std::nth_element(sorted.begin(), it, sorted.end());
    return *it + spare + extra;
  }
  bool running() const { return locked; }

  // The LCD gets another speed (FRAME_CLOCK)
  void setClock(uint32_t hz)
  {
    lineNs = clockLineNs(hz ? hz : CLOCK_NORMAL);
    period = (double)SCAN_LINES * CLOCKS_PER_LINE / (hz ? hz : CLOCK_NORMAL);
    clocked = hz != 0;
  }

  // When to start making the next frame. All times are in seconds.
  double startTime(double now) const
  {
    // No scan to line up with, or first change after a pause: go at once
    if (!locked || now - lastSent > .1) return now;
    const double soonest = std::max({now + encodeTime, linkFree, radioFree - TABLES});
    int64_t scan = lastScan + 1;
    // Better a little late than a whole scan later: the spare time may save it.
    // Threads never wake up exactly on time either.
    while (topTime(scan) - lead - spare - extra + LATE < soonest) scan++;
    return topTime(scan) - lead - spare - extra - encodeTime;
  }

  // Follows slow ones at once, so that the next slow one is still on time
  void encoded(double seconds)
  {
    encodeTime += (seconds > encodeTime ? .5 : .03) * (seconds - encodeTime);
    lastEncode = seconds;
  }

  void sent(uint16_t seq, double now, const EncodedFrame& frame)
  {
    const auto& rects = frame.rects;
    const double needed =
        beamLead(rects.size(), [&](uint32_t i) { return rects[i]; }, 0,
                 blockTime * 1e9, 1e9 / LINK_RATE) / 1e6;
    lead = needed > lead ? needed : lead + .1 * (needed - lead);
    if (works.size() < 120) works.push_back(needed + lastEncode);
    else works[nextWork++ % 120] = needed + lastEncode;

    const double start = std::max(now, linkFree);
    linkFree = start + frame.bytes.size() / LINK_RATE;
    Frame f{seq, frame.blocks, frame.bytes.size(), start, needed, 0, 0, 0};
    f.length = std::max(frame.blocks * blockTime, frame.bytes.size() / LINK_RATE) + .0006;
    for (const auto& r : rects) f.bottom = std::max<uint32_t>(f.bottom, r.y + r.h);
    if (locked) plan(f);
    queue.push_back(f);
    lastSent = now;
  }

  // The radio has drawn this frame. Returns when the LCD starts to show it: the
  // time of the top line, even if only something further down has changed.
  double drawn(double now, const Status& s)
  {
    while (!queue.empty() && queue.front().seq != s.seq) queue.pop_front();
    const double top = now - ANSWER_TIME - s.beamUs / 1e6;
    const int64_t scan = follow(top);
    lastScan = scan;
    radioFree = now - ANSWER_TIME;
    if (queue.empty()) return top;
    const Frame f = queue.front();
    queue.pop_front();
    // It may have been later than planned, and so will be those behind it then
    for (Frame& next : queue) plan(next);

    const bool raced = s.spareUs != SPARE_NONE;
    const double left = s.spareUs / 1e6;
    if (trace)
      fprintf(trace, "%u start %.2f lead %.2f planned %.2f shown %.2f beam %.2f spare %.2f late %d blocks %u bytes %zu decode %.2f gate %.2f data %.2f margin %.2f underruns %d error %d\n",
              s.seq, f.start * 1e3, f.lead * 1e3, f.scan ? topTime(f.scan) * 1e3 : 0., top * 1e3, s.beamUs / 1e3, raced ? left * 1e3 : 99., s.late, f.blocks, f.bytes, s.decodeUs / 1e3, s.waitUs / 1e3, s.dataUs / 1e3, spare * 1e3, s.underruns, s.error);
    if (raced) {
      if (s.late) torn++;
      if (f.scan && scan > f.scan && !s.late) {
        missed++;
        spare += .0005;
      } else if (left < WANTED + extra) {
        spare += std::min(.4 * (WANTED + extra - left), .002);
      } else if (f.scan == scan) {
        spare -= std::min(.01 * (left - WANTED - extra), .00002);
      }
      spare = std::clamp(spare, .0002, .008);
      const int32_t busy = s.decodeUs - s.waitUs;
      if (f.blocks > 200 && s.dataUs < 500)
        blockTime += .1 * (std::clamp(busy / 1e6 / f.blocks, 5e-6, 1.4e-5) - blockTime);
    }
    return top;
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
    linkFree = radioFree = 0;
  }

 private:
  struct Frame {
    uint16_t seq;
    uint32_t blocks;
    size_t bytes;
    double start, lead;
    int64_t scan;     // the one planned for, 0 if not known
    double length;    // how long the radio works on it
    uint32_t bottom;  // the line below the last one that changes
  };

  // Which scan the radio will put this frame in, after those before it
  void plan(Frame& f)
  {
    const double begin = std::max(f.start, radioFree - TABLES);
    lastScan = f.scan = scanAt(begin + f.lead - LATE);
    // Where the last picture has to be shown once more, it waits for the beam
    radioFree = std::max(begin + f.length,
                         topTime(f.scan - 1) + (f.bottom + BEAM_GUARD) * (lineNs / 1e9) + .0004);
  }

  double topTime(int64_t scan) const { return phase + (scan - phaseScan) * period; }

  int64_t scanAt(double t) const  // the first one from then on
  {
    return phaseScan + (int64_t)std::ceil((t - phase) / period);
  }

  // Takes the time of a scan's top line, and returns the number of that scan.
  // Answers may be delayed on their way but never come early: so follow early
  // ones quickly and late ones slowly.
  int64_t follow(double top)
  {
    if (!locked) {
      locked = true;
      phase = firstPhase = top;
      phaseScan = firstScan = lastScan = lastScan + 1000;
      return phaseScan;
    }
    const int64_t n = std::llround((top - phase) / period);
    const double error = top - (phase + n * period);
    away = std::abs(error) > .002 ? away + 1 : 0;
    // Three times that far off: the LCD has been stopped, or used by the radio
    phase += n * period + error * (away >= 3 ? 1 : error < 0 ? .3 : .02);
    phaseScan += n;
    if (!clocked && phaseScan - firstScan > 200) {
      const double measured = (phase - firstPhase) / (phaseScan - firstScan);
      if (std::abs(measured / NOMINAL_PERIOD - 1) < .01) period = measured;
    }
    return phaseScan;
  }

  static constexpr double NOMINAL_PERIOD = (double)SCAN_LINES * CLOCKS_PER_LINE / CLOCK_NORMAL;
  static constexpr double ANSWER_TIME = .0003;  // of the USB, at least
  static constexpr double LATE = .0005;
  // The radio needs this much of a frame before it can start with it, so that may
  // arrive while it is still busy with the last one
  static constexpr double TABLES = JPEG_TABLES / LINK_RATE;
  static constexpr double WANTED = .0010;  // how far to stay in front of the beam

  std::deque<Frame> queue;  // sent, not answered yet
  std::vector<double> works;  // of the last frames, without `spare`
  uint32_t nextWork = 0;
  double lastEncode = 0;
  bool locked = false, clocked = false;
  int away = 0;
  double period = NOMINAL_PERIOD, phase = 0, firstPhase = 0;
  int64_t phaseScan = 0, firstScan = 0, lastScan = 0;
  double lastSent = 0, linkFree = 0, radioFree = 0;
  double encodeTime = .002, blockTime = 9.7e-6, spare = .0015, lead = .003;
};

}  // namespace app
