# Before you start

> **Related articles:** [Installation guide](install.md), [Dual boot](dualboot.md), [Other distributions](other-distros.md)

Installing Linux on the Xiaomi Pad 6 requires familiarity with a Unix shell,
`fastboot`, and disk partitioning. All data on the device will be erased.

## Requirements

- Xiaomi Pad 6 (`pipa`) with an unlocked bootloader
- A computer running Linux or macOS. Windows can be used, but `fastboot` on
  Windows is unreliable
- [Android platform-tools](https://developer.android.com/tools/releases/platform-tools)
  (`adb`, `fastboot`)
- A USB-C cable that supports data transfer
- A USB keyboard, or the Xiaomi Pad 6 keyboard, for the first boot
- The latest HyperOS fastboot firmware for the device variant
- `boot.img`, `rootfs.img.zst` and `SHA256SUMS` from the
  [latest release](https://github.com/maakiopus/pipa-alarm/releases)

## Downloads

| File | Source |
| ---- | ------ |
| pipa-alarm images (`boot.img`, `rootfs.img.zst`) | [GitHub releases](https://github.com/maakiopus/pipa-alarm/releases) |
| Stock HyperOS fastboot ROM | [xmfirmwareupdater](https://xmfirmwareupdater.com/archive/miui/pipa) or [miuirom.org](https://miuirom.org/tablets/xiaomi-pad-6) |
| TWRP image | [pipa_mainline post](https://t.me/pipa_mainline/27559) |
| `parted` for aarch64 | [pipa_mainline post](https://t.me/pipa_mainline/27563) |
| Android platform-tools | [developer.android.com](https://developer.android.com/tools/releases/platform-tools) |
| Qualcomm EDL tools | [bkerler/edl](https://github.com/bkerler/edl) |

> **Note:** The Telegram links are community-hosted files and can disappear.
> Ask in the support groups if a link stops working.

## Device variants

The model number is printed on the back of the device.

| Region     | Model number |
| ---------- | ------------ |
| Global/EEA | `23043RP34G` |
| China      | `23043RP34C` |
| India      | `23043RP34I` |

Firmware is region-specific. Flashing an image from another region can
permanently damage the device.

## Back up data

Unlocking the bootloader erases the device, and flashing Linux erases it again.
Copy any data that must be preserved to another system first.

## Unlock the bootloader

The unlock procedure is outside the scope of this wiki. It requires a Windows
machine (or a virtual machine with reliable USB passthrough), the Mi Unlock
tool, and a waiting period imposed by Xiaomi. The
[Bootloader Unlock Wall of Shame](https://github.com/zenfyrdev/bootloader-unlock-wall-of-shame/blob/main/brands/xiaomi/README.md)
tracks the current process.

> **Note:** A China model running HyperOS 2 may need to be rolled back to
> HyperOS 1 or MIUI with EDL before it can be unlocked.

> **Tip:** If the tablet still runs MIUI 14 or HyperOS 1, unlock before updating
> to HyperOS. Updating first can make the unlock much harder.

> **Warning:** Unlocking the bootloader erases all data.

## Update the firmware

Before installing Linux, flash the newest official HyperOS fastboot ROM for the
device region. This provides a current bootloader and modem firmware.

1. Download the ROM from
   [xmfirmwareupdater](https://xmfirmwareupdater.com/archive/miui/pipa) or
   [miuirom.org](https://miuirom.org/tablets/xiaomi-pad-6).
2. Extract the archive.
3. Boot the tablet into fastboot mode.
4. Run `./flash_all.sh` (`flash_all.bat` on Windows).

> **Warning:** Do not run `flash_all_lock.sh`. It re-locks the bootloader.

## Boot modes

- **Fastboot**: hold **Volume Down + Power**.
- **Recovery**: hold **Volume Up + Power**. Android only; it stops working once Linux is installed.
- **EDL**: see [EDL recovery](edl.md).

## Terminology

- **Slot a / slot b**: the bootloader keeps two copies of boot-critical
  partitions. Android normally resides on one slot and Linux can reside on the
  other.
- **`boot_ab` / `boot_b`**: `boot_ab` is a fastboot target that writes both
  `boot_a` and `boot_b`. `boot_b` writes slot B only.
- **`dtbo`**: device tree overlay partition. Linux images normally require it
  to be empty.
- **`userdata`**: the main data partition. Flashing a rootfs to it erases
  Android.
- **`super`**: dynamic partition containing the system and vendor images.
- **`qbootctl`**: Linux utility for reading and changing the active slot.

## Recovering from errors

If a step fails, do not reboot. Ask in the
[pipa mainline](https://t.me/pipa_mainline) group first. A device stuck in
fastboot mode is usually recoverable; a device rebooted after an interrupted
partition write often is not.
