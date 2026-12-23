#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #5074, host side: runs DiskProbeStringEditorSaveTest in the guest
# and presses Command+S (Alt+S in QEMU) through QMP while it waits for it.
#
# Usage: string_editor_save_test.sh "<guest ssh command>" <QMP socket>
#	<DiskProbeStringEditorSaveTest path in the guest>
#	[DiskProbe path in the guest]
# Needs socat on the host.

ssh="$1"
qmp="$2"
test="$3"
diskprobe="${4:-/boot/system/apps/DiskProbe}"

output=$(mktemp)
$ssh "$test $diskprobe" < /dev/null > "$output" 2>&1 &
runner=$!

for i in $(seq 60); do
	sleep 1
	grep -q "waiting for Command+S" "$output" && break
	kill -0 $runner 2> /dev/null || break
done
sleep 2
{
	echo '{"execute": "qmp_capabilities"}'
	echo '{"execute": "send-key", "arguments": {"keys": [{"type": "qcode", "data": "alt"}, {"type": "qcode", "data": "s"}]}}'
	sleep 0.5
} | socat - UNIX-CONNECT:"$qmp" > /dev/null

wait $runner
status=$?
cat "$output"
rm -f "$output"
exit $status
