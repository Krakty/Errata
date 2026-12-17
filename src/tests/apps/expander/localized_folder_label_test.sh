#!/bin/sh
# SPDX-License-Identifier: MIT
# Ticket #7506: with translated folder names, Expander's destination panel
# named the current folder by its on-disk name ("Select 'home'...") while the
# panel itself shows the translated name ("Home" in German).
#
# Host-driven: switches the guest to German with translated application and
# folder names, opens the given Expander on an archive in the home folder,
# clicks "Ziel" (destination) with the USB tablet (QMP input-send-event) and
# reads the label of the panel's "Select current" button with hey. The
# locale settings are restored afterwards.
#
# Usage: localized_folder_label_test.sh "<guest ssh command>" <QMP socket>
#	<Expander path in the guest>
# The guest screen must be 1280x800 with a USB tablet; needs socat on the
# host.

ssh="$1"
qmp="$2"
expander="${3:-/boot/system/apps/Expander}"

qmp()
{
	{
		echo '{"execute": "qmp_capabilities"}'
		for command in "$@"; do
			echo "$command"
			sleep 0.1
		done
		sleep 0.2
	} | socat - UNIX-CONNECT:"$qmp" > /dev/null
}

click()
{
	x=$(($1 * 32767 / 1279))
	y=$(($2 * 32767 / 799))
	qmp "{\"execute\": \"input-send-event\", \"arguments\": {\"events\": [{\"type\": \"abs\", \"data\": {\"axis\": \"x\", \"value\": $x}}, {\"type\": \"abs\", \"data\": {\"axis\": \"y\", \"value\": $y}}]}}"
	sleep 0.3
	qmp '{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": true}}]}}' \
		'{"execute": "input-send-event", "arguments": {"events": [{"type": "btn", "data": {"button": "left", "down": false}}]}}'
}

# Locale settings: preferred language "de", translated folder names on.
german='SE1GMQAAAAABAAAA////////////////////////////////mwAAAAcAAAAFAAAABgAAAAQAAAAA
AAAAAQAAAP////8BAAwAUlRTQwEAAAAHAAAAAAAAAAMAAAABAAsAUlRTQwQAAAAUAAAAEwAAAAIA
AAABAAsAUlRTQwQAAAAUAAAAMgAAAP////8DAA8ARVRZQgEAAAABAAAAUQAAAAUAAAADACAATE9P
QgEAAAABAAAAYQAAAP////8BAAkAUlRTQwEAAAAHAAAAggAAAP////8DAAgATE9PQgEAAAABAAAA
kgAAAP////9jb252ZW50aW9ucwADAAAAZW4AZGF0ZUZvcm1hdAABAAAAAAEAAAAAAQAAAAABAAAA
AHRpbWVGb3JtYXQAAQAAAAABAAAAAAEAAAAAAQAAAAB1c2UyNEhvdXJDbG9jawAAdXNlU3RyaW5n
c0Zyb21QcmVmZXJyZWRMYW5ndWFnZQAAbGFuZ3VhZ2UAAwAAAGRlAGZpbGVzeXMAAQ=='

settings="/boot/home/config/settings/Locale settings"
archive=/boot/home/localized_folder_label_test.zip

echo "$german" | $ssh "hey Expander quit > /dev/null 2>&1; sleep 1;
	cp '$settings' /boot/home/locale_settings.test;
	base64 -d > '$settings';
	echo test > /boot/home/localized_folder_label_test.txt;
	cd /boot/home && zip -q $archive localized_folder_label_test.txt;
	$expander $archive > /dev/null 2>&1 < /dev/null & sleep 3;
	hey Expander set Frame of Window 0 to 'BRect(50,50,483,207)' > /dev/null;
	sleep 1"

# "Ziel" (destination) opens the folder panel in /boot/home
click 100 137
sleep 2

label=$($ssh "hey Expander get Label of View directoryButton of Window 1" \
	< /dev/null | sed -n 's/.*"result" (B_STRING_TYPE) : "\(.*\)"/\1/p')

$ssh "hey Expander quit > /dev/null 2>&1; sleep 1;
	kill \$(pidof Expander) > /dev/null 2>&1;
	cp /boot/home/locale_settings.test '$settings';
	rm -f /boot/home/locale_settings.test $archive \
		/boot/home/localized_folder_label_test.txt" < /dev/null

echo "button label in the destination panel of /boot/home: $label"
case "$label" in
	"'home' "*)
		echo "FAIL: the panel shows the folder as 'Home', the button says 'home'"
		exit 1
		;;
	"'Home' "*)
		echo PASS
		exit 0
		;;
esac
echo "FAIL: unexpected label"
exit 1
