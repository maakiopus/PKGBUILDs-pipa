# Xiaomi Pad 6 (Pipa) **A**rch**L**inux **ARM**

This wiki documents the installation and operation of Arch Linux ARM
(ALARM) on the Xiaomi Pad 6 (codename `pipa`), using the **pipa-alarm**
package repository and its prebuilt images.

The project publishes two kinds of artifacts:

- **Packages** at <https://alarm.maaki.cc/repo/>
- **Images** on the [releases page](https://github.com/maakiopus/pipa-alarm/releases):
  `boot.img`, `rootfs.img.zst`, and a combined `base.img.zst`

<div class="downloads">
<a href="https://github.com/maakiopus/pipa-alarm/releases/latest">Get Images</a>
</div>

The material is community-maintained and provided without warranty. An
incorrect step can render the device unbootable.

## Status

Everything works on the device, with caveats. See
[Hardware support](hardware.md) for the detailed per-component status.

| Feature | Status | Notes |
|---|---|---|
| Display, brightness, GPU | Working | Dual-DSI panel, KTZ8866 backlight, Adreno 650 |
| Wi-Fi, Bluetooth, USB | Working | `ath11k`, `btqca`, `dwc3` |
| Charging, battery, storage | Working | PMIC glink, fuel gauge, UFS 3.1 |
| Suspend and resume | Working | s2idle |
| Touchscreen and pen | Usable | NT36523; pen shares the controller |
| Speakers and microphone | Usable | AW88261 amps, WCD938x codec |
| Cameras | Usable | OV13B10 and HI846, software ISP, limited quality |
| Sensors | Usable | SSC through ADSP, `iio-sensor-proxy` |
| DisplayPort | Partial | Flaky output |

## Installation

- [Before you start](basics.md)
- [Installation guide](install.md)
- [Dual boot](dualboot.md)
- [First boot](first-boot.md)

## Maintenance

- [Package repository](packages.md)
- [Hardware support](hardware.md)
- [Troubleshooting](troubleshooting.md)
- [Tips and tricks](tips.md)

## Project

- [Other distributions](other-distros.md)
- [Credits](credits.md)

## Support

- pipa mainline: <https://t.me/pipa_mainline>
- general pipa: <https://t.me/xiaomi_pipa>

## Contributing

The source of this wiki is the `docs/` directory of the
[pipa-alarm repository](https://github.com/maakiopus/pipa-alarm). Build it with
`mdbook build docs` or `docs/build.sh`. The output is written to `wiki/`.
