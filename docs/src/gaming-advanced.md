# Gaming reference

> **Related articles:** [Gaming and x86 software](gaming.md), [Tips and tricks](tips.md)

Reference material for manual launches, compatibility notes, and binfmt setup.

## Compatibility

Turnip on Adreno 650 reports `storageBuffer8BitAccess=false` and `descriptorIndexing=true`. DXVK 3 requires `storageBuffer8BitAccess`, so DXVK 3 titles fail to create a Direct3D 11 device.

- `proton-cachyos` needs `PROTON_DXVK_SAREK=1`. Its automatic check tests `descriptorIndexing`, so it does not select DXVK-Sarek on this GPU.
- Steam's `Proton 11.0 (ARM64)` uses DXVK 2.7.1 and works without an override.
- Upstream `proton-ge` 11.19 uses DXVK 3 and fails. Pocknix's SM8250 `proton-ge-dxvk2` instead pins Valve Proton 11's DXVK 2.7.1 DLLs and removes `d7vk`.

## Manual Proton launch

```bash
mkdir -p "$HOME/.local/share/steam-arm/prefixes/example"
export STEAM_COMPAT_CLIENT_INSTALL_PATH="$HOME/.local/share/Steam"
export STEAM_COMPAT_DATA_PATH="$HOME/.local/share/steam-arm/prefixes/example"
cd "$HOME/Documents/example"
PROTON_DXVK_SAREK=1 gamescope --backend wayland -W 1280 -H 720 -r 60 -- \
  /usr/share/steam/compatibilitytools.d/proton-cachyos/proton run ./executable.exe
```

`proton-run --dry-run` prints the helper equivalent.

## Direct FEX and box64

```bash
FEX /path/to/amd64-binary
box64 /path/to/amd64-binary
```

`FEX` uses `fex-rootfs` and `fex-emu`; `proton-arm-guestos.service` mounts the rootfs at `/usr/share/guestos/fex-mesa` for Steam's FEX compatibility tool. `FEXBash` opens an x86_64 shell. `box64` uses host libraries.

## Steam internals

- `proton-arm-prep.service` links `proton-cachyos` and `proton-ge` into Steam.
- `steam-arm-game-launch` applies FEX profiles (`default`, `fast`, `compatible`) from `/usr/share/proton-arm/fex-profiles.json`, game tweaks from `/etc/steam-arm/game-tweaks.json`, Turnip overrides, and CPU topology.
- `steam` sources `/usr/lib/steam-arm/steam-env`: SM8250 big cores `4,5,6,7`, affinity `0xf0`, topology `4:4,5,6,7`.

## Binfmt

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

- [Gaming and x86 software](gaming.md)
- [Tips and tricks](tips.md)
