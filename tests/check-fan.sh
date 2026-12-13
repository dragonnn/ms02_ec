#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Supervised test. Ask for full speed briefly, then return one fan to Auto.
set -euo pipefail
if [[ $# != 1 || ! $1 =~ ^[123]$ ]]; then
    echo "Usage: sudo $0 1|2|3" >&2
    exit 1
fi
if command -v systemctl >/dev/null && systemctl is-active --quiet coolercontrold; then
    echo "Stop coolercontrold before testing." >&2
    exit 1
fi
chip=
for path in /sys/class/hwmon/hwmon*; do
    if [[ -r $path/name && $(<"$path/name") == ms02_ec ]]; then
        chip=$path
        break
    fi
done
if [[ -z $chip || ! -w $chip/pwm${1}_enable ]]; then
    echo "Need root and writable ms02_ec PWM controls." >&2
    exit 1
fi
cd "$chip"
for n in 1 2 3; do
    if [[ $(<"pwm${n}_enable") != 2 ]]; then
        echo "Expected all fans in Auto before testing." >&2
        exit 1
    fi
done
mode=pwm${1}_enable
report() {
    printf '%-10s CPU %s RPM   SYS1 %s RPM   SYS2 %s RPM\n' "$1" \
        "$(<fan1_input)" "$(<fan2_input)" "$(<fan3_input)"
}
restore() {
    if ! echo 2 > "$mode" || [[ $(<"$mode") != 2 ]]; then
        echo "Could not restore Auto. Check temperatures and reboot into BIOS." >&2
        exit 1
    fi
}
echo "Testing $(<"fan${1}_label")"
report Before
trap restore EXIT
trap 'exit 1' HUP INT TERM
echo 255 > "pwm$1"
echo 1 > "$mode"
for i in {1..5}; do
    sleep 1
    [[ $(<"$mode") == 1 ]] || { echo "Manual mode ended early." >&2; exit 1; }
    report Full
done
restore
trap - EXIT HUP INT TERM
for i in {1..5}; do
    sleep 1
    report Auto
done
