#!/usr/bin/env bash
# boot-until.sh LOG PID OUT [AFTER_S [MAX_S]]: watch a HakiOS boot on the Quest until it has shown what it will show.
#
#   LOG      the boot log's name in the run directory (boot-NNN.log, as run.sh printed it)
#   PID      QEMU's process ID on the Quest (run.sh printed it too)
#   OUT      where the log is pulled to on this machine when the watch ends
#   AFTER_S  seconds to let the boot run once wakeboardd's compositor is linked (default 300)
#   MAX_S    seconds after which the boot is stopped anyway (default 2400)
#
# Polls the log every 15 s and prints each milestone once, with the seconds since the watch began; stops QEMU AFTER_S
# after the compositor (or at MAX_S, or when QEMU has ended by itself) and pulls the log.
#   D=... sets the run directory (default /data/local/tmp/hakios/full-metal).
set -u
D=${D:-/data/local/tmp/hakios/full-metal}
[ $# -ge 3 ] || { sed -n '2,12s/^# \{0,1\}//p' "$0"; exit 2; }
log=$1 pid=$2 out=$3 after=${4:-300} max=${5:-2400}
start=$(date +%s)
names=(launchd bb-first-compile bb-first-refusal wb-compositor shared-tex shared-tex-refused shared-desc-made shared-tex-texture-refused frame)
pats=('launchd\[1\]' 'HakiosMetal\[backboardd [0-9]*\]: compiled' 'HakiosMetal\[backboardd [0-9]*\]: refused' \
	'HakiosMetal\[wakeboardd [0-9]*\]: linked composite_' 'is an IOSurface of rows' 'refused: a shared texture' \
	'Metal read no descriptor off shared surface' 'an IOSurface texture needs an MTLTextureDescriptor' 'FRAME')
declare -A seen
compositor=0
while :; do
	now=$(( $(date +%s) - start ))
	alive=$(adb shell "kill -0 $pid 2>/dev/null && echo 1 || echo 0" < /dev/null | tr -d '\r')
	text=$(adb shell "grep -a -o -E '$(IFS='|'; echo "${pats[*]}")' $D/$log 2>/dev/null | sort -u" < /dev/null | tr -d '\r')
	for i in "${!names[@]}"; do
		[ -n "${seen[${names[$i]}]:-}" ] && continue
		if printf '%s\n' "$text" | grep -q -E "${pats[$i]}"; then
			seen[${names[$i]}]=$now
			echo "${names[$i]} $now s"
			[ "${names[$i]}" = wb-compositor ] && compositor=$now
		fi
	done
	if [ "$alive" != 1 ]; then echo "QEMU ended by itself at $now s"; break; fi
	if [ "$compositor" -gt 0 ] && [ $((now - compositor)) -ge "$after" ] || [ "$now" -ge "$max" ]; then
		adb shell "kill $pid" < /dev/null
		echo "stopped at $now s"
		sleep 2
		break
	fi
	sleep 15
done
adb pull "$D/$log" "$out" < /dev/null | tail -1
echo "end at $(( $(date +%s) - start )) s"
