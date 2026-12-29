#!/bin/bash
# bash radio-sim.sh [frames]: the real radio.c on a Mac against a pretend firmware and access point (joins, DHCP, fallbacks, wifi-legacy), then hostile frames (200000), with
# the address and undefined-behaviour checkers; then with a fault put in on purpose, which must be found. About 20 s.
cd "$(dirname "$0")" || exit 1
O=$(mktemp -d /tmp/radio-sim.XXXXXX); n=$((${1:-200000} / 4)); bad=0; mkdir "$O/p"; cp ../*.h "$O/p/"
sed 's/if (95 + (size_t)dlen > len - 4)/if (0)/; s/dlen <= sizeof(plain) + 8 \&\&/1 \&\&/' ../radio.c > "$O/p/radio.c"
sed 's/o + 2 + e\[o + 1\] <= n;/1;/' ../ht.h > "$O/p/ht.h"
b() { xcrun clang -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -w -I"$2" -DRADIO="\"$2/radio.c\"" -DTESTS='"radio-sim-tests.h"' -o "$O/$1" radio-sim.c; }
b sim "$(cd .. && pwd)" & b planted "$O/p" & wait
for i in 5 6 7 8; do ("$O/sim" $n 0 $i > "$O/$i" 2>&1; echo "exit $?" >> "$O/$i") & done; ("$O/planted" 10000 0 5 > "$O/pl" 2>&1) & wait
cat "$O/5"; for i in 6 7 8; do tail -3 "$O/$i"; done
for i in 5 6 7 8; do grep -q 'exit 0' "$O/$i" || bad=1; done
grep -q AddressSanitizer "$O/pl" && echo "ok   the planted fault is found" || { echo "FAIL the planted fault was not found"; bad=1; }
rm -rf "$O"; [ $bad = 0 ] && echo "radio-sim PASS" || { echo "radio-sim FAIL"; exit 1; }
