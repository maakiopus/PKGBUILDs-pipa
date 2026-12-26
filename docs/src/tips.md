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

Native ARM64 Steam, ARM64 Proton builds, FEX emulation, and Turnip are packaged
directly in `pipa-alarm`:

```bash
sudo pacman -S steam proton-ge proton-cachyos proton-arm fex-emu fex-rootfs
```

Optional packages for per-game tweaks, compositing, overlays, and newer Turnip:

```bash
sudo pacman -S steam-game-launch gamescope mangohud turnip-pipa
```

### Steam and Proton

- **First launch**: Running `steam` invokes `steam-arm-install` if the client is
  not yet in `~/.local/share/Steam/steamrtarm64`. It downloads Valve's ARM64
  runtime and client and bootstraps under Xvfb, which can take several minutes.
- **Display**: Steam requires an X11/XWayland `DISPLAY`. `steam` auto-detects
  the active `/tmp/.X11-unix/X*` socket when launched from an app grid without
  `DISPLAY` set.
- **Proton selection**: `proton-ge` (`Proton-GE ... (ARM64)`) and
  `proton-cachyos` (`Proton-CachyOS ... (ARM64)`) install to
  `/usr/share/steam/compatibilitytools.d/`. The `proton-arm-prep.service` user
  unit automatically symlinks them into
  `~/.local/share/Steam/compatibilitytools.d/` (or run `proton-arm-prep` once).
  Enable one in Steam under **Properties → Compatibility → Force the use of a
  specific Steam Play compatibility tool**.
- **CPU pinning**: `steam` sources `/usr/lib/steam-arm/steam-env` automatically,
  pinning games to the SM8250 big cores (`4,5,6,7`, mask `0xf0`) via
  `STEAM_LAUNCH_WRAPPER_AFFINITY_LIST`, `WINE_CPU_TOPOLOGY`, and
  `PROTON_CPU_TOPOLOGY`.

### FEX x86/x86-64 emulation

`fex-emu` and `fex-rootfs` provide `/usr/share/fex-emu/RootFS/ArchLinux.sqsh`
and use `squashfuse` in userspace. Run standalone x86_64 binaries or an x86_64
shell directly with:

```bash
FEX /bin/uname -a
FEXBash
```

> **Note:** `proton-arm-guestos.service` (which mounts `ArchLinux.sqsh` at
> `/usr/share/guestos/fex-mesa` via kernel `mount -t squashfs`) currently fails
> on `linux-pipa` because `CONFIG_SQUASHFS_ZSTD` is not enabled in the kernel.
> Standalone `FEX` and `FEXBash` use `squashfuse` and are unaffected.

### Per-game launch options

With `steam-game-launch` installed, set a game's Steam launch options to:

```
steam-arm-game-launch %command%
```

It reads `/etc/steam-arm/game-tweaks.json` and `/usr/share/proton-arm/fex-profiles.json`
for per-game FEX profiles (`default`, `fast`, `compatible`), Turnip driver
overrides, and environment variables.

Older `box64` and `mangohud-git` packages are also still available in the
repository.

## Further reading

[rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki) covers
more general pipa topics. The [Arch Wiki](https://wiki.archlinux.org/) covers
anything Arch-specific.
