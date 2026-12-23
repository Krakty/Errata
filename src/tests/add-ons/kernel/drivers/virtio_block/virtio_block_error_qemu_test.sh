#!/bin/bash
# SPDX-License-Identifier: MIT
#
# Host side of virtio_block_error_test: boots a private copy of an image in
# QEMU with virtio-blk disks whose host side fails chosen requests (blkdebug
# error injection, reported to the guest as VIRTIO_BLK_S_IOERR), and checks
# that every failed request comes back as EIO, that requests next to it keep
# working, and that the guest neither panics nor hangs.
#
# usage: virtio_block_error_qemu_test.sh <image> <bfs_shell> <test-binary>
#		<work-dir> [queues [cpus [time-limit-seconds]]]
#
# The guest must run its UserBootscript at boot (nightly images do). Result:
# <work-dir>/{guest.log,serial.log,status}; exit status 0 if all checks of
# the guest script passed and the guest powered off by itself.
#
# The scratch disks:
#	1 (256 MiB)	writes covering 64 MiB, 102 MiB, or any full MiB from 192 MiB
#				on fail; reads covering 128 MiB or 166 MiB fail
#	2 (64 MiB)	every flush fails
set -u

if [ $# -lt 4 ]; then
	echo "usage: $0 <image> <bfs_shell> <test-binary> <work-dir>" \
		"[queues [cpus [time-limit-seconds]]]" >&2
	exit 2
fi
image=$1; shell=$2; test=$3; D=$4
queues=${5:-1}; cpus=${6:-4}; limit=${7:-1200}
name=${GUEST_NAME:-vblk-error-q$queues}

rm -rf "$D"; mkdir -p "$D" || exit 2
cp --reflink=auto --sparse=always "$image" "$D/boot.raw" || exit 2
truncate -s 256M "$D/errors.raw"
truncate -s 64M "$D/flush.raw"

# blkdebug only keeps the rules of the latest event active, so every rule is
# given for each of the events the raw format driver raises.
MiB=2048
rule()
{
	# rule <iotype> [sector]
	for event in read_aio write_aio flush_to_disk; do
		printf '[inject-error]\nevent = "%s"\niotype = "%s"\nerrno = "5"\n' \
			"$event" "$1"
		printf 'once = "off"\nimmediately = "off"\n'
		[ $# -gt 1 ] && printf 'sector = "%s"\n' "$2"
		echo
	done
}
{
	rule write $((64 * MiB))
	rule write $((102 * MiB))
	rule read $((128 * MiB))
	rule read $((166 * MiB))
	i=192
	while [ $i -lt 256 ]; do
		rule write $((i * MiB))
		i=$((i + 1))
	done
} > "$D/errors.conf"
rule flush > "$D/flush.conf"

cat > "$D/UserBootscript" << 'EOF'
#!/bin/sh
exec > /boot/home/test.log 2>&1
T=/boot/home/t/virtio_block_error_test
E=/dev/disk/virtual/virtio_block/1/raw
F=/dev/disk/virtual/virtio_block/2/raw
M=1048576
failed=0
echo "guest start $(date) cpus=$(sysinfo -cpu 2>/dev/null | grep -c 'CPU #')"
uname -a
grep 'virtio_block:' /var/log/syslog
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
note()
{
	# note <description> <command...>: the result is recorded only
	description=$1; shift
	"$@"
	echo "NOTE rc=$?: $description"
	sync
}
resources()
{
	echo "RESOURCES $1: threads $(ps -a | wc -l) sems $(listsem 2>/dev/null | wc -l)"
}

resources before

echo "### single requests"
check "write ok, 4 KiB" $T $E write ok $((1 * M)) 4096 4 1
check "write error, 4 KiB (driver buffer)" $T $E write eio $((64 * M)) 4096 4 1
check "write ok after error" $T $E write ok $((1 * M)) 4096 4 1
check "write error, 1 MiB (locked memory)" $T $E write eio $((64 * M)) $M 4 1
check "write error, unaligned (bounce buffer)" \
	$T $E write eio $((64 * M + 100)) 1000 4 1
check "write ok, unaligned" $T $E write ok $((1 * M + 100)) 1000 4 1
check "write error in second request of 8 MiB" \
	$T $E write eio $((96 * M)) $((8 * M)) 2 1
check "write ok, 8 MiB" $T $E write ok $((8 * M)) $((8 * M)) 2 1
check "write error in a later part of 8 MiB, unaligned" \
	$T $E write eio $((96 * M + 100)) $((8 * M)) 2 1
check "write ok, 8 MiB, unaligned" \
	$T $E write ok $((8 * M + 100)) $((8 * M)) 2 1
check "read ok, 4 KiB" $T $E read ok $((1 * M)) 4096 4 1
check "read error, 4 KiB (driver buffer)" $T $E read eio $((128 * M)) 4096 4 1
check "read ok after error" $T $E read ok $((1 * M)) 4096 4 1
check "read error, 1 MiB (locked memory)" $T $E read eio $((128 * M)) $M 4 1
check "read error, unaligned (bounce buffer)" \
	$T $E read eio $((128 * M + 100)) 1000 4 1
check "read error in second request of 8 MiB" \
	$T $E read eio $((160 * M)) $((8 * M)) 2 1
check "read ok, 8 MiB" $T $E read ok $((8 * M)) $((8 * M)) 2 1
check "read error in a later part of 8 MiB, unaligned" \
	$T $E read eio $((160 * M + 100)) $((8 * M)) 2 1
check "flush ok" $T $E flush ok 0 0 4 1
# (QEMU does not pass a flush on to a disk nothing was written to)
check "write ok on the disk whose flush fails" $T $F write ok $M 4096 4 1
check "flush error" $T $F flush eio 0 0 4 1
check "flush error again" $T $F flush eio 0 0 4 1

echo "### concurrent requests"
i=0
for spec in \
	"$E write ok $((2 * M)) 4096 2000 8" \
	"$E write eio $((64 * M)) 4096 600 8" \
	"$E write eio $((64 * M)) $M 60 4" \
	"$E write eio $((64 * M + 100)) 1000 200 4" \
	"$E write eio $((96 * M)) $((8 * M)) 10 2" \
	"$E write ok $((16 * M)) $M 100 4" \
	"$E write ok $((3 * M + 100)) 1000 300 4" \
	"$E read ok $((40 * M)) 65536 1000 8" \
	"$E read eio $((128 * M)) 4096 600 8" \
	"$E read eio $((128 * M)) $M 60 4" \
	"$E read eio $((128 * M + 100)) 1000 200 4" \
	"$E read eio $((160 * M)) $((8 * M)) 10 2" \
	"$E flush ok 0 0 300 4" \
	"$F flush eio 0 0 600 8" \
	"$F write ok $M 4096 1000 4" \
	"$F read ok $((2 * M)) 65536 500 4"; do
	$T $spec > /tmp/concurrent.$i 2>&1 &
	eval "pid$i=$!"
	i=$((i + 1))
done
count=$i
i=0
while [ $i -lt $count ]; do
	eval "wait \$pid$i"
	rc=$?
	cat /tmp/concurrent.$i
	if [ $rc -ne 0 ]; then
		failed=$((failed + 1))
		echo "CHECK FAILED ($rc): concurrent job $i"
	else
		echo "CHECK PASSED: concurrent job $i"
	fi
	i=$((i + 1))
done
sync

echo "### after the errors: nothing stuck"
check "write ok" $T $E write ok $((1 * M)) 4096 600 8
check "read ok" $T $E read ok $((1 * M)) 4096 600 8
check "flush ok" $T $E flush ok 0 0 16 4
check "write ok, flush disk" $T $F write ok $M 4096 600 8

echo "### BFS on the disk with write errors"
mkdir -p /tmp/e /tmp/f
check "mkfs" mkfs -q -t bfs $E Errors
check "mount" mount -t bfs $E /tmp/e
check "small file" sh -c 'echo hello > /tmp/e/small && sync'
# The writer of data that did not reach the disk must be told, by write(),
# fsync() or close(). Here it is fsync(): write() only fills the file cache
# and close() does not write it back. fsync() reports the error because it
# writes the modified pages itself; pages the page writer has failed on
# before stay modified, so they are written, and fail, again. Nothing
# records a failed write-back with the file, though: a later fsync() of a
# file whose pages got through at another attempt would not know.
check "a file before the failing blocks: no error, reads back" \
	$T /tmp/e/good file ok $((2 * M))
check "a file over the failing blocks: the writer gets EIO" \
	$T /tmp/e/fill file eio $((215 * M))
note "sync" sync
check "small file still reads" grep -q hello /tmp/e/small
note "read the filled file" sh -c 'cat /tmp/e/fill > /dev/null'
check "new file after the errors" sh -c 'echo again > /tmp/e/again && sync'
note "remove the filled file" rm /tmp/e/fill
check "unmount" unmount /tmp/e
note "checkfs" checkfs -c $E

echo "### BFS on the disk whose flush fails"
note "mkfs" mkfs -q -t bfs $F Flush
note "mount" mount -t bfs $F /tmp/f
# Only the flush fails on this disk, the data arrives. BFS does not flush
# the drive in fsync() at present; once it does, fsync() has to fail here.
# Either is accepted, but data whose fsync() succeeded must read back.
check "a file: fsync ok or EIO, and what was acknowledged reads back" \
	$T /tmp/f/file file any $((16 * M))
note "sync" sync
note "unmount" unmount /tmp/f

echo "### after the file systems: nothing stuck"
check "write ok" $T $E write ok $((1 * M)) 4096 100 4
check "flush error" $T $F flush eio 0 0 4 1

resources after
echo "### syslog:"
grep -i -E 'panic|ASSERT|virtio_block.*(error|fail|still|pending)' \
	/var/log/syslog | tail -30
echo "CHECKS FAILED: $failed"
echo "TEST COMPLETE $(date)"
sync
shutdown -q
EOF

{
	echo "mkdir /myfs/home/t"
	echo "cp :$test /myfs/home/t/virtio_block_error_test"
	echo "chmod 755 /myfs/home/t/virtio_block_error_test"
	echo "rm /myfs/home/config/settings/boot/UserBootscript"
	echo "cp :$D/UserBootscript /myfs/home/config/settings/boot/UserBootscript"
	echo "chmod 755 /myfs/home/config/settings/boot/UserBootscript"
	echo "sync"
	echo "exit"
} | "$shell" "$D/boot.raw" > "$D/inject.log" 2>&1

bootdev=${BOOT_DEVICE:-virtio-blk-pci,num-queues=$queues}
qemu-system-x86_64 -name "$name" -machine q35,accel=kvm -cpu host -m 2G \
	-smp "$cpus" \
	-drive "file=$D/boot.raw,format=raw,if=none,id=d0" \
	-device "$bootdev,drive=d0" \
	-drive "file=blkdebug:$D/errors.conf:$D/errors.raw,format=raw,if=none,id=d1,cache=writeback,werror=report,rerror=report" \
	-device "virtio-blk-pci,drive=d1,num-queues=$queues" \
	-drive "file=blkdebug:$D/flush.conf:$D/flush.raw,format=raw,if=none,id=d2,cache=writeback,werror=report,rerror=report" \
	-device "virtio-blk-pci,drive=d2,num-queues=$queues" \
	-nic none -display none -vga std -serial "file:$D/serial.log" \
	-monitor "unix:$D/monitor.sock,server=on,wait=off" \
	-pidfile "$D/qemu.pid" -daemonize || { echo "qemu failed" > "$D/status"; exit 2; }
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

printf 'cat /myfs/home/test.log\nexit\n' | "$shell" "$D/boot.raw" \
	> "$D/guest.log" 2>&1
passed=$(grep -c '^CHECK PASSED' "$D/guest.log")
failed=$(grep -c '^CHECK FAILED' "$D/guest.log")
complete=$(grep -c '^TEST COMPLETE' "$D/guest.log")
echo "$state elapsed=${elapsed}s queues=$queues cpus=$cpus" \
	"checks passed=$passed failed=$failed complete=$complete" \
	"load=$(cut -d' ' -f1-3 /proc/loadavg)" | tee "$D/status"
[ -z "${KEEP:-}" ] && rm -f "$D"/*.raw
[ $state = shutdown ] && [ "$complete" = 1 ] && [ "$failed" = 0 ]
