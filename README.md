# Minisforum MS-02 Ultra hardware monitor

`ms02_ec` exposes three fan speeds and two temperatures through Linux hwmon.
It has no PWM or fan control interface. The module checks the DMI product
`MS-02-Ultra`, board `ARWSA`, and BIOS version `1.06` before probing.
A BIOS update that changes this version will disable the driver until the
new firmware interface has been checked and the match updated.

## Install

Use DKMS 3, a C compiler, make, headers for the running kernel, and
`lm_sensors` (Arch Linux package name). Run these commands in the repository
root. Stop any direct EC port probes such as `ectool/fan-test` first and
leave them stopped while the module is loaded. They bypass the ACPI lock.

```sh
sudo make install
sudo modprobe ms02_ec
sensors 'ms02_ec-*'
```

The install target copies the module sources to `/usr/src/ms02_ec-0.1.0`
and runs DKMS for the current kernel. DKMS autoinstall is enabled for future
kernel updates. The module advertises a DMI alias for automatic loading.
For an already installed second kernel, run
`sudo dkms install ms02_ec/0.1.0 -k <kernel-release>` with its release string.

To test a local build without installing it, use `make` and
`sudo insmod ./ms02_ec.ko` in place of the first two commands above.

## Check the readings

Run `watch -n 2 "sensors 'ms02_ec-*'"` to monitor the values.
The hwmon device has `name` equal to `ms02_ec` under `/sys/class/hwmon/hwmon*`.
The channel order follows **Setup → Advanced → Hardware Monitor**.

| Label | Sysfs file | Unit | EC command | Index, high byte first |
|---|---|---|---|---|
| CPU Fan | fan1_input | RPM | 0xD5 | 0x19, 0x18 |
| SYS Fan1 | fan2_input | RPM | 0xD5 | 0x17, 0x16 |
| SYS Fan2 | fan3_input | RPM | 0xD5 | 0x15, 0x14 |
| CPU | temp1_input | millidegrees Celsius | 0xDD | 0x20 |
| System | temp2_input | millidegrees Celsius | 0xDD | 0x21 |

The driver calls `\_SB.PC00.LPCB.H_EC.EC2R(command, index)`. This firmware
method takes the PMMT mutex and uses command port 0x6C and data port 0x68.
Each channel is read on demand and cached for one second, including errors.
The driver checks the fan high byte again to catch a rollover between reads.
It reports zero and all-ones fan readings as unavailable, as the BIOS does.
It also treats temperature bytes 0x00 and 0xFF as unavailable.

If loading or reading fails, check `dkms status`, `sudo dmesg | tail -60`,
and the product, board, and BIOS fields in `/sys/class/dmi/id/`. A missing
EC2R method prevents registration. Firmware may return a byte even after
its internal poll times out, so compare unexpected readings with the BIOS.

## Remove

```sh
sudo modprobe -r ms02_ec
sudo dkms remove ms02_ec/0.1.0 --all
```

The source copy in `/usr/src/ms02_ec-0.1.0` can then be removed.

## Test in QEMU

Run `./tests/qemu.sh` as a regular user on x86-64 Linux. The script uses the
running kernel release and `/lib/modules/<release>/vmlinuz` by default.
Pass a release and optional kernel image path to select another kernel.
It needs matching headers, built-in ACPI and hwmon, module unloading,
SysRq, QEMU with TCG, iasl, cpio, Bash, kmod, mount, and lm-sensors.

The guest boots with a simulated ACPI device that replays a sample from the
MS-02 Ultra. It loads the module, runs sensors, checks the five sysfs labels
and values, then unloads the module and checks removal. No host module is
loaded. This test exercises the Linux interface. Physical EC timings and
firmware behavior still require testing on the machine.
