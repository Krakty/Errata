#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Removes the network interface of a QEMU guest and adds it again, several
# times, while sockets still refer to it: a TCP connection, IPv4 and IPv6
# multicast groups (interface_recreate_test hold), and whatever net_server
# has open for IPv6 autoconfiguration. Every time the interface must come
# back, alternately with a static address and through DHCP, and carry
# traffic: pings and a TCP echo to the host. The helper must be able to join
# its groups again on it, and a static route that was added while the old
# interface was down must not come back. At last it is removed and added
# while net_server quits, which releases the last references to it.
#
# usage: interface_recreate_qemu_test.sh <image> <bfs_shell> <test-binary>
#		<work-dir> [nic-model [cycles [time-limit-seconds]]]
#
# nic-model is a QEMU device (default virtio-net-pci; e1000 for ipro1000).
# The guest must run its UserBootscript at boot (nightly images do). Result:
# <work-dir>/{guest.log,serial.log,status}; exit status 0 if all checks of
# the guest script passed and the guest powered off by itself.
set -u

if [ $# -lt 4 ]; then
	echo "usage: $0 <image> <bfs_shell> <test-binary> <work-dir>" \
		"[nic-model [cycles [time-limit-seconds]]]" >&2
	exit 2
fi
image=$1; shell=$2; test=$3; D=$4
nic=${5:-virtio-net-pci}; cycles=${6:-10}; limit=${7:-900}
name=${GUEST_NAME:-vblk-ifrecreate-$nic}

rm -rf "$D"; mkdir -p "$D" || exit 2
cp --reflink=auto --sparse=always "$image" "$D/boot.raw" || exit 2

# an echo server on the host, which the guest reaches as 10.0.2.2
port=$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
socat "TCP-LISTEN:$port,bind=127.0.0.1,reuseaddr,fork" EXEC:cat \
	> /dev/null 2>&1 &
echo_pid=$!

sed -e "s/@PORT@/$port/" -e "s/@CYCLES@/$cycles/" > "$D/UserBootscript" << 'EOF'
#!/bin/sh
exec > /boot/home/test.log 2>&1
T=/boot/home/t/interface_recreate_test
HOST=10.0.2.2
PORT=@PORT@
failed=0
echo "guest start $(date)"
uname -a
check()
{
	# check <description> <command...>: the command must succeed
	description=$1; shift
	"$@"
	rc=$?
	if [ $rc -ne 0 ]; then
		failed=$((failed + 1))
		echo "CHECK FAILED ($rc): $description"
	else
		echo "CHECK PASSED: $description"
	fi
	sync
}
has_address()
{
	# waits for the interface to have the IPv4 address the host hands out
	i=0
	while [ $i -lt 60 ]; do
		ifconfig $dev 2> /dev/null | grep -q 'inet addr: 10\.0\.2\.15' \
			&& return 0
		sleep 1
		i=$((i + 1))
	done
	return 1
}
listed()
{
	ifconfig | grep -q "^$dev"
}
rejoin()
{
	# the helper joins its groups again, on the interface as it is now
	before=$(grep -c '^rejoined' /tmp/hold.log)
	kill -USR1 $holder
	i=0
	while [ $i -lt 10 ]; do
		[ $(grep -c '^rejoined' /tmp/hold.log) -gt $before ] && return 0
		sleep 1
		i=$((i + 1))
	done
	tail -2 /tmp/hold.log
	return 1
}
no_stale_route()
{
	! route list | grep -q '192\.0\.2\.0'
}
resources()
{
	echo "RESOURCES $1: threads $(ps -a | wc -l) sems $(listsem 2>/dev/null | wc -l)"
}

# the interface net_server configured at boot
i=0
while [ $i -lt 60 ]; do
	dev=$(ifconfig | grep -o '^/dev/net/[^ ]*' | head -1)
	[ -n "$dev" ] && has_address && break
	sleep 1
	i=$((i + 1))
done
echo "interface: $dev"
ifconfig $dev
check "address from DHCP at boot" has_address
check "ping at boot" ping -c 3 $HOST
check "TCP echo at boot" $T echo $HOST $PORT 200000

$T hold $dev $HOST $PORT > /tmp/hold.log 2>&1 &
holder=$!
i=0
while [ $i -lt 20 ] && ! grep -q holding /tmp/hold.log; do
	sleep 1
	i=$((i + 1))
done
cat /tmp/hold.log
check "sockets refer to the interface" grep -q holding /tmp/hold.log
resources before

cycle=1
while [ $cycle -le @CYCLES@ ]; do
	echo "### cycle $cycle"
	if [ $((cycle % 3)) -eq 0 ]; then
		# a route that is added while the interface is down
		check "$cycle: down" ifconfig $dev down
		check "$cycle: static route while down" \
			route add $dev 192.0.2.0 netmask 255.255.255.0 gw $HOST
	fi
	check "$cycle: delete" ifconfig --delete $dev
	check "$cycle: interface is gone" sh -c "! ifconfig | grep -q '^$dev'"
	if [ $((cycle % 2)) -eq 1 ]; then
		check "$cycle: add with a static address" \
			ifconfig $dev 10.0.2.15 255.255.255.0 up
		check "$cycle: default route" route add $dev default gw $HOST
	else
		check "$cycle: add with auto-config" ifconfig $dev auto-config up
		check "$cycle: address from DHCP" has_address
	fi
	check "$cycle: interface is listed" listed
	check "$cycle: no route of the removed interface is back" no_stale_route
	check "$cycle: the groups can be joined again" rejoin
	ifconfig $dev
	check "$cycle: ping" ping -c 3 $HOST
	check "$cycle: TCP echo" $T echo $HOST $PORT 200000
	if [ $((cycle % 4)) -eq 0 ]; then
		# also without any pause in between
		check "$cycle: delete and add at once" sh -c \
			"ifconfig --delete $dev && ifconfig $dev 10.0.2.15 255.255.255.0 up && route add $dev default gw $HOST"
		check "$cycle: ping after delete and add at once" ping -c 3 $HOST
	fi
	cycle=$((cycle + 1))
done

check "the sockets were held all the time" kill -0 $holder
kill $holder
sleep 1
resources after
echo "### after releasing the sockets"
check "delete" ifconfig --delete $dev
check "add with a static address" ifconfig $dev 10.0.2.15 255.255.255.0 up
check "default route" route add $dev default gw $HOST
check "ping" ping -c 3 $HOST
check "TCP echo" $T echo $HOST $PORT 200000

echo "### the last references go away while the interface is added again"
# (what net_server has open is all that still refers to the interface)
n=1
while [ $n -le 3 ]; do
	check "$n: delete" ifconfig --delete $dev
	check "$n: net_server quits" sh -c 'kill $(pidof net_server)'
	check "$n: add at once" ifconfig $dev 10.0.2.15 255.255.255.0 up
	# net_server is started again, and configures the interface as well
	sleep 5
	check "$n: interface is listed" listed
	check "$n: address" has_address
	check "$n: ping" ping -c 3 $HOST
	check "$n: TCP echo" $T echo $HOST $PORT 200000
	n=$((n + 1))
done

echo "### syslog:"
grep -i -E 'panic|ASSERT' /var/log/syslog | tail -20
echo "CHECKS FAILED: $failed"
echo "TEST COMPLETE $(date)"
sync
shutdown -q
EOF

{
	echo "mkdir /myfs/home/t"
	echo "cp :$test /myfs/home/t/interface_recreate_test"
	echo "chmod 755 /myfs/home/t/interface_recreate_test"
	echo "rm /myfs/home/config/settings/boot/UserBootscript"
	echo "cp :$D/UserBootscript /myfs/home/config/settings/boot/UserBootscript"
	echo "chmod 755 /myfs/home/config/settings/boot/UserBootscript"
	echo "sync"
	echo "exit"
} | "$shell" "$D/boot.raw" > "$D/inject.log" 2>&1

qemu-system-x86_64 -name "$name" -machine q35,accel=kvm -cpu host -m 2G \
	-smp 2 \
	-drive "file=$D/boot.raw,format=raw,if=none,id=d0" \
	-device "${BOOT_DEVICE:-virtio-blk-pci},drive=d0" \
	-netdev user,id=n0 -device "$nic,netdev=n0" \
	-display none -vga std -serial "file:$D/serial.log" \
	-monitor "unix:$D/monitor.sock,server=on,wait=off" \
	-pidfile "$D/qemu.pid" -daemonize \
	|| { echo "qemu failed" > "$D/status"; kill $echo_pid; exit 2; }
pid=$(cat "$D/qemu.pid")
monitor()
{
	printf '%s\n' "$1" | socat - "UNIX-CONNECT:$D/monitor.sock" \
		> /dev/null 2>&1
}

start=$(date +%s)
state=shutdown
sent=0
while kill -0 "$pid" 2> /dev/null; do
	now=$(( $(date +%s) - start ))
	# FirstBootPrompt, if it shows up
	if [ $sent -eq 0 ] && [ $now -ge 30 ]; then
		monitor "sendkey ret"; sent=1
	fi
	if grep -qa -E 'PANIC:|Welcome to Kernel Debugging Land' \
			"$D/serial.log" 2> /dev/null; then
		sleep 5; state=panic; break
	fi
	if [ $now -ge "$limit" ]; then state=timeout; break; fi
	sleep 2
done
elapsed=$(( $(date +%s) - start ))
if [ $state != shutdown ]; then
	monitor "quit"; sleep 2
	kill -0 "$pid" 2> /dev/null && kill "$pid"
fi
kill $echo_pid 2> /dev/null

printf 'cat /myfs/home/test.log\nexit\n' | "$shell" "$D/boot.raw" \
	> "$D/guest.log" 2>&1
passed=$(grep -c '^CHECK PASSED' "$D/guest.log")
failed=$(grep -c '^CHECK FAILED' "$D/guest.log")
complete=$(grep -c '^TEST COMPLETE' "$D/guest.log")
echo "$state elapsed=${elapsed}s nic=$nic cycles=$cycles" \
	"checks passed=$passed failed=$failed complete=$complete" \
	"load=$(cut -d' ' -f1-3 /proc/loadavg)" | tee "$D/status"
[ -z "${KEEP:-}" ] && rm -f "$D"/*.raw
[ $state = shutdown ] && [ "$complete" = 1 ] && [ "$failed" = 0 ]
