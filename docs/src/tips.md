# Tips and tricks

> **Related articles:** [Hardware support](hardware.md), [Troubleshooting](troubleshooting.md), [Package repository](packages.md)

## Use zram instead of swapping to UFS

Compressed RAM swap is faster than the internal storage and avoids its write
cycles. It is useful on a 6 or 8 GB device.

On pipa-alarm (systemd), use `zram-generator`:

```bash
sudo pacman -S zram-generator
```

`/etc/systemd/zram-generator.conf`:

```ini
[zram0]
zram-size = ram / 2
compression-algorithm = zstd
```

Then reload and start it:

```bash
sudo systemctl daemon-reload
sudo systemctl start systemd-zram-setup@zram0.service
```

Check with `zramctl`.

On ARMtix (OpenRC, runit, s6, dinit) the ARMtix guide uses `zramen` instead.
See the
[ARMtix guide](https://github.com/Neo10e/armtix-xiaomi-pipa/blob/main/guide/tips-and-tricks.md).

## Display rotation and touch

Landscape is the default. The orientation comes from the kernel command line
in `/boot/cmdline.txt`:

```
video=DSI-1:panel_orientation=right_side_up
```

| Value | Result |
|---|---|
| `normal` | Portrait |
| `right_side_up` | Landscape (default) |
| `left_side_up` | Landscape, other direction |
| `upside_down` | Upside down |

After editing, run `sudo flashkernel.sh` and reboot. With teto
(`bootloader=teto`), that command does not flash a boot slot; teto reads
`/boot/cmdline.txt` on the next boot.

The text console is separate: `fbcon=rotate:N` (0 normal, 1 90°, 2 180°,
3 270°).

The login screen follows the same orientation. SDDM runs under Wayland
(`/etc/sddm.conf.d/20-wayland.conf`), and its KWin output file
(`/var/lib/sddm/.config/kwinoutputconfig.json`) pins the rotation and turns
auto-rotate off.

Want portrait? Set `panel_orientation=normal`, delete that KWin output file,
and reboot.

In Plasma, KWin may auto-rotate when a keyboard or mouse is connected. Turn
off auto-rotate under System Settings, Display and Monitor to keep it fixed.

### KDE Plasma

Configure rotation for the login screen under Settings, Login Screen, Apply
Plasma Settings.

[OpenSwipe](https://github.com/itsdestin/openswipe) adds swipe typing and word
suggestions to Plasma's on-screen keyboard. It needs Plasma 6.7 or newer and
`plasma-keyboard`. The Arch package is x86_64 only, so on pipa build it from
source, install the resulting `swipe-keyboard` package, then enable it inside
the Plasma session:

```bash
swipe-keyboard enable
```

### GNOME

GNOME extensions useful on a tablet:

- [Screen Rotation](https://github.com/shyzus/gnome-shell-extension-screen-autorotate)
  for automatic rotation or a manual toggle
- [GJS OSK](https://github.com/Vishram1123/gjs-osk) for a usable on-screen
  keyboard (remove it if the Enter key gets stuck)
- [TouchUP](https://github.com/mityax/gnome-extension-touchup) for touch-friendly
  shell elements

## Power and session management

`loginctl` manages sessions and power without root:

```bash
loginctl suspend
loginctl reboot
loginctl poweroff
```

To keep user services running after logout:

```bash
loginctl enable-linger $USER
```

Add the user to the `power` group if power commands are refused.

## Run a script on suspend

Place an executable script in `/usr/lib/systemd/system-sleep/`:

```sh
#!/bin/sh
case $1/$2 in
  pre/*)  echo "Going to $2..." ;;
  post/*) echo "Waking up from $2..." ;;
esac
```

## Widevine for Firefox and Chromium

Install the `widevine` package from this repository. It configures the CDM for
Firefox and Chromium-based browsers. It does not work for Flatpak browsers.

## Dual-boot slot switching

- Linux to Android: `sudo qbootctl -s a`
- Android to Linux: [Boot Control](https://github.com/capntrips/BootControl)
  app (root), or `fastboot set_active b` from another machine
- Check: `sudo qbootctl -a`

> **Warning:** Switching slots with `qbootctl` has bricked devices. Verify the
> slot before confirming, and keep the stock ROM available.

## Gaming and x86 software

`box64` and `mangohud-git` are available in this repository, but they are old.
For newer builds, see [Pocknix](https://github.com/shuuri-labs/pocknix-os),
which provides packages tuned to the SoC and Linux.

To use its repositories, add this to `/etc/pacman.conf`:

```ini
[pocknix]
SigLevel = Required DatabaseOptional
Server = https://pocknix.shuuri.net/repo/v2/sm8250

[pocknix-shared]
SigLevel = Required DatabaseOptional
Server = https://pocknix.shuuri.net/repo/v2/shared
```

## Further reading

[rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki) covers
more general pipa topics. The [Arch Wiki](https://wiki.archlinux.org/) covers
anything Arch-specific.
