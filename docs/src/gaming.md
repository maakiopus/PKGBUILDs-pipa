# Gaming and x86 software

> **Related articles:** [Tips and tricks](tips.md), [Hardware support](hardware.md), [Package repository](packages.md)

Native ARM64 Steam, Proton, FEX, box64, gamescope, and MangoHud are packaged.

## Installation

```bash
sudo pacman -S steam proton-cachyos proton-arm fex-emu fex-rootfs box64 \
  steam-game-launch gamescope mangohud turnip-pipa
```

`proton-ge` is also packaged, but DXVK 3 fails to create a Direct3D 11 device on Adreno 650; see [Compatibility](#compatibility).

## Launcher helpers

`proton-run` and `x86-run` from `steam-game-launch` are the recommended entry points. Run them as the desktop user, not with `sudo`.

```bash
proton-run ./executable.exe
proton-run --gamescope --mangohud ./executable.exe
proton-run --proton proton11 --prefix example ./executable.exe
x86-run ./amd64-binary
x86-run --gamescope --mangohud ./amd64-binary
x86-run --runner box64 ./amd64-binary
```

- `proton-run` runs Windows PE executables with `proton-cachyos` (sets `PROTON_DXVK_SAREK=1`) or Steam `Proton 11.0 (ARM64)`. Prefixes use `$HOME/.local/share/steam-arm/prefixes/<name>` by default; `--prefix` accepts a name or absolute path.
- `x86-run` runs Linux x86/x86_64 binaries with FEX or box64.
- With a terminal and no mode options, both show installed gamescope/MangoHud combinations; flags select a mode without prompting.
- Common flags: `--gamescope`, `--mangohud`, `--resolution WxH`, `--refresh HZ`, `--gamescope-backend`, `--menu`, `--dry-run`, and `--help`.
- Gamescope defaults to `--backend wayland`, 1280x720 at 60 Hz.
- When `MANGOHUD_CONFIGFILE` and user MangoHud configuration are absent, both use `/usr/share/steam-game-launch/MangoHud.conf`: top-left, `font_scale=1.8`, position/preset switching keybinds disabled.

## Steam

- First launch runs `steam-arm-install`, downloading Valve's ARM64 runtime and client into `~/.local/share/Steam/steamrtarm64` under Xvfb. This takes several minutes.
- Steam requires X11/XWayland and detects `/tmp/.X11-unix/X*` when `DISPLAY` is unset.
- `proton-arm-prep.service` links `proton-cachyos` and `proton-ge` into Steam. Select the tool per game under **Properties → Compatibility**: `proton-cachyos` or `Proton 11.0 (ARM64)`.
- Add `steam-arm-game-launch %command%` in per-game launch options. It applies FEX profiles from `/usr/share/proton-arm/fex-profiles.json` (`default`, `fast`, `compatible`), `/etc/steam-arm/game-tweaks.json`, Turnip overrides, and CPU topology settings.
- For `proton-cachyos` with gamescope:

```text
PROTON_DXVK_SAREK=1 steam-arm-game-launch gamescope --backend wayland -W 1280 -H 720 -r 60 -- %command%
```

- `steam` sources `/usr/lib/steam-arm/steam-env`: SM8250 big cores `4,5,6,7`, affinity `0xf0`, topology `4:4,5,6,7`.

## Compatibility

| Component | Notes |
|---|---|
| `proton-cachyos` | Works with `PROTON_DXVK_SAREK=1`. Turnip reports `descriptorIndexing=true`, so the automatic DXVK-Sarek check does not trigger; the helper sets the override explicitly. |
| Proton 11.0 (ARM64) | Works on Adreno 650 with its bundled DXVK. |
| `proton-ge` 11.19 | Fails to create a Direct3D 11 device: Turnip on Adreno 650 reports `storageBuffer8BitAccess=false`, which DXVK 3 requires. |

## Manual launches

Windows executable outside Steam, using the equivalent of `proton-run`:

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

`FEX` uses `fex-rootfs` and `fex-emu`; `proton-arm-guestos.service` mounts the rootfs at `/usr/share/guestos/fex-mesa` for Steam's FEX compatibility tool. `FEXBash` opens an x86_64 shell. `box64` uses host libraries and can run simpler binaries without the FEX rootfs.

Use `x86-run` or `proton-run --dry-run` to print an equivalent command.

## Automatic x86_64 execution with binfmt

| Package | Rules |
|---|---|
| `fex-emu` | `/usr/lib/binfmt.d/FEX-x86.conf`, `/usr/lib/binfmt.d/FEX-x86_64.conf` |
| `box64` | `/etc/binfmt.d/box64.conf`, `/etc/binfmt.d/box32.conf` |

With both installed, box64 handles direct amd64 ELF execution first. Explicit `FEX` and `box64` always use the named emulator.

For automatic FEX execution, disable the box64 rules and restart `systemd-binfmt`:

```bash
sudo mv /etc/binfmt.d/box64.conf /etc/binfmt.d/box64.conf.disabled
sudo mv /etc/binfmt.d/box32.conf /etc/binfmt.d/box32.conf.disabled
sudo systemctl restart systemd-binfmt
```

No reboot is required. Check `ls /proc/sys/fs/binfmt_misc`: `FEX-x86_64` and `FEX-x86` should be present and `box64` absent. A `box64` upgrade can restore its rules; repeat the steps if needed.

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
