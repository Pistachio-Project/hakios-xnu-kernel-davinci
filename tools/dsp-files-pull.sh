#!/bin/sh
# The files the audio DSP's sensor domain reads through the application processor (board/adsp.c, boot-arg adsp_fastrpc=4), taken
# from the phone's Android into firmware/BOARD/dsp/, which darwin/userland/root26-darwin.sh puts in the image as /hakios/dsp/ (and
# the kernel serves the DSP read only: its /vendor, /mnt/vendor/persist and /persist, /sys):
#
#   /vendor/etc/sensors                    -> firmware/BOARD/dsp/vendor/etc/sensors      (the whole directory: sns_reg_config, config/*.json)
#   /mnt/vendor/persist/sensors            -> firmware/BOARD/dsp/persist/sensors         (the registry; if it can be read, see below)
#   /sys/devices/soc0/hw_platform          -> firmware/BOARD/dsp/sys/devices/soc0/hw_platform
#   /sys/devices/soc0/platform_version     -> firmware/BOARD/dsp/sys/devices/soc0/platform_version
#
# Only reads, on the phone: "adb pull", "cat", "ls" and, for the persist partition when the shell cannot read it, "tar c" under
# "su -c" if the phone has su (nothing is written to the phone, nothing is changed in it). Nothing here is committed
# (firmware/ is git-ignored: the files are the phone's own).
#
# Other phones may be plugged in: the serial of the phone is REQUIRED (adb devices lists them), and the script does nothing
# without it, nor for a serial adb does not list as a device in the state "device".
#
# usage: tools/dsp-files-pull.sh SERIAL [BOARD]        (BOARD: the directory under firmware/, default davinci)
set -eu
usage() {
	echo "usage: tools/dsp-files-pull.sh SERIAL [BOARD]   (the serial of the phone to read, from 'adb devices'; there is no default)" >&2
	exit 2
}
[ $# -ge 1 ] && [ $# -le 2 ] || usage
serial=$1
board=${2:-davinci}
case "$serial" in
'' | -* | *[!A-Za-z0-9._:-]*) echo "dsp-files-pull: '$serial' is not a serial" >&2; usage ;;
esac
case "$board" in
'' | *[!A-Za-z0-9._-]* | .*) echo "dsp-files-pull: '$board' is not a board name" >&2; usage ;;
esac
# (a phone that is not the one these files are for)
case "$serial" in
0216026b872b3e03) echo "dsp-files-pull: $serial is not the Mi 9T: not touched" >&2; exit 2 ;;
esac
root=$(cd "$(dirname "$0")/.." && pwd)
dst=$root/firmware/$board/dsp
ADB=${ADB:-adb}
phone() { "$ADB" -s "$serial" "$@"; }

state=$("$ADB" devices | awk -v s="$serial" '$1 == s { print $2 }')
[ "$state" = device ] || { echo "dsp-files-pull: '$serial' is not a device adb lists in the state \"device\" (it is: '${state:-absent}')" >&2; exit 1; }
echo "dsp-files-pull: $serial: $(phone shell getprop ro.product.device | tr -d '\r') ($(phone shell getprop ro.product.model | tr -d '\r')); into $dst"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# 1. the sensors' configuration, which the vendor partition has for anybody
[ "$(phone shell 'ls -d /vendor/etc/sensors > /dev/null 2>&1 && echo yes' | tr -d '\r')" = yes ] || { echo "dsp-files-pull: no /vendor/etc/sensors on the phone" >&2; exit 1; }
mkdir -p "$tmp/vendor"
phone pull /vendor/etc/sensors "$tmp/vendor/"
[ -d "$tmp/vendor/sensors" ] || { echo "dsp-files-pull: the pull of /vendor/etc/sensors left nothing" >&2; exit 1; }

# 2. the registry in the persist partition: the shell may not read it, root can
mkdir -p "$tmp/persist"
if [ "$(phone shell 'ls /mnt/vendor/persist/sensors > /dev/null 2>&1 && echo yes' | tr -d '\r')" = yes ]; then
	phone pull /mnt/vendor/persist/sensors "$tmp/persist/" || echo "dsp-files-pull: part of /mnt/vendor/persist/sensors could not be pulled" >&2
elif [ -n "$(phone shell 'command -v su' | tr -d '\r')" ]; then
	echo "dsp-files-pull: /mnt/vendor/persist/sensors is not readable by the shell: read with su (tar, reading only)"
	phone exec-out "su -c 'tar cf - -C /mnt/vendor/persist sensors'" | tar xf - -C "$tmp/persist" ||
		echo "dsp-files-pull: the su read of /mnt/vendor/persist/sensors failed" >&2
else
	echo "dsp-files-pull: /mnt/vendor/persist/sensors is not readable here and there is no su: left out (the sensors have no registry then)" >&2
fi

# 3. the two files of the board the sensors' hub reads from sysfs
mkdir -p "$tmp/sys/devices/soc0"
for f in hw_platform platform_version; do
	phone exec-out "cat /sys/devices/soc0/$f" > "$tmp/sys/devices/soc0/$f" || echo "dsp-files-pull: /sys/devices/soc0/$f not read" >&2
done

# in place, as the DSP's own paths go (the kernel maps /vendor to vendor/, /mnt/vendor/persist and /persist to persist/, /sys to sys/)
mkdir -p "$dst/vendor/etc" "$dst/persist" "$dst/sys/devices/soc0"
rm -rf "$dst/vendor/etc/sensors"
mv "$tmp/vendor/sensors" "$dst/vendor/etc/sensors"
if [ -d "$tmp/persist/sensors" ]; then
	rm -rf "$dst/persist/sensors"
	mv "$tmp/persist/sensors" "$dst/persist/sensors"
fi
for f in hw_platform platform_version; do
	[ ! -s "$tmp/sys/devices/soc0/$f" ] || mv "$tmp/sys/devices/soc0/$f" "$dst/sys/devices/soc0/$f"
done
echo "dsp-files-pull: $(find "$dst" -type f | wc -l) files in $dst"
