# Dual boot

> **Related articles:** [Installation guide](install.md), [Troubleshooting](troubleshooting.md)

This guide uses the recommended layout: Android on slot A and Linux on slot B.
Either system can be selected at boot. If your slots are swapped, adjust the
slot letters in the commands below.

This guide first installs Linux on slot B, so you can switch between Android
and Linux with `fastboot set_active`. The optional teto boot menu is recommended
if you want to choose an OS at every boot without switching slots.

- U-Boot as a secondary bootloader, providing UEFI and a boot menu (used by
  Nura/postmarketOS); the packaged `uboot-pipa` build is described in
  [Kernel and boot configuration](boot.md#u-boot).
- teto (`teto-boot`): recommended boot menu for Android and Linux. See
  [Add the teto boot menu](#4-add-the-teto-boot-menu-recommended).
- other bootloaders discussed in the pipa groups; create
  `/boot/.external-bootloader` to stop automatic bootloader management.

> **Warning:** Repartitioning erases all data on the device. Back up first. If a
> command fails, stop and ask in
> [pipa mainline](https://t.me/pipa_mainline). Do not reboot to see what
> happens.

## Requirements

- Xiaomi Pad 6 with an unlocked bootloader
- Computer with `adb` and `fastboot`
- USB-C data cable
- TWRP image for pipa ([rmux's build](https://t.me/pipa_mainline/27559)) and
  aarch64 `parted` ([binary](https://t.me/pipa_mainline/27563))
- The pipa-alarm `boot.img` and `rootfs.img`
- The stock fastboot ROM for the device region, in case recovery is needed

## Slots

- Slot A: Android
- Slot B: Linux

Switching slots:

- From Android (root): [Boot Control](https://github.com/capntrips/BootControl)
- From Linux: `sudo qbootctl -s a` (or `b`)
- From fastboot on another machine: `fastboot set_active a` (safest, but
  requires a second device)
- GUI: [QbootControl](https://github.com/khairul169/qbootctrl-gui)

> **Warning:** `qbootctl` and the GUI have bricked devices by corrupting the
> GPT. Prefer `fastboot set_active`, and keep the stock ROM available before
> switching.

Disable Android OTA updates. Android writes updates to the inactive slot,
which is where Linux resides.

## 1. Prepare Android

1. Enable USB debugging.
2. Reboot to the bootloader: **Volume Down + Power**.
3. Verify that the device is detected:

```bash
fastboot devices
```

## 2. Repartition

Run the commands one at a time, in order.

### Boot TWRP temporarily

```bash
fastboot boot boot-rmux.img
```

Use the actual filename of the TWRP image.

### Push parted

```bash
adb push parted /tmp/parted
adb shell
```

Inside the shell:

```bash
chmod +x /tmp/parted
/tmp/parted /dev/block/sda
```

The prompt changes to `(parted)`.

### Inspect the layout

```text
print
```

Locate the partition named `userdata`. On a stock pipa it is usually partition
34, starting at `11.1GB` and ending near the disk size (`253GB` in the example).
Record its number, start, and end. Stop if these original values differ; do not
apply the example commands to a different layout.

Example:

```text
Number  Start   End     Size    File system  Name      Flags
...
34      11.1GB  253GB   242GB             userdata
```

If `userdata` ends well before the disk size, the device has been
repartitioned before. Stop and verify the layout before changing anything.

### Delete and recreate the partitions

Only continue if the original `userdata` partition is number 34 and its
boundaries match the reference layout above. The new split point below is a
separate choice.

```text
rm 34
```

Answer `yes` to the in-use warning, then `ignore` when parted reports that the
kernel could not be informed of the change. Verify that the correct partition
is being deleted first.

Choose a split point. It becomes both the end of Android's `userdata` and the
start of Linux. The example uses `153GB` (about 100GB for Linux). To leave Linux
about 80GB instead, replace both `153GB` values below with `173GB`.

```text
mkpart userdata ext4 11.1GB 153GB
mkpart linux ext4 153GB 253GB
```

Run these commands one at a time after confirming the original partition number
and boundaries match. Check the new values before pressing Enter; overlapping
partitions can erase Android or make the device unbootable.

Result:

```text
Number  Start   End     Size    File system  Name
34      11.1GB  153GB   142GB   ext4
35      153GB   253GB   100GB   ext4
```

### Optional: EFI system partition

pipa-alarm boots through the Android bootloader with `boot.img`, so no ESP is
required. Add one only for UEFI boot (for example U-Boot) or if you already
have one.

Placement decides what is easy to resize later:

- **ESP last**: the small ESP can be backed up, deleted and recreated whenever
  the Linux partition needs to grow.
- **Linux partition last**: growing the root filesystem is trivial, and the ESP
  stays untouched before it.

Most people resize the root filesystem more often, so Linux last is the safer
default. If you create an ESP, 512 MiB is enough:

```text
mkpart esp fat32 <start> <end>
name <number> esp
set <number> esp on
```

### Name the partitions

```text
name 34 userdata
name 35 linux
```

Fastboot locates partitions by name, so the names matter.

### Exit

```text
quit
exit
adb reboot
```

Boot Android once to confirm that the new layout works before installing
Linux.

## 3. Install Linux

Power off, then hold **Volume Down + Power**.

```bash
fastboot flash boot_b boot.img
fastboot flash linux rootfs.img
fastboot erase dtbo_b
fastboot set_active b
fastboot reboot
```

`linux` is the partition name chosen above. If a different name was used,
substitute it.

`set_active b` is required. Flashing `boot_b` does not change which slot the
bootloader starts.

After the reboot, the device starts Linux directly. Complete
[First boot](first-boot.md) before adding the recommended teto boot menu.

## 4. Add the teto boot menu (recommended)

For dual-boot setups, install teto after completing
[First boot](first-boot.md#6-add-the-teto-boot-menu-recommended-dual-boot-only).
It adds a menu for choosing Android or Linux at boot.

`pipa-kernel-hooks` keeps `/boot/teto/teto.cfg` in sync with the installed
kernels and preserves custom entries. See
[Kernel and boot configuration](boot.md).

## 5. Reverting to Stock

> **Warning:** This restores the stock partition layout and erases all data,
> including Linux. Continue only if you intend to remove the Linux split.

To return to the stock layout:

1. Download and extract the fastboot ROM. Get it from
   [xmfirmwareupdater](https://xmfirmwareupdater.com/archive/miui/pipa) or
   [miuirom.org](https://miuirom.org/tablets/xiaomi-pad-6).
2. From the extracted ROM root, run:

```bash
cd images
fastboot flash partition:0 gpt_both0.bin
cd ..
fastboot -w
./flash_all.sh
```

On Windows, run `flash_all.bat` from the ROM root instead.

This also restores the stock partition table, which is required before
re-locking the bootloader.

## Recovering a corrupted GPT after switching slots

> **Note:** This is fixed in the latest qbootctl. If it still happens, a
> [community post](https://t.me/pipa_mainline/19784) documents a fix, in
> addition to the GPT restore below.

`qbootctl` can corrupt the GPT and leave the device in a fastboot loop. It can
usually be repaired without EDL:

1. Download and extract the fastboot stock ROM. Downloads:
   [xmfirmwareupdater](https://xmfirmwareupdater.com/archive/miui/pipa) or
   [miuirom.org](https://miuirom.org/tablets/xiaomi-pad-6).
2. Open `images/` and locate `gpt_both4.bin`. This is the boot LUN's GPT, a
   different disk from `gpt_both0.bin`.
3. Flash it:

```bash
fastboot flash partition:4 gpt_both4.bin
```

For deeper recovery, see [EDL recovery](edl.md).
