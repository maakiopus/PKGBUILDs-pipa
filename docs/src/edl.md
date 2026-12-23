# EDL recovery

> **Related articles:** [Troubleshooting](troubleshooting.md), [Dual boot](dualboot.md), [Before you start](basics.md)

EDL (Emergency Download) is Qualcomm's low-level USB mode, identified by USB ID
`05c6:9008`. It runs before the bootloader and can write raw storage. It is the
last resort when fastboot no longer works.

> **Warning:** EDL writes raw partitions. A wrong loader, LUN or partition name
> can permanently destroy the device. Read the whole page before writing
> anything.

## Entering EDL

The usual Qualcomm combination is **Volume Up + Volume Down + Power** while
connected over USB. If fastboot still works, `fastboot oem edl` is more
reliable. The screen stays black in EDL; confirm the mode on the computer:

```bash
lsusb | grep 05c6:9008
```

If the device is completely dead, EDL can be forced with the mainboard test
points, which requires opening the tablet. See
[this post](https://t.me/mipad6/139392) in the AOSP group.

## Firehose loader

The firehose loader (`prog_firehose_*.elf`) is signed for the device's PK hash.
A loader from another device, even one with the same SoC, fails authentication.

Possible sources:

- [Xiaomi Pad 6 AOSP group post](https://t.me/mipad6/137728):
  `prog_ufs_firehose_sm8250_ddr_5.elf` (722.9 KB, tagged `#patched_firehose`)
- The stock EDL/service firmware for pipa, for the device region. Fastboot ROMs
  do not always contain a loader.
- The pipa Telegram groups ([pipa mainline](https://t.me/pipa_mainline),
  [xiaomi_pipa](https://t.me/xiaomi_pipa)). They are the usual place for community loaders, but they
  are not publicly searchable.
- Do not use "universal" loaders from random download sites.

## Tools

- [bkerler/edl](https://github.com/bkerler/edl): Python, Linux/macOS/Windows
- [edl-ng](https://github.com/strongtz/edl-ng): newer alternative
- Windows: MiFlash with the EDL ROM. A copy of
  [MiFlash 2017.04.25](https://t.me/mipad6/138549) (45.9 MB zip) is posted in
  the Xiaomi Pad 6 AOSP group. The
  [patched MiFlash](https://xdaforums.com/t/patched-miflash-for-poco-f3-edl-flash-no-internet-required.4723044/)
  and Renate's EDL.exe are the no-authorization routes described in the
  [EDL access thread](https://xdaforums.com/t/complete-edl-access-thanks-to-renate.4729287/),
  which lists the Xiaomi Pad 6 as a supported device.
- Windows drivers for the 9008 mode are posted in the same group:
  [driver.zip](https://t.me/mipad6/24153) (16.7 MB) and
  [MiUsbDriver.exe](https://t.me/mipad6/24152) (881.5 KB).

## Basic flow

Read the partition table first:

```bash
edl printgpt --memory=ufs
```

Dump the LUNs before writing anything:

```bash
edl rl dumps --memory=ufs --skip=userdata --genxml
```

Restoring is done with the stock EDL firmware, either through MiFlash
(`rawprogram*.xml`, `patch*.xml`) or:

```bash
edl qfil rawprogram0.xml patch0.xml images/
```

Then leave EDL:

```bash
edl reset
```

Use the exact rawprogram and patch files that belong to your device and region.

## Getting help

Your mileage may vary. Good luck.
