# EdgeX

EdgeX shows the screen of your Mac on the display of a RadioMaster TX16S MK3 radio.
The connection is one USB cable. At the same time, the radio is a USB joystick for a
flight simulator.

| Item | Value |
|---|---|
| Frame rate | 60 fps |
| Delay | 3 ms with a full screen of text in motion ([test results](#test-results)) |
| Picture | 800 x 480 pixels, the full display |
| Joystick | 500 stick reports each second, at the same time |
| Radio | RadioMaster TX16S MK3 only |
| Firmware | EdgeTX 2.12.5 with one more USB mode |

![The test picture on the display of the radio](docs/images/test-picture.png)

*The test picture, as the radio decodes it. A computer simulation made this image. It is
not a photograph.*

> [!WARNING]
> DO NOT FLY AN AIRCRAFT WITH THIS FIRMWARE BEFORE YOU DO A FULL CHECK OF THE RADIO.
> REMOVE THE PROPELLERS BEFORE YOU DO THE CHECK. We used this firmware on one radio only.
> We did not do a flight test. An aircraft that you cannot control can cause injury.

> [!CAUTION]
> INSTALL THIS FIRMWARE ONLY ON A TX16S MK3. It can cause a failure of other radios. You
> install this firmware at your own risk.

## Known problems

- When the full screen moves, you can see faults in the picture. We do not know the cause
  at this time. If you see these faults, start the app with `--classic`. You then see
  fewer faults, but the delay is longer.
- Small text is not sharp while it moves. It becomes sharp when the movement stops.
- We did not do a full test of the usual functions of the radio with this firmware.
- There is no app for Windows or Linux.

## Necessary items

- A RadioMaster TX16S MK3 with EdgeTX 2.12.5
- A USB cable that can transmit data
- A Mac with Apple silicon and macOS 14 or later (we used macOS 27.2)
- [Homebrew](https://brew.sh) and the command line tools of Xcode
- Docker, but only if you compile the firmware

## Install the firmware

Before you start, make a copy of all the files on the SD card of the radio. The
installation does not change your models or your settings.

1. Download `tx16smk3-pcscreen.uf2` and `SHA256.txt` from the
   [Releases](https://github.com/xatuke/edgex/releases) page.
2. Put the two files in the same folder.
3. Download this repository:

   ```sh
   git clone https://github.com/xatuke/edgex.git
   cd edgex
   ```

4. Disconnect the USB cable from the radio.
5. Set the radio to off.
6. Hold the two horizontal trims toward the center of the radio.
7. Set the radio to on.
8. When the display shows the bootloader, release the trims.
9. Connect the radio to the Mac with the USB cable.
10. Type this command, with the correct path of the file:

    ```sh
    firmware/install.sh ~/Downloads/tx16smk3-pcscreen.uf2
    ```

11. Wait for the message `INSTALLED - safe to unplug`.
12. Disconnect the USB cable.
13. Set the radio to off, and then to on.

The script does these checks:

- The radio is a TX16S MK3.
- The file has no damage.
- The radio has all the blocks of the new firmware.
- The bootloader did not change.

> [!CAUTION]
> DO NOT DISCONNECT THE USB CABLE BEFORE YOU SEE THE MESSAGE. If the script shows an
> error, keep the cable connected and do step 10 again.

## Compile the app

1. Install the JPEG library:

   ```sh
   brew install jpeg-turbo
   ```

2. Compile the app:

   ```sh
   app/build.sh
   ```

## Show the Mac on the radio

1. Set the radio to on.
2. Select a model that has no aircraft. We recommend a special model for the simulator.
3. Connect the radio to the Mac with the USB cable.
4. On the radio, select **PC Screen + Joystick**.
5. On the Mac, start the app:

   ```sh
   app/pcscreen
   ```

6. If macOS asks for permission to record the screen, give the permission to your
   terminal. Then start the app again.

The app shows its data one time each second:

```text
Capturing display 0 (1800x1169)
Connected. RTN on the radio hides the picture; Ctrl-C here stops.
Drawing line by line, in front of the LCD's beam.
 60.0 fps   12.6 KB/frame   756 KB/s  quality  8 ... delay: 3 ms, 95% below 3 ... LCD 60.01 Hz
```

To stop the app, push Ctrl-C. To hide the picture on the radio, push the RTN button.

### Use the radio as a joystick

1. Start your simulator.
2. Select **TX16SMK3 Joystick** as the controller.
3. Calibrate the sticks if the simulator tells you to do this.

### Options of the app

| Option | Function |
|---|---|
| `--classic` | Prepares each picture on a hidden page. The delay is longer. |
| `--no-sync` | Keeps the display of the radio at its usual 57.4 Hz. |
| `--fill` | Fills the display and removes the edges of the picture. |
| `--stretch` | Fills the display and changes the shape of the picture. |
| `--display N` | Shows a different screen of the Mac. The first screen is 0. |
| `--budget KB` | Sets the size of each picture. The default is 14 KB. |
| `--test` | Shows the test picture. |
| `--trace FILE` | Records the time data of each picture. |

`app/pcscreen --help` shows all the options.

## Test results

We did these tests with a TX16S MK3 and a MacBook Pro with Apple silicon. The joystick
operated during the tests.

For the screen of the Mac, the delay starts when the Mac shows a picture. For the test
picture, it starts at the time that the app gives to the picture. The delay stops when the
display of the radio starts to show the first line that changed. The display then uses
16.7 ms to show all its lines. The app and the radio calculate these times. We did not
measure the delay with a camera.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/delay-parts-dark.svg">
  <img alt="Delay of three methods, divided into the test picture, the Mac app, and the radio. In step: 11 ms. No-sync: 17 ms. Classic: 33 ms." src="docs/images/delay-parts-light.svg">
</picture>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/delay-spread-dark.svg">
  <img alt="Mean delay and the delay that 95 percent of the pictures stay below. In step: 11 and 11 ms. No-sync: 17 and 25 ms. Classic: 33 and 42 ms." src="docs/images/delay-spread-light.svg">
</picture>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/frame-rate-dark.svg">
  <img alt="Frame rate in each of 46 seconds. 48 fps in the first second, then 59.1 fps on average." src="docs/images/frame-rate-light.svg">
</picture>

### Test picture

All 384,000 pixels of the test picture change 60 times each second. Each value is the mean
of eight tests. Each test uses the data of one second.

| Method | Option | Frame rate | Mean delay | 95% of the pictures |
|---|---|---|---|---|
| Line by line, in step | default | 59.9 fps | 11 ms | 11 ms or less |
| Line by line, 57.4 Hz | `--no-sync` | 56.9 fps | 17 ms | 25 ms or less |
| Hidden page | `--classic` | 56.6 fps | 33 ms | 42 ms or less |

### Screen of the Mac

macOS gives a picture to the app approximately 3 ms before the Mac shows it. Thus, the
delay is less than with the test picture.

| Movement | Method | Frame rate | Mean delay | 95% of the pictures |
|---|---|---|---|---|
| Full screen of text | default | 60.0 fps | 3 ms | 3 ms or less |
| Full screen of text | `--no-sync` | 57.4 fps | 6 to 8 ms | 12 ms or less |
| 40% of the screen | default | 59 to 60 fps | 5 to 6 ms | 7 ms or less |

These values do not include the first two seconds.

### USB

| Item | Value |
|---|---|
| Speed of the USB connection of the radio | 12 Mbit/s |
| Maximum data rate that we measured, with the joystick | approximately 930 KB/s |
| Data rate of a picture without compression, at 60 fps | approximately 45,000 KB/s |
| Joystick reports | 500 each second |
| Longest time between two reports | 3.1 ms |

The files in [`docs/data`](docs/data) contain the data of the graphs. This command makes
the graphs again:

```sh
python3 docs/charts.py
```

## How it operates

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/diagram-dark.svg">
  <img alt="On the Mac: screen, find the changes, JPEG compression, wait for the correct time. USB sends the picture to the radio: JPEG decoder, color converter, display memory, display. The radio sends the position of the display back to the Mac. The sticks of the radio send USB joystick data to the simulator." src="docs/images/diagram-light.svg">
</picture>

**Compression.** The app finds the parts of the screen that changed. It sends only these
parts, as JPEG data. Parts that move have a lower quality. When the movement stops, the app
sends these parts again with a high quality.

![The same part of the test picture during the movement and after the movement](docs/images/moving-and-still.png)

*The same part of the test picture, four times larger. Left: during the movement. Right:
after the movement stops.*

**Line by line.** The display shows its lines from top to bottom, and then starts again.
The radio writes each group of 16 lines immediately before the display gets to them. Thus,
the top of a picture is visible before the Mac sends the bottom.

**In step.** The Mac shows 60 pictures each second, but the display of the radio usually
shows 57.4. In PC Screen mode, the app adjusts the clock of the display. The two screens
then have the same speed, and each picture is ready at the correct time. The clock goes
back to its usual speed when you stop PC Screen mode.

**Joystick.** The radio shows the Mac two USB devices in one: a serial port for the
pictures, and the usual EdgeTX joystick.

### Files

| Folder | Contents |
|---|---|
| [`app`](app) | The Mac app |
| [`firmware/tx16smk3`](firmware/tx16smk3) | The new files of the firmware |
| [`firmware/edgetx-2.12.5.patch`](firmware/edgetx-2.12.5.patch) | The changes to files of EdgeTX |
| [`firmware`](firmware) | The scripts that compile and install the firmware |
| [`tests`](tests) | The tests |
| [`docs`](docs) | The images and the data of this document |

## Compile the firmware

1. Start Docker.
2. Download EdgeTX 2.12.5 and add the changes. This uses approximately 460 MB:

   ```sh
   firmware/setup.sh
   ```

3. Compile the firmware:

   ```sh
   firmware/build.sh
   ```

4. Install `firmware/build/tx16smk3-pcscreen.uf2`. Refer to
   [Install the firmware](#install-the-firmware).

The firmware contains the date and the time of the compilation. Thus, your file and the file
on the Releases page have different SHA-256 values.

> [!CAUTION]
> DO NOT REMOVE BLOCKS FROM A UF2 FILE. The bootloader uses the block numbers to erase the
> memory. Use `firmware/make_install.py`, which keeps all the blocks.

## Do the tests

These tests do not use a radio. They use a simulated radio.

```sh
app/build.sh
tests/run.sh
```

To do a test with a radio, select **PC Screen + Joystick** and type these commands:

```sh
app/pcscreen --test --seconds 10
tests/build/joystick 10
```

## Go back to the official firmware

1. Download `edgetx-firmware-v2.12.5.zip` from the
   [EdgeTX 2.12.5](https://github.com/EdgeTX/edgetx/releases/tag/v2.12.5) page.
2. Open the ZIP file and find `tx16smk3-0ebe2e9.uf2`.
3. Make a file that keeps the bootloader of the radio:

   ```sh
   python3 firmware/make_install.py ~/Downloads/tx16smk3-0ebe2e9.uf2 official.uf2
   ```

4. Do steps 4 to 13 of [Install the firmware](#install-the-firmware) with `official.uf2`.

We made this file and did a check of its contents. We did not install it.

## Help us

- Tell us about a fault: open an [issue](https://github.com/xatuke/edgex/issues). Write
  the version of macOS and the text that the app shows.
- Photographs and slow-motion videos of the display help us to find faults.
- Send a change: open a pull request. Do the tests first.

## License

EdgeX contains changes to EdgeTX. It has the same license:
[GNU General Public License, version 2](LICENSE).

- [EdgeTX](https://github.com/EdgeTX/edgetx) is the firmware of the radio.
- [libjpeg-turbo](https://libjpeg-turbo.org) makes the JPEG data on the Mac.

EdgeX is not a product of EdgeTX or RadioMaster.

*We wrote this document with the rules of ASD-STE100 Simplified Technical English.*
