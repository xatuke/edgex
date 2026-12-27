// Drawing in front of the beam, in simulated time: the radio's logic
// (pc_screen_beam.h) together with the app's (beam_pacer.h). Whether a frame is
// torn is worked out separately here, from the times of all writes, and has to
// agree with what the radio reports.
//
// Build: clang++ -std=c++17 -O1 -fsanitize=address,undefined
//   -Ifirmware/tx16smk3 -Iapp -I"$(brew --prefix jpeg-turbo)/include"
//   tests/beam_test.cpp -o tests/beam_test
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "beam_pacer.h"
#include "genlock.h"

using namespace pcscreen;
using app::EncodedFrame;
using PRect = pcscreen::Rect;

#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static std::mt19937 rng(1);
static double uniform(double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); }

static const double PERIOD = (double)SCAN_LINES * CLOCKS_PER_LINE / CLOCK_NORMAL;

// The LCD: line() is what the hardware register gives, less the lines above
struct Lcd {
  double phase, period = PERIOD;
  int64_t first = 0;  // the number of the scan at `phase`
  double top(int64_t scan) const { return phase + (scan - first) * period; }
  double scans(double t) const { return first + (t - phase) / period; }
  void setPeriod(double t, double p)
  {
    const int64_t n = (int64_t)std::floor(scans(t));
    const double part = scans(t) - n;
    phase = t - part * p;
    first = n;
    period = p;
  }
  int32_t line(double t) const
  {
    double lines = (t - phase) / period * SCAN_LINES;
    int32_t l = std::min(499, (int32_t)std::floor(lines - std::floor(lines / SCAN_LINES) * SCAN_LINES));
    return l < 488 ? l : l - SCAN;  // 12 lines come before the top one
  }
};

static void testBeam()
{
  for (int n = 0; n < 200000; n++) {
    Lcd lcd{uniform(0, 1), PERIOD * uniform(.999, 1.001)};
    const uint32_t offset = rng();
    const double a = uniform(1, 2), b = a + uniform(0, .25);
    Beam beam;
    const int32_t first = lcd.line(a);
    beam.start((uint32_t)(int64_t)(a * 1e6) + offset, first);
    const int32_t p = beam.position((uint32_t)(int64_t)(b * 1e6) + offset, lcd.line(b));
    const double real = first + (b - a) / lcd.period * SCAN_LINES;
    CHECK(std::abs(p - real) < 3);
  }
  for (int32_t a = -2000; a < 2000; a++) CHECK(floorDiv(a, 500) == (int)std::floor(a / 500.));
}

struct Radio {
  double linkRate = 935 * 1024;
  double jpeg = .30e-3, convert = .25e-3, write = .465e-3;  // per full strip
  double noise = .1;      // of the time to write a strip
  double hiccup = 0;      // chance per strip that something takes 0.5 ms
  double skew = 0;        // more data at the top (1) or the bottom (-1)
};

struct Scene {
  std::string name;
  void (*make)(EncodedFrame&, int n);
};

static void add(EncodedFrame& f, int col, int row, int cols, int rows, uint32_t len)
{
  f.rects.push_back({(uint16_t)(col * 16), (uint16_t)(row * 16), (uint16_t)(cols * 16), (uint16_t)(rows * 16), len});
}

struct Result {
  double fps = 0, delay = 0;
  int frames = 0, torn = 0, late = 0, tornLater = 0, missedScans = 0;
  double p95 = 0, settled = 0;  // with `Source`: age of the pictures; seconds until in step
};

// The computer's screen. Pictures come 8 to 14 ms before they are shown there.
struct Source {
  double hz = 60;     // pictures per second
  double grid = 60;   // refreshes per second
  bool sync = true;   // Genlock
};

static Result run(const Scene& scene, const Radio& radio, double seconds, const Source* source = nullptr)
{
  const double crystal = uniform(.99995, 1.00005);
  Lcd lcd{uniform(0, .017), PERIOD * crystal};
  lineNs = clockLineNs(CLOCK_NORMAL);
  app::Genlock genlock;
  uint32_t clockSent = 0;
  double clockAt = 0, lastOff = 0;
  struct Picture { double shown, delivered; };
  std::deque<Picture> pictures;  // not delivered yet
  Picture newest{};
  int64_t made = 0;
  const double sourcePhase = uniform(0, .02);
  std::vector<double> ages;
  app::BeamPacer pacer;
  struct Answer { double at; Status s; };
  std::deque<Answer> answers;
  int32_t radioLineNs = lineNs;
  double now = 0, linkFree = 0, radioFree = 0, delaySum = 0;
  uint32_t blockNs = 9700;
  uint16_t seq = 0;
  std::vector<int64_t> shownIn;
  Result result;

  auto nextPicture = [&]() -> const Picture& {
    if (pictures.empty()) {
      const double refresh = std::ceil(++made * source->grid / source->hz - 1e-6);
      const double shown = 1 + sourcePhase + refresh / source->grid / 1.00001;
      const double before = rng() % 100 == 0 ? uniform(7.8e-3, 8.2e-3) : uniform(8.2e-3, 14e-3);
      pictures.push_back({shown + uniform(-2e-5, 2e-5), std::max(shown - before, newest.delivered + 1e-4)});
    }
    return pictures.front();
  };

  auto deliver = [&] {
    while (!answers.empty() && answers.front().at <= now) {
      pacer.drawn(answers.front().at, answers.front().s);
      answers.pop_front();
    }
  };

  for (int n = 0; now < seconds; n++) {
    bool fresh = !source;
    for (;;) {  // like the app: wait for room, then for the right moment
      deliver();
      while (source && nextPicture().delivered <= now) {
        newest = nextPicture();
        pictures.pop_front();
        genlock.picture(newest.shown, newest.delivered);
        fresh = true;
      }
      if (answers.size() >= 3) { now = answers.front().at; continue; }
      if (!fresh) {
        now = nextPicture().delivered;
        if (!answers.empty()) now = std::min(now, answers.front().at);
        continue;
      }
      const double start = pacer.startTime(now);
      if (start <= now) break;
      CHECK(start - now < .06);
      double until = answers.empty() ? start : std::min(start, answers.front().at);
      if (source) until = std::min(until, nextPicture().delivered);
      now = std::max(now, until);
      now += uniform(0, .0002);  // and looks again, after waking up a little late
    }
    EncodedFrame f;
    scene.make(f, n);
    double fits = 1;  // the encoder limits the size by where the parts are
    uint32_t sum = 16;
    for (const PRect& r : f.rects) sum += r.len + 12, fits = std::min(fits, (double)app::roomInFront(r.y + r.h) / sum);
    for (PRect& r : f.rects) r.len = std::max(650., r.len * fits);
    uint32_t offset = alignData(16 + f.rects.size() * 12);
    std::vector<uint32_t> offsets;
    for (const PRect& r : f.rects) {
      offsets.push_back(offset);
      offset = alignData(offset + r.len);
      f.blocks += r.w / 16 * r.h / 16;
    }
    f.bytes.resize((offset + 63) & ~63);
    const double encode = uniform(.8e-3, 2.2e-3) + (rng() % 100 == 0 ? .003 : 0);
    now += encode;
    pacer.encoded(encode);
    pacer.sent(++seq, now, f);

    // USB
    const double sendStart = std::max(now + uniform(.1e-3, .4e-3), linkFree);
    auto arrives = [&](double bytes) { return sendStart + bytes / radio.linkRate; };
    linkFree = arrives(f.bytes.size());

    // The new speed of the LCD follows the frame, and is used after it
    uint32_t newClock = 0;
    if (source && source->sync) {
      if (!clockSent) newClock = app::Genlock::NOMINAL;
      else if (now - clockAt > .1 && pacer.running()) newClock = genlock.clock(pacer.top(), pacer.work());
      if (newClock && std::abs((double)newClock - clockSent) < 400) newClock = 0;
      if (newClock) pacer.setClock(clockSent = newClock), clockAt = now;
      if (clockSent && std::abs(genlock.error()) > .0008) lastOff = now;
    }

    // Radio. It has its own idea of the speed of the LCD
    const int32_t appLineNs = lineNs;
    lineNs = radioLineNs;
    const double begin = std::max(radioFree, arrives(64)) + 30e-6;
    const uint32_t there = begin >= linkFree ? MAX_FRAME : (uint32_t)((begin - sendStart) * radio.linkRate);
    Beam beam;
    BeamPlan plan;
    const int32_t line = lcd.line(begin);
    auto us = [&](double t) { return (uint32_t)(int64_t)(t * 1e6) + 0xFFFF0000u; };
    auto position = [&](double t) { return beam.position(us(t), lcd.line(t)); };
    beam.start(us(begin), line);
    plan.start(line, beamLead(f.rects.size(), [&](uint32_t i) { return f.rects[i]; }, there, blockNs, 1040));

    double decoded = begin, converted = begin, written = begin, gated = 0;
    int64_t scan = INT64_MIN;
    bool torn = false;
    for (size_t i = 0; i < f.rects.size(); i++) {
      const PRect& r = f.rects[i];
      const double w = r.w / 800., rows = r.h / 16;
      decoded = std::max(decoded, arrives(offsets[i] + std::min(r.len, JPEG_TABLES)));
      for (int row = 0; row < rows; row++) {
        const double part = (row + 1) / rows;
        const double data = part + radio.skew * part * (1 - part);
        decoded = std::max(decoded + radio.jpeg * w, arrives(offsets[i] + r.len * data));
        converted = std::max(decoded, converted) + radio.convert * w;
        double start = std::max(converted, written);
        const uint32_t y = r.y + row * 16;
        const double before = start;
        while (plan.wait(y, position(start))) start += 20e-6;
        gated += start - before;
        written = start + radio.write * w * uniform(1, 1 + 2 * radio.noise) + (uniform(0, 1) < radio.hiccup ? .5e-3 : 0);
        plan.written(y, position(written + 5e-6));
        // Which scan is the first to show this strip, and did the one before it
        // get the old one completely?
        const int64_t shows = (int64_t)std::ceil(lcd.scans(written) - (double)y / SCAN_LINES);
        if (scan == INT64_MIN) scan = shows;
        if (shows != scan) torn = true;
        if (start < lcd.top(shows - 1) + (y + 16) * lcd.period / SCAN_LINES) torn = true;
        scan = std::max(scan, shows);
      }
    }
    radioFree = written;
    if (torn) CHECK(plan.late());
    result.frames++;
    result.torn += torn;
    if (now > 1) result.tornLater += torn;
    const double top = lcd.top(scan);
    if (now > 1) {
      if (!shownIn.empty()) result.missedScans += std::max<int64_t>(0, scan - shownIn.back() - 1);
      shownIn.push_back(scan);
      delaySum += top - now;
      if (source && now > 6) ages.push_back(top - newest.shown);
    }
    if (f.blocks > 200) {
      const double ns = std::clamp((written - begin - gated) * 1e9 / f.blocks, 5000., 14000.);
      blockNs += ((int32_t)ns - (int32_t)blockNs) / 8;
    }

    Status s{};
    s.seq = seq;
    s.decodeUs = (written - begin) * 1e6;
    s.waitUs = gated * 1e6;
    s.beamUs = linesToUs(position(written) - plan.top());
    s.spareUs = linesToUs(std::clamp(plan.spare(), -500, 500));
    s.late = plan.late();
    // The top line according to the radio has to be right. (It also calls strips
    // late that were just in time.)
    CHECK(std::abs(written - s.beamUs / 1e6 - top) < .2e-3 || plan.late());
    result.late += plan.late() > 0;
    answers.push_back({written + uniform(.3e-3, 1.0e-3), s});
    lineNs = appLineNs;
    if (newClock) radioLineNs = clockLineNs(newClock);
    if (newClock) lcd.setPeriod(written + 20e-6, (double)SCAN_LINES * CLOCKS_PER_LINE / newClock * crystal);
  }
  result.fps = shownIn.size() / (now - 1);
  result.delay = delaySum / shownIn.size();
  if (source) {
    std::sort(ages.begin(), ages.end());
    result.delay = 0;
    for (double a : ages) result.delay += a / ages.size();
    result.p95 = ages[ages.size() * 95 / 100];
    result.settled = lastOff;
  }
  return result;
}

static const Scene scenes[] = {
    {"whole screen", [](EncodedFrame& f, int) { add(f, 0, 0, 50, 30, uniform(12500, 14500)); }},
    {"window in the middle", [](EncodedFrame& f, int n) { add(f, 10 + n % 9, 9, 20, 12, uniform(9000, 13000)); }},
    {"near the bottom", [](EncodedFrame& f, int) { add(f, 5, 25, 20, 4, uniform(2000, 6000)); }},
    {"two side by side", [](EncodedFrame& f, int) { add(f, 0, 2, 15, 20, uniform(3000, 6000)); add(f, 30, 4, 15, 24, uniform(3000, 6000)); }},
    {"changing all the time", [](EncodedFrame& f, int) {
       int n = 1 + rng() % 4;
       for (int i = 0; i < n; i++) { int row = rng() % 26, col = rng() % 40; add(f, col, row, 1 + rng() % (50 - col), 1 + rng() % (30 - row), uniform(700, 9000 / n)); }
       std::sort(f.rects.begin(), f.rects.end(), [](const PRect& a, const PRect& b) { return a.y < b.y; });
     }},
};

int main()
{
  testBeam();
  struct { const char* name; Radio radio; } radios[] = {
      {"as measured", {}},
      {"slow copying", {935 * 1024, .30e-3, .25e-3, .50e-3}},
      {"data mostly at the top", {935 * 1024, .30e-3, .25e-3, .465e-3, .1, 0, .6}},
      {"data mostly at the bottom", {935 * 1024, .30e-3, .25e-3, .465e-3, .1, 0, -.6}},
      {"hiccups", {935 * 1024, .30e-3, .25e-3, .465e-3, .1, .01}},
      {"too slow", {935 * 1024, .30e-3, .25e-3, .60e-3}},
  };
  struct { const char* name; Source source; } sources[] = {
      {"60 fps, LCD at 57.4 Hz", {60, 60, false}},
      {"60 fps, in step", {60, 60, true}},
      {"59.94 fps, in step", {59.94, 59.94, true}},
      {"120 fps, in step", {120, 120, true}},
      {"60 of 120 Hz, in step", {60, 120, true}},
      {"24 fps, in step", {24, 120, true}},
      {"45 fps, in step", {45, 60, true}},
      {"75 fps, not in step", {75, 75, true}},
  };
  for (auto& [name, source] : sources) {
    printf("%s\n", name);
    for (int i : {0, 1, 4}) {
      Result r = run(scenes[i], {}, 60, &source);
      printf("  %-22s %5.1f fps, top line %5.1f ms after the computer shows it, 95%% below %5.1f, torn %d of %d, last off by 0.8 ms at %.1f s\n",
             scenes[i].name.c_str(), r.fps, r.delay * 1e3, r.p95 * 1e3, r.torn, r.frames, r.settled);
    }
  }
  for (auto& [name, radio] : radios) {
    printf("%s\n", name);
    for (const Scene& scene : scenes) {
      Result r = run(scene, radio, 60);
      printf("  %-22s %5.1f fps, sent %5.1f ms before the top line, torn %d of %d (%d after the first second, %d nearly), scans without a new frame %d\n",
             scene.name.c_str(), r.fps, r.delay * 1e3, r.torn, r.frames, r.tornLater, r.late - r.torn, r.missedScans);
    }
  }
}
