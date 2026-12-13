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
# SMBIOS type 0, firmware version 1.06, EC release 0.19.
printf '\x00\x18\x00\x00\x01\x02\x00\xe8\x03\x00\x08\x00\x00\x00\x00\x00\x00\x00\x00\x00\x05\x20\x00\x13TEST\0%s\0%s\0\0' \
    1.06 10/28/2026 > "$work/bios"
tools=(bash mount insmod rmmod sensors sleep)
flags=()
case ${TEST:-pwm} in
    pwm) ;;
    check) cp tests/check-fan.sh "$root/check-fan" ;;
    overheat)
        flags=(-D OVERHEAT)
        touch "$root/overheat"
        ;;
    coolercontrol)
        tools+=(coolercontrold ip cat)
        mkdir -p "$root"/{etc/coolercontrol,tmp,run,var/lib/coolercontrol}
        ;;
    *) echo "Unknown test" >&2; exit 1 ;;
esac
iasl "${flags[@]}" -p "$work/ec" tests/ec.asl
cp Kbuild ms02_ec.c "$work/"
make -C "/lib/modules/$kernel/build" M="$work" modules
cp "$work/ms02_ec.ko" "$root/"
for tool in "${tools[@]}"; do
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
if [[ -f /check-fan ]]; then
    insmod /ms02_ec.ko
    bash /check-fan 2
    rmmod ms02_ec
    echo 'MS02 TEST PASSED'
    exit 0
fi
if [[ -f /overheat ]]; then
    insmod /ms02_ec.ko
    for chip in /sys/class/hwmon/*; do
        [[ $(<"$chip/name") == ms02_ec ]] || continue
        echo 1 > "$chip/pwm1_enable"
        echo 204 > "$chip/pwm1"
        sleep 3
        [[ $(<"$chip/pwm1_enable") == 2 ]]
        if echo 1 > "$chip/pwm1_enable" 2>/dev/null; then exit 1; fi
        rmmod ms02_ec
        echo 'MS02 TEST PASSED'
        exit 0
    done
    exit 1
fi
insmod /ms02_ec.ko pwm=0
sensors 'ms02_ec-*'
for chip in /sys/class/hwmon/*; do
    if [[ $(<"$chip/name") == ms02_ec ]]; then
        [[ $(<"$chip/fan1_input") == 1279 && $(<"$chip/fan1_label") == 'CPU Fan' ]]
        [[ $(<"$chip/fan2_input") == 1901 && $(<"$chip/fan2_label") == 'SYS Fan1' ]]
        [[ $(<"$chip/fan3_input") == 745 && $(<"$chip/fan3_label") == 'SYS Fan2' ]]
        [[ $(<"$chip/temp1_input") == 48000 && $(<"$chip/temp1_label") == CPU ]]
        [[ $(<"$chip/temp2_input") == 33000 && $(<"$chip/temp2_label") == System ]]
        [[ ! -e $chip/pwm1 && ! -e $chip/pwm2 && ! -e $chip/pwm3 ]]
        rmmod ms02_ec
        [[ ! -e $chip ]]
        insmod /ms02_ec.ko
        for chip in /sys/class/hwmon/*; do
            [[ $(<"$chip/name") == ms02_ec ]] && break
        done
        [[ $(<"$chip/name") == ms02_ec && ! -e $chip/pwm4 ]]
        for n in 1 2 3; do
            [[ $(<"$chip/pwm${n}_enable") == 2 && $(<"$chip/pwm$n") == 255 ]]
        done
        if [[ -x /bin/coolercontrold ]]; then
            export CC_DBUS=off CC_SERVICE_MANAGER=off CC_SENSORS_DETECT=off
            export CC_TLS=off CC_HOST_IP4=127.0.0.1 CC_HOST_IP6= CC_RUNTIME_DRIVER=epoll
            ip link set lo up
            # Generate fresh defaults inside the VM, then apply known settings.
            coolercontrold >/first.log 2>&1 &
            pid=$!
            sleep 6
            kill -TERM "$pid"
            wait "$pid"
            cat >> /etc/coolercontrol/config.toml <<'CONF'

[device-settings.5487694e0772fd6de403bbe9e4bafbb016e0abf5b5e9a0345a2630f56fd05ed4]
fan1 = { speed_fixed = 90 }
fan2 = { speed_fixed = 75 }
fan3 = { speed_fixed = 60 }
CONF
            coolercontrold >/cc.log 2>&1 &
            pid=$!
            sleep 8
            for n in 1 2 3; do
                [[ $(<"$chip/pwm${n}_enable") == 1 ]]
            done
            [[ $(<"$chip/pwm1") == 230 && $(<"$chip/pwm2") == 191 && $(<"$chip/pwm3") == 153 ]]
            kill -TERM "$pid"
            wait "$pid"
            for n in 1 2 3; do
                [[ $(<"$chip/pwm${n}_enable") == 2 ]]
            done
            rmmod ms02_ec
            echo 'MS02 TEST PASSED'
            exit 0
        fi
        if echo 256 > "$chip/pwm1" 2>/dev/null; then exit 1; fi
        if echo 3 > "$chip/pwm1_enable" 2>/dev/null; then exit 1; fi
        echo 1 > "$chip/pwm1_enable"
        echo 204 > "$chip/pwm1"
        echo 0 > "$chip/pwm1"
        [[ $(<"$chip/pwm1") == 77 && $(<"$chip/pwm2_enable") == 2 ]]
        echo 2 > "$chip/pwm1_enable"
        echo 128 > "$chip/pwm2"
        echo 1 > "$chip/pwm2_enable"
        echo 0 > "$chip/pwm3_enable"
        [[ $(<"$chip/pwm2") == 128 && $(<"$chip/pwm3") == 255 ]]
        [[ $(<"$chip/pwm2_enable") == 1 && $(<"$chip/pwm3_enable") == 0 ]]
        sensors 'ms02_ec-*'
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
    -acpitable file="$work/ec.aml" -smbios file="$work/bios" \
    -chardev file,id=cmd,path="$work/cmd" -device isa-debugcon,chardev=cmd,iobase=0x6c,readback=0 \
    -chardev file,id=data,path="$work/data" -device isa-debugcon,chardev=data,iobase=0x68,readback=0 \
    -smbios type=1,product=MS-02-Ultra -smbios type=2,product=ARWSA \
    -append 'console=ttyS0 quiet panic=1' | tee "$work/output"
grep -q 'MS02 TEST PASSED' "$work/output"

# QEMU captures command and data port writes separately.
commands=$(od -An -tx1 -v "$work/cmd" | tr -d '[:space:]')
data=$(od -An -tx1 -v "$work/data" | tr -d '[:space:]')
echo "EC data trace: $data"
[[ $commands =~ ^(d5)+$ && ${#data} == $((2 * ${#commands})) ]]
case ${TEST:-pwm} in
    pwm) [[ $data == 21c8200221a0213c20003164300241c8400230004000 ]] ;;
    check) [[ $data == 31c830023000 ]] ;;
    overheat) [[ $data == 21c8200221a02000 ]] ;;
    coolercontrol)
        # Channel order can vary between daemon runs.
        [[ $data == *21b4* && $data == *3196* && $data == *4178* ]]
        [[ $data == *2000* && $data == *3000* && $data == *4000* ]]
        ;;
esac
echo 'MS02 PWM TRACE PASSED'
