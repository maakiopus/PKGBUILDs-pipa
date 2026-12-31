# Gaming and x86 software

> **Related articles:** [Tips and tricks](tips.md), [Hardware support](hardware.md), [Package repository](packages.md)

## Installation

Install the base stack:

```bash
sudo pacman -S steam proton-cachyos proton-arm fex-emu fex-rootfs \
  box64 steam-game-launch gamescope mangohud turnip-pipa
```

`proton-ge` is packaged, but DXVK 3 fails on Adreno 650. Use `proton-cachyos` with DXVK-Sarek or Steam's `Proton 11.0 (ARM64)`.

## Launcher helpers

`steam-game-launch` provides `proton-run` and `x86-run`. They select installed tools, manage per-game prefixes, and wrap gamescope and MangoHud.

Run Windows executables with `proton-run`:

```bash
proton-run ./executable.exe
proton-run --gamescope --mangohud ./executable.exe
proton-run --proton proton11 --prefix example ./executable.exe
```

Run Linux x86/x86_64 binaries with `x86-run`:

```bash
x86-run ./amd64-binary
x86-run --gamescope --mangohud ./amd64-binary
x86-run --runner box64 ./amd64-binary
```

- `proton-run` uses `proton-cachyos` by default, with `PROTON_DXVK_SAREK=1`. Prefixes live in `$HOME/.local/share/steam-arm/prefixes/<name>`; `--prefix` accepts a name or absolute path. Use `--proton proton11` for Steam Proton.
- `x86-run` uses FEX by default; `--runner box64` selects box64.
- With a terminal and no mode options, both commands show installed gamescope and MangoHud combinations. `--menu` forces the menu; `--dry-run` prints the command.
- Gamescope defaults to `--backend wayland`, 1280x720 at 60 Hz. Change it with `--resolution WxH` and `--refresh HZ`.
- If no MangoHud configuration is set, both commands use `/usr/share/steam-game-launch/MangoHud.conf`: top-left, `font_scale=1.8`, position and preset keybinds disabled.
- Run both commands as the desktop user, not with `sudo`.

## Steam

- The first `steam` launch runs `steam-arm-install`: it downloads the ARM64 client and runtime into `~/.local/share/Steam/steamrtarm64` under Xvfb. This takes several minutes.
- Steam requires X11/XWayland and detects `/tmp/.X11-unix/X*` when `DISPLAY` is unset.
- `proton-arm-prep.service` links system compatibility tools. Select `proton-cachyos` or `Proton 11.0 (ARM64)` per game under **Properties → Compatibility**.
- Add `steam-arm-game-launch %command%` under per-game launch options. It loads FEX profiles (`default`, `fast`, `compatible`) from `/usr/share/proton-arm/fex-profiles.json`, `/etc/steam-arm/game-tweaks.json`, Turnip overrides, and CPU topology.
- For `proton-cachyos` with gamescope:

  ```text
  PROTON_DXVK_SAREK=1 steam-arm-game-launch gamescope --backend wayland -W 1280 -H 720 -r 60 -- %command%
  ```

- `steam` sources `/usr/lib/steam-arm/steam-env`: SM8250 big cores `4,5,6,7`, affinity `0xf0`, topology `4:4,5,6,7`.

## Compatibility

| Component | Notes |
|---|---|
| `proton-cachyos` | Needs `PROTON_DXVK_SAREK=1`. Turnip reports `descriptorIndexing=true`, so automatic DXVK-Sarek detection does not trigger. |
| Proton 11.0 (ARM64) | Works on Adreno 650 with the bundled DXVK. |
| `proton-ge` 11.19 | Fails to create a Direct3D 11 device: DXVK 3 requires `storageBuffer8BitAccess`, which Turnip reports as `false` on Adreno 650. |

## Manual launches

Windows executable outside Steam:

```bash
mkdir -p "$HOME/.local/share/steam-arm/prefixes/example"
export STEAM_COMPAT_CLIENT_INSTALL_PATH="$HOME/.local/share/Steam"
export STEAM_COMPAT_DATA_PATH="$HOME/.local/share/steam-arm/prefixes/example"
cd "$HOME/Documents/example"
PROTON_DXVK_SAREK=1 gamescope --backend wayland -W 1280 -H 720 -r 60 -- \
  /usr/share/steam/compatibilitytools.d/proton-cachyos/proton run ./executable.exe
```

Linux amd64 binaries:

```bash
FEX /path/to/amd64-binary
box64 /path/to/amd64-binary
```

`FEX` uses `fex-rootfs` and `fex-emu`; `proton-arm-guestos.service` mounts the rootfs at `/usr/share/guestos/fex-mesa` for Steam. `FEXBash` opens an x86_64 shell. `box64` uses host libraries and can run simpler binaries without the FEX rootfs.

Use `proton-run --dry-run` or `x86-run --dry-run` to print the equivalent helper command.

## Automatic x86_64 execution with binfmt

| Package | Rules |
|---|---|
| `fex-emu` | `/usr/lib/binfmt.d/FEX-x86.conf`, `/usr/lib/binfmt.d/FEX-x86_64.conf` |
| `box64` | `/etc/binfmt.d/box64.conf`, `/etc/binfmt.d/box32.conf` |

With both installed, box64 handles direct amd64 ELF execution first. Explicit `FEX` and `box64` commands always use the named emulator.

To use FEX for direct execution, disable the box64 rules and restart `systemd-binfmt`:

```bash
sudo mv /etc/binfmt.d/box64.conf /etc/binfmt.d/box64.conf.disabled
sudo mv /etc/binfmt.d/box32.conf /etc/binfmt.d/box32.conf.disabled
sudo systemctl restart systemd-binfmt
```

No reboot is required. `ls /proc/sys/fs/binfmt_misc` should list `FEX-x86_64` and `FEX-x86`, with `box64` absent. A `box64` upgrade can restore its rules; repeat the steps if needed.

To restore box64:

```bash
sudo mv /etc/binfmt.d/box64.conf.disabled /etc/binfmt.d/box64.conf
sudo mv /etc/binfmt.d/box32.conf.disabled /etc/binfmt.d/box32.conf
sudo systemctl restart systemd-binfmt
```

## See also

- [Tips and tricks](tips.md)
- [Hardware support](hardware.md)
- [rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki)
