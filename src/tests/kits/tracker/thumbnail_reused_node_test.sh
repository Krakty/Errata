#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
#
# Haiku ticket #18637: a new file that got the node of a deleted image was
# shown with the deleted image's thumbnail. The thumbnail generator put the
# thumbnail in Tracker's node icon cache, but the image's model did not know
# that its icon came from there, so the entry was not removed with it.
#
# This test runs on the host of a QEMU guest: it controls the guest through
# ssh, takes screen dumps through QMP (qmp_input.py) and reads the icon's
# colours with ImageMagick. It assumes a 1280x800 screen and thumbnails on
# (Tracker's default). The images are made on the host.
#
# Usage: thumbnail_reused_node_test.sh <QMP socket> <ssh command...>
qmp=$1
shift
ssh=("$@")
input() { python3 "$(dirname "$0")/qmp_input.py" "$qmp" "$@"; }
work=$(mktemp -d "${TMPDIR:-$PWD}/thumbnail_reused_node.XXXXXX")
trap 'rm -rf "$work"' EXIT

# A yellow image, and a green one. Their texture keeps the WebP thumbnails
# longer than 256 bytes, which the WebPTranslator could not identify before
# translators/webp-identify-short-file.
magick -seed 7 -size 128x128 plasma:'#ffff00-#c0c000' "$work/yellow.png"
magick -seed 7 -size 128x128 plasma:'#00ff00-#00b000' "$work/green.png"

# Prints "yellow", "green" or the colour of the middle of the first icon in
# a window at 100,100 in icon view (the icon at 130-161, 142-173).
icon_colour() {
	input screendump "$work/screen.ppm"
	sleep 1
	local c
	c=$(magick "$work/screen.ppm" -crop 8x8+142+154 +repage -scale 1x1! \
		-depth 8 txt:- | sed -n 's/^0,0: *(\([0-9,]*\)).*/\1/p')
	local r g b
	IFS=, read -r r g b <<< "$c"
	if [ -z "$b" ]; then
		echo "rgb($c)"
	elif [ "$r" -gt 160 ] && [ "$g" -gt 160 ] && [ "$b" -lt 110 ]; then
		echo yellow
	elif [ "$r" -lt 110 ] && [ "$g" -gt 160 ] && [ "$b" -lt 110 ]; then
		echo green
	else
		echo "rgb($c)"
	fi
}

# Waits up to 10 seconds for the icon to show the given colour (the
# thumbnail is made in the background), prints the last colour seen.
wait_for_colour() {
	local c
	for _ in 1 2 3 4 5; do
		c=$(icon_colour)
		[ "$c" = "$1" ] && break
		sleep 1
	done
	echo "$c"
}

dir=/boot/home/thumbnail_reused_node
"${ssh[@]}" "rm -rf $dir; mkdir $dir; cat > $dir/a.png" < "$work/yellow.png"
"${ssh[@]}" "cd $dir; mimeset -f a.png; open $dir; sleep 2
	hey Tracker set Frame of Window thumbnail_reused_node \
		to 'BRect(100,100,400,300)' > /dev/null"
input key alt-1
first=$(wait_for_colour yellow)
inode=$("${ssh[@]}" "ls -i $dir/a.png" | awk '{ print $1 }')

# Replace the image with another one that gets the same node, twice.
replace() {
	"${ssh[@]}" "cd $dir; rm $1; sync; cat > $2" < "$work/$3.png"
	"${ssh[@]}" "cd $dir; mimeset -f $2"
	"${ssh[@]}" "ls -i $dir/$2" | awk '{ print $1 }'
}
inode2=$(replace a.png b.png green)
second=$(wait_for_colour green)
inode3=$(replace b.png c.png yellow)
third=$(wait_for_colour yellow)

"${ssh[@]}" "hey Tracker quit Window thumbnail_reused_node > /dev/null; rm -rf $dir"
echo "a.png (node $inode) icon: $first; b.png (node $inode2) icon: $second;" \
	"c.png (node $inode3) icon: $third"
if [ "$inode" != "$inode2" ] || [ "$inode" != "$inode3" ]; then
	echo "SKIP: the new files did not get the same node"
	exit 2
fi
if [ "$first" = yellow ] && [ "$second" = green ] && [ "$third" = yellow ]; then
	echo "PASS: each new file shows its own thumbnail"
	exit 0
fi
echo "FAIL: a new file shows the thumbnail of the deleted one"
exit 1
