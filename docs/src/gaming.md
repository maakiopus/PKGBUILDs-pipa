# Gaming and x86 software

> **Related articles:** [Gaming reference](gaming-advanced.md), [Tips and tricks](tips.md), [Hardware support](hardware.md), [Package repository](packages.md)

`steam-game-launch` provides two launchers: `proton-run` for Windows executables and `x86-run` for Linux x86/x86_64 binaries. They handle prefixes, installed Proton/FEX tools, gamescope, and MangoHud.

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

Steam requires X11/XWayland and detects `/tmp/.X11-unix/X*` when `DISPLAY` is unset.

## Known limitations

On Adreno 650, `proton-ge` (upstream DXVK 3) fails to create a Direct3D 11 device. Use the default `proton-run` setup or Steam's `Proton 11.0 (ARM64)`. See [Compatibility](gaming-advanced.md#compatibility) for details.

For manual commands, FEX/box64 details, Steam internals, and binfmt setup, see [Gaming reference](gaming-advanced.md).

## See also

- [Tips and tricks](tips.md)
- [Hardware support](hardware.md)
- [rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki)
