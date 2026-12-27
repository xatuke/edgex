// Feeds the radio's receiver the way its USB hardware does: 64-byte packets, a
// transfer ending on a short packet or when full, and a computer that must wait
// while nothing is armed.
#include "pc_screen_rx.h"
#include <cassert>
#include <cstdio>
#include <deque>
#include <random>
#include <vector>
using namespace pcscreen;
static std::mt19937 rng(12345);
static unsigned rnd(unsigned a, unsigned b) { return a + rng() % (b - a + 1); }
typedef std::vector<uint8_t> Bytes;

static Bytes frame(uint16_t seq, uint32_t size) {
  Header h{FRAME_MAGIC, size, seq, FRAME_IMAGE, 0, 0}; h.check = headerCheck(h);
  Bytes f(paddedSize(size)); memcpy(f.data(), &h, 16);
  for (uint32_t i = 0; i < size; i++) f[16 + i] = (uint8_t)(seq * 31 + i * 7);
  return f;
}
static bool intact(const Header* h, uint32_t bytes = MAX_FRAME) {  // the first so many bytes of it
  const uint8_t* p = (const uint8_t*)(h + 1);
  for (uint32_t i = 0; i < h->size && i + 16 < bytes; i++) if (p[i] != (uint8_t)(h->seq * 31 + i * 7)) return false;
  return true;
}
struct Usb {
  std::vector<uint8_t> mem = std::vector<uint8_t>(SLOT_SIZE * SLOTS + 64, 0xEE);
  Receiver rx; uint32_t armed = 0, got = 0; std::deque<Bytes> packets;
  Usb() { rx.reset(mem.data()); arm(); }
  void arm() { armed = rx.armSize(); got = 0; assert(armed % 64 == 0 && armed <= 1023 * 64);
    if (armed) assert(rx.armPtr() + armed <= mem.data() + SLOT_SIZE * SLOTS); }
  void write(const Bytes& b, size_t from, size_t n) { while (n) { size_t k = n < 64 ? n : 64; packets.emplace_back(b.begin() + from, b.begin() + from + k); from += k; n -= k; } }
  bool step() { if (!armed || packets.empty()) return false;
    Bytes p = packets.front(); packets.pop_front(); memcpy(rx.armPtr() + got, p.data(), p.size()); got += p.size();
    if (p.size() < 64 || got == armed) { rx.onData(got); arm(); } return true; }
  void release() { if (rx.release()) arm(); }
};

#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static void testGrace()
{
  // Any start, also just before the clock wraps around; several looks in the same
  // microsecond, which made version 9 of the firmware give up at once
  for (uint32_t start : {0u, 1u, 2u, 1000u, 0x7FFFFFFFu, 0xFFFFFFF0u, 0xFFFFFFFEu, 0xFFFFFFFFu}) {
    Grace g;
    for (int i = 0; i < 5; i++) CHECK(!g.over(start, 100));
    for (uint32_t us = 0; us <= 100; us++) CHECK(!g.over(start + us, 100));
    CHECK(g.over(start + 101, 100));
    g.stop();
    CHECK(!g.over(start + 500, 100));  // starts again, however long that took
    CHECK(!g.over(start + 600, 100));
    CHECK(g.over(start + 601, 100));
  }
}

int main() {
  testGrace();
  size_t total = 0, stalls = 0, early = 0, moved = 0;
  for (int run = 0; run < 400; run++) {                // clean stream, random splits and a slow reader
    Usb u; unsigned n = 60, next = 0; std::deque<Bytes> out;
    for (unsigned i = 0; i < n; i++) { static const uint32_t edge[] = {0,1,47,48,49,111,112,113,18000,MAX_FRAME - 16};
      out.push_back(frame(i, rnd(0, 3) ? rnd(0, 30000) : edge[rnd(0, 9)])); }
    size_t pos = 0; bool split = run & 1; const Header* seen = nullptr;
    for (long guard = 0; next < n; guard++) { assert(guard < 4000000);
      if (!out.empty() && u.packets.size() < 50) { size_t left = out.front().size() - pos, k = split ? rnd(1, left) : left;
        u.write(out.front(), pos, k); pos += k; if (pos == out.front().size()) { out.pop_front(); pos = 0; } }
      u.step(); if (!u.armed) stalls++;
      if (const Header* h = u.rx.incoming()) {           // a frame that is still arriving: right one, and what is there is right
        assert(!u.rx.front() && h->seq == next); uint32_t n = u.rx.arrived(u.got); assert(n >= 16 && n < paddedSize(h->size));
        if (rnd(0, 20) == 0) assert(intact(h, n)); if (seen) moved += seen != h; seen = h; early++; }
      if (seen && u.rx.front()) { assert(u.rx.front() == seen && u.rx.arrived(0) == MAX_FRAME); seen = nullptr; }
      if (rnd(0, run % 7 ? 40 : 2000) == 0 || (!u.armed && rnd(0, 5) == 0) || (out.empty() && u.packets.empty()))
        if (const Header* h = u.rx.front()) { assert(h->seq == next); assert(intact(h)); next++; total++; u.release(); }
    }
    assert(u.rx.resyncCount() == 0 && !u.rx.front());
  }
  assert(early && !moved);
  printf("clean stream: %zu frames intact and in order, computer had to wait %zu times; %zu looks at arriving frames, all right\n", total, stalls, early);

  size_t good = 0, sent = 0;                           // junk between frames: must recover, never deliver damage as valid
  for (int run = 0; run < 400; run++) { Usb u;
    for (unsigned i = 0; i < 20; i++) {
      if (rnd(0, 2) == 0) { Bytes j(rnd(1, 300)); for (auto& b : j) b = rnd(0, 4) ? rng() : "PCS1"[rnd(0, 3)]; u.write(j, 0, j.size()); }
      Bytes f = frame(i, rnd(1, 5000)); u.write(f, 0, f.size()); sent++;
      while (u.step()) while (const Header* h = u.rx.front()) { assert(headerValid(*h)); good += intact(h); u.release(); }
    } }
  printf("with junk inserted: %zu of %zu frames recovered\n", good, sent); assert(good == sent);

  size_t ok = 0, bad = 0;                              // random rect tables must never point outside the frame
  for (int i = 0; i < 300000; i++) { alignas(32) uint8_t b[16 + 400]; for (auto& x : b) x = rnd(0, 2) ? 0 : rng();
    Header* h = (Header*)b; h->size = rnd(0, 400); h->rects = rnd(0, 6);
    for (unsigned k = 0; k < h->rects && (k + 1) * 12 <= 400; k++) if (rnd(0, 1)) { Rect r{(uint16_t)(rnd(0, 52) * 16), (uint16_t)(rnd(0, 31) * 16), (uint16_t)(rnd(0, 51) * 16), (uint16_t)(rnd(0, 31) * 16), rnd(0, 120)}; memcpy(b + 16 + k * 12, &r, 12); }
    for (unsigned k = 0; k < 7; k++) { Rect r; const uint8_t* d = nullptr;
      if (frameRect(*h, b, k, r, d)) { ok++; assert(d >= b + 16 + h->rects * 12 && ((d - b) & 31) == 0 && d + r.len <= b + 16 + h->size && r.x + r.w <= 800 && r.y + r.h <= 480); } else bad++; } }
  printf("rect checks: %zu accepted, all in bounds; %zu rejected\n", ok, bad);

  // A minimal header the hardware can decode, then damaged in every way: exact-size
  // heap copies, so that the sanitizer sees any read past the end.
  Bytes good_ = {0xFF,0xD8, 0xFF,0xE0,0,4,1,2, 0xFF,0xDB,0,4,1,2, 0xFF,0xC0,0,17,8,0,32,3,0x20,3,1,0x22,0,2,0x11,1,3,0x11,1, 0xFF,0xC4,0,4,1,2, 0xFF,0xDA,0,4,1,2};
  assert(jpegUsable(good_.data(), good_.size(), 800, 32) && !jpegUsable(good_.data(), good_.size(), 800, 48) && !jpegUsable(good_.data(), good_.size(), 784, 32));
  size_t yes = 0, no = 0;
  for (size_t n = 0; n <= good_.size(); n++) { Bytes c(good_.begin(), good_.begin() + n); c.shrink_to_fit(); if (jpegUsable(c.data(), n, 800, 32)) yes++; else no++; }
  assert(yes == 1);
  for (int i = 0; i < 400000; i++) { Bytes c = good_; for (unsigned k = rnd(1, 4); k--;) c[rnd(0, c.size() - 1)] = rng(); c.resize(rnd(0, 3) ? c.size() : rnd(0, c.size())); c.shrink_to_fit(); if (jpegUsable(c.data(), c.size(), 800, 32)) yes++; else no++; }
  printf("JPEG check: %zu accepted, %zu damaged ones rejected, no read out of bounds\n", yes, no);
}
