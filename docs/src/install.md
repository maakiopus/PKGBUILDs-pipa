# Installation guide

> **Related articles:** [Before you start](basics.md), [Dual boot](dualboot.md), [First boot](first-boot.md), [Troubleshooting](troubleshooting.md)

This page describes a single-boot installation of pipa-alarm, replacing
Android. For a configuration that keeps Android, see [Dual boot](dualboot.md).

> **Warning:** Your warranty is now void. I am not responsible for bricked
> devices, dead SD cards, thermonuclear war, or you getting fired because the
> alarm app failed. Do some research before flashing. YOU are choosing to make
> these modifications, and if you point the finger at me for messing up your
> device, I will laugh at you.

## Download the images

Download `boot.img`, `rootfs.img.zst`, `SHA256SUMS` and optionally
`base.img.zst` from the
[latest base release](https://github.com/maakiopus/pipa-alarm/releases).

Verify the checksums and decompress the root filesystem:

```bash
sha256sum -c --ignore-missing SHA256SUMS
zstd -d rootfs.img.zst
```

`--ignore-missing` allows the check to pass when the optional `base.img.zst`
was not downloaded.

`base.img.zst` is a combined GPT image containing the boot and root filesystem
partitions. It is intended for tools that require a disk image.

> **Warning:** Never flash `base.img` over a running device. Flash the boot and
> rootfs images to their respective partitions.

## Flash the images

1. Power off the device.
2. Hold **Volume Down + Power** until the fastboot screen appears.
3. Verify that the device is detected:

```bash
fastboot devices
```

No output indicates a driver, cable or port problem. Resolve it before
continuing.

4. Flash the images:

```bash
fastboot flash boot_ab boot.img
fastboot flash userdata rootfs.img
fastboot erase dtbo
fastboot reboot
```

If fastboot rejects `dtbo`, use `fastboot erase dtbo_ab`.

`boot_ab` writes both boot slots, so the active slot does not matter for a
single-boot installation.

> **Note:** The first boot takes several minutes. It ends at a console, not a
> desktop. Log in as `root` with the default password `root`, then change it.
> See [First boot](first-boot.md).

> **Warning:** `fastboot flash userdata` erases Android and all of its data.

## Contents of the image

The root filesystem contains Arch Linux ARM and the pipa packages from this
repository: kernel, firmware, device configuration, audio, camera and sensor
stack. It is a base system without a desktop environment.

## Boot failures

- Confirm that `rootfs.img` was flashed, not `rootfs.img.zst`.
- Confirm that `dtbo` was erased.
- Re-flash `boot.img` to the slot the device boots from: `boot_ab` for a
  single-boot installation, `boot_b` for the Android/Linux split.
- On Windows, errors such as `std::bad_alloc` usually come from platform-tools.
  Update it, run from a short path such as `C:\platform-tools`, or use Linux,
  WSL or a live USB.
- See [Troubleshooting](troubleshooting.md) for recovery procedures.
