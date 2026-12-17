#!/bin/sh
# Copyright 2026, RenkuOS contributors.
# Distributed under the terms of the MIT License.
# SPDX-License-Identifier: MIT
# Checks that the default settings files that build_haiku_image put into a
# built image carry the SYS:PACKAGE attribute (<name>-<version> of the package
# they came from), which the package daemon needs to update them later
# (HaikuPorts issue #12890).
#
# Run on Haiku: image_settings_package_attribute_check.sh <haiku image file>
# Prints each settings file with its attribute; exits 0 if all have one.
set -u
image=$1
mountPoint=/tmp/image-settings-check-$$
mkdir -p $mountPoint
device=$(diskimage register "$image" | grep -o '/dev/[^"]*')
[ -n "$device" ] || { echo "could not register $image"; exit 2; }
mount -ro "$device" $mountPoint || { diskimage unregister "$device"; exit 2; }

total=0
missing=0
# etc/, network/ and package-repositories/ are put there by the image
# definition, not extracted from packages. Symlinks can't be tagged on a Linux
# build host (no extended attributes on symlinks); the package daemon tags
# those when it first updates them.
for f in $(find $mountPoint/system/settings -type f ! -path "*/etc/*" \
		! -path "*/network/*" ! -path "*/package-repositories/*"); do
	total=$((total + 1))
	value=$(catattr -d SYS:PACKAGE "$f" 2>/dev/null)
	if [ -z "$value" ]; then
		missing=$((missing + 1))
		echo "MISSING  ${f#$mountPoint}"
	else
		echo "$value  ${f#$mountPoint}"
	fi
done

unmount $mountPoint
diskimage unregister "$device" > /dev/null
rmdir $mountPoint

echo "$total package settings files, $missing without SYS:PACKAGE"
[ $total -gt 0 ] && [ $missing -eq 0 ] && echo PASS && exit 0
echo FAIL
exit 1
