#!/bin/bash
# Compiles and runs all tests that need no radio. Compile the app first: app/build.sh
cd "$(dirname "$0")/.." || exit 1
J=$(brew --prefix jpeg-turbo 2>/dev/null || echo /opt/homebrew/opt/jpeg-turbo)
O=tests/build; mkdir -p $O; failed=0
make() { clang++ -std=c++17 -O1 -g -Wall -Ifirmware/tx16smk3 -Iapp -I"$J/include" "$@" "$J/lib/libturbojpeg.a" -Wl,-w; }
S=-fsanitize=address,undefined
make $S tests/rx_test.cpp -o $O/rx_test & make $S tests/desc_test.cpp -o $O/desc_test &
make $S tests/beam_test.cpp -o $O/beam_test & make tests/fake_radio.cpp -o $O/fake_radio &
clang++ -std=c++17 -O2 -fobjc-arc tests/joystick.mm -framework IOKit -framework Foundation -o $O/joystick &
wait
for t in rx_test desc_test beam_test; do
  if $O/$t > $O/$t.txt 2>&1; then echo "$t: passed"; else echo "$t: FAILED"; tail -3 $O/$t.txt; failed=1; fi
done
# The app with a simulated radio: in step, with damaged frames, with the older methods
sim() { # name, how often a frame fails, what the radio can do, options of the app
  local n=$1 fail=$2 can=$3; shift 3; rm -f $O/$n.port
  $O/fake_radio $O/$n.port $O/$n.lcd 935 12 $fail $can > $O/$n.txt 2>&1 & local r=$!
  for i in 1 2 3 4 5 6 7 8 9 10; do [ -s $O/$n.port ] && break; sleep .2; done
  app/pcscreen --port "$(cat $O/$n.port)" --test --seconds 8 --dump $O/$n.sent "$@" > $O/$n.app 2>&1
  kill $r; if wait $r; then echo "simulated radio, $n: passed ($(grep -o '[0-9.]* fps' $O/$n.txt | head -1))"; else echo "simulated radio, $n: FAILED"; cat $O/$n.txt; return 1; fi
}
for s in "in-step 0 3" "with-faults 97 3" "no-sync 0 3 --no-sync" "classic 0 3 --classic"; do sim $s || failed=1; done
exit $failed
