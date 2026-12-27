// Shows what the radio's joystick sends: reports per second, the longest gap
// between two reports, and where the sticks are.
// Build: clang++ -std=c++17 -O2 -fobjc-arc tests/joystick.mm -framework IOKit
//   -framework Foundation -o tests/joystick     Run: tests/joystick SECONDS
#import <Foundation/Foundation.h>
#import <IOKit/hid/IOHIDManager.h>
#include <mach/mach_time.h>

#include <algorithm>
#include <map>
#include <vector>

struct Axis { long value = 0, low = LONG_MAX, high = LONG_MIN; };
static std::map<uint32_t, Axis> axes;
static std::vector<double> times;
static long buttonChanges = 0;
static std::vector<uint8_t> last;
static long changed = 0;

static double seconds(uint64_t t)
{
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return (double)t * tb.numer / tb.denom / 1e9;
}

static void onReport(void*, IOReturn, void*, IOHIDReportType, uint32_t, uint8_t* data, CFIndex size, uint64_t when)
{
  times.push_back(seconds(when));
  if (last.size() != (size_t)size || memcmp(last.data(), data, size)) changed++;
  last.assign(data, data + size);
}

static void onValue(void*, IOReturn, void*, IOHIDValueRef v)
{
  IOHIDElementRef e = IOHIDValueGetElement(v);
  if (IOHIDElementGetUsagePage(e) == 9) { buttonChanges++; return; }
  if (IOHIDElementGetUsagePage(e) != 1) return;
  Axis& a = axes[IOHIDElementGetUsage(e)];
  a.value = IOHIDValueGetIntegerValue(v);
  a.low = std::min(a.low, a.value), a.high = std::max(a.high, a.value);
}

int main(int argc, char** argv)
{
  const double duration = argc > 1 ? atof(argv[1]) : 5;
  IOHIDManagerRef m = IOHIDManagerCreate(nullptr, 0);
  IOHIDManagerSetDeviceMatching(m, (__bridge CFDictionaryRef) @{@kIOHIDDeviceUsagePageKey : @1, @kIOHIDDeviceUsageKey : @5});
  IOHIDManagerScheduleWithRunLoop(m, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
  IOReturn r = IOHIDManagerOpen(m, 0);
  if (r) { printf("cannot open the joysticks: %x\n", r); return 1; }
  NSSet* devices = CFBridgingRelease(IOHIDManagerCopyDevices(m));
  IOHIDDeviceRef radio = nullptr;
  for (id d in devices) {
    NSString* name = (__bridge NSString*)IOHIDDeviceGetProperty((__bridge IOHIDDeviceRef)d, CFSTR(kIOHIDProductKey));
    if ([name containsString:@"TX16S"]) radio = (__bridge IOHIDDeviceRef)d;
  }
  if (!radio) { puts("no radio joystick found"); return 1; }
  static uint8_t buffer[256];
  IOHIDDeviceRegisterInputReportWithTimeStampCallback(radio, buffer, sizeof(buffer), onReport, nullptr);
  IOHIDDeviceRegisterInputValueCallback(radio, onValue, nullptr);
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, duration, false);

  printf("%zu reports of %zu bytes in %.1f s", times.size(), last.size(), duration);
  if (times.size() > 1) {
    std::vector<double> gaps;
    for (size_t i = 1; i < times.size(); i++) gaps.push_back((times[i] - times[i - 1]) * 1000);
    std::sort(gaps.begin(), gaps.end());
    printf(": %.0f per second, time between two: %.1f ms usually, %.1f ms at most in 99 of 100, %.1f ms worst",
           (times.size() - 1) / (times.back() - times.front()), gaps[gaps.size() / 2], gaps[gaps.size() * 99 / 100], gaps.back());
  }
  printf("\n%ld reports differed from the one before, %ld button changes\n", changed, buttonChanges);
  for (auto& [usage, a] : axes) printf("axis %x: now %ld, from %ld to %ld\n", usage, a.value, a.low, a.high);
}
