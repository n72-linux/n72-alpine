#!/bin/sh
# nsbench.sh [URLS_FILE]: browser phase 0 measurements on the N72.
# Loads every URL in a fresh headless NetSurf (nsmonkey, 320x480 window),
# cold (no disk cache), once with JavaScript off and once on, and writes
# a TSV line per load to $OUT (default /root/nsbench.tsv):
#   js url status wall_s cpu_s peak_rss_kb page_w page_h js_console_msgs
# status: done (throbber stopped), timeout ($TMO s), died.
# Dumps go to /root, never /tmp (16 MiB tmpfs).

URLS=${1:-/root/nsbench-urls.txt}
OUT=${OUT:-/root/nsbench.tsv}
TMO=${TMO:-90}
W=/root/nsbench.d
export N72_MONKEY_W=320 N72_MONKEY_H=480
HZ=100

up() { cut -d' ' -f1 /proc/uptime; }

# utime+stime of a pid, in clock ticks
cpu() { awk '{ print $14 + $15 }' /proc/$1/stat 2>/dev/null; }

run() {
	url=$1 js=$2
	rm -rf /root/.cache/netsurf /root/.netsurf
	mkdir -p $W; rm -f $W/in $W/log; mkfifo $W/in
	nsmonkey --enable_javascript=$js < $W/in > $W/log 2>/dev/null &
	pid=$!
	exec 3> $W/in
	t0=$(up)
	echo "WINDOW NEW $url" >&3
	status=timeout c=0
	while :; do
		if ! kill -0 $pid 2>/dev/null; then status=died; break; fi
		# done: the throbber started and its last change was a stop (a new
		# window reports a stop before the fetch starts)
		if grep -q '^WINDOW START_THROBBER' $W/log &&
		   [ "$(grep '^WINDOW S[A-Z]*_THROBBER' $W/log | tail -1 | cut -d' ' -f2)" = STOP_THROBBER ]; then
			status=done; break
		fi
		t=$(up)
		if [ $(awk -v a=$t -v b=$t0 -v m=$TMO 'BEGIN{print (a-b>m)}') = 1 ]; then break; fi
		c=$(cpu $pid); sleep 0.2
	done
	t1=$(up)
	[ $status != died ] && c=$(cpu $pid)
	hwm=$(awk '/^VmHWM/ { print $2 }' /proc/$pid/status 2>/dev/null)
	echo QUIT >&3; exec 3>&-
	( sleep 5; kill -9 $pid 2>/dev/null ) & k=$!
	wait $pid 2>/dev/null; kill $k 2>/dev/null
	ext=$(grep '^WINDOW UPDATE_EXTENT' $W/log | tail -1)
	pw=$(echo "$ext" | awk '{ for (i = 1; i < NF; i++) if ($i == "WIDTH") print $(i + 1) }')
	ph=$(echo "$ext" | awk '{ for (i = 1; i < NF; i++) if ($i == "HEIGHT") print $(i + 1) }')
	nlog=$(grep -c '^WINDOW CONSOLE_LOG' $W/log)
	cp $W/log "$W/$(echo "$url" | tr -c 'A-Za-z0-9.\n' _ | cut -c1-60).js$js.log"
	printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' $js "$url" $status \
		$(awk -v a=$t1 -v b=$t0 'BEGIN{printf "%.1f", a-b}') \
		$(awk -v c=${c:-0} -v h=$HZ 'BEGIN{printf "%.1f", c/h}') \
		${hwm:-0} ${pw:-0} ${ph:-0} $nlog | tee -a $OUT
}

printf 'js\turl\tstatus\twall_s\tcpu_s\tpeak_rss_kb\tpage_w\tpage_h\tjs_msgs\n' > $OUT
free -m > $W.free 2>/dev/null
grep -v '^#' "$URLS" | while read -r url; do
	[ -n "$url" ] || continue
	run "$url" 0
	run "$url" 1
done
