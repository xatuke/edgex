// Decides what to send for each picture: the parts that changed, as JPEG, sized
// to fit the USB link. Parts that had to be sent at low quality are sent again,
// sharper, as soon as there is room.
#pragma once

#include <turbojpeg.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "pc_screen_beam.h"
#include "pc_screen_rx.h"

namespace app {

using namespace pcscreen;
using Rect = pcscreen::Rect;  // macOS has a Rect too

constexpr uint32_t PITCH = SCREEN_W * 4;               // BGRX
constexpr uint32_t PICTURE_BYTES = PITCH * SCREEN_H;
constexpr int BEST_QUALITY = 90;
constexpr unsigned MAX_RECTS = 8;
constexpr double RECT_COST = 14;  // JPEG headers, in blocks of picture data

// What the radio needs per block, in microseconds (measured). It has to finish
// a frame between two refreshes of its LCD, which are 17.4 ms apart.
constexpr double DECODE_COST = 9.1;
constexpr double COPY_COST = 15.6;  // parts it takes from the picture before
constexpr double MAX_COST = 14500;

// In front of the beam: a part has to be there before the beam is, so the higher up
// it ends, the less data it may have. This is how much can come up to its end when
// the frame starts LEAD_US before the top line, which a full picture needs anyway.
constexpr int32_t LEAD_US = 2000;
constexpr int32_t LAST_STRIP_US = 600;  // to convert and store it
constexpr double LINK_SPEED = 940 * 1024;  // bytes per second, measured
inline uint32_t roomInFront(uint32_t bottom)
{
  const int32_t us = LEAD_US - LAST_STRIP_US + linesToUs((int32_t)(bottom - MCU) - BEAM_GUARD);
  return std::max(1500., us * LINK_SPEED / 1e6);
}

struct Area {
  uint32_t col, row, cols, rows;
  uint32_t blocks() const { return cols * rows; }
};

struct EncodedFrame {
  std::vector<uint8_t> bytes;
  int quality = 0;        // of the changed parts, 0 if only sharpening
  uint32_t changed = 0;   // blocks
  uint32_t sharpened = 0;
  uint32_t blocks = 0;    // all that the radio has to decode
  uint32_t copied = 0;    // blocks it has to copy from the previous picture
  std::vector<Rect> rects;  // in the order the radio draws them
  uint32_t top = 0;       // first changed line
};

class Encoder
{
 public:
  uint32_t budget = 14 * 1024;
  // Every byte costs time on the way to the radio. Frames are not made bigger
  // than this just to sharpen what stands still.
  uint32_t sharpenBudget = 6 * 1024;
  int minQuality = 8;
  // The radio draws into the picture it is showing: nothing to copy, but the
  // order matters
  bool inPlace = false;

  Encoder() : sent(PICTURE_BYTES)
  {
    tj = tj3Init(TJINIT_COMPRESS);
    if (!tj) throw std::runtime_error("no JPEG encoder");
    tj3Set(tj, TJPARAM_SUBSAMP, TJSAMP_420);
    reset();
  }
  ~Encoder() { tj3Destroy(tj); }
  Encoder(const Encoder&) = delete;

  // The radio has nothing yet, or lost it: the next frame has to be complete
  void reset() { full = true; }

  bool needsSharpening() const
  {
    for (uint8_t q : blockQuality)
      if (q < BEST_QUALITY) return true;
    return false;
  }

  const std::vector<uint8_t>& lastPicture() const { return sent; }

  // Returns false when the radio already shows this picture at full quality
  bool encode(const uint8_t* picture, uint16_t seq, EncodedFrame& out)
  {
    uint64_t dirty[MCU_ROWS];
    findChanges(picture, dirty);
    std::vector<Area> areas = toAreas(dirty);
    if (!inPlace && limitCopying(areas, dirty)) areas = toAreas(dirty);
    std::sort(areas.begin(), areas.end(), above);

    parts.clear();
    out = EncodedFrame();
    uint32_t size = 0;

    // Something else is blurred, and constant movement leaves no room to fix it
    const bool backlog = !areas.empty() && !full && blurredOutside(dirty);

    if (!areas.empty()) {
      size = encodeChanges(picture, areas, backlog ? budget * 7 / 8 : budget);
      out.quality = quality;
      for (const Area& a : areas) {
        out.changed += a.blocks();
        remember(picture, a, quality);
      }
      full = false;
    }
    const uint32_t limit = backlog ? budget : sharpenBudget;
    if (size + 1500 < limit && parts.size() < MAX_RECTS)
      out.sharpened = sharpen(picture, limit - size, areas.empty());

    if (parts.empty()) return false;
    if (out.sharpened) placeLast();
    assemble(seq, FRAME_IMAGE, out.bytes);

    uint64_t covered[MCU_ROWS] = {};
    for (const Part& p : parts) {
      out.blocks += p.area.blocks();
      cover(p.area, covered);
    }
    for (uint32_t row = 0; !inPlace && row < MCU_ROWS; row++)
      out.copied += __builtin_popcountll(previous[row] & ~covered[row]);
    memcpy(previous, covered, sizeof(previous));
    out.rects.clear();
    out.top = SCREEN_H;
    for (const Part& p : parts) {
      out.rects.push_back(rectOf(p));
      out.top = std::min(out.top, p.area.row * MCU);
    }
    return true;
  }

  // A frame without picture data
  static std::vector<uint8_t> control(uint16_t seq, FrameType type,
                                      uint8_t argument = 0)
  {
    std::vector<uint8_t> bytes(USB_PACKET, 0);
    Header h{FRAME_MAGIC, 0, seq, type, argument, 0};
    h.check = headerCheck(h);
    memcpy(bytes.data(), &h, sizeof(h));
    return bytes;
  }

  static std::vector<uint8_t> clock(uint16_t seq, uint32_t hz)
  {
    std::vector<uint8_t> bytes(USB_PACKET, 0);
    const LcdClock c{hz};
    Header h{FRAME_MAGIC, sizeof(c), seq, FRAME_CLOCK, 0, 0};
    h.check = headerCheck(h);
    memcpy(bytes.data(), &h, sizeof(h));
    memcpy(bytes.data() + sizeof(h), &c, sizeof(c));
    return bytes;
  }

 private:
  struct Part {
    Area area;
    std::vector<uint8_t> jpeg;
  };

  static bool above(const Area& a, const Area& b)
  {
    return a.row != b.row ? a.row < b.row : a.col < b.col;
  }

  static bool overlap(const Area& a, const Area& b)
  {
    return a.row < b.row + b.rows && b.row < a.row + a.rows &&
           a.col < b.col + b.cols && b.col < a.col + a.cols;
  }

  static Rect rectOf(const Part& p)
  {
    return {(uint16_t)(p.area.col * MCU), (uint16_t)(p.area.row * MCU),
            (uint16_t)(p.area.cols * MCU), (uint16_t)(p.area.rows * MCU),
            (uint32_t)p.jpeg.size()};
  }

  // The radio draws from top to bottom. The sharpened part was added last: moves
  // it to its place, unless it has to be drawn over one of the others.
  void placeLast()
  {
    for (size_t i = parts.size() - 1; i > 0; i--) {
      if (!above(parts[i].area, parts[i - 1].area) || overlap(parts[i].area, parts[i - 1].area)) break;
      std::swap(parts[i], parts[i - 1]);
    }
  }

  void findChanges(const uint8_t* picture, uint64_t* dirty) const
  {
    for (uint32_t row = 0; row < MCU_ROWS; row++) {
      dirty[row] = full ? columnMask(0, SCREEN_W) : 0;
      for (uint32_t y = row * MCU; !full && y < (row + 1) * MCU; y++) {
        const uint8_t* a = picture + y * PITCH;
        const uint8_t* b = sent.data() + y * PITCH;
        if (memcmp(a, b, PITCH) == 0) continue;
        for (uint32_t col = 0; col < MCU_COLS; col++)
          if (memcmp(a + col * MCU * 4, b + col * MCU * 4, MCU * 4))
            dirty[row] |= 1ull << col;
      }
    }
  }

  // Covers the changed blocks with a few rectangles, joining those that are
  // cheaper to send as one.
  static std::vector<Area> toAreas(const uint64_t* dirty)
  {
    std::vector<Area> list;
    static const uint64_t none[MCU_ROWS] = {};
    forEachMissing(dirty, none,
                   [&](uint32_t col, uint32_t row, uint32_t cols, uint32_t rows) {
                     list.push_back({col, row, cols, rows});
                     return true;
                   });

    if (list.size() > 200) {  // scattered all over: not worth sorting out
      Area all = list[0];
      for (const Area& a : list) all = join(all, a);
      return {all};
    }
    while (list.size() > 1) {
      double best = 1e9;
      size_t bi = 0, bj = 0;
      for (size_t i = 0; i < list.size(); i++)
        for (size_t j = i + 1; j < list.size(); j++) {
          double extra = (double)join(list[i], list[j]).blocks() -
                         list[i].blocks() - list[j].blocks() - RECT_COST;
          if (extra < best) best = extra, bi = i, bj = j;
        }
      if (best > 0 && list.size() < MAX_RECTS) break;
      list[bi] = join(list[bi], list[bj]);
      list.erase(list.begin() + bj);
    }
    return list;
  }

  static Area join(const Area& a, const Area& b)
  {
    uint32_t col = std::min(a.col, b.col), row = std::min(a.row, b.row);
    uint32_t right = std::max(a.col + a.cols, b.col + b.cols);
    uint32_t bottom = std::max(a.row + a.rows, b.row + b.rows);
    return {col, row, right - col, bottom - row};
  }

  uint32_t compress(const uint8_t* picture, const Area& a, int q,
                    std::vector<uint8_t>& out)
  {
    unsigned char* buf = nullptr;
    size_t len = 0;
    tj3Set(tj, TJPARAM_QUALITY, q);
    if (tj3Compress8(tj, picture + a.row * MCU * PITCH + a.col * MCU * 4,
                     a.cols * MCU, PITCH, a.rows * MCU, TJPF_BGRX, &buf, &len))
      throw std::runtime_error(tj3GetErrorStr(tj));
    out.assign(buf, buf + len);
    tj3Free(buf);
    return alignData(len) + sizeof(Rect);
  }

  // How much smaller (< 1) or bigger the parts could be, by where they are
  double roomLeft(uint32_t size, uint32_t room) const
  {
    double ratio = (double)room / size;
    uint32_t bytes = sizeof(Header);
    for (const Part& p : parts) {
      if (!inPlace) break;
      bytes += alignData(p.jpeg.size()) + sizeof(Rect);
      ratio = std::min(ratio, (double)roomInFront((p.area.row + p.area.rows) * MCU) / bytes);
    }
    return ratio;
  }

  // The same for one more part, in bytes
  uint32_t roomFor(const Area& a, uint32_t room) const
  {
    if (!inPlace) return room;
    double most = std::min(room, roomInFront((a.row + a.rows) * MCU));
    uint32_t bytes = sizeof(Header);
    for (const Part& p : parts) {
      bytes += alignData(p.jpeg.size()) + sizeof(Rect);
      const uint32_t end = above(p.area, a) ? a.row + a.rows : p.area.row + p.area.rows;
      most = std::min(most, (double)roomInFront(end * MCU) - bytes);
    }
    return std::max(0., most);
  }

  uint32_t encodeAt(const uint8_t* picture, const std::vector<Area>& areas,
                    int q)
  {
    uint32_t size = 0;
    parts.resize(areas.size());
    for (size_t i = 0; i < areas.size(); i++) {
      parts[i].area = areas[i];
      size += compress(picture, areas[i], q, parts[i].jpeg);
    }
    return size;
  }

  // Picks a quality that fits. Compressing twice makes the frame late, so this
  // starts with what should fit going by the last frame, and accepts a size that
  // is a little off. Below minQuality the picture gets too ugly: then the frame
  // is allowed to be bigger, and takes longer to send.
  uint32_t encodeChanges(const uint8_t* picture, const std::vector<Area>& areas,
                         uint32_t room)
  {
    const uint32_t hardLimit = MAX_FRAME - 2 * USB_PACKET;
    int q = std::clamp((int)std::lround(nextQuality), minQuality, BEST_QUALITY);
    int tooBig = BEST_QUALITY + 1;
    uint32_t size = 0;
    double ratio = 1;

    for (int attempt = 0; attempt < 4; attempt++) {
      size = encodeAt(picture, areas, q);
      ratio = roomLeft(size, room);
      if (ratio < .89 && q > minQuality) {
        tooBig = q;
        q = std::max(minQuality, std::min(q - 1, (int)(q * std::pow(ratio, 1.2))));
      } else if (ratio > 2 && q + 4 < tooBig && q < BEST_QUALITY) {
        q = std::min({BEST_QUALITY, tooBig - 1, std::max(q + 4, (int)(q * std::pow(ratio, .7)))});
      } else {
        break;
      }
    }
    nextQuality = std::clamp(q * std::pow(std::clamp(ratio, .5, 1.5), .6),
                             (double)minQuality, (double)BEST_QUALITY);
    for (int low = q; size > hardLimit && low > 1;) {
      low = std::max(1, low / 2);
      size = encodeAt(picture, areas, low);
      q = low;
    }
    quality = q;
    return size;
  }

  // Adds one rectangle of blocks whose quality can be improved
  uint32_t sharpen(const uint8_t* picture, uint32_t room, bool alone)
  {
    uint32_t first = 0;
    while (first < MCU_ROWS && !rowNeedsSharpening(first)) first++;
    if (first == MCU_ROWS) return 0;

    uint32_t last = first;
    while (last + 1 < MCU_ROWS && rowNeedsSharpening(last + 1)) last++;

    uint32_t rows = std::min(last - first + 1, sharpenRows);
    for (;;) {
      uint32_t left = MCU_COLS, right = 0;
      for (uint32_t row = first; row < first + rows; row++)
        for (uint32_t col = 0; col < MCU_COLS; col++)
          if (blockQuality[row * MCU_COLS + col] < BEST_QUALITY) {
            left = std::min(left, col);
            right = std::max(right, col + 1);
          }
      Part part;
      part.area = {left, first, right - left, rows};
      uint32_t size = compress(picture, part.area, BEST_QUALITY, part.jpeg);
      const uint32_t most = roomFor(part.area, room);
      if (size > most && rows > 1) {
        rows = std::max(1u, std::min(rows - 1, (uint32_t)(rows * (double)most / size)));
        continue;
      }
      if (size > most && !alone) return 0;
      sharpenRows = size * 2 < most ? rows * 2 : rows + 1;
      remember(picture, part.area, BEST_QUALITY);
      parts.push_back(std::move(part));
      return parts.back().area.blocks();
    }
  }

  static void cover(const Area& a, uint64_t* covered)
  {
    for (uint32_t row = a.row; row < a.row + a.rows; row++)
      covered[row] |= columnMask(a.col * MCU, a.cols * MCU);
  }

  // The radio draws into the picture before the last one, so it has to copy what
  // the last frame changed and this one does not. After a big change that takes
  // longer than sending it again: then adds some of it to `dirty`.
  bool limitCopying(const std::vector<Area>& areas, uint64_t* dirty) const
  {
    if (areas.empty() || full) return false;
    uint64_t covered[MCU_ROWS] = {};
    uint32_t blocks = 0, copied = 0;
    for (const Area& a : areas) {
      blocks += a.blocks();
      cover(a, covered);
    }
    for (uint32_t row = 0; row < MCU_ROWS; row++)
      copied += __builtin_popcountll(previous[row] & ~covered[row]);
    double excess = blocks * DECODE_COST + copied * COPY_COST - MAX_COST;
    if (excess <= 0 || !copied) return false;
    for (uint32_t row = 0; row < MCU_ROWS && excess > 0; row++) {
      const uint64_t add = previous[row] & ~covered[row];
      dirty[row] |= add;
      excess -= __builtin_popcountll(add) * (COPY_COST - DECODE_COST);
    }
    return true;
  }

  bool blurredOutside(const uint64_t* dirty) const
  {
    for (uint32_t row = 0; row < MCU_ROWS; row++)
      for (uint32_t col = 0; col < MCU_COLS; col++)
        if (blockQuality[row * MCU_COLS + col] < 60 && !(dirty[row] >> col & 1)) return true;
    return false;
  }

  bool rowNeedsSharpening(uint32_t row) const
  {
    for (uint32_t col = 0; col < MCU_COLS; col++)
      if (blockQuality[row * MCU_COLS + col] < BEST_QUALITY) return true;
    return false;
  }

  void remember(const uint8_t* picture, const Area& a, int q)
  {
    for (uint32_t y = a.row * MCU; y < (a.row + a.rows) * MCU; y++) {
      size_t at = y * PITCH + a.col * MCU * 4;
      memcpy(&sent[at], picture + at, a.cols * MCU * 4);
    }
    for (uint32_t row = a.row; row < a.row + a.rows; row++)
      memset(&blockQuality[row * MCU_COLS + a.col], q, a.cols);
  }

  void assemble(uint16_t seq, FrameType type, std::vector<uint8_t>& bytes) const
  {
    const uint32_t tableEnd = sizeof(Header) + parts.size() * sizeof(Rect);
    uint32_t end = alignData(tableEnd);
    for (const Part& p : parts) end = alignData(end + p.jpeg.size());
    const uint32_t payload = end - sizeof(Header);

    bytes.assign(paddedSize(payload), 0);
    Header h{FRAME_MAGIC, payload, seq, type, (uint8_t)parts.size(), 0};
    h.check = headerCheck(h);
    memcpy(bytes.data(), &h, sizeof(h));

    uint8_t* table = bytes.data() + sizeof(h);
    uint32_t at = alignData(tableEnd);
    for (const Part& p : parts) {
      const Rect r = rectOf(p);
      memcpy(table, &r, sizeof(r));
      table += sizeof(r);
      memcpy(&bytes[at], p.jpeg.data(), p.jpeg.size());
      at = alignData(at + p.jpeg.size());
    }
  }

  tjhandle tj;
  std::vector<uint8_t> sent;  // what the radio shows, before compression
  uint8_t blockQuality[MCU_ROWS * MCU_COLS] = {};
  std::vector<Part> parts;
  uint64_t previous[MCU_ROWS] = {};  // what the last frame covered
  bool full = true;
  int quality = 0;  // of the last changes
  double nextQuality = 40;
  uint32_t sharpenRows = 4;
};

}  // namespace app
