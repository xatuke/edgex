// Shows this Mac's screen on a TX16S MK3 running the PC Screen firmware.
//
//   capture (ScreenCaptureKit, scaled to 800x480 by the GPU)
//     -> Encoder (changed parts only, as JPEG) -> USB serial port -> radio
//
// The radio answers each frame. The Pacer uses that to send each frame just in time
// for the next refresh of the LCD, so none of them waits in a queue. With firmware
// version 7 the radio draws in front of the LCD's beam, and the BeamPacer sends each
// frame just before the beam starts at the top.

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/serial/IOSerialKeys.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <fcntl.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <poll.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

#include "beam_pacer.h"
#include "encoder.h"
#include "genlock.h"
#include "pacer.h"

using namespace pcscreen;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

static std::atomic<bool> quit{false};

struct Options {
  std::string port;
  std::string dump;
  std::string trace;
  int display = 0;
  int inFlight = 3;
  int budgetKb = 14;
  int minQuality = 8;
  int writePath = WRITE_BEAM;
  bool pacing = true;
  bool sync = true;
  double extraMs = 0;
  double seconds = 0;
  bool test = false;
  bool linkTest = false;
  int label = 0;  // number shown in the test picture, to compare settings by eye
  enum { ALL_MOVES, BALL_MOVES, NOTHING_MOVES } scene = ALL_MOVES;
  enum { FIT, FILL, STRETCH } scale = FIT;
};

static double secondsSince(Clock::time_point t)
{
  return std::chrono::duration<double>(Clock::now() - t).count();
}

// Seconds, for the Pacer and for measuring delays
static double nowSeconds()
{
  return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------
// The newest picture. Older ones that were not sent in time are skipped.
// ---------------------------------------------------------------------------

struct Mailbox {
  std::mutex lock;
  std::condition_variable changed;  // new picture, or an answer of the radio
  std::vector<uint8_t> picture = std::vector<uint8_t>(app::PICTURE_BYTES);
  uint64_t number = 0;
  double onScreen = 0;   // when the computer showed it
  double delivered = 0;  // when we got it
  app::Genlock genlock;

  void put(const uint8_t* pixels, size_t pitch, double shownAt)
  {
    {
      std::lock_guard<std::mutex> g(lock);
      for (uint32_t y = 0; y < SCREEN_H; y++)
        memcpy(&picture[y * app::PITCH], pixels + y * pitch, app::PITCH);
      number++;
      onScreen = shownAt;
      delivered = nowSeconds();
      genlock.picture(onScreen, delivered);
    }
    changed.notify_all();
  }
};
static Mailbox mailbox;

// ---------------------------------------------------------------------------
// Screen capture
// ---------------------------------------------------------------------------

@interface Capture : NSObject <SCStreamOutput, SCStreamDelegate>
@property(strong) SCStream* stream;
@end

@implementation Capture
- (void)stream:(SCStream*)stream
    didOutputSampleBuffer:(CMSampleBufferRef)sample
                   ofType:(SCStreamOutputType)type
{
  if (type != SCStreamOutputTypeScreen || !CMSampleBufferIsValid(sample)) return;
  NSArray* info = (__bridge NSArray*)CMSampleBufferGetSampleAttachmentsArray(sample, false);
  NSNumber* status = [info.firstObject objectForKey:SCStreamFrameInfoStatus];
  if (status.integerValue != SCFrameStatusComplete) return;  // nothing new

  CVPixelBufferRef image = CMSampleBufferGetImageBuffer(sample);
  if (!image || CVPixelBufferGetWidth(image) != SCREEN_W ||
      CVPixelBufferGetHeight(image) != SCREEN_H)
    return;
  double age = 0;
  if (NSNumber* t = [info.firstObject objectForKey:SCStreamFrameInfoDisplayTime]) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    age = (double)(int64_t)(mach_absolute_time() - t.unsignedLongLongValue) * base.numer / base.denom / 1e9;
  }
  const double shownAt = nowSeconds() - age;
  CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  mailbox.put((const uint8_t*)CVPixelBufferGetBaseAddress(image),
              CVPixelBufferGetBytesPerRow(image), shownAt);
  CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
}

- (void)stream:(SCStream*)stream didStopWithError:(NSError*)error
{
  fprintf(stderr, "\nScreen capture stopped: %s\n", error.localizedDescription.UTF8String);
  quit = true;
  mailbox.changed.notify_all();
}
@end

static Capture* startCapture(const Options& opt)
{
  if (!CGPreflightScreenCaptureAccess()) {
    CGRequestScreenCaptureAccess();
    fprintf(stderr,
            "This needs permission to see the screen: System Settings > Privacy & Security >\n"
            "Screen & System Audio Recording. Turn on the app you started this from (your\n"
            "terminal), restart it, and run this again.\n");
    return nil;
  }

  __block SCShareableContent* content = nil;
  __block NSError* failure = nil;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent* c, NSError* e) {
    content = c;
    failure = e;
    dispatch_semaphore_signal(done);
  }];
  dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
  if (!content || opt.display >= (int)content.displays.count) {
    fprintf(stderr, "Can't read the screen list: %s\n",
            failure ? failure.localizedDescription.UTF8String : "no such display");
    return nil;
  }

  SCDisplay* display = content.displays[opt.display];
  double w = display.width, h = display.height;  // points
  SCStreamConfiguration* config = [SCStreamConfiguration new];
  config.width = SCREEN_W;
  config.height = SCREEN_H;
  config.pixelFormat = kCVPixelFormatType_32BGRA;
  config.colorSpaceName = kCGColorSpaceSRGB;
  config.minimumFrameInterval = kCMTimeZero;  // every refresh of the screen
  config.queueDepth = 4;
  config.showsCursor = YES;
  config.scalesToFit = YES;
  config.backgroundColor = CGColorGetConstantColor(kCGColorBlack);

  double sx = SCREEN_W / w, sy = SCREEN_H / h;
  if (opt.scale == Options::FIT) {
    double s = std::min(sx, sy);
    double tw = std::round(w * s), th = std::round(h * s);
    config.destinationRect = CGRectMake(std::floor((SCREEN_W - tw) / 2),
                                        std::floor((SCREEN_H - th) / 2), tw, th);
  } else if (opt.scale == Options::FILL) {
    double s = std::max(sx, sy);
    double cw = SCREEN_W / s, ch = SCREEN_H / s;
    config.sourceRect = CGRectMake((w - cw) / 2, (h - ch) / 2, cw, ch);
  }
  if (opt.scale != Options::FIT) config.preservesAspectRatio = NO;

  Capture* capture = [Capture new];
  SCContentFilter* filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
  capture.stream = [[SCStream alloc] initWithFilter:filter configuration:config delegate:capture];
  NSError* error = nil;
  dispatch_queue_t queue = dispatch_queue_create(
      "capture", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
  [capture.stream addStreamOutput:capture type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&error];
  if (!error) {
    __block NSError* startError = nil;
    [capture.stream startCaptureWithCompletionHandler:^(NSError* e) {
      startError = e;
      dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    error = startError;
  }
  if (error) {
    fprintf(stderr, "Can't capture the screen: %s\n", error.localizedDescription.UTF8String);
    return nil;
  }
  printf("Capturing display %d (%.0fx%.0f)\n", opt.display, w, h);
  return capture;
}

// A digit made of seven bars, white on black
static void drawDigit(std::vector<uint8_t>& px, int digit)
{
  static const uint8_t BARS[10] = {0x77, 0x24, 0x5D, 0x6D, 0x2E, 0x6B, 0x7B, 0x25, 0x7F, 0x6F};
  auto box = [&](int x, int y, int w, int h, uint32_t color) {
    for (int j = y; j < y + h; j++)
      for (int i = x; i < x + w; i++) ((uint32_t*)&px[j * app::PITCH])[i] = color;
  };
  const uint8_t bars = BARS[digit % 10];
  box(16, 16, 96, 160, 0);
  if (bars & 1) box(36, 28, 56, 12, 0xFFFFFF);
  if (bars & 2) box(28, 36, 12, 56, 0xFFFFFF);
  if (bars & 4) box(88, 36, 12, 56, 0xFFFFFF);
  if (bars & 8) box(36, 90, 56, 12, 0xFFFFFF);
  if (bars & 16) box(28, 98, 12, 56, 0xFFFFFF);
  if (bars & 32) box(88, 98, 12, 56, 0xFFFFFF);
  if (bars & 64) box(36, 152, 56, 12, 0xFFFFFF);
}

// Moving picture that needs no permission: gradients, text-like detail and a
// ball. Stands still for the last two seconds, to see it get sharp.
static void testPattern(const Options& opt)
{
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
  std::vector<uint8_t> px(app::PICTURE_BYTES);
  auto start = Clock::now();
  auto next = start;
  for (int n = 0; !quit; n++) {
    double t = secondsSince(start);
    bool still = opt.seconds > 0 && t > opt.seconds - 2;
    static int f = 0;
    if (!still) f = n;
    if (opt.label) f = n;
    if (opt.scene == Options::NOTHING_MOVES) f = 0;
    int bx = 400 + (int)(300 * sin(f * .05)), by = 240 + (int)(150 * cos(f * .037));
    if (opt.scene != Options::ALL_MOVES) f = 0;
    for (int y = 0; y < (int)SCREEN_H; y++) {
      uint32_t* row = (uint32_t*)&px[y * app::PITCH];
      for (int x = 0; x < (int)SCREEN_W; x++) {
        uint32_t r = (x + f * 2) * 255 / 1100 & 255, g = y * 255 / 480, b = (x / 4 + y / 4 + f) & 255;
        if (y > 380 && x < 500 && ((x * 7 + f * 14) / 23 + y / 3) % 3 == 0) r = g = b = 235;
        int d = (x - bx) * (x - bx) + (y - by) * (y - by);
        if (d < 3600) r = 255, g = 80 + d / 30, b = 40;
        row[x] = r << 16 | g << 8 | b;
      }
    }
    if (opt.label) drawDigit(px, opt.label);
    // As regular as a real screen
    next += std::chrono::nanoseconds(16666667);
    if (Clock::now() > next) next = Clock::now();
    std::this_thread::sleep_until(next);
    mailbox.put(px.data(), app::PITCH, std::chrono::duration<double>(next.time_since_epoch()).count());
  }
}

// ---------------------------------------------------------------------------
// The radio's USB serial port
// ---------------------------------------------------------------------------

// In PC Screen mode the radio is a joystick too, and goes by that name. In plain
// joystick mode it has no serial port.
static std::string findRadio()
{
  std::string found;
  io_iterator_t it = 0;
  CFMutableDictionaryRef match = IOServiceMatching(kIOSerialBSDServiceValue);
  if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &it) != KERN_SUCCESS) return found;
  while (io_object_t service = IOIteratorNext(it)) {
    NSString* name = CFBridgingRelease(IORegistryEntrySearchCFProperty(
        service, kIOServicePlane, CFSTR("USB Product Name"), kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents));
    NSString* path = CFBridgingRelease(IORegistryEntryCreateCFProperty(
        service, CFSTR(kIOCalloutDeviceKey), kCFAllocatorDefault, 0));
    if ([name isKindOfClass:NSString.class] && ([name hasSuffix:@"SMK3 Joystick"] || [name hasSuffix:@"PC Screen"]) && path)
      found = path.UTF8String;
    IOObjectRelease(service);
  }
  IOObjectRelease(it);
  return found;
}

static int openPort(const std::string& path)
{
  int fd = open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (fd < 0) return -1;
  ioctl(fd, TIOCEXCL);
  termios t;
  if (tcgetattr(fd, &t) == 0) {
    cfmakeraw(&t);
    t.c_cflag |= CLOCAL | CREAD;
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    tcsetattr(fd, TCSANOW, &t);
  }
  tcflush(fd, TCIOFLUSH);
  return fd;
}

// Gives up when the radio takes nothing for two seconds
static bool sendAll(int fd, const std::vector<uint8_t>& bytes)
{
  size_t at = 0;
  while (at < bytes.size() && !quit) {
    ssize_t n = write(fd, &bytes[at], bytes.size() - at);
    if (n > 0) {
      at += n;
    } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
      return false;
    } else {
      pollfd p{fd, POLLOUT, 0};
      if (poll(&p, 1, 2000) == 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL))) return false;
    }
  }
  return !quit;
}

// ---------------------------------------------------------------------------
// One connection
// ---------------------------------------------------------------------------

struct Link {
  int fd = -1;
  std::atomic<bool> lost{false};
  // guarded by mailbox.lock
  uint16_t answered = 0;
  bool hello = false, hidden = false, needFull = false;
  uint32_t shown = 0, bad = 0, retried = 0;
  uint64_t decodeUs = 0, waitUs = 0, maxDecodeUs = 0, copyUs = 0, jpegUs = 0, convertUs = 0, writeUs = 0, dataUs = 0;
  uint8_t lastError = 0, writePath = 0;
  uint32_t underruns = 0;
  bool racing = false;  // the radio draws in front of the beam
  app::Pacer pacer;     // when it does not
  app::BeamPacer beamPacer;

  // Keeping the LCD in step with this computer's screen
  bool sync = true;       // wanted
  bool canClock = false;  // and possible
  uint32_t clockSent = 0, notClocked = 0;
  double clockAt = 0;

  // The new speed for the LCD, or 0 to leave it
  uint32_t nextClock(double now)
  {
    if (!canClock) return 0;
    uint32_t hz = app::Genlock::NOMINAL;
    if (clockSent) {
      if (now - clockAt < .1 || !beamPacer.running()) return 0;
      hz = mailbox.genlock.clock(beamPacer.top(), beamPacer.work());
      if (std::abs((double)hz - clockSent) < 400) return 0;
    }
    clockSent = hz;
    clockAt = now;
    beamPacer.setClock(hz);
    return hz;
  }

  // Delays of the frames with new content
  struct Trip {
    uint16_t seq;
    bool fresh;
    double onScreen, delivered, sent;
    uint32_t top;  // first line that changed
  };
  std::deque<Trip> trips;
  std::vector<double> delays;
  double captureTime = 0, appTime = 0, radioTime = 0;

  double startTime(double now) const { return racing ? beamPacer.startTime(now) : pacer.startTime(now); }
  double margin() const { return racing ? beamPacer.margin() : pacer.margin(); }
  uint32_t missed() const { return racing ? beamPacer.missed : pacer.missed; }

  // `topShown` is when the LCD started with the top line
  void arrived(uint16_t seq, double topShown)
  {
    while (!trips.empty() && (int16_t)(trips.front().seq - seq) < 0) trips.pop_front();
    if (trips.empty() || trips.front().seq != seq) return;
    const Trip t = trips.front();
    trips.pop_front();
    if (!t.fresh) return;
    const double now = topShown + t.top * (lineNs / 1e9);
    delays.push_back(now - t.onScreen);
    captureTime += t.delivered - t.onScreen;
    appTime += t.sent - t.delivered;
    radioTime += now - t.sent;
  }

  void readAnswers()
  {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint8_t buf[512];
    size_t have = 0;
    while (!lost && !quit) {
      pollfd p{fd, POLLIN, 0};
      if (poll(&p, 1, 100) == 0) continue;
      ssize_t n = read(fd, buf + have, sizeof(buf) - have);
      if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
      if (n <= 0) break;
      have += n;
      size_t at = 0;
      while (have - at >= OLD_STATUS_SIZE) {
        Status s = {};
        memcpy(&s, buf + at, OLD_STATUS_SIZE);
        if (s.magic != STATUS_MAGIC) {
          at++;
          continue;
        }
        const size_t size = s.features & FEATURE_BEAM ? sizeof(Status) : OLD_STATUS_SIZE;
        if (have - at < size) break;
        memcpy(&s, buf + at, size);
        at += size;
        handle(s);
      }
      memmove(buf, buf + at, have - at);
      have -= at;
    }
    lost = true;
    mailbox.changed.notify_all();
  }

  void handle(const Status& s)
  {
    {
      const double now = nowSeconds();
      std::lock_guard<std::mutex> g(mailbox.lock);
      answered = s.seq;
      if (s.code == STATUS_SHOWN && s.decodeUs && racing) {
        arrived(s.seq, beamPacer.drawn(now, s));
      } else if (s.code == STATUS_SHOWN && s.decodeUs) {
        pacer.shown(s.seq, now, s.decodeUs / 1e6, s.dataUs / 1e6);
        arrived(s.seq, now);
      } else {
        pacer.dropped(s.seq);
        beamPacer.dropped(s.seq);
      }
      underruns += s.underruns;
      switch (s.code) {
        case STATUS_HELLO:
          hello = true;
          pacer.decodesWhileReceiving = s.features & FEATURE_STREAMING;
          racing = (s.features & FEATURE_BEAM) && writePath == WRITE_BEAM;
          hidden = false;
          needFull = true;
          // It has gone back to its normal speed
          canClock = sync && racing && (s.features & FEATURE_CLOCK);
          clockSent = notClocked = 0;
          beamPacer.reset();
          beamPacer.setClock(0);
          break;
        case STATUS_HIDDEN:
          hidden = true;
          break;
        case STATUS_BAD_FRAME:
          bad++;
          lastError = s.error;
          needFull = true;
          break;
        case STATUS_NEED_FULL:
          needFull = true;
          break;
        case STATUS_SHOWN:
          if (!s.decodeUs) break;  // answer to a frame without changes
          shown++;
          notClocked = clockSent && !s.clocked ? notClocked + 1 : 0;
          if (notClocked > 30) {  // it could not do it
            canClock = false;
            clockSent = notClocked = 0;
            beamPacer.setClock(0);
          }
          retried += s.error != 0;
          dataUs += s.dataUs;
          decodeUs += s.decodeUs;
          waitUs += s.waitUs;
          copyUs += s.copyUs;
          jpegUs += s.jpegUs;
          convertUs += s.convertUs;
          writeUs += s.writeUs;
          maxDecodeUs = std::max<uint64_t>(maxDecodeUs, s.decodeUs);
          break;
      }
    }
    mailbox.changed.notify_all();
  }
};

static bool sayHello(Link& link, uint16_t& seq)
{
  for (int attempt = 0; attempt < 3 && !quit && !link.lost; attempt++) {
    // The radio may still wait for the rest of a frame of an earlier run
    if (attempt && !sendAll(link.fd, std::vector<uint8_t>(MAX_FRAME, 0))) return false;
    if (!sendAll(link.fd, app::Encoder::control(++seq, FRAME_HELLO, link.writePath))) return false;
    std::unique_lock<std::mutex> g(mailbox.lock);
    if (mailbox.changed.wait_for(g, milliseconds(700), [&] { return link.hello || link.lost || quit; }) &&
        link.hello)
      return true;
  }
  return false;
}

// Frames with an empty rectangle: the radio takes them in and refuses them at
// once, so only the link limits the speed.
static void measureLink(Link& link, uint16_t& seq)
{
  for (uint32_t size : {18u * 1024, 60u * 1024}) {
    std::vector<uint8_t> frame(size, 0x55);
    auto start = Clock::now();
    uint32_t count = 0;
    double worst = 0;
    while (secondsSince(start) < 3 && !quit && !link.lost) {
      Header h{FRAME_MAGIC, size - (uint32_t)sizeof(Header), ++seq, FRAME_IMAGE, 1, 0};
      h.check = headerCheck(h);
      pcscreen::Rect none{0, 0, 0, 0, 4};  // no area
      memcpy(&frame[0], &h, sizeof(h));
      memcpy(&frame[sizeof(h)], &none, sizeof(none));
      auto t = Clock::now();
      if (!sendAll(link.fd, frame)) break;
      std::unique_lock<std::mutex> g(mailbox.lock);
      mailbox.changed.wait_for(g, milliseconds(1000), [&] { return (uint16_t)(seq - link.answered) < 3 || quit || link.lost; });
      worst = std::max(worst, secondsSince(t));
      count++;
    }
    double s = secondsSince(start);
    printf("link: %u frames of %u KB, %.0f KB/s, slowest %.1f ms\n", count, size / 1024, count * (size / 1024.) / s, worst * 1000);
  }
  quit = true;
}

// Wakes this thread up on time, like audio threads
static void makeRealTime()
{
  mach_timebase_info_data_t base;
  mach_timebase_info(&base);
  auto ticks = [&](double ms) { return (uint32_t)(ms * 1e6 * base.denom / base.numer); };
  thread_time_constraint_policy_data_t policy = {ticks(17), ticks(4), ticks(12), 1};
  thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                    (thread_policy_t)&policy, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

static void runLink(int fd, const Options& opt, Clock::time_point started)
{
  makeRealTime();
  Link link;
  link.fd = fd;
  link.writePath = opt.writePath;
  link.sync = opt.sync && opt.pacing;
  link.beamPacer.extra = opt.extraMs / 1000;
  if (!opt.trace.empty()) link.pacer.trace = link.beamPacer.trace = fopen(opt.trace.c_str(), "w");
  std::thread reader([&] { link.readAnswers(); });
  uint16_t seq = 0;

  if (!sayHello(link, seq)) {
    if (!quit) fprintf(stderr, "The radio does not answer. Is \"PC Screen\" selected on it?\n");
  } else {
    if (opt.linkTest) measureLink(link, seq);
    printf("Connected. RTN on the radio hides the picture; Ctrl-C here stops.\n");
    app::Encoder encoder;
    encoder.budget = opt.budgetKb * 1024;
    encoder.minQuality = opt.minQuality;
    encoder.inPlace = link.racing;
    printf(link.racing ? "Drawing line by line, in front of the LCD's beam.\n" : "Drawing on a hidden page.\n");
    std::vector<uint8_t> picture(app::PICTURE_BYTES);
    app::EncodedFrame frame;
    uint64_t seen = 0, bytes = 0, frames = 0, qualitySum = 0, qualityCount = 0;
    double encodeTime = 0;
    bool pending = false;  // something may be left to send
    // Frames that only sharpen would be in the way of the next movement
    const auto QUIET = milliseconds(60);
    auto lastChange = Clock::now() - QUIET;
    bool wasHidden = false;
    auto lastSent = Clock::now(), lastAnswer = lastSent, lastReport = lastSent;
    uint16_t lastAnswered = seq;
    Link::Trip trip = {};
    auto adjustClock = [&](bool onlyFirst) {
      uint32_t hz = 0;
      {
        std::lock_guard<std::mutex> g(mailbox.lock);
        if (!onlyFirst || !link.clockSent) hz = link.nextClock(nowSeconds());
      }
      return !hz || sendAll(fd, app::Encoder::clock(seq, hz));
    };

    while (!quit && !link.lost) {
      bool hidden;
      {
        std::unique_lock<std::mutex> g(mailbox.lock);
        auto ready = [&] {
          if (quit || link.lost) return true;
          if ((uint16_t)(seq - link.answered) >= opt.inFlight) return false;
          return mailbox.number != seen || (pending && Clock::now() - lastChange >= QUIET) || (link.needFull && !link.hidden);
        };
        const auto giveUp = Clock::now() + milliseconds(100);
        while (Clock::now() < giveUp) {
          if (!ready()) {
            const bool quietSoon = pending && lastChange + QUIET > Clock::now();
            mailbox.changed.wait_until(g, quietSoon ? std::min(giveUp, lastChange + QUIET) : giveUp);
            continue;
          }
          const double now = nowSeconds();
          const double start = opt.pacing && !quit && !link.lost ? link.startTime(now) : now;
          if (start <= now) break;
          mailbox.changed.wait_until(g, std::min(giveUp, Clock::now() + std::chrono::microseconds((int64_t)((start - now) * 1e6) + 1)));
        }
        if (link.answered != lastAnswered) lastAnswer = Clock::now();
        lastAnswered = link.answered;
        if (seq == link.answered) lastAnswer = Clock::now();
        if (secondsSince(lastAnswer) > 1.5) {  // answers got lost: start over
          link.answered = seq;
          link.needFull = true;
          link.pacer.reset();
          link.beamPacer.reset();
        }
        hidden = link.hidden;
        bool room = (uint16_t)(seq - link.answered) < opt.inFlight;
        if (!room) pending = pending || mailbox.number != seen;
        if (room && !hidden && mailbox.number) {
          if (mailbox.number != seen) {
            picture = mailbox.picture;
            trip.onScreen = mailbox.onScreen;
            trip.delivered = mailbox.delivered;
            seen = mailbox.number;
            pending = true;
          }
          if (link.needFull) {
            link.needFull = false;
            encoder.reset();
            pending = true;
          }
        } else if (!room || hidden) {
          if (hidden) pending = false;
        }
        if (!room) hidden = true;  // only skips sending in this round
      }

      if (link.hidden != wasHidden) {
        wasHidden = link.hidden;
        printf(wasHidden ? "\nHidden on the radio. Press Enter here to show it again.\n" : "\nShown again.\n");
      }
      if (wasHidden) {
        pollfd p{STDIN_FILENO, POLLIN, 0};
        char line[256];
        if (poll(&p, 1, 0) > 0 && read(STDIN_FILENO, line, sizeof(line)) > 0)
          if (!sendAll(fd, app::Encoder::control(++seq, FRAME_HELLO, link.writePath))) break;
      }

      if (!adjustClock(true)) break;
      if (!hidden && pending && seen) {
        auto t = Clock::now();
        bool any = encoder.encode(picture.data(), seq + 1, frame);
        encodeTime += secondsSince(t);
        pending = any;
        if (any) {
          seq++;
          std::lock_guard<std::mutex> g(mailbox.lock);
          trip.seq = seq;
          trip.fresh = frame.changed > 0;
          trip.top = frame.top;
          trip.sent = nowSeconds();
          link.trips.push_back(trip);
          if (trip.fresh) lastChange = Clock::now();
          if (link.racing) {
            link.beamPacer.encoded(secondsSince(t));
            link.beamPacer.sent(seq, trip.sent, frame);
          } else {
            link.pacer.encoded(secondsSince(t));
            link.pacer.sent(seq, trip.sent, frame.bytes.size(), frame.blocks, frame.copied);
          }
        }
        if (any) {
          if (!sendAll(fd, frame.bytes) || !adjustClock(false)) break;
          lastSent = Clock::now();
          bytes += frame.bytes.size();
          frames++;
          if (frame.quality) qualitySum += frame.quality, qualityCount++;
        }
      } else if (secondsSince(lastSent) > 0.5) {  // tell the radio we are alive
        if (!sendAll(fd, app::Encoder::control(++seq, FRAME_IMAGE))) break;
        lastSent = Clock::now();
      }

      double dt = secondsSince(lastReport);
      if (dt >= 1) {
        std::lock_guard<std::mutex> g(mailbox.lock);
        auto ms = [&](uint64_t us) { return link.shown ? us / 1000. / link.shown : 0; };
        std::sort(link.delays.begin(), link.delays.end());
        const size_t n = link.delays.size();
        const double total = link.captureTime + link.appTime + link.radioTime;
        auto average = [&](double sum) { return n ? sum / n : 0; };
        printf("%5.1f fps  %5.1f KB/frame  %4.0f KB/s  quality %2.0f  encode %.1f ms  "
               "radio: decode %.1f ms, max %.1f (copy %.1f, jpeg %.1f, convert %.1f, write %.1f, data %.1f), wait %.1f ms, bad %u (error %u), retried %u  "
               "delay: %.0f ms, 95%% below %.0f (capture %.1f, app %.1f, radio %.1f), margin %.1f, missed %u, torn %u, underruns %u, LCD %.2f Hz, off by %.1f ms\n",
               link.shown / dt, frames ? bytes / 1024. / frames : 0, bytes / 1024. / dt,
               qualityCount ? (double)qualitySum / qualityCount : 0, frames ? encodeTime * 1000 / frames : 0,
               link.shown ? link.decodeUs / 1000. / link.shown : 0, link.maxDecodeUs / 1000.,
               ms(link.copyUs), ms(link.jpegUs), ms(link.convertUs), ms(link.writeUs), ms(link.dataUs),
               link.shown ? link.waitUs / 1000. / link.shown : 0, link.bad, link.lastError, link.retried,
               average(total) * 1000, n ? link.delays[n * 95 / 100] * 1000 : 0, average(link.captureTime) * 1000,
               average(link.appTime) * 1000, average(link.radioTime) * 1000, link.margin() * 1000, link.missed(), link.beamPacer.torn, link.underruns,
               (link.clockSent ? link.clockSent : CLOCK_NORMAL) / (double)(SCAN_LINES * CLOCKS_PER_LINE), link.clockSent ? mailbox.genlock.error() * 1000 : 0.);
        link.delays.clear();
        link.captureTime = link.appTime = link.radioTime = 0;
        fflush(stdout);
        link.shown = 0;
        link.decodeUs = link.waitUs = link.maxDecodeUs = 0;
        link.copyUs = link.jpegUs = link.convertUs = link.writeUs = link.dataUs = 0;
        bytes = frames = qualitySum = qualityCount = 0;
        encodeTime = 0;
        lastReport = Clock::now();
      }
      if (opt.seconds > 0 && secondsSince(started) > opt.seconds) quit = true;
    }

    if (!opt.dump.empty()) {
      if (FILE* f = fopen(opt.dump.c_str(), "wb")) {
        fwrite(encoder.lastPicture().data(), 1, app::PICTURE_BYTES, f);
        fclose(f);
      }
    }
  }
  link.lost = true;
  reader.join();
  if (link.pacer.trace) fclose(link.pacer.trace);
}

static int usage()
{
  printf("pcscreen: shows this Mac's screen on a TX16S MK3 (USB mode \"PC Screen\")\n\n"
         "  --fit | --fill | --stretch   whole screen with black bars (default), cropped, or distorted\n"
         "  --display N                  which display, 0 is the first\n"
         "  --budget KB                  size aimed for per frame (default 14): less is faster but uglier\n"
         "  --min-quality Q              JPEG quality never goes below this (default 8)\n"
         "  --in-flight N                frames on their way at once, 1 to 3 (default 3)\n"
         "  --no-pacing                  send as fast as possible: more delay, only to compare\n"
         "  --classic                    draw each picture on a hidden page and show it when complete:\n"
         "                               more delay, but never torn. Always so before firmware version 7\n"
         "  --no-sync                    leave the radio's LCD at 57.4 Hz, instead of in step with this screen\n"
         "  --extra-ms MS                draw further in front of the beam: more delay, only to compare\n"
         "  --write-path N               how the radio stores pixels: 0 MDMA (--classic), 1 DMA2D, 2 direct,\n"
         "                               3 in front of the LCD's beam (default)\n"
         "  --test                       moving test picture instead of the screen\n"
         "  --test-label N               with a digit, to compare settings by eye\n"
         "  --test-scene N               0: all of it moves, 1: only the ball, 2: nothing\n"
         "  --link-test                  only measure the USB speed\n"
         "  --seconds N                  stop after N seconds\n"
         "  --port PATH                  serial port, instead of finding the radio\n"
         "  --dump FILE                  save the last picture sent (raw BGRX)\n"
         "  --trace FILE                 write down the timing of every frame\n");
  return 2;
}

int main(int argc, char** argv)
{
  Options opt;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
    if (a == "--fit") opt.scale = Options::FIT;
    else if (a == "--fill") opt.scale = Options::FILL;
    else if (a == "--stretch") opt.scale = Options::STRETCH;
    else if (a == "--test") opt.test = true;
    else if (a == "--no-pacing") opt.pacing = false;
    else if (a == "--no-sync") opt.sync = false;
    else if (a == "--classic") opt.writePath = WRITE_MDMA;
    else if (a == "--link-test") opt.linkTest = opt.test = true;
    else if (!v) return usage();
    else if (a == "--test-label") opt.label = atoi(v), i++;
    else if (a == "--test-scene") opt.scene = (decltype(opt.scene))std::clamp(atoi(v), 0, 2), i++;
    else if (a == "--extra-ms") opt.extraMs = std::clamp(atof(v), 0., 8.), i++;
    else if (a == "--display") opt.display = std::max(0, atoi(v)), i++;
    else if (a == "--budget") opt.budgetKb = std::clamp(atoi(v), 4, 60), i++;
    else if (a == "--min-quality") opt.minQuality = std::clamp(atoi(v), 1, app::BEST_QUALITY), i++;
    else if (a == "--write-path") opt.writePath = std::clamp(atoi(v), 0, WRITE_PATHS - 1), i++;
    else if (a == "--in-flight") opt.inFlight = std::clamp(atoi(v), 1, 3), i++;
    else if (a == "--seconds") opt.seconds = atof(v), i++;
    else if (a == "--port") opt.port = v, i++;
    else if (a == "--dump") opt.dump = v, i++;
    else if (a == "--trace") opt.trace = v, i++;
    else return usage();
  }

  struct sigaction sa = {};
  sa.sa_handler = [](int) { quit = true; };
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);

  @autoreleasepool {
    Capture* capture = nil;
    std::thread pattern;
    if (opt.test) {
      pattern = std::thread([&] { testPattern(opt); });
    } else {
      capture = startCapture(opt);
      if (!capture) return 1;
    }

    auto started = Clock::now();
    bool told = false;
    while (!quit) {
      std::string path = opt.port.empty() ? findRadio() : opt.port;
      int fd = path.empty() ? -1 : openPort(path);
      if (fd < 0) {
        if (!told) printf("Waiting for the radio: connect it and choose \"PC Screen\" on it.\n");
        fflush(stdout);
        told = true;
        std::this_thread::sleep_for(milliseconds(300));
        if (opt.seconds > 0 && secondsSince(started) > opt.seconds) quit = true;
        continue;
      }
      runLink(fd, opt, started);
      close(fd);
      told = false;
      if (!quit) {
        printf("Disconnected.\n");
        std::this_thread::sleep_for(milliseconds(500));
      }
    }

    if (pattern.joinable()) pattern.join();
    if (capture) {
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      [capture.stream stopCaptureWithCompletionHandler:^(NSError*) { dispatch_semaphore_signal(done); }];
      dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    }
  }
  return 0;
}
