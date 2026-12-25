# EDL recovery

> **Related articles:** [Troubleshooting](troubleshooting.md), [Dual boot](dualboot.md), [Before you start](basics.md)

EDL (Emergency Download) is Qualcomm's USB recovery mode (`05c6:9008`). It runs
before the bootloader and writes raw storage. Use it only after fastboot
recovery fails.

> **Warning:** A wrong loader, LUN or partition name can permanently destroy
> the device. Read this page before writing.

## Before you begin

### Try fastboot first

Most slot-switch failures recover with the stock GPTs. Do not use EDL while
fastboot still works.

> **Note:** Older `qbootctl` versions and some GUI front ends have corrupted
> the GPT; see [qbootctl#4](https://github.com/linux-msm/qbootctl/issues/4). The
> latest repository release has not caused issues so far. Prefer
> `fastboot set_active a` (or `b`) from another machine, or
> [Boot Control](https://github.com/capntrips/BootControl).

1. Get the stock GPT binaries from
   [fastboot-fix.zip](https://t.me/pipa_mainline/34622) or the official fastboot
   ROM's `images/` directory
   ([xmfirmwareupdater](https://xmfirmwareupdater.com/archive/miui/pipa),
   [miuirom.org](https://miuirom.org/tablets/xiaomi-pad-6)).
2. Enter fastboot (**Volume Down + Power**) and check detection:

   ```bash
   fastboot devices
   ```

3. Run `flash_all_except_lun0` from
   [fastboot-fix.zip](https://t.me/pipa_mainline/34622). It restores stock
   firmware and LUN 1-5 GPTs, leaving LUN 0 intact.

   > **Warning:** `flash_all.sh` / `flash_all.bat` restores stock partitioning
   > and erases the Linux split.

4. If that fails, flash the boot-LUN GPTs directly:

   ```bash
   fastboot flash partition:1 gpt_both1.bin
   fastboot flash partition:2 gpt_both2.bin
   fastboot flash partition:3 gpt_both3.bin
   fastboot flash partition:4 gpt_both4.bin
   fastboot flash partition:5 gpt_both5.bin
   ```

   `partition:N` is the UFS LUN, not a partition number. LUN 4 is the boot LUN;
   LUN 0 holds `userdata` and `linux`. Do not flash `gpt_both0.bin` unless you
   want to remove the `linux` split.
5. If fastboot still fails, continue with EDL.

### Install the tools

Install [bkerler/edl](https://github.com/bkerler/edl):

```bash
git clone https://github.com/bkerler/edl
cd edl
git submodule update --init --recursive
pip3 install .
```

On Arch, install `android-tools python python-pip git xz` first, then stop
ModemManager:

```bash
sudo systemctl stop ModemManager
```

Alternatives: [edl-ng](https://github.com/strongtz/edl-ng). On Windows, use
[MiFlash 2017.04.25](https://t.me/mipad6/138549) or the
[patched MiFlash](https://xdaforums.com/t/patched-miflash-for-poco-f3-edl-flash-no-internet-required.4723044/)
and [EDL.exe](https://xdaforums.com/t/complete-edl-access-thanks-to-renate.4729287/).
Windows 9008 drivers: [driver.zip](https://t.me/mipad6/24153),
[MiUsbDriver.exe](https://t.me/mipad6/24152).

### Obtain a firehose loader

The loader is signed for the device's PK hash. Use the pipa loader from the
[Xiaomi Pad 6 AOSP group](https://t.me/mipad6/137728):
`prog_ufs_firehose_sm8250_ddr_5.elf` (722.9 KB, `#patched_firehose`).

Fallbacks: stock EDL firmware for your region, or the
[pipa mainline](https://t.me/pipa_mainline) / [xiaomi_pipa](https://t.me/xiaomi_pipa)
groups. Do not use random "universal" loaders.

If autodetection fails, add the loader to every command:

```bash
edl <command> --loader=prog_ufs_firehose_sm8250_ddr_5.elf --memory=ufs
```

## Usage

### Enter EDL mode

Connect USB and use one of:

- **Volume Up + Volume Down + Power**
- From fastboot: `fastboot oem edl`
- From Android with USB debugging: `adb reboot edl`
- Dead device: mainboard test points, requires opening the tablet; see
  [this post](https://t.me/mipad6/139392)

The screen stays black. Check detection:

```bash
lsusb | grep 05c6:9008
```

### Back up partitions

> **Note:** Recovering from a `qbootctl` slot switch? Skip to
> [Flash GPT binaries](#flash-gpt-binaries).

Read the partition table first:

```bash
edl printgpt --memory=ufs
```

Random active flags on unrelated partitions mean the GPT is corrupted. Dump the
GPTs and small partitions:

```bash
edl rl dumps --memory=ufs --skip=userdata,linux --genxml
```

Remove `linux` from `--skip` to include the Linux root filesystem. The `dumps`
directory contains `gpt_mainN.bin`, `gpt_backupN.bin`, partition images and
`rawprogram*.xml` files. If a command fails, reset and re-enter EDL:

```bash
edl reset
```

### Flash GPT binaries

Get `gpt_bothN.bin` from
[fastboot-fix.zip](https://t.me/pipa_mainline/34622) or the stock fastboot ROM
([xmfirmwareupdater](https://xmfirmwareupdater.com/archive/miui/pipa),
[miuirom.org](https://miuirom.org/tablets/xiaomi-pad-6)). Each file contains
the primary and backup GPT for one LUN. On pipa, sectors are 4096 bytes: primary
is the first 6 sectors, backup is the last 5.

> **Warning:** Do not run `edl w gpt gpt_bothN.bin`. `edl w gpt` writes from
> sector 0, so the backup copy would overwrite the first partition. Split the
> file first.

For LUN 4 (the boot LUN):

```bash
dd if=gpt_both4.bin of=gpt_main4.bin bs=4096 count=6
dd if=gpt_both4.bin of=gpt_backup4.bin bs=4096 skip=6 count=5
```

A stock `gpt_both4.bin` is 45056 bytes (6 + 5 sectors). If sizes differ, stop
and check the firmware variant. Write the primary GPT:

```bash
edl w gpt gpt_main4.bin --memory=ufs --lun=4
```

Note the total sector count from:

```bash
edl printgpt --memory=ufs --lun=4
```

Write the backup GPT at `sectors - 5` (replace `TOTAL_SECTORS` with the hex
value after `sectors:0x`):

```bash
edl ws $((0x<TOTAL_SECTORS> - 5)) gpt_backup4.bin --memory=ufs --lun=4
```

Repeat for each damaged boot LUN (1-5) with its `gpt_bothN.bin` and `--lun=N`.

For LUN 0, only if returning to the factory Android layout:

```bash
dd if=gpt_both0.bin of=gpt_main0.bin bs=4096 count=6
dd if=gpt_both0.bin of=gpt_backup0.bin bs=4096 skip=6 count=5
edl w gpt gpt_main0.bin --memory=ufs --lun=0
```

Then write the LUN 0 backup GPT the same way. Flashing `gpt_both0.bin` removes
the `linux` partition; back up Linux data first.

Leave EDL:

```bash
edl reset
```

GPT restore does not restore firmware or boot images. Afterwards, flash the
stock fastboot ROM (`flash_all_except_lun0` keeps the split; `flash_all.sh`
restores full stock) or reinstall [pipa-alarm](install.md).

### Restore full stock firmware

Use the EDL package's `rawprogram` and `patch` XML files for your device and
region:

```bash
edl qfil rawprogram0.xml patch0.xml images/ --memory=ufs
```

This rewrites the whole partition table and firmware, and erases the Linux
split.

## Troubleshooting

- **Device not detected:** check `lsusb | grep 05c6:9008`; stop
  `ModemManager`; install the 9008 driver on Windows.
- **Loader fails:** pass `--loader=prog_ufs_firehose_sm8250_ddr_5.elf` and verify
  the file is the patched pipa loader.
- **Command fails or device disconnects:** run `edl reset`, re-enter EDL and
  retry.
- **Still boots only to fastboot:** reflash the stock ROM with
  `flash_all_except_lun0`, or use `edl qfil`.

Still stuck? Ask in [pipa mainline](https://t.me/pipa_mainline) or
[xiaomi_pipa](https://t.me/xiaomi_pipa) with the exact command, error text and
`edl printgpt --memory=ufs` output.

## See also

- [qbootctl issue #4](https://github.com/linux-msm/qbootctl/issues/4)
- [bkerler/edl](https://github.com/bkerler/edl)
- [fastboot-fix.zip: stock GPTs and repair script](https://t.me/pipa_mainline/34622)
- [Stock pipa fastboot ROMs on xmfirmwareupdater](https://xmfirmwareupdater.com/archive/miui/pipa)
- [Stock pipa fastboot ROMs on miuirom.org](https://miuirom.org/tablets/xiaomi-pad-6)
- [Patched pipa loader](https://t.me/mipad6/137728)
