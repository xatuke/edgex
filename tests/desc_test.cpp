// Checks the USB description of the PC Screen + Joystick mode the way a computer
// reads it. Build: clang++ -std=c++17 -fsanitize=address,undefined
//   -Ifirmware/tx16smk3 tests/desc_test.cpp -o tests/desc_test
#include "pc_screen_desc.h"

#include <cstdio>
#include <cstdlib>
#include <set>
#include <vector>

#define CHECK(c) do { if (!(c)) { printf("FAILED line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

// ST's serial port description: interfaces 0 and 1, endpoints 82, 01, 81
static const uint8_t serial[] = {
    9, 2, 67, 0, 2, 1, 0, 0xC0, 50,
    9, 4, 0, 0, 1, 2, 2, 1, 0,
    5, 0x24, 0, 0x10, 1,  5, 0x24, 1, 0, 1,  4, 0x24, 2, 2,  5, 0x24, 6, 0, 1,
    7, 5, 0x82, 3, 8, 0, 0x10,
    9, 4, 1, 0, 2, 0x0A, 0, 0, 0,
    7, 5, 0x01, 2, 64, 0, 0,
    7, 5, 0x81, 2, 64, 0, 0};

int main()
{
  static_assert(sizeof(serial) == 67);
  for (uint16_t report = 1; report <= 64; report++) {
    for (uint16_t reportDesc : {50, 74, 160, 300}) {
      std::vector<uint8_t> out(pcscreen::MAX_CONFIG_DESC);
      uint32_t n = pcscreen::compositeConfig(out.data(), serial, sizeof(serial), reportDesc, report, 5);
      CHECK(n == 67 + 8 + 9 + 9 + 7);
      CHECK(out[0] == 9 && out[1] == 2 && (out[2] | out[3] << 8) == (int)n && out[4] == 3);
      std::set<int> interfaces, endpoints;
      int current = -1, left = 0;
      bool association = false, hid = false;
      uint32_t at = 0;
      while (at < n) {
        const uint8_t* d = &out[at];
        CHECK(d[0] >= 2 && at + d[0] <= n);
        if (d[1] == 0x0B) {
          CHECK(interfaces.empty() && d[2] == 0 && d[3] == 2);
          association = true;
        } else if (d[1] == 4) {
          CHECK(left == 0);
          CHECK(interfaces.insert(d[2]).second);
          current = d[2], left = d[4];
          if (current == 2) CHECK(d[5] == 3);
        } else if (d[1] == 0x21) {
          CHECK(current == 2 && d[0] == 9 && (d[7] | d[8] << 8) == reportDesc);
          hid = true;
        } else if (d[1] == 5) {
          CHECK(left-- > 0);
          CHECK(endpoints.insert(d[2]).second);
          if (d[2] == 0x83) CHECK(current == 2 && d[3] == 3 && d[4] == report && d[6] == 1);
        }
        at += d[0];
      }
      CHECK(at == n && left == 0 && association && hid);
      CHECK((interfaces == std::set<int>{0, 1, 2}));
      CHECK((endpoints == std::set<int>{0x01, 0x81, 0x82, 0x83}));
    }
  }
  uint8_t out[pcscreen::MAX_CONFIG_DESC];
  CHECK(pcscreen::compositeConfig(out, serial, sizeof(serial), 74, 0, 5) == 0);
  CHECK(pcscreen::compositeConfig(out, serial, sizeof(serial), 74, 65, 5) == 0);
  CHECK(pcscreen::compositeConfig(out, serial, 200, 74, 19, 5) == 0);
  puts("USB description OK");
}
