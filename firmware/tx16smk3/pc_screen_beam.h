/*
 * PC screen streaming: drawing in front of the beam.
 *
 * The LCD is refreshed line by line, from top to bottom, all the time. A picture
 * that is drawn straight into the memory being shown looks whole as long as each
 * line is written after the beam has passed it for the last picture, and before
 * the beam comes back for the next one. Then nothing waits for a complete picture:
 * the lower half may still be on its way while the upper half is already visible.
 *
 * Positions are in lines. 0 is the top line of the scan that was running when the
 * frame was started, SCAN_LINES that of the next one, and so on.
 *
 * No hardware access here, so the same code is unit-tested on a computer. The
 * computer's side uses it as well, to know when to send.
 *
 * License GPLv2: http://www.gnu.org/licenses/gpl-2.0.html
 */

#pragma once

#include "pc_screen_rx.h"

namespace pcscreen {

inline int32_t clockLineNs(uint32_t hz)
{
  return (int32_t)((uint64_t)CLOCKS_PER_LINE * 1000000000 / hz);
}

// How long the LCD needs for a line. Changes with its clock (FRAME_CLOCK).
inline int32_t lineNs = clockLineNs(CLOCK_NORMAL);
constexpr int32_t SCAN = SCAN_LINES;

// Lines to keep away from the beam: the LCD controller reads a little ahead
constexpr int32_t BEAM_GUARD = 3;

inline int32_t usToLines(int32_t us) { return (int32_t)((int64_t)us * 1000 / lineNs); }
inline int32_t linesToUs(int32_t lines) { return (int32_t)((int64_t)lines * lineNs / 1000); }

inline int32_t floorDiv(int32_t a, int32_t b)
{
  return a >= 0 ? a / b : -((b - 1 - a) / b);
}

// Counts on from the line that the LCD controller reports, which starts again
// with each scan. The clock only has to tell how many scans have gone by.
class Beam
{
 public:
  void start(uint32_t us, int32_t line)
  {
    since = us;
    first = line;
  }

  int32_t position(uint32_t us, int32_t line) const
  {
    const int32_t guess = first + usToLines((int32_t)(us - since));
    return line + floorDiv(guess - line + SCAN / 2, SCAN) * SCAN;
  }

 private:
  uint32_t since = 0;
  int32_t first = 0;
};

// How long a frame has to be started before the beam is at the top line, so that
// all of it gets drawn in front of the beam, in us. This is less than zero when
// only lower parts have changed.
//
// rect(i) gives the parts in the order they are drawn, `arrived` is how much of
// the frame is there already. Assumes that data is spread evenly over each part.
template <class F>
inline int32_t beamLead(uint32_t rects, F rect, uint32_t arrived,
                        uint32_t blockNs, uint32_t byteNs)
{
  auto when = [&](uint32_t bytes) {
    return bytes <= arrived ? 0 : (int32_t)((uint64_t)(bytes - arrived) * byteNs / 1000);
  };
  int32_t lead = INT32_MIN, now = 0;
  uint32_t offset = alignData(sizeof(Header) + rects * sizeof(Rect));
  for (uint32_t i = 0; i < rects; i++) {
    const Rect r = rect(i);
    const uint32_t rows = r.h / MCU;
    const int32_t strip = r.w / MCU * blockNs / 1000;
    const int32_t rest = strip * 6 / 5;  // converting and copying a decoded strip
    const uint32_t tables = r.len < JPEG_TABLES ? r.len : JPEG_TABLES;

    const int32_t begin = now > when(offset + tables) ? now : when(offset + tables);
    int32_t first = begin + strip, last = begin + (int32_t)rows * strip;
    if (first < when(offset + r.len / rows)) first = when(offset + r.len / rows);
    if (last < when(offset + r.len)) last = when(offset + r.len);
    const int32_t top = first + rest - linesToUs(r.y - BEAM_GUARD);
    const int32_t bottom = last + rest - linesToUs(r.y + r.h - MCU - BEAM_GUARD);
    if (lead < top) lead = top;
    if (lead < bottom) lead = bottom;
    now = last;
    offset = alignData(offset + r.len);
  }
  return lead;
}

// Keeps one frame on the right side of the beam
class BeamPlan
{
 public:
  // `position` is where the beam is now. The frame goes into the first scan for
  // which there is enough time.
  void start(int32_t position, int32_t leadUs)
  {
    scan = -floorDiv(-(position + usToLines(leadUs)), SCAN);
    spareLines = INT32_MAX;
    lateStrips = 0;
  }

  // How many lines the beam still has to go before the strip at `y` may be
  // written, because it has to be shown the way it is once more. 0: now.
  int32_t wait(uint32_t y, int32_t position) const
  {
    const int32_t left = (scan - 1) * SCAN + (int32_t)(y + MCU) + BEAM_GUARD - position;
    return left > 0 ? left : 0;
  }

  // The strip at `y` is written completely. When the beam was faster, the rest
  // of the frame can only be seen in the next scan.
  void written(uint32_t y, int32_t position)
  {
    int32_t spare = scan * SCAN + (int32_t)y - BEAM_GUARD - position;
    if (spareLines > spare) spareLines = spare;
    if (spare < 0) lateStrips++;
    for (; spare < 0; spare += SCAN) scan++;
  }

  // The top line of the scan that shows the frame
  int32_t top() const { return scan * SCAN; }
  int32_t spare() const { return spareLines; }  // the least of all strips
  uint32_t late() const { return lateStrips; }

 private:
  int32_t scan = 0;
  int32_t spareLines = INT32_MAX;
  uint32_t lateStrips = 0;
};

}  // namespace pcscreen
