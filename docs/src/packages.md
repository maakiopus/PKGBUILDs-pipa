# Package repository

> **Related articles:** [First boot](first-boot.md), [Tips and tricks](tips.md)

The repository is served at <https://alarm.maaki.cc/repo/>.

> **Note:** the old GitHub Pages repository
> (<https://maakiopus.github.io/pipa-alarm/repo/>) is no longer updated.

Add the following section to `/etc/pacman.conf`:

```ini
[pipa-alarm]
SigLevel = Required DatabaseRequired
Server = https://alarm.maaki.cc/repo/
```

The repository is signed. Trust the key once:

```bash
curl -fsSLO https://alarm.maaki.cc/repo/pipa-alarm.gpg
sudo pacman-key --add pipa-alarm.gpg
sudo pacman-key --lsign-key EE38C665B60ABB17D5C225E66609F7308409D3AF
```

Then update the system:

```bash
sudo pacman -Syu
```

`-Syu`, not `-Sy`. Syncing only the database and then installing a package is a
partial upgrade, which is a common way to break an Arch system.

The repository is signed (`SigLevel = Required DatabaseRequired`). Treat it as
any other third-party source: it can change the system.

> **Warning:** Some packages are highly device-specific, especially the
> kernels (`linux-pipa`, `linux-pipa-dev`) and the firmware packages.
> Installing a kernel or device package that does not match the rest of the
> system, or mixing package versions, can leave the tablet unbootable. Update
> the whole system with `pacman -Syu` instead of upgrading single packages,
> and keep a working `boot.img` to fall back to.

## Contents

- `linux-pipa`, `linux-pipa-dev`, `linux-pipa-headers`: kernels and headers.
  Each kernel installs into `/boot/<kernel>/` with only the pipa DTB.
- `linux-firmware-pipa-*`: pipa firmware for adreno, adsp, cdsp, awinic,
  nuvolta, novatek, hexagonfs, slpi and venus
- `device-xiaomi-pipa`: device configuration (ALSA UCM, wireplumber, udev
  rules, sensor services)
- `pipa-kernel-hooks`: pacman hook and `pipa-boot-update` bootloader management. See
  [Kernel and boot configuration](boot.md).
- `teto-boot`: optional teto boot menu for `boot_b` and `teto-config-update` helper
- `uboot-pipa`: optional U-Boot bootloader for `boot_b` and `uboot-flash-bootloader` helper
- `mkbootimg-pipa`, `qbootctl`: boot image and slot utilities
- `bootmac`: Wi-Fi and Bluetooth MAC address handling
- `swclock-offset`: software clock, since pipa's RTC is not writable
- `hexagonrpcd`, `iio-sensor-proxy`: sensor and DSP stack
- `pipewire` and its subpackages, `alsa-card-profiles`, `gst-plugin-pipewire`:
  audio stack
- `pipa-camera`, `pipewire-libcamera`: camera stack
- `pipa-orientation`
- `qcom-va-driver`: hardware video decoding
- `bankstown`
- `widevine`, `box64`, `mangohud`, `mangohud-git`, `llvm-mingw`
- `mesa-pipa`, `turnip-pipa`, `gamescope`: GPU drivers and SteamOS session compositor
- `fex-emu`, `fex-rootfs`: FEX x86/x86-64 emulator and x86_64 Arch rootfs
- `steam`, `steam-game-launch`: native ARM64 Steam client installer/launcher,
  per-game launch wrapper, and standalone `proton-run` / `x86-run` launchers
- `proton-ge-dxvk2`, `proton-cachyos`, `proton-arm`: ARM64 Proton compatibility
  tools and ARM Proton plumbing (`proton-ge-dxvk2` uses DXVK 2.7.1 for Adreno 650)

For missing or outdated packages, open an issue on
[PKGBUILDs-pipa](https://github.com/maakiopus/PKGBUILDs-pipa) or send a pull request to
[PKGBUILDs-pipa](https://github.com/maakiopus/PKGBUILDs-pipa).
