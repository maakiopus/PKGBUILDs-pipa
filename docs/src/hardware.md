# Hardware support

> **Related articles:** [Troubleshooting](troubleshooting.md), [Other distributions](other-distros.md)

This page summarizes hardware support on pipa. Status depends on the kernel
and firmware, and changes over time. The camera and audio notes below reflect
the current packages in
[PKGBUILDs-pipa](https://github.com/maakiopus/PKGBUILDs-pipa).

## Device

| Specification | Value |
| ------------- | ----- |
| SoC | Qualcomm Snapdragon 870 (SM8250-AC) |
| CPU | Octa-core Kryo 585: 1x3.2 GHz, 3x2.42 GHz, 4x1.80 GHz |
| GPU | Adreno 650 |
| Display | 11.0 inch IPS LCD, 1800x2880, 144 Hz |
| Memory | 6 or 8 GB |
| Storage | 128 or 256 GB (UFS 3.1) |
| Original software | Android 13 (MIUI 14) |

Specifications from the [Nura wiki](https://wiki.nura.eco/wiki/Xiaomi_Pad_6_(xiaomi-pipa))
(the renamed postmarketOS wiki) and its archived upstream page.

The Notes column lists the kernel driver behind each subsystem. SM8250 SoC
support is upstream in the mainline kernel. Pipa-specific pieces, such as the
device tree, panel driver and sensor glue, live in the
[pipa-mainline](https://github.com/pipa-mainline/linux) tree.

## Summary

| Subsystem | Status | Mainline | Notes |
| --------- | ------ | -------- | ----- |
| Display | Working | Pipa-specific | `drm_msm` (MDSS/DPU/DSI 7nm PHY) drives the dual-DSI panel; Novatek NT36532 panel driver |
| Brightness | Working | Yes | Kinetic KTZ8866 backlight driver |
| Touchscreen and pen | Usable | With patches | `nt36523-spi`; the pen uses the same controller |
| GPU | Working | Yes | Adreno 650 through `drm_msm`/Freedreno |
| Hardware video decode | Usable | With patches | Venus firmware with the `qcom-va-driver` userspace driver |
| USB host/client | Working | Yes | `dwc3-qcom` plus QMP and QUSB2 PHYs |
| DP alt mode | Partial | Yes | msm DP driver with the QMP combo PHY; output is flaky |
| UFS | Working | Yes | `ufs_qcom` with the QMP UFS PHY |
| Charging | Working | Yes | `pmic_glink` and the `qcom_smb5` charger |
| Fast charging | Working | Yes | approximately 10 W observed; bq2597x fast-charge controller |
| Battery status | Working | Yes | `qcom_battmgr` and the fuel gauge |
| Suspend/sleep | Working | Yes | s2idle |
| Wi-Fi | Working | Yes | `ath11k_pci`/`ath11k`; QCA6390-family firmware from the pipa firmware packages |
| Bluetooth | Working | Yes | `btqca` and `hci_uart`; service must be enabled |
| Speakers | Usable | With patches | SM8250 sound card with LPASS/QDSP6, WCD938x codec and AW88261 amplifiers; UCM plus PipeWire DSP chain |
| Microphone | Usable | With patches | top-side microphones through the WCD938x codec |
| Rear camera | Usable | With patches | `qcom_camss` and `i2c_qcom_cci`, `ov13b10` sensor, libcamera softISP, CN3927 VCM autofocus; usable, limited quality |
| Front camera | Usable | With patches | `hi846` sensor through the same CAMSS path; usable, limited quality |
| Camera flash | Working | Yes | PMIC `white:flash` LED, udev rule sets group access |
| Accelerometer | Usable | With patches | SSC sensors through ADSP (`qcom_q6v5_adsp`) and `iio-sensor-proxy` |
| Ambient light | Usable | With patches | same sensor stack |
| Hall sensor | Working | Yes | magnetic cover detection |
| Xiaomi keyboard | Working | Yes | USB HID; NFC does not work (the tablet has none, the keyboard case may) |
| Xiaomi pen | Usable | With patches | through the touch controller, including charging |
| Sensors after suspend | Usable | With patches | `pipa-sensors-suspend.service` stops the bridge; `pipa-sensors-resume.service` restarts it and `iio-sensor-proxy` |

Status: **Working** means no known issues, **Usable** means it works with
limitations or rough edges, and **Partial** means limited or unreliable.

Mainline: **Yes** means the driver is upstream. **With patches** means
upstream drivers plus pipa patches or userspace glue. **Pipa-specific** means
the driver is out-of-tree in the pipa kernel.

## Display

pipa ships with one of two panels, CSOT or Tianma. The variant is visible in the kernel command line:

```bash
grep -o 'msm_drm[^ ]*' /proc/cmdline
```

- CSOT: `qcom,mdss_dsi_m82_42_02_0b_dual_dphy_video`
- Tianma: `qcom,mdss_dsi_m82_36_02_0a_dual_dphy_video`

Both panel firmware files are included in the image (`nt36532_csot.bin`,
`nt36532_tianma.bin`). The backlight is a Kinetic KTZ8866.

## Audio

The codec drives four speaker channels (`FL`, `FR`, `RL`, `RR`) over TDM at
48 kHz, 16-bit. The ALSA UCM profile exposes them as a four-channel `Speaker`
device.

The user does not talk to the raw device. WirePlumber renames it to
`Raw Speaker Device (do not use)` and inserts a PipeWire filter chain
(`/usr/share/pipa-audio/pipa-audio.json`) that presents a normal stereo sink
called `Pipa Speakers`. The chain:

- applies a gain stage
- limits and clips the output
- widens the stereo image with a mid/side stage (side gain +15%)
- duplicates left and right onto the four speaker channels

Relevant commits in `PKGBUILDs-pipa`: `3f209f21` (PipeWire DSP chain and
four-channel mapping), `1c2cc1e6` (four-corner routing), `e7d988e7` (mid/side
width).

The microphone captures two channels at 44.1 kHz from the top-side microphones.

## Camera

Both sensors run through libcamera's software ISP (softISP) on the GPU. The
kernel side is the Qualcomm CAMSS and CCI pair with the OV13B10 and HI846
sensor drivers. The `libcamera` package carries the softISP autofocus patch,
GPU statistics, and defect pixel correction, which is enabled by default.

`pipa-camera` installs per-sensor tuning files under
`/usr/share/libcamera/ipa/softisp/` (`ov13b10.yaml`, `hi846.yaml`) and the udev
rule for camera permissions. The rear sensor has a calibrated polynomial
lens-shading correction.

`pipa-camera-app` is a GTK4 client with photo and video capture, Off/Auto/On/
Torch flash modes, zoom and manual controls, Fill/Fit viewfinder, and capture
metadata written to the PNG.

Image quality is usable but limited. The softISP path is slower and simpler
than a hardware ISP, low light is noisy, and the front sensor is the weaker of
the two. This is a limitation of the current software stack.

## Connectivity

Wi-Fi uses `ath11k` with the QCA6391 firmware. `bootmac` derives stable
Wi-Fi and Bluetooth MAC addresses from the device serial number.

Bluetooth works after enabling the service:

```bash
sudo systemctl enable --now bluetooth
```

## Power and storage

Charging and battery reporting work through the PMIC glink stack. Fast
charging has been measured at approximately 10 W. Suspend and resume work, but
the sensor stack can need a moment afterwards. See
[Troubleshooting](troubleshooting.md).

## Sensors

The accelerometer, ambient light sensor and hall sensor work through
`hexagonrpcd` and `iio-sensor-proxy`. Around suspend,
`pipa-sensors-suspend.service` stops the sensor bridge and
`pipa-sensors-resume.service` restarts it together with `iio-sensor-proxy`. If
the sensors remain unavailable, restart the services manually.

## Additional sources

- [PKGBUILDs-pipa commit history](https://github.com/maakiopus/PKGBUILDs-pipa)
- [rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki)
- [ARMtix guide](https://github.com/Neo10e/armtix-xiaomi-pipa)
- [postmarketOS wiki](https://wiki.postmarketos.org/wiki/Xiaomi_Pad_6_(xiaomi-pipa))
