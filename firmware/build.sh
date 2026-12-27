#!/bin/bash
# Compiles the firmware in EdgeTX's Docker image and makes the file to install.
# Compiles in parallel, but links alone: the linker can crash under emulation when
# it shares make's job slots. The bootloader is linked first because everything
# else waits for it.
cd "$(dirname "$0")" || exit 1
[ -d edgetx ] || { echo "Run firmware/setup.sh first"; exit 1; }
cp tx16smk3/pc_screen* edgetx/radio/src/targets/tx16smk3/
mkdir -p build
echo "Compiling. This takes a few minutes. Details: firmware/build/log.txt"
docker run --rm --platform linux/amd64 -v "$PWD/edgetx:/src:ro" -v "$PWD/build:/build" -w /build ghcr.io/edgetx/edgetx-dev:2.12 bash -c '
git config --global --add safe.directory "*"
[ -f arm-none-eabi/Makefile ] || { cmake -DPCB=TX16SMK3 -DCMAKE_BUILD_TYPE=Release -Wno-dev /src && cmake --build . --target arm-none-eabi-configure; } || exit 1
B="cmake --build arm-none-eabi"
$B -j6 --target bootloader -- -k; $B --target bootloader || exit 1
$B -j6 --target firmware -- -k
$B --target firmware-size' > build/log.txt 2>&1 || { tail -20 build/log.txt; echo "It did not compile"; exit 1; }
python3 make_install.py build/arm-none-eabi/firmware.uf2 build/tx16smk3-pcscreen.uf2 &&
  (cd build && shasum -a 256 tx16smk3-pcscreen.uf2 > SHA256.txt) && echo "Made firmware/build/tx16smk3-pcscreen.uf2"
