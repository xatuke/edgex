// Stands in for the radio on a pseudo terminal: same receiver and the same
// partial-update logic as the firmware, with the USB speed, decode time and
// screen refresh simulated. Checks every JPEG for what the hardware decoder
// can not do, and saves what the LCD would show at the end.
//
//   fake_radio PORT_FILE OUT_FILE [KB_PER_S] [DECODE_MS] [BREAK_EVERY] [STREAMING]
//
// STREAMING 2: draws in front of the beam if asked to, like firmware version 7.
// 3: and lets the computer set the speed of the LCD, like version 8.
// 1: decodes frames while they arrive, 0: like firmware version 3.
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <termios.h>
#include <turbojpeg.h>
#include <unistd.h>
#include <util.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "pc_screen_beam.h"
#include "pc_screen_rx.h"

using namespace pcscreen;
using Clock = std::chrono::steady_clock;
static std::atomic<bool> quit{false};

static std::vector<uint8_t> memory(SLOT_SIZE* SLOTS);
static std::vector<uint32_t> buffers[2];
static Receiver rx;
static std::mutex irq;  // "interrupts masked"
static std::condition_variable wake;
static int port;
static uint32_t got = 0;  // of the running transfer
static bool streaming = true;
static bool canRace = false, canClock = false, beamMode = false;
static uint32_t clockHz = 0;
static const Clock::time_point epoch = Clock::now();
static double period = (double)SCAN_LINES * CLOCKS_PER_LINE / CLOCK_NORMAL, phase = 0;

static double seconds() { return std::chrono::duration<double>(Clock::now() - epoch).count(); }

static void setClock(uint32_t hz)
{
  const double now = seconds(), scans = (now - phase) / period;
  period = (double)SCAN_LINES * CLOCKS_PER_LINE / (hz ? hz : CLOCK_NORMAL) * 1.00003;  // no two clocks are the same
  phase = now - scans * period;
  clockHz = hz;
  lineNs = clockLineNs(hz ? hz : CLOCK_NORMAL);
}

// Less than 0: the blanking before the top line
static int32_t beamLine()
{
  const double scans = (seconds() - phase) / period;
  const int32_t line = (scans - std::floor(scans)) * SCAN_LINES;
  return line < 488 ? line : line - SCAN;
}

static void answer(uint16_t seq, StatusCode code, uint32_t decode, uint32_t wait, int32_t beamUs = 0, const BeamPlan* plan = nullptr)
{
  Status s{STATUS_MAGIC, seq, code, 0, (uint16_t)decode, (uint16_t)wait, 0, 0, 0, 0, 0, (uint8_t)((streaming ? FEATURE_STREAMING : 0) | (canRace ? FEATURE_BEAM : 0) | (canClock ? FEATURE_CLOCK : 0)), 0, (int16_t)beamUs, SPARE_NONE, 0, clockHz != 0, {}};
  if (plan) s.spareUs = linesToUs(std::clamp(plan->spare(), -SCAN, SCAN)), s.late = plan->late();
  const ssize_t size = canRace ? sizeof(s) : OLD_STATUS_SIZE;
  if (write(port, &s, size) != size) quit = true;
}

int main(int argc, char** argv)
{
  if (argc < 3) return 2;
  double rate = (argc > 3 ? atof(argv[3]) : 1100) * 1024;
  double decodeMs = argc > 4 ? atof(argv[4]) : 9;
  int breakEvery = argc > 5 ? atoi(argv[5]) : 0;
  streaming = argc > 6 ? atoi(argv[6]) : 1;
  canRace = argc > 6 && atoi(argv[6]) >= 2;
  canClock = argc > 6 && atoi(argv[6]) == 3;
  signal(SIGTERM, [](int) { quit = true; });
  signal(SIGINT, [](int) { quit = true; });

  int slave;
  char name[256];
  if (openpty(&port, &slave, name, nullptr, nullptr)) return perror("openpty"), 1;
  termios t;
  tcgetattr(slave, &t);
  cfmakeraw(&t);
  tcsetattr(slave, TCSANOW, &t);
  FILE* pf = fopen(argv[1], "w");
  fprintf(pf, "%s\n", name);
  fclose(pf);

  for (auto& b : buffers) b.assign(SCREEN_W * SCREEN_H, 0xFF00FF);  // pink: must never be shown
  rx.reset(memory.data());

  std::thread usb([&] {
    uint32_t armed = 0;
    uint8_t* ptr = nullptr;
    double credit = 0;
    auto last = Clock::now();
    while (!quit) {
      if (!armed) {
        std::lock_guard<std::mutex> g(irq);
        armed = rx.armSize();
        if (armed > 1023 * 64) printf("REQUEST TOO BIG FOR THE USB HARDWARE\n"), abort();
        ptr = rx.armPtr();
        got = 0;
      }
      auto now = Clock::now();
      credit = std::min(4096., credit + rate * std::chrono::duration<double>(now - last).count());
      last = now;
      if (!armed || credit < 64) {
        usleep(200);
        continue;
      }
      pollfd p{port, POLLIN, 0};
      if (poll(&p, 1, 20) <= 0) continue;
      uint32_t want = 64 - got % 64;  // the hardware only sees whole packets here
      ssize_t n = read(port, ptr + got, want);
      if (n <= 0) continue;
      credit -= n;
      std::lock_guard<std::mutex> g(irq);
      got += n;
      if (got == armed) {
        if (rx.onData(got)) wake.notify_one();
        armed = got = 0;
      }
    }
    wake.notify_one();
  });

  tjhandle tj = tj3Init(TJINIT_DECOMPRESS);
  tj3Set(tj, TJPARAM_FASTUPSAMPLE, 1);  // like the DMA2D: no colours from the block next to it
  uint64_t stale[MCU_ROWS] = {};
  unsigned shown = 0;
  bool haveFull = false;
  uint32_t raced = 0, late = 0, blockNs = 9700;
  uint32_t frames = 0, partial = 0, images = 0, failures = 0, refused = 0;
  auto first = Clock::now(), lastShown = first;

  while (!quit) {
    const Header* front;
    {
      std::unique_lock<std::mutex> g(irq);
      wake.wait_for(g, std::chrono::milliseconds(50), [&] { return rx.front() || (streaming && rx.incoming()) || quit; });
      front = rx.front();
      if (!front && streaming) front = rx.incoming();
    }
    if (!front) continue;
    const auto began = Clock::now();
    if (beamMode && haveFull && ((const Header*)front)->rects && ((const Header*)front)->type == FRAME_IMAGE) {
      const uint8_t* frame = (const uint8_t*)front;
      const Header h = *front;
      auto arrived = [&] { std::lock_guard<std::mutex> g(irq); return rx.arrived(got); };
      auto waitFor = [&](uint32_t bytes) { while (!quit && arrived() < bytes) usleep(50); };
      auto us = [] { return (uint32_t)(int64_t)(seconds() * 1e6); };
      waitFor(sizeof(Header) + h.rects * sizeof(Rect));
      std::vector<Rect> rects(h.rects);
      memcpy(rects.data(), frame + sizeof(Header), h.rects * sizeof(Rect));
      images++;
      bool ok = !(breakEvery && images % breakEvery == 0);
      for (const Rect& r : rects) ok = ok && r.w && r.h && r.x + r.w <= SCREEN_W && r.y + r.h <= SCREEN_H && r.len < MAX_FRAME;
      Beam beam;
      BeamPlan plan;
      const int32_t line = beamLine();
      beam.start(us(), line);
      auto position = [&] { return beam.position(us(), beamLine()); };
      if (ok) plan.start(line, beamLead(rects.size(), [&](uint32_t i) { return rects[i]; }, arrived(), blockNs, 1040));
      const double start = seconds();
      double gated = 0;
      uint32_t offset = alignData(sizeof(Header) + rects.size() * sizeof(Rect)), blocks = 0;
      double ready = start;
      for (size_t i = 0; ok && i < rects.size(); i++) {
        const Rect& r = rects[i];
        const uint32_t rows = r.h / MCU;
        const double strip = decodeMs / 1000 / MCU_ROWS * r.w / SCREEN_W;
        waitFor(offset + std::min(r.len, JPEG_TABLES));
        for (uint32_t row = 0; row < rows; row++) {
          waitFor(offset + r.len * (row + 1) / rows);
          ready = std::max(ready, seconds() - strip) + strip;
          while (seconds() < ready) usleep(20);
          const double before = seconds();
          while (!quit && plan.wait(r.y + row * MCU, position())) usleep(20);
          gated += seconds() - before;
          plan.written(r.y + row * MCU, position());
        }
        blocks += r.w / MCU * rows;
        offset = alignData(offset + r.len);
      }
      const double busy = seconds() - start;
      while (!quit) {
        std::lock_guard<std::mutex> g(irq);
        if (rx.front()) break;
      }
      if (quit) break;
      for (unsigned i = 0; ok && i < h.rects; i++) {
        Rect r;
        const uint8_t* data;
        ok = frameRect(h, frame, i, r, data) && jpegUsable(data, std::min(r.len, JPEG_TABLES), r.w, r.h);
        if (!ok) printf("REFUSED frame %u part %u\n", h.seq, i), refused++;
        ok = ok && !tj3DecompressHeader(tj, data, r.len) &&
             !tj3Decompress8(tj, data, r.len, (uint8_t*)&buffers[shown][r.y * SCREEN_W + r.x], SCREEN_W * 4, TJPF_BGRX);
      }
      if (ok) {
        raced++, late += plan.late() > 0;
        if (blocks > 200) blockNs += ((int32_t)std::clamp((busy - gated) * 1e9 / blocks, 5000., 14000.) - (int32_t)blockNs) / 8;
        if (!frames++) first = Clock::now();
        lastShown = Clock::now();
        answer(h.seq, STATUS_SHOWN, busy * 1e6, gated * 1e6, linesToUs(position() - plan.top()), &plan);
      } else {
        failures++;
        haveFull = false;
        answer(h.seq, STATUS_BAD_FRAME, 1, 0);
      }
      std::lock_guard<std::mutex> g(irq);
      rx.release();
      continue;
    }
    if (streaming) {  // the decoder keeps up with the data
      std::unique_lock<std::mutex> g(irq);
      while (!quit && !rx.front()) wake.wait_for(g, std::chrono::milliseconds(20));
      if (quit) break;
      if (rx.front() != front) printf("FRAME MOVED\n"), abort();
    }
    Header h = *front;
    const uint8_t* frame = (const uint8_t*)front;

    if (h.type == FRAME_HELLO) {
      haveFull = false;
      beamMode = canRace && h.rects == WRITE_BEAM;
      setClock(0);
      answer(h.seq, STATUS_HELLO, 0, 0);
    } else if (h.type == FRAME_CLOCK) {
      LcdClock c;
      memcpy(&c, frame + sizeof(h), sizeof(c));
      if (h.size != sizeof(c) || c.hz < CLOCK_MIN || c.hz > CLOCK_MAX) printf("REFUSED clock %u\n", c.hz), refused++;
      else setClock(c.hz);
    } else if (!h.rects) {
      answer(h.seq, haveFull ? STATUS_SHOWN : STATUS_NEED_FULL, 0, 0);
    } else {
      images++;
      uint64_t covered[MCU_ROWS] = {};
      Rect r;
      const uint8_t* data;
      bool ok = !(breakEvery && images % breakEvery == 0);
      for (unsigned i = 0; ok && i < h.rects; i++) {
        ok = frameRect(h, frame, i, r, data);
        const char* why = !ok ? "bad rectangle" : ((data - memory.data()) % 32) ? "not aligned" : jpegUsable(data, r.len, r.w, r.h) ? nullptr : "not decodable by the hardware";
        if (why) {
          printf("REFUSED frame %u part %u: %s\n", h.seq, i, why);
          refused++;
          ok = false;
        }
        for (uint32_t row = r.y / MCU; ok && row < (r.y + r.h) / MCU; row++) covered[row] |= columnMask(r.x, r.w);
      }
      bool full = true;
      for (uint32_t row = 0; row < MCU_ROWS; row++) full = full && covered[row] == columnMask(0, SCREEN_W);

      if (ok && !full && !haveFull) {
        answer(h.seq, STATUS_NEED_FULL, 0, 0);
      } else {
        unsigned hidden = shown ^ 1;
        if (ok && !full) {
          partial++;
          forEachMissing(stale, covered, [&](uint32_t col, uint32_t row, uint32_t cols, uint32_t rows) {
            for (uint32_t y = row * MCU; y < (row + rows) * MCU; y++)
              memcpy(&buffers[hidden][y * SCREEN_W + col * MCU], &buffers[shown][y * SCREEN_W + col * MCU], cols * MCU * 4);
            return true;
          });
        }
        for (unsigned i = 0; ok && i < h.rects; i++) {
          frameRect(h, frame, i, r, data);
          ok = !tj3DecompressHeader(tj, data, r.len) && tj3Get(tj, TJPARAM_JPEGWIDTH) == r.w &&
               tj3Get(tj, TJPARAM_JPEGHEIGHT) == r.h &&
               !tj3Decompress8(tj, data, r.len, (uint8_t*)&buffers[hidden][r.y * SCREEN_W + r.x], SCREEN_W * 4, TJPF_BGRX);
        }
        auto finished = std::max(Clock::now() + std::chrono::microseconds(streaming ? 1200 : 0),
                                 (streaming ? began : Clock::now()) + std::chrono::microseconds((int)(decodeMs * 1000)));
        std::this_thread::sleep_until(finished);
        if (!ok) {
          failures++;
          haveFull = false;
          answer(h.seq, STATUS_BAD_FRAME, 1, 0);
        } else {
          auto now = Clock::now();
          double s = std::chrono::duration<double>(now - epoch).count();
          double wait = phase + (std::floor((s - phase) / period) + 1) * period - s;
          usleep((useconds_t)(wait * 1e6));
          shown = hidden;
          haveFull = true;
          memcpy(stale, covered, sizeof(stale));
          if (!frames++) first = Clock::now();
          lastShown = Clock::now();
          answer(h.seq, STATUS_SHOWN, (uint32_t)(decodeMs * 1000), (uint32_t)(wait * 1e6), linesToUs(beamLine()));
        }
      }
    }
    std::lock_guard<std::mutex> g(irq);
    rx.release();
  }
  usb.join();

  double s = std::chrono::duration<double>(lastShown - first).count();
  printf("fake radio: %u shown in %.1f s (%.1f fps), %u partial, %u failed, %u refused, %u resyncs\n", frames, s,
         s > 0 ? (frames - 1) / s : 0, partial, failures, refused, rx.resyncCount());
  if (canRace) printf("drawn in front of the beam: %u, torn: %u\n", raced, late);
  FILE* f = fopen(argv[2], "wb");
  fwrite(buffers[shown].data(), 4, SCREEN_W * SCREEN_H, f);
  fclose(f);
  return refused ? 1 : 0;
}
