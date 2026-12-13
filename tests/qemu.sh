#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Boot a disposable guest. All module operations take place inside the VM.
set -euo pipefail
cd "$(dirname "$0")/.."
kernel=${1:-$(uname -r)}
image=${2:-/lib/modules/$kernel/vmlinuz}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
root=$work/root
mkdir -p "$root"/{proc,sys,dev,etc/sensors.d,bin}
: > "$root/etc/sensors3.conf"
iasl -p "$work/ec" tests/ec.asl
cp Kbuild ms02_ec.c "$work/"
make -C "/lib/modules/$kernel/build" M="$work" modules
cp "$work/ms02_ec.ko" "$root/"
for tool in bash mount insmod rmmod sensors; do
    binary=$(command -v "$tool")
    cp -L "$binary" "$root/bin/$tool"
    ldd "$binary" | awk '{for (i=1;i<=NF;i++) if ($i ~ /^\//) print $i}' |
        xargs -r cp -L --parents -t "$root"
done

cat > "$root/init" <<'GUEST'
#!/bin/bash
set -eu
export PATH=/bin
[[ $$ == 1 && -f /ms02_ec.ko ]]
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev
trap 'echo b > /proc/sysrq-trigger' EXIT
insmod /ms02_ec.ko
sensors 'ms02_ec-*'
for chip in /sys/class/hwmon/*; do
    if [[ $(<"$chip/name") == ms02_ec ]]; then
        [[ $(<"$chip/fan1_input") == 1279 && $(<"$chip/fan1_label") == 'CPU Fan' ]]
        [[ $(<"$chip/fan2_input") == 1901 && $(<"$chip/fan2_label") == 'SYS Fan1' ]]
        [[ $(<"$chip/fan3_input") == 745 && $(<"$chip/fan3_label") == 'SYS Fan2' ]]
        [[ $(<"$chip/temp1_input") == 48000 && $(<"$chip/temp1_label") == CPU ]]
        [[ $(<"$chip/temp2_input") == 33000 && $(<"$chip/temp2_label") == System ]]
        [[ ! -e $chip/pwm1 ]]
        rmmod ms02_ec
        [[ ! -e $chip ]]
        echo 'MS02 TEST PASSED'
        exit 0
    fi
done
exit 1
GUEST
chmod +x "$root/init"
(cd "$root"; find . -print0 | cpio --null -o -H newc --owner=0:0) > "$work/initrd"
timeout 90 qemu-system-x86_64 -accel tcg -cpu max -m 768 -nodefaults \
    -no-reboot -display none -serial stdio -kernel "$image" -initrd "$work/initrd" \
    -acpitable file="$work/ec.aml" -smbios type=0,version=1.06 \
    -smbios type=1,product=MS-02-Ultra -smbios type=2,product=ARWSA \
    -append 'console=ttyS0 quiet panic=1' | tee "$work/output"
grep -q 'MS02 TEST PASSED' "$work/output"
