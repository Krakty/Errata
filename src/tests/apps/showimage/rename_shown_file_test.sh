#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #8524: when the file ShowImage is showing was renamed, the window
# kept the old name in its title, and going to the next and previous file
# never came back to the renamed file.
#
# Runs in the guest: writes four small PPM images into a folder of its own,
# opens the first one in the given ShowImage (from the command line, so
# without a Tracker window to navigate by), renames that file, and reads the
# window title with hey. Then it sends "next file" four times with
# window_message (src/tests/misc) and expects to come back to the renamed
# file.
#
# Usage: rename_shown_file_test.sh [ShowImage path] [window_message path]
# ShowImage must be found by hey under the name of the given file.

showimage="${1:-/boot/system/apps/ShowImage}"
window_message="${2:-window_message}"
name=$(basename "$showimage")
dir=/boot/home/rename_shown_file_test.$$

# prints the title of the window that shows a file of the test folder
title()
{
	for i in 0 1 2 3; do
		hey -t 5 "$name" get Title of Window $i 2> /dev/null \
			| sed -n 's/.*"result" (B_STRING_TYPE) : "\(.*\)"$/\1/p' \
			| grep "^$dir/"
	done | head -1
}

hey -t 5 "$name" quit > /dev/null 2>&1
sleep 1
mkdir -p $dir
for i in 1 2 3 4; do
	{
		printf 'P6\n16 16\n255\n'
		head -c 768 /dev/zero | tr '\0' "$i"
	} > $dir/img$i.ppm
done

"$showimage" $dir/img1.ppm > /dev/null 2>&1 < /dev/null &
sleep 4
opened=$(title)
echo "opened: $opened"

mv $dir/img1.ppm $dir/renamed1.ppm
sleep 2
renamed=$(title)
echo "after the file was renamed: $renamed"

visited=
current=$renamed
for i in 1 2 3 4; do
	"$window_message" "$name" "$current" mFLN > /dev/null
	sleep 2
	current=$(title)
	echo "next: $current"
	visited="$visited $current"
done

hey -t 5 "$name" quit > /dev/null 2>&1
sleep 1
rm -rf $dir

if [ "$opened" != "$dir/img1.ppm" ]; then
	echo "FAIL (the image was not opened)"
	exit 1
fi
if [ "$renamed" != "$dir/renamed1.ppm" ]; then
	echo "FAIL (the title does not follow the new name)"
	exit 1
fi
case "$visited" in
	*img2.ppm*img3.ppm*img4.ppm*renamed1.ppm*)
		echo PASS
		exit 0
		;;
esac
echo "FAIL (next file does not go through img2, img3, img4, renamed1)"
exit 1
