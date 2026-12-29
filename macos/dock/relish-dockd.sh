#!/bin/sh
# relish-dockd (2026-12-11): dock and undock by themselves. Every second it looks at the USB-C state the kernel keeps
# (kern.sweet_pd, line 2: "DP alt mode configured ... HPD high" = a dock with a monitor that is on) and at whether the
# external display is in use (kern.sweet_fb_dp_on), and runs dpaux to match:
#   monitor seen for 2 s, not docked      -> dpaux dock nopause notpg   (the panel blanks, touch becomes a trackpad)
#   docked, monitor gone for 5 s          -> dpaux undock
#   docked, WindowServer picked another monitor mode (System Settings > Displays; kern.sweet_fb_dp_want, 2026-12-14)
#                                          -> dpaux retime   (the link to that mode; a failed retime is not repeated)
# A failed dock is retried 3 times 30 s apart, then every 5 minutes, so a bad cable cannot loop fast.
# At boot (monitor already plugged in) it waits for WindowServer and for BOOT_SETTLE seconds of uptime first: a dock
# before the GUI is up can fail or leave the external screen black (2026-12-11).
# Logs to /var/local/dp/dockd.log (kept short). Off: launchctl disable system/com.relish.dockd; then bootout.
# Settings in /var/local/dp/dockd.conf (sh syntax): DPAUX=..., DOCK_ARGS="...", POLL=1, SETTLE=2, UNDOCK_SETTLE=5,
# BOOT_SETTLE=20.
DPAUX=/var/local/bin/dpaux
DOCK_ARGS="nopause notpg"
POLL=1
SETTLE=2            # seconds a monitor must be seen before docking
UNDOCK_SETTLE=5     # seconds it must be gone before undocking (a monitor going to sleep can drop HPD briefly)
BOOT_SETTLE=20      # seconds of uptime (and WindowServer running) before the first dock
LOG=/var/local/dp/dockd.log
mkdir -p /var/local/dp
[ -f /var/local/dp/dockd.conf ] && . /var/local/dp/dockd.conf

log() { echo "$(date '+%Y-%m-%d %H:%M:%S') $*" >> "$LOG"; }
uptime_s() { b=$(sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\).*/\1/'); echo $(( $(date +%s) - ${b:-0} )); }
gui_ready() { pgrep -qx WindowServer && [ "$(uptime_s)" -ge "$BOOT_SETTLE" ]; }
trim_log() { [ "$(wc -c < "$LOG" 2>/dev/null || echo 0)" -gt 200000 ] && tail -c 100000 "$LOG" > "$LOG.tmp" && mv "$LOG.tmp" "$LOG"; }

seen=0 gone=0 tries=0 next_try=0 plugged_was=0 waited=0
log "start (dpaux $DPAUX, dock args: $DOCK_ARGS)"
while :; do
	line=$(sysctl -n kern.sweet_pd 2>/dev/null | sed -n 2p)
	docked=$(sysctl -n kern.sweet_fb_dp_on 2>/dev/null || echo 0)
	case "$line" in
	*"DP alt mode configured"*"HPD high"*) monitor=1 ;;
	*) monitor=0 ;;
	esac
	now=$(date +%s)
	if [ "$monitor" = 1 ]; then
		seen=$((seen + 1)); gone=0
	else
		gone=$((gone + 1)); seen=0
		[ "$plugged_was" = 1 ] && [ "$gone" -ge "$SETTLE" ] && { tries=0; next_try=0; plugged_was=0; }
	fi
	if [ "$monitor" = 1 ] && [ "$docked" != 1 ] && [ "$seen" -ge "$SETTLE" ] && ! gui_ready; then
		[ "$waited" = 1 ] || log "monitor seen ($line), waiting for WindowServer and $BOOT_SETTLE s of uptime"
		waited=1
	elif [ "$monitor" = 1 ] && [ "$docked" != 1 ] && [ "$seen" -ge "$SETTLE" ] && [ "$now" -ge "$next_try" ]; then
		plugged_was=1
		tries=$((tries + 1))
		log "monitor seen ($line): docking, try $tries"
		"$DPAUX" dock $DOCK_ARGS > /var/local/dp/dock-last.log 2>&1
		rc=$?
		docked=$(sysctl -n kern.sweet_fb_dp_on 2>/dev/null || echo 0)
		if [ "$docked" = 1 ]; then
			log "docked (dpaux rc $rc); modes: $(grep -c '^now' /var/local/dp/modes.txt 2>/dev/null || echo 0) usable now, $(grep -vc '^#' /var/local/dp/modes.txt 2>/dev/null || echo 0) offered"
			tries=0
		else
			wait=30; [ "$tries" -lt 3 ] || wait=300
			log "dock failed (dpaux rc $rc, see /var/local/dp/dock-last.log); next try in $wait s"
			next_try=$((now + wait))
		fi
		trim_log
	elif [ "$docked" = 1 ] && [ "$monitor" = 1 ] && want=$(sysctl -n kern.sweet_fb_dp_want 2>/dev/null) &&
	    [ -n "$want" ] && [ "$want" != 0 ]; then
		log "WindowServer picked mode $want: retiming"
		"$DPAUX" retime $DOCK_ARGS > /var/local/dp/retime-last.log 2>&1
		rc=$?
		# dpaux gone half way: the kernel would hold the frames for ever, panel and monitor black
		[ "$(sysctl -n kern.sweet_fb_dp_on 2>/dev/null)" = 1 ] || sysctl kern.sweet_fb_dp_on=0 >/dev/null 2>&1
		if [ "$(sysctl -n kern.sweet_fb_dp_want 2>/dev/null)" != 0 ]; then
			sysctl kern.sweet_fb_dp_want=0 >/dev/null 2>&1   # not reached: do not retry it every second
			log "retime to $want did not take (dpaux rc $rc, see /var/local/dp/retime-last.log)"
		else
			log "retimed to $want (dpaux rc $rc, kern.sweet_fb_dp_mode $(sysctl -n kern.sweet_fb_dp_mode 2>/dev/null))"
		fi
		trim_log
	elif [ "$docked" = 1 ] && [ "$monitor" = 0 ] && [ "$gone" -ge "$UNDOCK_SETTLE" ]; then
		log "monitor gone ($line): undocking"
		"$DPAUX" undock > /var/local/dp/undock-last.log 2>&1
		log "undocked (dpaux rc $?, kern.sweet_fb_dp_on $(sysctl -n kern.sweet_fb_dp_on 2>/dev/null))"
		trim_log
	fi
	sleep "$POLL"
done
