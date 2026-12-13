# Minisforum MS-02 Ultra hardware monitor

> This driver is AI-generated. **Use at your own risk.**

`ms02_ec` exposes three fan speeds and two temperatures through Linux hwmon.
It exposes individual PWM controls by default on EC 0.19. Loading the module
leaves the firmware fan settings unchanged. The module checks the DMI product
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

The install target copies the module sources to `/usr/src/ms02_ec-0.2.1`
and runs DKMS for the current kernel. DKMS autoinstall is enabled for future
kernel updates. The module advertises a DMI alias for automatic loading.
For an already installed second kernel, run
`sudo dkms install ms02_ec/0.2.1 -k <kernel-release>` with its release string.

To test a local build without installing it, use `make` and
`sudo insmod ./ms02_ec.ko` in place of the first two commands above.

## CoolerControl and individual fan duty

The driver exposes CPU, SYS Fan1 and SYS Fan2 independently. It leaves
the global profile and stored BIOS curves alone.
Set each of those three **User Mode** fields to **Auto** in **Setup →
Advanced → Hardware Monitor** first. The EC has no known readback for these
control fields. Returning to Auto cannot restore an existing custom setting.

### Test before upgrading

From this repository, build and test temporarily before replacing the
installed DKMS module. Stop any other fan controllers first. Avoid running
the test under heavy load.

```sh
make
sudo systemctl stop coolercontrold
sudo modprobe -r ms02_ec
sudo insmod ./ms02_ec.ko
sudo ./tests/check-fan.sh 1
```

The test requests full CPU fan duty for five seconds, requests Auto on exit,
and displays all three RPM readings. Watch for the selected fan to speed up
and then settle. Fan speed can take longer than five seconds to settle.
Repeat with 2 and 3 individually. If a different fan responds or Auto fails,
stop testing and check the BIOS settings. To return to the installed driver,
unload the test module, run `sudo modprobe ms02_ec`, and restart CoolerControl.

Once verified, run `sudo systemctl start coolercontrold`. The current boot
will use the test module until it is unloaded. CoolerControl should detect
the following controls under `ms02_ec`. Select one fan at a time and
start at a high duty. Avoid automatic fan-stop calibration.

| CoolerControl fan | Duty | Control |
|---|---|---|
| CPU Fan | pwm1 | pwm1_enable |
| SYS Fan1 | pwm2 | pwm2_enable |
| SYS Fan2 | pwm3 | pwm3_enable |

### Upgrade and reload

From the repository root, install the new version and reload the driver
so CoolerControl sees all three channels. No module options are required.

```sh
sudo make install
sudo systemctl stop coolercontrold
sudo modprobe -r ms02_ec
sudo modprobe ms02_ec
sudo systemctl start coolercontrold
```

For monitoring only, load the module with `sudo modprobe ms02_ec pwm=0`.
To keep that choice after reboot, add `options ms02_ec pwm=0` to
`/etc/modprobe.d/ms02-ec.conf`. This mode hides the PWM files and uses
only the firmware EC2R method for readings.

### Semantics and limits

- The [CoolerControl hwmon interface](https://docs.coolercontrol.org/reference/faq)
  uses `pwmN_enable=1` for manual control and 2 for Auto. Value 0 requests
  full cooling. The driver converts 0–255 to the EC's 0–200 scale. It clamps
  manual requests to at least 77/255 (about 30%) by default. This is a
  precaution. The stall threshold is unknown. The load-time `min_pwm`
  parameter adjusts this floor. A stopped fan triggers the guard.
- Writes to `pwmN` in Auto stage the next manual duty. The initial value
  is 255. In Auto, CoolerControl may show 100% as a result. In manual mode,
  it shows the last requested duty after clamping. Only the RPM is measured.
  In a VM, lm-sensors 3.6.2 displayed 128% for 255, while CoolerControl 5.1.1
  interpreted it as 100%. Use CoolerControl or sysfs to check the request.
- Control uses the same PMMT lock as ACPI. The BIOS uses three-byte writes
  with command 0xD5, index, then value. The mode indices are 0x20, 0x30,
  and 0x40. The duty indices are one higher. The driver writes duty first,
  then EC mode 2 for fixed or 0 for Auto. No raw mailbox access is exposed.
- While controlling a fan, the driver checks once per second and requests
  Auto if RPM is unavailable, either temperature is invalid, CPU reaches
  85 °C or System reaches 70 °C. These thresholds are driver choices. A hot
  or invalid temperature blocks entry. It also requests Auto on unload,
  shutdown and suspend. A failed reset is logged. Check temperatures and
  reboot into Setup if recovery fails.
- The EC does not acknowledge the applied duty. Successful writes only
  confirm mailbox transfer. A crashed controller application can leave the
  last duty active while the kernel guard runs. A kernel hang can prevent
  recovery. Check cooling under load before relying on a custom curve.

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

Stop fan controllers and remove any persistent PWM option first.

```sh
sudo modprobe -r ms02_ec
sudo dkms remove ms02_ec/0.2.1 --all
```

The source copy in `/usr/src/ms02_ec-0.2.1` can then be removed.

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


The default QEMU test also captures both mailbox port traces, including
manual duty changes and Auto on unload. Optional cases run with the same
synthetic firmware and do not modify the host.

```sh
TEST=overheat ./tests/qemu.sh
TEST=check ./tests/qemu.sh
TEST=coolercontrol ./tests/qemu.sh
```

The last case needs iproute2 and coolercontrold (tested with 5.1.1).
It creates a fresh configuration in the VM, sets 90%, 75% and 60%,
checks all three controls and verifies Auto after daemon shutdown.
