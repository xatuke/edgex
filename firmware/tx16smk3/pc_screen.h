/*
 * PC screen streaming: shows a computer's screen, sent over USB, on the LCD.
 * The radio is a USB joystick at the same time.
 *
 * License GPLv2: http://www.gnu.org/licenses/gpl-2.0.html
 */

#pragma once

#include <stdint.h>

// Called by the USB driver around USB_SCREEN_MODE
void pcScreenUsbStart();
void pcScreenUsbStop();

// Called by the mixer task: sends the state of the sticks and switches
void pcScreenSendReport(const uint8_t* report, uint16_t size);

// Called by the UI task on each cycle. While this returns true the PC screen
// owns the LCD and the 2D accelerator, and the UI must not draw.
bool pcScreenOwnsDisplay();

// Called by the UI task with true before it draws regardless of the above (the
// power off screen). Returns once the LCD and the 2D accelerator are free.
void pcScreenHold(bool hold);

// Keys and backlight while the PC screen is shown. RTN goes back to the radio.
void pcScreenHandleKeys();
