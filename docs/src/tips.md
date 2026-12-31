# Tips and tricks

> **Related articles:** [Gaming and x86 software](gaming.md), [Hardware support](hardware.md), [Troubleshooting](troubleshooting.md), [Package repository](packages.md)

## Use zram instead of swapping to UFS

Compressed RAM swap is faster than UFS and avoids storage writes. Useful on
6 or 8 GB devices.

Install `zram-generator`:

```bash
sudo pacman -S zram-generator
```

`/etc/systemd/zram-generator.conf`:

```ini
[zram0]
zram-size = ram / 2
compression-algorithm = zstd
```

Apply and check:

```bash
sudo systemctl daemon-reload
sudo systemctl start systemd-zram-setup@zram0.service
zramctl
```

For ARMtix (OpenRC, runit, s6, dinit), use `zramen` from the
[ARMtix guide](https://github.com/Neo10e/armtix-xiaomi-pipa/blob/main/guide/tips-and-tricks.md).

## Display rotation and touch

Landscape is default. Set orientation in `/boot/<kernel>/cmdline.txt` (usually
`/boot/linux-pipa/cmdline.txt`):

```
video=DSI-1:panel_orientation=right_side_up
```

| Value | Result |
|---|---|
| `normal` | Portrait |
| `right_side_up` | Landscape (default) |
| `left_side_up` | Landscape, other direction |
| `upside_down` | Upside down |

After editing, run `sudo pipa-boot-update` and reboot. With teto this does not
flash a boot slot. See [Kernel and boot configuration](boot.md).

Console rotation is separate: `fbcon=rotate:N` (0 normal, 1 90°, 2 180°,
3 270°).

SDDM follows the same orientation. `/etc/sddm.conf.d/20-wayland.conf` selects
Wayland, and `/var/lib/sddm/.config/kwinoutputconfig.json` pins rotation and
disables auto-rotate.

For portrait, set `panel_orientation=normal`, delete the KWin output file, and
reboot. In Plasma, turn off auto-rotate under **System Settings → Display and
Monitor** when a keyboard or mouse is attached.

### KDE Plasma

Configure login screen rotation under **Settings → Login Screen → Apply Plasma
Settings**.

[OpenSwipe](https://github.com/itsdestin/openswipe) adds swipe typing and word
suggestions to Plasma's on-screen keyboard. It requires Plasma 6.7+ and
`plasma-keyboard`. The Arch package is x86_64 only; build it from source on
pipa, install `swipe-keyboard`, then run:

```bash
swipe-keyboard enable
```

### GNOME

Useful GNOME extensions:

- [Screen Rotation](https://github.com/shyzus/gnome-shell-extension-screen-autorotate)
  for automatic rotation or a manual toggle
- [GJS OSK](https://github.com/Vishram1123/gjs-osk) for an on-screen keyboard
  (remove it if the Enter key gets stuck)
- [TouchUP](https://github.com/mityax/gnome-extension-touchup) for touch-friendly
  shell elements

## Power and session management

`loginctl` manages power without root:

```bash
loginctl suspend
loginctl reboot
loginctl poweroff
```

Keep user services after logout with `loginctl enable-linger $USER`. Add the
user to the `power` group if power commands are refused.

## Run a script on suspend

Place an executable script in `/usr/lib/systemd/system-sleep/`:

```sh
#!/bin/sh
case $1/$2 in
  pre/*)  echo "Going to $2..." ;;
  post/*) echo "Waking up from $2..." ;;
esac
```

## Deep suspend-to-idle

The pipa kernel has an opt-in deep s2idle mode. It offlines secondary CPUs and
lets the panel and touch controller enter full suspend paths. Fast s2idle keeps
them powered for faster resume.

In 20-minute measurements with Wi-Fi and USB-C Ethernet connected, fast s2idle
used 782 mW and deep s2idle used 515 mW (34% lower).

```bash
echo 1 | sudo tee /sys/power/deep_s2idle   # enable deep s2idle
echo 0 | sudo tee /sys/power/deep_s2idle   # return to fast s2idle
cat /sys/power/deep_s2idle                 # current value
```

The setting resets to `0` at boot. Deep resume is slower; test with
`sudo rtcwake -m mem -s 10` before relying on it overnight.

> **Note:** Stop userspace sleep inhibitors first. If a policy daemon keeps PPS
> active, switch to fixed charging before long suspends.

## Widevine for Firefox and Chromium

The `widevine` package configures the CDM for Firefox and Chromium. It does not
work in Flatpak browsers.

## Dual-boot slot switching

- Linux to Android: `sudo qbootctl -s a`
- Android to Linux: [Boot Control](https://github.com/capntrips/BootControl)
  (root), or `fastboot set_active b` from another machine
- Check: `sudo qbootctl -a`

> **Warning:** `qbootctl` slot switching has bricked devices. Verify the slot
> before confirming, and keep the stock ROM available.

## Further reading

[rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki) covers
more pipa topics. The [Arch Wiki](https://wiki.archlinux.org/) covers
Arch-specific topics.
