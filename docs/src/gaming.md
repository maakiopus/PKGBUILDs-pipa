# Gaming and x86 software

> **Related articles:** [Tips and tricks](tips.md), [Hardware support](hardware.md), [Package repository](packages.md)

## Installation

```bash
sudo pacman -S steam proton-cachyos proton-arm fex-emu fex-rootfs box64 \
  steam-game-launch gamescope mangohud turnip-pipa
```

`proton-ge` is packaged, but DXVK 3 fails on Adreno 650. Use `proton-cachyos` with DXVK-Sarek or Steam's `Proton 11.0 (ARM64)`.

## Running Windows applications

`proton-run` runs `.exe` files with `proton-cachyos` (default) or Steam `Proton 11.0 (ARM64)`. Prefixes live in `$HOME/.local/share/steam-arm/prefixes/<name>`.

```bash
proton-run ./executable.exe
proton-run --gamescope --mangohud ./executable.exe
proton-run --proton proton11 --prefix example ./executable.exe
```

## Running Linux x86 applications

`x86-run` runs Linux x86/x86_64 binaries with FEX (default) or box64.

```bash
x86-run ./amd64-binary
x86-run --gamescope --mangohud ./amd64-binary
x86-run --runner box64 ./amd64-binary
```

Both helpers run as the desktop user. In a terminal without mode flags, they show installed gamescope/MangoHud combinations. `--help` lists options; `--dry-run` prints the command. Gamescope defaults to `--backend wayland`, 1280x720 at 60 Hz (`--resolution`, `--refresh`). Without user MangoHud configuration, both use `/usr/share/steam-game-launch/MangoHud.conf` (top-left, `font_scale=1.8`, switching keybinds disabled).

## Steam

1. Launch `steam` once. It downloads the ARM64 runtime into `~/.local/share/Steam/steamrtarm64` under Xvfb; this takes several minutes.
2. Select `proton-cachyos` or `Proton 11.0 (ARM64)` per game under **Properties → Compatibility**.
3. Add `steam-arm-game-launch %command%` under launch options.
4. For `proton-cachyos` with gamescope, use:

   ```text
   PROTON_DXVK_SAREK=1 steam-arm-game-launch gamescope --backend wayland -W 1280 -H 720 -r 60 -- %command%
   ```

Steam requires X11/XWayland and detects `/tmp/.X11-unix/X*` when `DISPLAY` is unset. `steam-arm-game-launch` applies FEX profiles (`default`, `fast`, `compatible`), game tweaks, Turnip overrides, and CPU topology. `steam` sources `/usr/lib/steam-arm/steam-env`, setting SM8250 big cores `4,5,6,7`, affinity `0xf0`, topology `4:4,5,6,7`.

## Compatibility

| Component | Notes |
|---|---|
| `proton-cachyos` | Needs `PROTON_DXVK_SAREK=1`. Turnip reports `descriptorIndexing=true`, so automatic DXVK-Sarek detection does not trigger. |
| Proton 11.0 (ARM64) | Works on Adreno 650 with bundled DXVK. |
| `proton-ge` 11.19 | Fails Direct3D 11 creation: Turnip reports `storageBuffer8BitAccess=false`, required by DXVK 3. |

## Launching manually with Proton

```bash
mkdir -p "$HOME/.local/share/steam-arm/prefixes/example"
export STEAM_COMPAT_CLIENT_INSTALL_PATH="$HOME/.local/share/Steam"
export STEAM_COMPAT_DATA_PATH="$HOME/.local/share/steam-arm/prefixes/example"
cd "$HOME/Documents/example"
PROTON_DXVK_SAREK=1 gamescope --backend wayland -W 1280 -H 720 -r 60 -- \
  /usr/share/steam/compatibilitytools.d/proton-cachyos/proton run ./executable.exe
```

```bash
FEX /path/to/amd64-binary
box64 /path/to/amd64-binary
```

`FEX` uses `fex-rootfs`; `proton-arm-guestos.service` mounts it at `/usr/share/guestos/fex-mesa` for Steam. `FEXBash` opens an x86_64 shell. `box64` uses host libraries. Use `--dry-run` with either helper to print the equivalent command.

## Automatic x86_64 execution with binfmt

`fex-emu` installs `/usr/lib/binfmt.d/FEX-x86.conf` and `FEX-x86_64.conf`; `box64` installs `/etc/binfmt.d/box64.conf` and `box32.conf`. With both installed, box64 handles direct amd64 ELF execution.

1. Disable the box64 rules and restart `systemd-binfmt` to use FEX:

   ```bash
   sudo mv /etc/binfmt.d/box64.conf /etc/binfmt.d/box64.conf.disabled
   sudo mv /etc/binfmt.d/box32.conf /etc/binfmt.d/box32.conf.disabled
   sudo systemctl restart systemd-binfmt
   ```

2. Check `ls /proc/sys/fs/binfmt_misc`: `FEX-x86_64` and `FEX-x86` should be present, with `box64` absent. No reboot is required. A `box64` upgrade can restore its rules.
3. Restore box64 with:

   ```bash
   sudo mv /etc/binfmt.d/box64.conf.disabled /etc/binfmt.d/box64.conf
   sudo mv /etc/binfmt.d/box32.conf.disabled /etc/binfmt.d/box32.conf
   sudo systemctl restart systemd-binfmt
   ```

## See also

- [Tips and tricks](tips.md)
- [Hardware support](hardware.md)
- [rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki)
