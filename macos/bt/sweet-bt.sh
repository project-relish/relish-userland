#!/bin/sh
# sweet-bt: Bluetooth on macOS, from its boot job org.relish.bt. btbridge starts the chip once Wi-Fi is up and offers it as the serial port
# /dev/cu.BLTH; only then bluetoothd is started, from a copy of its own job with BT_HCI_TRANSPORT=H4:POSIX. Its job stays disabled for launchd:
# without a port it hung the login screens (2026-11-22). If it keeps stopping it is taken out again, and the phone goes on without Bluetooth.
#   sweet-bt run | stop | status
JOB=/System/Library/LaunchDaemons/com.apple.bluetoothd.plist
T=/var/local/bt; P=$T/com.apple.bluetoothd.plist; PORT=/dev/cu.BLTH
PARKED=/var/local/disabled-audio-plugins; OFF=/var/local/bt.off
say() { echo "$(date '+%m-%d %H:%M:%S') $*"; }
daemon() { pgrep -x bluetoothd | head -1; }
runs() { launchctl print system/com.apple.bluetoothd 2>/dev/null | awk '$1 == "runs" { print $3; exit }'; }	# how often launchd has started it
park() {	# its sound plug-in without the daemon ate a core
	A=/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver
	[ -d $A ] && mkdir -p $PARKED && [ ! -d $PARKED/BTAudioHALPlugin.driver ] && mv $A $PARKED/ && say "the Bluetooth sound plug-in is parked" && killall coreaudiod
}
out() { launchctl bootout system/com.apple.bluetoothd 2>/dev/null; launchctl disable system/com.apple.bluetoothd; park; }
case "${1:-status}" in
run)
	[ ! -e $OFF ] || { say "off ($OFF)"; exit 0; }
	mkdir -p $T /etc/bluetool
	: > /etc/bluetool/SkipBluetoothFirmwareBoot	# btbridge boots the chip, not BlueTool's Broadcom script
	rm -f $PORT
	/var/local/bin/btbridge -q -p $PORT > $T/btbridge.out 2>&1 &
	bridge=$!
	i=0
	while [ $i -lt 420 ] && [ ! -L $PORT ]; do	# it waits for Wi-Fi's radio itself, up to 5 minutes; the firmware takes 22 s
		kill -0 $bridge 2>/dev/null || { say "btbridge stopped:"; tail -5 $T/btbridge.out; sleep 30; exit 1; }	# launchd starts us again
		sleep 1; i=$((i + 1))
	done
	[ -L $PORT ] || { say "no port after 7 minutes"; kill $bridge; exit 1; }
	say "the chip is up: $(readlink $PORT)"
	cp $JOB $P
	/usr/libexec/PlistBuddy -c "Delete :Disabled" $P 2>/dev/null
	/usr/libexec/PlistBuddy -c "Add :EnvironmentVariables dict" $P 2>/dev/null
	/usr/libexec/PlistBuddy -c "Delete :EnvironmentVariables:BT_HCI_TRANSPORT" $P 2>/dev/null
	/usr/libexec/PlistBuddy -c "Add :EnvironmentVariables:BT_HCI_TRANSPORT string H4:POSIX" $P
	launchctl enable system/com.apple.bluetoothd
	launchctl bootstrap system $P; rc=$?
	launchctl disable system/com.apple.bluetoothd	# not at the next boot by itself; this one runs on
	say "bluetoothd: bootstrap $rc"
	last=$(daemon); starts=0; n=0; good=0
	while kill -0 $bridge 2>/dev/null; do
		sleep 5; n=$((n + 5)); now=$(daemon)
		# (one that ends within a second is mostly missed by looking every 5: launchd's own count tells)
		r=$(runs); r=${r:-0}; [ $n -gt 5 ] || base=$r; starts=$((r - base))
		if [ "$now" != "$last" ]; then last=$now; good=0; say "bluetoothd is now ${now:-gone} (started $r times)"; elif [ -n "$now" ]; then good=$((good + 5)); else good=0; fi
		if [ $starts -ge 6 ] && [ $n -lt 300 ]; then
			say "bluetoothd keeps stopping: taken out until the next start. Its last words:"
			log show --last 3m --predicate 'process == "bluetoothd"' --style compact 2>/dev/null | grep -iE 'fault|fatal|error|fail|assert|transport|version' | tail -25
			ls -t /Library/Logs/DiagnosticReports 2>/dev/null | grep -i bluetoothd | head -2
			out
			wait $bridge; exit 0
		fi
		[ $n -lt 600 ] || { n=0; starts=0; }
		# steady for a minute: the sound plug-in for Bluetooth, parked while there was no daemon for it (it ate a core), goes back
		if [ $good -eq 60 ] && [ -d $PARKED/BTAudioHALPlugin.driver ] && [ ! -d /System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver ]; then
			mv $PARKED/BTAudioHALPlugin.driver /System/Library/Audio/Plug-Ins/HAL/ && say "the Bluetooth sound plug-in is back" && killall coreaudiod
		fi
	done
	say "btbridge stopped:"; tail -5 $T/btbridge.out; out; exit 1 ;;
stop)	launchctl bootout system/org.relish.bt 2>/dev/null; out; pkill -x btbridge; rm -f $PORT; echo stopped ;;
status)
	ps ax -o pid,etime,command | grep -E "[b]luetoothd|[b]tbridge|[B]lueTool"; ls -l $PORT 2>&1
	echo "== sweet-bt"; tail -40 /var/local/sweet-bt.log; echo "== btbridge"; tail -25 $T/btbridge.out
	echo "== kernel"; dmesg | grep -a "SWEET BTHCI" | tail -20
	echo "== bluetoothd"; log show --last 5m --predicate 'process == "bluetoothd"' --style compact 2>/dev/null | grep -iE 'transport|H4|open|fatal|error|fail|controller|power|version|chipset' | tail -40 ;;
*)	echo "usage: sweet-bt run | stop | status"; exit 2 ;;
esac
