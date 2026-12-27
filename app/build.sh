#!/bin/bash
# Compiles the Mac app. Needs Xcode's command line tools and "brew install jpeg-turbo".
cd "$(dirname "$0")" || exit 1
J=$(brew --prefix jpeg-turbo 2>/dev/null || echo /opt/homebrew/opt/jpeg-turbo)
[ -f "$J/lib/libturbojpeg.a" ] || { echo "Install libjpeg-turbo first: brew install jpeg-turbo"; exit 1; }
clang++ -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter -fobjc-arc -mmacosx-version-min=14.0 \
  -I "$J/include" -I ../firmware/tx16smk3 main.mm "$J/lib/libturbojpeg.a" -Wl,-w \
  -framework Foundation -framework ScreenCaptureKit -framework CoreMedia -framework CoreVideo \
  -framework CoreGraphics -framework IOKit -o pcscreen && echo "Made app/pcscreen"
