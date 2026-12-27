/*
 * PC screen streaming: wire format and stream receiver.
 *
 * No hardware access here, so the same code is unit-tested on a computer.
 *
 * License GPLv2: http://www.gnu.org/licenses/gpl-2.0.html
 */

#pragma once

#include <stdint.h>
#include <string.h>

namespace pcscreen {

constexpr uint32_t FRAME_MAGIC = 0x33534350;   // "PCS3", computer -> radio
constexpr uint32_t STATUS_MAGIC = 0x41534350;  // "PCSA", radio -> computer

constexpr uint32_t USB_PACKET = 64;
// Header + payload + padding. The DMA takes at most 64 KB in one go.
constexpr uint32_t MAX_FRAME = 64 * 1024;
constexpr uint32_t SLOT_SIZE = MAX_FRAME + 2 * USB_PACKET;
constexpr unsigned SLOTS = 3;

// The USB peripheral counts at most 1023 packets for each request
constexpr uint32_t MAX_REQUEST = 512 * USB_PACKET;

constexpr uint32_t SCREEN_W = 800;
constexpr uint32_t SCREEN_H = 480;
constexpr uint32_t MCU = 16;  // 4:2:0 JPEG block, in pixels

// A JPEG's tables come first, about 620 bytes. Decoding starts when this many are
// there: with the header, that makes 11 USB packets.
constexpr uint32_t JPEG_TABLES = 672;

enum FrameType : uint8_t {
  FRAME_IMAGE = 0,
  FRAME_HELLO = 1,
  FRAME_CLOCK = 2,  // sets the speed of the LCD: an LcdClock follows. No answer
};

enum DecodeError : uint8_t {
  DECODE_OK = 0,
  DECODE_UNSUPPORTED = 1,  // not the kind of JPEG the hardware can decode
  DECODE_BAD_SIZE = 2,  // more or less picture data than announced
  DECODE_DMA_ERROR = 3,
  DECODE_TIMEOUT = 4,
  DECODE_CONVERT_ERROR = 5,
  DECODE_NO_DATA = 6,  // the rest of the frame did not come
};

// Status::features
constexpr uint8_t FEATURE_STREAMING = 1;  // decodes frames while they arrive
constexpr uint8_t FEATURE_BEAM = 2;  // WRITE_BEAM, and Status has all its fields
constexpr uint8_t FEATURE_CLOCK = 4;  // FRAME_CLOCK

// How finished pixels get to the frame buffer. The computer picks one in
// Header::rects of a FRAME_HELLO, to compare them.
enum WritePath : uint8_t {
  WRITE_MDMA = 0,    // convert in fast RAM, then copy with the MDMA
  WRITE_DMA2D = 1,   // convert in fast RAM, then copy with the DMA2D
  WRITE_DIRECT = 2,  // convert straight into the frame buffer
  WRITE_BEAM = 3,    // like WRITE_MDMA, but into the frame buffer being shown,
                     // in front of the beam: see pc_screen_beam.h
  WRITE_PATHS
};

enum StatusCode : uint8_t {
  STATUS_SHOWN = 0,
  STATUS_BAD_FRAME = 1,   // could not decode: send a full frame next
  STATUS_HIDDEN = 2,      // the user left the PC screen on the radio
  STATUS_HELLO = 3,
  STATUS_NEED_FULL = 4,   // partial frame without a previous full one
};

// Every frame is padded with zeros to a multiple of USB_PACKET.
struct __attribute__((packed)) Header {
  uint32_t magic;
  uint32_t size;  // payload bytes after this header, without padding
  uint16_t seq;
  uint8_t type;
  uint8_t rects;
  uint32_t check;
};

// The payload starts with Header::rects of these, followed by the JPEG data of
// each in the same order. Each starts at a multiple of DATA_ALIGN bytes from
// the start of the frame, which is what the DMA and the cache need.
struct __attribute__((packed)) Rect {
  uint16_t x, y, w, h;  // multiples of MCU
  uint32_t len;
};

// The computer keeps the LCD in step with its own screen, so that each picture
// arrives just when it is needed. This lasts while the PC screen is shown.
struct __attribute__((packed)) LcdClock {
  uint32_t hz;  // pixel clock, CLOCK_MIN to CLOCK_MAX, or 0 for the normal one
};

constexpr uint32_t CLOCKS_PER_LINE = 836;
constexpr uint32_t SCAN_LINES = 500;  // SCREEN_H and the blanking
constexpr uint32_t CLOCK_NORMAL = 24000000;  // 57.4 Hz
constexpr uint32_t CLOCK_MIN = 24858000;     // 59.5 Hz
constexpr uint32_t CLOCK_MAX = 25285000;     // 60.5 Hz

struct __attribute__((packed)) Status {
  uint32_t magic;
  uint16_t seq;
  uint8_t code;
  uint8_t error;       // DecodeError. With STATUS_SHOWN: worked the second time
  uint16_t decodeUs;   // all of the below until the picture is complete
  uint16_t waitUs;     // from then until it is on the LCD. With WRITE_BEAM: part
                       // of decodeUs, waiting for the beam to get out of the way
  uint16_t copyUs;     // bringing the hidden buffer up to date
  uint16_t jpegUs;     // time the decoder was busy
  uint16_t convertUs;  // time the converter was busy
  uint16_t writeUs;    // time the copy to the frame buffer was busy
  uint16_t dataUs;     // time spent waiting for the rest of the frame
  uint8_t features;
  uint8_t underruns;   // the LCD did not get its pixels in time
  // Only with FEATURE_BEAM:
  int16_t beamUs;      // since the beam was at the top line of the scan that shows
                       // this frame, or less than zero if that is still to come
  int16_t spareUs;     // how close the beam came, SPARE_NONE if not WRITE_BEAM
  uint8_t late;        // strips that the beam was faster than: visible tearing
  uint8_t clocked;     // 1: the LCD runs at the speed of the last FRAME_CLOCK
  uint8_t reserved[2];
};

constexpr int16_t SPARE_NONE = INT16_MAX;
constexpr uint32_t OLD_STATUS_SIZE = 24;  // without FEATURE_BEAM

static_assert(sizeof(Header) == 16, "wire format");
static_assert(sizeof(Rect) == 12, "wire format");
static_assert(sizeof(Status) == 32, "wire format");

inline uint32_t headerCheck(const Header& h)
{
  uint32_t rest = h.seq | ((uint32_t)h.type << 16) | ((uint32_t)h.rects << 24);
  return ~(h.magic ^ ((h.size << 7) | (h.size >> 25)) ^ rest);
}

inline uint32_t paddedSize(uint32_t payload)
{
  return (sizeof(Header) + payload + USB_PACKET - 1) & ~(USB_PACKET - 1);
}

inline bool headerValid(const Header& h)
{
  return h.magic == FRAME_MAGIC && h.size <= MAX_FRAME - sizeof(Header) &&
         h.check == headerCheck(h);
}

constexpr uint32_t DATA_ALIGN = 32;

inline uint32_t alignData(uint32_t offset)
{
  return (offset + DATA_ALIGN - 1) & ~(DATA_ALIGN - 1);
}

// Finds rect number `idx` and its JPEG data. Every offset is checked against
// the frame size, so a damaged frame can not read or draw out of bounds.
// `h` has to be a copy: the buffer may be overwritten when USB restarts.
inline bool frameRect(const Header& h, const uint8_t* frame, unsigned idx,
                      Rect& r, const uint8_t*& data)
{
  if (idx >= h.rects || h.size > MAX_FRAME) return false;
  const uint32_t end = sizeof(Header) + h.size;
  uint32_t offset = alignData(sizeof(Header) + h.rects * sizeof(Rect));

  for (unsigned i = 0;; i++) {
    if (offset >= end) return false;
    memcpy(&r, frame + sizeof(Header) + i * sizeof(Rect), sizeof(Rect));
    if (r.len == 0 || r.len > end - offset) return false;
    if (i == idx) break;
    offset = alignData(offset + r.len);
  }

  data = frame + offset;
  return r.w && r.h && !((r.x | r.y | r.w | r.h) & (MCU - 1)) &&
         r.x + r.w <= SCREEN_W && r.y + r.h <= SCREEN_H;
}

// Checks that this is a JPEG the hardware can decode, with the announced size:
// baseline, 4:2:0, with its tables, without restart markers.
inline bool jpegUsable(const uint8_t* d, uint32_t len, uint32_t w, uint32_t h)
{
  if (len < 4 || d[0] != 0xFF || d[1] != 0xD8) return false;
  bool frame = false, huffman = false, quant = false;
  uint32_t i = 2;
  while (i + 4 <= len && d[i] == 0xFF) {
    const uint8_t marker = d[i + 1];
    const uint32_t size = (d[i + 2] << 8) | d[i + 3];
    if (size < 2 || size > len - i - 2) return false;
    const uint8_t* p = d + i + 4;
    if (marker == 0xC0) {
      if (size < 17 || p[0] != 8 || p[5] != 3) return false;
      if ((uint32_t)((p[1] << 8) | p[2]) != h) return false;
      if ((uint32_t)((p[3] << 8) | p[4]) != w) return false;
      if (p[7] != 0x22 || p[10] != 0x11 || p[13] != 0x11) return false;
      frame = true;
    } else if (marker == 0xC4) {
      huffman = true;
    } else if (marker == 0xDB) {
      quant = true;
    } else if (marker == 0xDA) {
      return frame && huffman && quant;
    } else if (marker < 0xE0) {  // other kinds of JPEG, restart markers
      return false;
    }
    i += 2 + size;
  }
  return false;
}

// A set of screen blocks: one bit per column, one word per row.
constexpr uint32_t MCU_COLS = SCREEN_W / MCU;
constexpr uint32_t MCU_ROWS = SCREEN_H / MCU;

inline uint64_t columnMask(uint32_t x, uint32_t w)
{
  return ((1ull << (w / MCU)) - 1) << (x / MCU);  // at most 50 columns
}

// Calls copy(col, row, cols, rows) for areas that together are exactly the
// blocks in `stale` but not in `covered`. Stops when copy() returns false.
template <class F>
inline bool forEachMissing(const uint64_t* stale, const uint64_t* covered,
                           F copy)
{
  for (uint32_t row = 0; row < MCU_ROWS;) {
    uint64_t need = stale[row] & ~covered[row];
    uint32_t rows = 1;
    while (row + rows < MCU_ROWS &&
           (stale[row + rows] & ~covered[row + rows]) == need)
      rows++;

    for (uint32_t col = 0; need && col < MCU_COLS;) {
      if (!((need >> col) & 1)) {
        col++;
        continue;
      }
      uint32_t cols = 1;
      while (col + cols < MCU_COLS && ((need >> (col + cols)) & 1)) cols++;
      if (!copy(col, row, cols, rows)) return false;
      col += cols;
    }
    row += rows;
  }
  return true;
}

// Allows something a little time to happen. That starts with the first look at it,
// so an interrupted task does not find the time used up when it comes back.
class Grace
{
 public:
  void stop() { running = false; }

  bool over(uint32_t now, uint32_t us)
  {
    if (!running) {
      running = true;
      since = now;
    }
    return now - since > us;
  }

 private:
  bool running = false;
  uint32_t since = 0;
};

// Turns the USB byte stream into whole frames, in a ring of SLOTS buffers.
//
// onData() runs in the USB interrupt. front() is called by the consumer, and
// release() too, with that interrupt masked. When all slots are full, armSize()
// is 0: nothing is requested from USB, which makes the computer wait.
class Receiver
{
 public:
  void reset(uint8_t* memory)
  {
    mem = memory;
    writeIdx = readIdx = 0;
    ready = 0;
    fill = stashed = 0;
    stalled = false;
    resyncs = 0;
    resets = resets + 1;
  }

  // Changes when all that was received is thrown away
  uint32_t generation() const { return resets; }

  // Where the next bytes go, and how many to ask for (a multiple of USB_PACKET)
  uint8_t* armPtr() { return slot(writeIdx) + fill; }

  uint32_t armSize()
  {
    if (stalled) return 0;
    Header h;
    if (fill >= sizeof(Header)) {
      memcpy(&h, slot(writeIdx), sizeof(h));
      uint32_t missing = paddedSize(h.size) - fill;
      missing = (missing + USB_PACKET - 1) & ~(USB_PACKET - 1);
      return missing < MAX_REQUEST ? missing : MAX_REQUEST;
    }
    return USB_PACKET;
  }

  // Returns true when at least one more frame is ready, or the header of one
  bool onData(uint32_t len)
  {
    if (stalled) return false;
    const bool started = fill < sizeof(Header);
    fill += len;
    const bool published = process();
    return published || (started && fill >= sizeof(Header));
  }

  const Header* front() const
  {
    return ready ? (const Header*)slot(readIdx) : nullptr;
  }

  // The frame that is being received, when there is no complete one. It stays at
  // the same place, and front() returns it once it is complete.
  const Header* incoming() const
  {
    if (ready || stalled || fill < sizeof(Header)) return nullptr;
    Header h;
    memcpy(&h, slot(writeIdx), sizeof(h));
    if (!headerValid(h)) return nullptr;
    return (const Header*)slot(writeIdx);
  }

  // How many bytes of the oldest frame are there. `running` is how much has
  // arrived of the transfer that onData() will report next.
  uint32_t arrived(uint32_t running) const
  {
    return ready ? MAX_FRAME : fill + running;
  }

  // Returns true if reception was stopped and has to be armed again
  bool release()
  {
    if (!ready) return false;
    readIdx = (readIdx + 1) % SLOTS;
    ready = ready - 1;
    if (!stalled) return false;
    stalled = false;
    memcpy(slot(writeIdx), stash, stashed);
    fill = stashed;
    stashed = 0;
    process();
    return !stalled;
  }

  unsigned queued() const { return ready; }
  uint32_t resyncCount() const { return resyncs; }

 private:
  uint8_t* slot(unsigned i) const { return mem + i * SLOT_SIZE; }

  bool process()
  {
    bool published = false;
    while (fill >= sizeof(Header)) {
      uint8_t* buf = slot(writeIdx);
      Header h;
      memcpy(&h, buf, sizeof(h));

      if (!headerValid(h)) {
        // lost the frame boundary: go to the next place a header could start
        uint32_t i = 1;
        while (i < fill) {
          uint32_t n = fill - i < 4 ? fill - i : 4;
          if (memcmp(buf + i, &FRAME_MAGIC, n) == 0) break;
          i++;
        }
        memmove(buf, buf + i, fill - i);
        fill -= i;
        resyncs++;
        continue;
      }

      uint32_t total = paddedSize(h.size);
      if (fill < total) break;

      uint32_t extra = fill - total;
      if (extra > sizeof(stash)) extra = 0;  // can not happen, see armSize()
      writeIdx = (writeIdx + 1) % SLOTS;
      ready = ready + 1;
      published = true;

      if (ready == SLOTS) {
        memcpy(stash, buf + total, extra);
        stashed = extra;
        fill = 0;
        stalled = true;
        break;
      }
      memcpy(slot(writeIdx), buf + total, extra);
      fill = extra;
    }
    return published;
  }

  uint8_t* mem = nullptr;
  unsigned writeIdx = 0;
  unsigned readIdx = 0;
  volatile uint32_t resets = 0;
  volatile unsigned ready = 0;
  uint32_t fill = 0;
  uint8_t stash[2 * USB_PACKET];
  uint32_t stashed = 0;
  bool stalled = false;
  uint32_t resyncs = 0;
};

}  // namespace pcscreen
