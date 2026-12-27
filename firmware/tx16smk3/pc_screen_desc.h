/*
 * USB description of the PC Screen mode: a serial port (CDC) that carries the
 * picture, and next to it the same joystick (HID) as in USB joystick mode.
 *
 * This file has no hardware dependencies, so that it can be tested on a PC.
 *
 * License GPLv2: http://www.gnu.org/licenses/gpl-2.0.html
 */

#pragma once

#include <stdint.h>
#include <string.h>

namespace pcscreen {

constexpr uint8_t HID_INTERFACE = 2;  // 0 and 1 are the serial port
constexpr uint8_t HID_ENDPOINT = 0x83;
constexpr uint32_t HID_MAX_REPORT = 64;

constexpr uint32_t CONFIG_HEADER = 9;
constexpr uint32_t HID_DESC_SIZE = 9;
constexpr uint32_t MAX_CONFIG_DESC = 128;

inline void hidDescriptor(uint8_t* out, uint16_t reportDescSize)
{
  const uint8_t desc[HID_DESC_SIZE] = {
      9, 0x21, 0x11, 0x01, 0, 1, 0x22,
      (uint8_t)reportDescSize, (uint8_t)(reportDescSize >> 8)};
  memcpy(out, desc, sizeof(desc));
}

// Makes the configuration descriptor out of that of the serial port, which has
// interfaces 0 and 1. Returns its size, or 0 if something does not fit.
inline uint32_t compositeConfig(uint8_t* out, const uint8_t* serial,
                                uint32_t serialSize, uint16_t reportDescSize,
                                uint16_t reportSize, uint8_t hidName)
{
  // Tells the computer that interfaces 0 and 1 belong together
  const uint8_t association[8] = {8, 0x0B, 0, 2, 0x02, 0x02, 0x01, 0};
  const uint8_t interface[9] = {9, 0x04, HID_INTERFACE, 0, 1, 0x03, 0, 0, hidName};
  const uint8_t endpoint[7] = {7, 0x05, HID_ENDPOINT, 0x03,
                               (uint8_t)reportSize, 0, 1};  // every ms
  const uint32_t size = serialSize + sizeof(association) + sizeof(interface) +
                        HID_DESC_SIZE + sizeof(endpoint);
  if (serialSize <= CONFIG_HEADER || size > MAX_CONFIG_DESC || !reportSize ||
      reportSize > HID_MAX_REPORT)
    return 0;

  uint8_t* p = out;
  memcpy(p, serial, CONFIG_HEADER);
  p[2] = size;
  p[3] = size >> 8;
  p[4] = 3;  // interfaces
  p += CONFIG_HEADER;
  memcpy(p, association, sizeof(association));
  p += sizeof(association);
  memcpy(p, serial + CONFIG_HEADER, serialSize - CONFIG_HEADER);
  p += serialSize - CONFIG_HEADER;
  memcpy(p, interface, sizeof(interface));
  p += sizeof(interface);
  hidDescriptor(p, reportDescSize);
  p += HID_DESC_SIZE;
  memcpy(p, endpoint, sizeof(endpoint));
  return size;
}

}  // namespace pcscreen
