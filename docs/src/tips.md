# Tips and tricks

> **Related articles:** [Hardware support](hardware.md), [Troubleshooting](troubleshooting.md), [Package repository](packages.md)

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

## Gaming and x86 software

Native ARM64 Steam, Proton, FEX, Turnip, and box64 are packaged:

```bash
sudo pacman -S steam proton-ge-dxvk2 proton-cachyos proton-arm fex-emu fex-rootfs box64
```

Optional:

```bash
sudo pacman -S steam-game-launch gamescope mangohud turnip-pipa
```

### Steam and Proton

- **First run**: `steam` runs `steam-arm-install` to download Valve's ARM64
  runtime and client into `~/.local/share/Steam/steamrtarm64` and bootstrap
  under Xvfb (several minutes).
- **Display**: `steam` requires X11/XWayland and auto-detects `/tmp/.X11-unix/X*`
  when `DISPLAY` is unset.
- **Proton**: `proton-arm-prep.service` symlinks `proton-ge` and
  `proton-cachyos` into `~/.local/share/Steam/compatibilitytools.d/` (or run
  `proton-arm-prep` once). Select the tool per game under **Properties →
  Compatibility**.
- **Adreno 650**: Turnip advertises `descriptorIndexing` but not
  `storageBuffer8BitAccess`. DXVK 3 builds, including `proton-ge` 11.19, fail
  to create a Direct3D 11 device. `proton-cachyos` checks
  `descriptorIndexing` when choosing DXVK-Sarek, so set
  `PROTON_DXVK_SAREK=1` explicitly. Steam's `Proton 11.0 (ARM64)` works
  without the override.
- **CPU pinning**: `steam` sources `/usr/lib/steam-arm/steam-env`. On SM8250
  it pins games to the big cores `4,5,6,7` (mask `0xf0`, topology
  `4:4,5,6,7`).

### Running Windows executables

Run a Windows executable outside Steam with Proton, gamescope, and FEX. This
example uses a separate prefix and DXVK-Sarek:

```bash
mkdir -p "$HOME/.local/share/steam-arm/prefixes/example"
export STEAM_COMPAT_CLIENT_INSTALL_PATH="$HOME/.local/share/Steam"
export STEAM_COMPAT_DATA_PATH="$HOME/.local/share/steam-arm/prefixes/example"
cd "$HOME/Documents/example"
PROTON_DXVK_SAREK=1 gamescope --backend wayland -W 1280 -H 720 -r 60 -- \
  /usr/share/steam/compatibilitytools.d/proton-cachyos/proton run ./executable.exe
```

Adjust `-W`, `-H`, and `-r` for the preferred output size and refresh rate.
Run from Plasma Wayland. The prefix is created on first launch.

From Steam, add the executable under **Games → Add a Non-Steam Game** and
select `proton-cachyos` or `Proton 11.0 (ARM64)` under **Properties →
Compatibility**. For `proton-cachyos` with gamescope, use:

```text
PROTON_DXVK_SAREK=1 steam-arm-game-launch gamescope --backend wayland -W 1280 -H 720 -r 60 -- %command%
```

### Linux amd64 binaries

Run an amd64 binary explicitly with FEX or box64:

```bash
FEX /path/to/amd64-binary
box64 /path/to/amd64-binary
```

`FEX` uses `fex-rootfs` and `fex-emu`; `proton-arm-guestos.service` mounts
the rootfs at `/usr/share/guestos/fex-mesa` for Steam's FEX compatibility
tool. `FEXBash` opens an x86_64 shell. `box64` uses host libraries and can run
simpler binaries without the FEX rootfs.

### Game launchers

`proton-run` and `x86-run` (from `steam-game-launch`) run Windows and Linux
x86 games with an installed launch-option menu.

```bash
proton-run ./executable.exe
proton-run --gamescope --mangohud ./executable.exe
proton-run --proton proton11 --prefix example ./executable.exe
x86-run --gamescope ./amd64-binary
x86-run --runner box64 --mangohud ./amd64-binary
```

`proton-run` accepts Windows PE executables, uses Proton-CachyOS (with
`PROTON_DXVK_SAREK=1`) or Steam Proton 11.0, and creates a prefix under
`$HOME/.local/share/steam-arm/prefixes/<name>`. `--prefix` accepts a name or
absolute path. `x86-run` accepts Linux x86/x86_64 binaries and uses FEX or
box64.

With a terminal and no mode options, both commands show available
gamescope/MangoHud combinations for installed tools; non-interactive runs use
the default mode. Gamescope defaults to `--backend wayland`, 1280x720 at
60 Hz; change it with `--resolution` and `--refresh`. `--dry-run` prints the
command, `--menu` forces the menu, and `--help` lists every flag.

When `MANGOHUD_CONFIGFILE` is unset and no user MangoHud configuration exists,
both commands use `/usr/share/steam-game-launch/MangoHud.conf` as the default.
The bundled configuration uses the top-left position and removes the HUD
position and preset switching keybinds.

### Configuring binfmt to auto translate x86_64 binaries

The packages install systemd-binfmt rules:

| Package | Rules |
|---|---|
| `fex-emu` | `/usr/lib/binfmt.d/FEX-x86.conf`, `/usr/lib/binfmt.d/FEX-x86_64.conf` |
| `box64` | `/etc/binfmt.d/box64.conf`, `/etc/binfmt.d/box32.conf` |

With both installed, box64 handles direct amd64 ELF execution first. Explicit
`FEX` and `box64` always use the named emulator.

For automatic FEX execution, disable the box64 rules and restart
`systemd-binfmt`:

```bash
sudo mv /etc/binfmt.d/box64.conf /etc/binfmt.d/box64.conf.disabled
sudo mv /etc/binfmt.d/box32.conf /etc/binfmt.d/box32.conf.disabled
sudo systemctl restart systemd-binfmt
```

No reboot is required. Check with `ls /proc/sys/fs/binfmt_misc`:
`FEX-x86_64` and `FEX-x86` should be present and `box64` absent. Direct amd64
ELF execution then uses FEX. A `box64` upgrade can restore its rules; repeat if
needed.

To restore box64:

```bash
sudo mv /etc/binfmt.d/box64.conf.disabled /etc/binfmt.d/box64.conf
sudo mv /etc/binfmt.d/box32.conf.disabled /etc/binfmt.d/box32.conf
sudo systemctl restart systemd-binfmt
```

### Per-game launch options

Set launch options to:

```text
steam-arm-game-launch %command%
```

This reads `/etc/steam-arm/game-tweaks.json` and
`/usr/share/proton-arm/fex-profiles.json` for FEX profiles (`default`, `fast`,
`compatible`), Turnip overrides, and environment variables. Combine it with the
gamescope and `PROTON_DXVK_SAREK=1` options above for `proton-cachyos`.

## Further reading

[rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki) covers
more pipa topics. The [Arch Wiki](https://wiki.archlinux.org/) covers
Arch-specific topics.
