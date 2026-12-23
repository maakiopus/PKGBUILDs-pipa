# Troubleshooting

> **Related articles:** [Hardware support](hardware.md), [Dual boot](dualboot.md), [Tips and tricks](tips.md)

Begin with the simple checks: boot a current kernel, update the system, and
inspect `dmesg`.

## Sensors stop working after suspend

The sensor stack is stopped and restarted around suspend:
`pipa-sensors-suspend.service` stops the bridge, and
`pipa-sensors-resume.service` restarts it and `iio-sensor-proxy`. Sensors return
on their own. If they do not, restart the services in this order:

```bash
sudo systemctl restart iio-sensor-proxy
sudo systemctl restart hexagonrpcd-sdsp
sudo systemctl restart iio-sensor-proxy
```

To check whether the sensors are producing values:

```bash
monitor-sensor
```

## Audio does not work

- Check that `pipewire` and `wireplumber` are running for the user.
- The device configuration package provides the ALSA UCM profile
  `Xiaomi Pad 6.conf`.
- `alsamixer` and `pavucontrol` display the actual routing.

## Bluetooth does not work

Verify that `bluez`, `bluez-utils` and `bootmac` are installed and enable the
service:

```bash
sudo systemctl enable --now bluetooth
bluetoothctl
```

A `bluez` update has broken Bluetooth on pipa before. Rolling back to an older
version may help.

## DRM services (Netflix, Spotify) fail

The Widevine CDM is not shipped for ARM64 Linux. Install the `widevine` package
from this repository, or use
[Asahi Linux' widevine-installer](https://github.com/AsahiLinux/widevine-installer)
where available. Both only affect Firefox and Chromium-based browsers installed
as system packages, not Flatpaks.

## GNOME Night Light does not work

Fixed in newer GNOME versions. Older releases had nothing to shift the panel
colour with because it has no colour profile; update GNOME if Night Light is
still missing.

## Performance is poor and power profiles are missing

Install `tuned` and `tuned-ppd`.

## GTK/libadwaita applications render incorrectly on new kernels

This is a known GTK/GSK issue on kernels newer than 6.19. Force the legacy
renderer:

```bash
echo "GSK_RENDERER=gl" | sudo tee -a /etc/environment
```

See the
[postmarketOS wiki](https://wiki.postmarketos.org/wiki/Xiaomi_Pad_6_(xiaomi-pipa)#GTK_apps_flicker).

## Docker reports missing iptables

Mostly observed on Fedora:

```bash
sudo alternatives --set iptables /usr/bin/iptables-nft
sudo systemctl restart docker
```

## Fastboot crashes on Windows

`libc++abi: terminating due to uncaught exception ... std::bad_alloc` is a
known platform-tools problem on Windows.

- Use the latest
  [platform-tools](https://developer.android.com/tools/releases/platform-tools)
  from a short path such as `C:\platform-tools`
- Run the terminal as administrator
- Alternatively use WSL, a Linux virtual machine or a Linux live USB
- GUI alternatives: Uotan Toolbox or web fastboot

## The device is stuck in fastboot

Recovery is usually possible without EDL.

1. Download the fastboot stock ROM for pipa from
   [xmfirmwareupdater](https://xmfirmwareupdater.com/archive/miui/pipa) or
   [miuirom.org](https://miuirom.org/tablets/xiaomi-pad-6).
2. Extract it and open `images/`.
3. Locate `gpt_both4.bin` for a broken boot-LUN GPT, or `gpt_both0.bin` to
   restore the stock main-LUN table. They belong to different disks.
4. In fastboot:

```bash
fastboot flash partition:4 gpt_both4.bin
```

or, for a full GPT restore:

```bash
fastboot flash partition:0 gpt_both0.bin
fastboot -w
```

Then flash the stock ROM with `flash_all.sh` and boot Android once before
retrying Linux.

If `partition:4` alone does not recover it, flash the other boot-LUN GPTs from the ROM's `images/` directory:

```bash
fastboot flash partition:1 gpt_both1.bin
fastboot flash partition:2 gpt_both2.bin
fastboot flash partition:3 gpt_both3.bin
fastboot flash partition:5 gpt_both5.bin
```

Do not flash `gpt_both0.bin` unless you intend to restore the stock main LUN and accept the data loss.

If this fails, see [EDL recovery](edl.md).

## External display is not detected

DP alt mode is flaky. Disconnect the monitor from its power supply before connecting the HDMI/DP cable, then reconnect power. This has been reported to make the monitor detectable.

## Camera does not work or the preview is white

- Verify that the user is in the `video` group, then log in again.
- List the detected cameras with `cam -l` (`libcamera-tools`).
- Ensure that `libcamera`, `pipa-camera` and `pipewire-libcamera` are installed
  and up to date.
- A silent white preview usually indicates a dma-heap permission problem.
  Reinstall `pipa-camera` so the udev rules are applied, then reboot.

## Getting help

Ask in [pipa mainline](https://t.me/pipa_mainline) or
[xiaomi_pipa](https://t.me/xiaomi_pipa). Include the model number, what was
flashed, the exact command that failed, and the error text.
