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
in `/boot/<kernel>/cmdline.txt` (usually `/boot/linux-pipa/cmdline.txt`):

```
video=DSI-1:panel_orientation=right_side_up
```

| Value | Result |
|---|---|
| `normal` | Portrait |
| `right_side_up` | Landscape (default) |
| `left_side_up` | Landscape, other direction |
| `upside_down` | Upside down |

After editing, run `sudo pipa-boot-update` and reboot. With teto, that command
does not flash a boot slot. See [Kernel and boot configuration](boot.md).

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

## Deep suspend-to-idle

The pipa kernel has an opt-in deep suspend-to-idle mode. It offlines secondary
CPUs during suspend and lets the panel and touch controller enter their full
suspend paths. Fast s2idle keeps the panel and touch powered for a faster
resume.

In 20-minute measurements with Wi-Fi and a USB-C Ethernet adapter connected,
fast s2idle used 782 mW and deep s2idle used 515 mW, about 34% less.

Enable deep mode for subsequent suspends:

```bash
echo 1 | sudo tee /sys/power/deep_s2idle
```

Return to fast s2idle:

```bash
echo 0 | sudo tee /sys/power/deep_s2idle
```

The setting defaults to `0` and resets to `0` at boot. Check the current value
with:

```bash
cat /sys/power/deep_s2idle
```

Deep mode has a slower resume than fast s2idle. Test suspend and wake before
relying on it overnight:

```bash
sudo rtcwake -m mem -s 10
```

> **Note:** The mode does not handle userspace sleep policy. Stop active sleep
> inhibitors before testing suspend, and switch PPS charging to fixed charging
> before long suspends if a policy daemon keeps PPS active.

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

Native ARM64 Steam, Proton, FEX, Turnip, and box64 are packaged in
`pipa-alarm`:

```bash
sudo pacman -S steam proton-ge-dxvk2 proton-cachyos proton-arm fex-emu fex-rootfs
sudo pacman -S box64
```

Optional:

```bash
sudo pacman -S steam-game-launch gamescope mangohud turnip-pipa
```

### Steam and Proton

- **First run**: `steam` runs `steam-arm-install` to fetch Valve's ARM64
  runtime/client into `~/.local/share/Steam/steamrtarm64` and bootstrap under
  Xvfb (takes a few minutes).
- **Display**: `steam` requires X11/XWayland and auto-detects `/tmp/.X11-unix/X*`
  when `DISPLAY` is unset.
- **Proton**: `proton-arm-prep.service` symlinks `proton-ge` and
  `proton-cachyos` into `~/.local/share/Steam/compatibilitytools.d/` (or run
  `proton-arm-prep` once). Enable per game under **Properties → Compatibility**.
- **Adreno 650 compatibility**: Turnip on Adreno 650 does not advertise
  `storageBuffer8BitAccess`. DXVK 3 builds, including `proton-ge`, fail to
  create a Direct3D 11 device. Use Steam's `Proton 11.0 (ARM64)`, or use
  `proton-cachyos` with `PROTON_DXVK_SAREK=1` (DXVK-Sarek).
- **CPU pinning**: `steam` sources `/usr/lib/steam-arm/steam-env` to pin games
  to SM8250 big cores (`4,5,6,7`, mask `0xf0`).

### Running Windows executables

A Windows `.exe` can run outside Steam through Proton, gamescope, and FEX.
The example uses a separate prefix and `proton-cachyos` with DXVK-Sarek:

```bash
mkdir -p "$HOME/.local/share/steam-arm/prefixes/ultrakill"
export STEAM_COMPAT_CLIENT_INSTALL_PATH="$HOME/.local/share/Steam"
export STEAM_COMPAT_DATA_PATH="$HOME/.local/share/steam-arm/prefixes/ultrakill"
cd "$HOME/Documents/ULTRAKILL"
PROTON_DXVK_SAREK=1 gamescope --backend wayland -W 1280 -H 720 -r 60 -- \
  /usr/share/steam/compatibilitytools.d/proton-cachyos/proton run ./ULTRAKILL.exe
```

Change `-W`, `-H`, and `-r` to the preferred output size and refresh rate.
The prefix is created on the first launch. Run the command from the Plasma
Wayland session.

To launch an executable from Steam instead, add it under **Games → Add a
Non-Steam Game** and select `proton-cachyos` or `Proton 11.0 (ARM64)` under
**Properties → Compatibility**. For `proton-cachyos` with gamescope, set the
launch options to:

```text
PROTON_DXVK_SAREK=1 steam-arm-game-launch gamescope --backend wayland -W 1280 -H 720 -r 60 -- %command%
```

### Linux amd64 binaries

Run an amd64 Linux executable explicitly with FEX or box64:

```bash
FEX /path/to/amd64-binary
box64 /path/to/amd64-binary
```

`FEX` uses the packaged `fex-rootfs` and `fex-emu`. `FEXBash` opens an
interactive x86_64 shell. `box64` uses the host libraries and can run simpler
amd64 binaries without the FEX rootfs.

> **Note:** `proton-arm-guestos.service` (kernel `mount -t squashfs` for
> `/usr/share/guestos/fex-mesa`) currently fails on `linux-pipa` because
> `CONFIG_SQUASHFS_ZSTD` is disabled. Standalone `FEX` and `FEXBash` work.

### Automatic binfmt execution

The packages install systemd-binfmt rules:

| Package | Rules |
|---|---|
| `fex-emu` | `/usr/lib/binfmt.d/FEX-x86.conf`, `/usr/lib/binfmt.d/FEX-x86_64.conf` |
| `box64` | `/etc/binfmt.d/box64.conf`, `/etc/binfmt.d/box32.conf` |

With both packages installed, box64 handles direct amd64 ELF execution first.
The explicit `FEX` and `box64` commands always use the named emulator.

To make FEX handle direct amd64 execution automatically, disable the box64
rules and restart `systemd-binfmt`:

```bash
sudo mv /etc/binfmt.d/box64.conf /etc/binfmt.d/box64.conf.disabled
sudo mv /etc/binfmt.d/box32.conf /etc/binfmt.d/box32.conf.disabled
sudo systemctl restart systemd-binfmt
```

No reboot is required. Check the registered handlers with:

```bash
ls /proc/sys/fs/binfmt_misc
```

`FEX-x86_64` and `FEX-x86` should be present and `box64` absent. Direct
execution of an amd64 ELF then uses FEX. A `box64` package upgrade can restore
its rules; disable them again after an upgrade.

To restore box64 as the automatic handler:

```bash
sudo mv /etc/binfmt.d/box64.conf.disabled /etc/binfmt.d/box64.conf
sudo mv /etc/binfmt.d/box32.conf.disabled /etc/binfmt.d/box32.conf
sudo systemctl restart systemd-binfmt
```

### Per-game launch options

With `steam-game-launch`, set a game's launch options to:

```
steam-arm-game-launch %command%
```

Reads `/etc/steam-arm/game-tweaks.json` and `/usr/share/proton-arm/fex-profiles.json`
for FEX profiles (`default`, `fast`, `compatible`), Turnip overrides, and env vars.
Combine it with the gamescope and `PROTON_DXVK_SAREK=1` options above for
`proton-cachyos`.

## Further reading

[rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki) covers
more general pipa topics. The [Arch Wiki](https://wiki.archlinux.org/) covers
anything Arch-specific.
