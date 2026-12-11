#!/bin/bash
# watch-log.sh [-f] [-a] [LOG]: follow a HakiOS boot on the Quest, live, from this machine.
#
#   LOG  a boot log's name in the run directory (boot-NNN.log); the newest one when left out
#   -f   focus: only crashes, refusals, the GPU, the Metal plug-in, backboardd and wakeboardd
#   -a   all: keep the lines hidden by default (stage-cache dumps, AIR dumps, shared-region unnests)
#
# Colours: red, a process dying or the kernel panicking; yellow, something refused or failing; green, the GPU or a
# pipeline coming up; cyan, backboardd and wakeboardd. Ctrl-C stops watching; the boot goes on.
#
#   D=... sets the run directory (default /data/local/tmp/hakios/full-metal).
set -u
D=${D:-/data/local/tmp/hakios/full-metal}
focus=0 all=0
while getopts fa o; do
	case $o in
	f) focus=1 ;;
	a) all=1 ;;
	*) sed -n '2,10s/^# \{0,1\}//p' "$0"; exit 2 ;;
	esac
done
shift $((OPTIND - 1))
log=${1:-$(adb shell "ls -t $D/boot-*.log 2>/dev/null | head -1" < /dev/null | tr -d '\r')}
log=${log##*/}
[ -n "$log" ] || { echo "watch-log.sh: no boot log in $D" >&2; exit 1; }
running=$(adb shell "ps -A -o ARGS | grep -c '[q]emu-system'" < /dev/null | tr -d '\r')
echo "watch-log.sh: $D/$log (QEMU running: ${running:-?})" >&2

hide='HMSTAGE |dump refused-|airdump: |triggered unnest of range'
keep='userabort|usertrap|panic[(]|crashed:|terminate_with_payload|refused|failed|[Ee]rror|HakiosMetal|hakios-virtgpu|compiled|backboardd|wakeboardd|FRAME'

adb shell "tail -n +1 -f $D/$log" < /dev/null |
	LC_ALL=C awk -v hide="$hide" -v keep="$keep" -v focus=$focus -v all=$all '
	{
		sub(/\r$/, "")
		if (!all && $0 ~ hide) next
		if (focus && $0 !~ keep) next
		c = ""
		if ($0 ~ /userabort|usertrap|panic[(]|crashed:|terminate_with_payload/) c = "\033[1;31m"
		else if ($0 ~ /refused|failed|[Ee]rror/) c = "\033[33m"
		else if ($0 ~ /compiled|device: |kgsl context|FRAME/) c = "\033[32m"
		else if ($0 ~ /backboardd|wakeboardd/) c = "\033[36m"
		print (c != "" ? c $0 "\033[0m" : $0)
		fflush()
	}'
