# Gaming and x86 software

> **Related articles:** [Tips and tricks](tips.md), [Hardware support](hardware.md), [Package repository](packages.md)

## Installation

```bash
sudo pacman -S steam proton-cachyos proton-arm fex-emu fex-rootfs box64 \
  steam-game-launch gamescope mangohud turnip-pipa
```

## Running Windows applications

Open a terminal in the game directory and run the executable:

```bash
cd ~/Games/Example
proton-run ./game.exe
```

Enable gamescope and MangoHud:

```bash
proton-run --gamescope --mangohud ./game.exe
```

Use Steam's Proton or a named prefix:

```bash
proton-run --proton proton11 --prefix example ./game.exe
```

`proton-run` uses `proton-cachyos` with `PROTON_DXVK_SAREK=1` by default. The prefix is created in `$HOME/.local/share/steam-arm/prefixes/<name>`.

## Running Linux x86 applications

Run a Linux x86/x86_64 binary with FEX:

```bash
x86-run ./program
```

Add gamescope and MangoHud:

```bash
x86-run --gamescope --mangohud ./program
```

Use box64 instead of FEX:

```bash
x86-run --runner box64 ./program
```

## Gamescope and MangoHud

Both helpers accept `--gamescope` and `--mangohud`. Without mode flags in a terminal, they show a menu of installed combinations. `--help` lists every option; `--dry-run` prints the command.

Gamescope defaults to `--backend wayland` at 1280x720 and 60 Hz. Change it with `--resolution WxH` and `--refresh HZ`.

If no MangoHud configuration is set, both helpers use `/usr/share/steam-game-launch/MangoHud.conf`: top-left, `font_scale=1.8`, position and preset keybinds disabled.

## Steam

1. Run `steam` once. It downloads the ARM64 client and runtime into `~/.local/share/Steam/steamrtarm64` under Xvfb; this takes several minutes.
2. Select `proton-cachyos` or `Proton 11.0 (ARM64)` per game under **Properties → Compatibility**.
3. Add `steam-arm-game-launch %command%` under launch options.
4. For `proton-cachyos` with gamescope, use:

   ```text
   PROTON_DXVK_SAREK=1 steam-arm-game-launch gamescope --backend wayland -W 1280 -H 720 -r 60 -- %command%
   ```

Steam requires X11/XWayland and detects `/tmp/.X11-unix/X*` when `DISPLAY` is unset. `proton-arm-prep.service` links system compatibility tools into Steam.

`steam-arm-game-launch` applies FEX profiles (`default`, `fast`, `compatible`) from `/usr/share/proton-arm/fex-profiles.json`, game tweaks from `/etc/steam-arm/game-tweaks.json`, Turnip overrides, and CPU topology. `steam` sources `/usr/lib/steam-arm/steam-env`: SM8250 big cores `4,5,6,7`, affinity `0xf0`, topology `4:4,5,6,7`.

## Compatibility

Turnip on Adreno 650 reports `storageBuffer8BitAccess=false` and `descriptorIndexing=true`. DXVK 3 requires `storageBuffer8BitAccess`, so DXVK 3 titles fail to create a Direct3D 11 device.

| Component | Notes |
|---|---|
| `proton-cachyos` | Needs `PROTON_DXVK_SAREK=1`. Its automatic check tests `descriptorIndexing`, so it does not select DXVK-Sarek on this GPU. |
| Proton 11.0 (ARM64) | Works on Adreno 650 with bundled DXVK 2.7.1. |
| `proton-ge` 11.19 | Upstream build uses DXVK 3 and fails. Pocknix's SM8250 `proton-ge-dxvk2` pins Valve Proton 11's DXVK 2.7.1 and removes `d7vk`. |

## Launching without wrappers

### Launching manually with Proton

```bash
mkdir -p "$HOME/.local/share/steam-arm/prefixes/example"
export STEAM_COMPAT_CLIENT_INSTALL_PATH="$HOME/.local/share/Steam"
export STEAM_COMPAT_DATA_PATH="$HOME/.local/share/steam-arm/prefixes/example"
cd "$HOME/Documents/example"
PROTON_DXVK_SAREK=1 gamescope --backend wayland -W 1280 -H 720 -r 60 -- \
  /usr/share/steam/compatibilitytools.d/proton-cachyos/proton run ./executable.exe
```

`proton-run --dry-run` prints the helper equivalent.

### Direct FEX and box64

```bash
FEX /path/to/amd64-binary
box64 /path/to/amd64-binary
```

`FEX` uses `fex-rootfs` and `fex-emu`; `proton-arm-guestos.service` mounts the rootfs at `/usr/share/guestos/fex-mesa` for Steam's FEX compatibility tool. `FEXBash` opens an x86_64 shell. `box64` uses host libraries.

### Binfmt

| Package | Rules |
|---|---|
| `fex-emu` | `/usr/lib/binfmt.d/FEX-x86.conf`, `/usr/lib/binfmt.d/FEX-x86_64.conf` |
| `box64` | `/etc/binfmt.d/box64.conf`, `/etc/binfmt.d/box32.conf` |

With both installed, box64 handles direct amd64 ELF execution first. Explicit `FEX` and `box64` commands always use the named emulator.

To use FEX for direct execution:

1. Disable the box64 rules and restart `systemd-binfmt`:

   ```bash
   sudo mv /etc/binfmt.d/box64.conf /etc/binfmt.d/box64.conf.disabled
   sudo mv /etc/binfmt.d/box32.conf /etc/binfmt.d/box32.conf.disabled
   sudo systemctl restart systemd-binfmt
   ```

2. Check `ls /proc/sys/fs/binfmt_misc`: `FEX-x86_64` and `FEX-x86` should be present, with `box64` absent. No reboot is required. A `box64` upgrade can restore its rules; repeat the steps if needed.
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
