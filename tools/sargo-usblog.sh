#!/bin/bash
# Host side (macOS) of the phone's USB Ethernet live log (kernel boot-arg
# sweetusb=2, bsd/dev/sweet_usb.c).
#
#   tools/sargo-usblog.sh [LOGFILE]        default logs/live-YYYYmmdd-HHMMSS.txt
#
# Start it, then `fastboot boot` the image (or the other way round). It waits
# for the phone's CDC-ECM interface (host MAC 02:00:5e:77:ee:01; macOS drives
# it without extra software), gives it 192.168.7.1/24 (sudo: asks for your
# password once) and prints + saves the kernel console the phone streams to
# UDP port 5140. The phone (192.168.7.2) waits until it hears from
# 192.168.7.1 and then sends its whole log buffer, so the boot is included.
# Ctrl-C stops it. Linux: tools/sweet-usbnet.sh.
set -euo pipefail
cd "$(dirname "$0")/.."
mac=02:00:5e:77:ee:01
out=${1:-logs/live-$(date +%Y%m%d-%H%M%S).txt}
mkdir -p "$(dirname "$out")"

find_if() {
	ifconfig -a | awk -v m="$mac" '
		/^[a-z0-9]+: / { i = $1; sub(":", "", i) }
		$1 == "ether" && $2 == m { print i; exit }'
}

echo "log: $out"
# The listener first: nothing is lost while the address is being set.
python3 -u - "$out" <<'PY' &
import socket, sys
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(('', 5140))
with open(sys.argv[1], 'ab') as f:
    while True:
        data, _ = s.recvfrom(65535)
        f.write(data); f.flush()
        sys.stdout.buffer.write(data); sys.stdout.buffer.flush()
PY
listener=$!
trap 'kill $listener 2>/dev/null' EXIT

have=
while :; do
	ifc=$(find_if)
	if [[ -z $ifc ]]; then
		[[ -z $have ]] || echo "--- phone's USB interface gone, waiting for it again" >&2
		[[ -n $have || -n ${waiting:-} ]] || echo "waiting for the phone's USB network interface ($mac) ..." >&2
		waiting=1 have=
	elif ! ifconfig "$ifc" | grep -q 'inet 192\.168\.7\.1 '; then
		echo "--- $ifc: setting 192.168.7.1/24 (sudo)" >&2
		sudo ifconfig "$ifc" inet 192.168.7.1 netmask 255.255.255.0 up
		have=1
		echo "--- $ifc up; the phone is 192.168.7.2 (ping 192.168.7.2); log follows" >&2
	fi
	kill -0 $listener 2>/dev/null || { echo "listener stopped" >&2; exit 1; }
	sleep 1
done
