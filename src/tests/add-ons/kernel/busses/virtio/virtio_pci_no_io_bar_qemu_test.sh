#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Hot-adds a conventional PCI bridge into a PCIe root port of a QEMU q35
# guest, and transitional virtio-blk and virtio-net devices behind it. The
# firmware gives the empty root port no I/O window unless it is asked to
# (io-reserve), so the I/O BAR with the legacy registers of the devices
# cannot be assigned; they have to attach through their modern registers.
#
# usage: virtio_pci_no_io_bar_qemu_test.sh <image> <bfs_shell> <work-dir>
#		[io|noio [time-limit-seconds]]
#
# "noio" (default) is the case above, "io" the control with an I/O window.
# The guest must run its UserBootscript at boot (nightly images do). Result:
# <work-dir>/{guest.log,serial.log,status}; exit status 0 if all checks of
# the guest script passed and the guest powered off by itself.
set -u

if [ $# -lt 3 ]; then
	echo "usage: $0 <image> <bfs_shell> <work-dir>" \
		"[io|noio [time-limit-seconds]]" >&2
	exit 2
fi
image=$1; shell=$2; D=$3
mode=${4:-noio}; limit=${5:-600}
name=${GUEST_NAME:-vblk-noiobar-$mode}
port=
[ "$mode" = io ] && port=",io-reserve=4096"

rm -rf "$D"; mkdir -p "$D" || exit 2
cp --reflink=auto --sparse=always "$image" "$D/boot.raw" || exit 2
truncate -s 64M "$D/hot.raw"

cat > "$D/UserBootscript" << 'EOF'
#!/bin/sh
exec > /boot/home/test.log 2>&1
DISK=/dev/disk/virtual/virtio_block/1/raw
NIC=/dev/net/virtio/1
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
appears()
{
	# appears <path> <seconds>
	i=0
	while [ $i -lt $2 ]; do
		[ -e $1 ] && return 0
		sleep 1
		i=$((i + 1))
	done
	return 1
}
has_address()
{
	i=0
	while [ $i -lt 60 ]; do
		ifconfig $NIC 2> /dev/null | grep -q 'inet addr: 10\.0\.3\.' \
			&& return 0
		sleep 1
		i=$((i + 1))
	done
	return 1
}
pattern()
{
	dd if=/dev/urandom of=/boot/home/pattern bs=1M count=16 2> /dev/null \
		&& dd if=/boot/home/pattern of=$DISK bs=1M 2> /dev/null \
		&& dd if=$DISK of=/boot/home/readback bs=1M count=16 2> /dev/null \
		&& cmp /boot/home/pattern /boot/home/readback
}
file_system()
{
	mkdir -p /tmp/hot \
		&& mkfs -q -t bfs $DISK Hot \
		&& mount -t bfs $DISK /tmp/hot \
		&& cp /boot/home/pattern /tmp/hot/pattern \
		&& sync \
		&& cmp /boot/home/pattern /tmp/hot/pattern \
		&& unmount /tmp/hot
}

sync
# the host adds the bridge and the devices once the boot disk is quiet
check "hot-added disk appears" appears $DISK 240
check "16 MiB written to the disk read back the same" pattern
check "BFS on the disk" file_system
check "hot-added network device appears" appears $NIC 60
check "its interface gets an address from DHCP" has_address
check "ping through it" ping -c 3 10.0.3.2
ifconfig $NIC
echo "### syslog:"
grep -i -E 'virtio_pci|hotplug|shpc|PANIC' /var/log/syslog | tail -30
echo "CHECKS FAILED: $failed"
echo "TEST COMPLETE $(date)"
sync
shutdown -q
EOF

{
	echo "rm /myfs/home/config/settings/boot/UserBootscript"
	echo "cp :$D/UserBootscript /myfs/home/config/settings/boot/UserBootscript"
	echo "chmod 755 /myfs/home/config/settings/boot/UserBootscript"
	echo "sync"
	echo "exit"
} | "$shell" "$D/boot.raw" > "$D/inject.log" 2>&1

qemu-system-x86_64 -name "$name" -machine q35,accel=kvm -cpu host -m 2G \
	-smp 4 \
	-drive "file=$D/boot.raw,format=raw,if=none,id=d0" \
	-device virtio-blk-pci,drive=d0 \
	-netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
	-device "pcie-root-port,id=rp3,chassis=3,bus=pcie.0,addr=0x12$port" \
	-global ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off \
	-display none -vga std -serial "file:$D/serial.log" \
	-monitor "unix:$D/monitor.sock,server=on,wait=off" \
	-pidfile "$D/qemu.pid" -daemonize || { echo "qemu failed" > "$D/status"; exit 2; }
pid=$(cat "$D/qemu.pid")
monitor()
{
	printf '%s\n' "$1" | socat -T 2 - "UNIX-CONNECT:$D/monitor.sock" \
		>> "$D/monitor.log" 2>&1
}

start=$(date +%s)
state=shutdown
sent=0
added=0
while kill -0 "$pid" 2> /dev/null; do
	now=$(( $(date +%s) - start ))
	# FirstBootPrompt, if it shows up
	if [ $sent -eq 0 ] && [ $now -ge 30 ]; then
		monitor "sendkey ret"; sent=1
	fi
	# the boot script has started when net_server configured the interface
	if [ $added -eq 0 ] && [ $now -ge 60 ]; then
		added=1
		monitor "device_add pci-bridge,id=hbr,chassis_nr=9,bus=rp3"
		sleep 10
		monitor "drive_add 0 if=none,file=$D/hot.raw,format=raw,id=hpd"
		monitor "device_add virtio-blk-pci,drive=hpd,id=hpdisk,bus=hbr,addr=0x1"
		sleep 5
		monitor "netdev_add user,id=hpn,net=10.0.3.0/24"
		monitor "device_add virtio-net-pci,netdev=hpn,id=hpnic,bus=hbr,addr=0x2"
		monitor "info pci"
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

printf 'cat /myfs/home/test.log\nexit\n' | "$shell" "$D/boot.raw" \
	> "$D/guest.log" 2>&1
passed=$(grep -c '^CHECK PASSED' "$D/guest.log")
failed=$(grep -c '^CHECK FAILED' "$D/guest.log")
complete=$(grep -c '^TEST COMPLETE' "$D/guest.log")
echo "$state elapsed=${elapsed}s mode=$mode" \
	"checks passed=$passed failed=$failed complete=$complete" \
	"load=$(cut -d' ' -f1-3 /proc/loadavg)" | tee "$D/status"
grep -a -E 'virtio_pci|PCI: hotplug: (bridge|added)' "$D/serial.log" | tail -8
[ -z "${KEEP:-}" ] && rm -f "$D"/*.raw
[ $state = shutdown ] && [ "$complete" = 1 ] && [ "$failed" = 0 ]
