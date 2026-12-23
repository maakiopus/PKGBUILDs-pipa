# Other distributions

> **Related articles:** [Before you start](basics.md), [Hardware support](hardware.md), [Credits](credits.md)

Linux on pipa is not a single project. Several distributions have ports, each
with its own kernel, images and limitations. The table is compiled from
[rr1111's pipa-linux-wiki](https://rr1111.github.io/pipa-linux-wiki) and the
[ARMtix guide](https://github.com/Neo10e/armtix-xiaomi-pipa). Project status
changes quickly; verify it at the source.

Usability is beginner / packages / stability, from rr1111's wiki and
indicative only. `?` means unknown.

| Distribution | Base | Status | Usability | Images | Notes |
| ------------ | ---- | ------ | --------- | ------ | ----- |
| [Pocketblue](https://github.com/pocketblue/pocketblue) | Fedora Atomic | Active | 5/5 · 4.5/5 · 5/5 | Yes | Immutable, atomic updates, own wiki, flash script, UEFI + GRUB |
| [Fedora by rr1111](https://github.com/rr1111/pipa-fedora-builder-43) | Fedora | Active | 4/5 · 5/5 · 4/5 | Yes | KDE, Plasma Mobile, GNOME or TTY; `user`/`147147`, `root`/`fedora`; dnf kernel updates write the active slot; `widevine-installer` |
| [ARMtix by Neo10e](https://github.com/Neo10e/armtix-xiaomi-pipa) | Artix | Active | 2/5 · 3/5 · ? | Yes | OpenRC, runit, s6 or dinit; root/`armtix`; manual resize, network and keyring setup; AURIS |
| [Nura (postmarketOS)](https://wiki.nura.eco/wiki/Xiaomi_Pad_6_(xiaomi-pipa)) | Alpine | Active | 4/5 (systemd) · ? · 2/5 | pmbootstrap | Renamed from postmarketOS in 2026; selectable init and desktop; U-Boot as a secondary bootloader provides UEFI |
| [pipa-alarm](https://github.com/maakiopus/pipa-alarm) | ALARM | Semi-active | 3/5 · 3/5 · ? | Yes | This project |
| [Fedora by PipaDB](https://github.com/PipaDB/fedora-xiaomi-pipa) | Fedora | Semi-active | - | Yes | Older Fedora images |
| [Void by userg0d](https://github.com/userg0d/void-linux-pipa) | Void | Semi-active | - | Yes | Void Linux |
| [Void by adomerle](https://github.com/pipa-mainline/void-pipa) | Void | Stale | - | ? | Original Void port |
| [Fedora by timoxa0](https://github.com/timoxa0/pipa-fedora-builder) | Fedora | Stale | - | Yes | Original Fedora builder |
| [Ubuntu/Fedora by TheMojoMan](https://github.com/TheMojoMan/xiaomi-pipa) | Ubuntu, Fedora | Stale | - | Yes | Older images and scripts |
| [Ultramarine by aymanrgab](https://github.com/aymanrgab/ultramarine-pipa) | Ultramarine | Unknown | - | ? | Katsu-based port |
| [EndeavourOS by aymanrgab](https://github.com/aymanrgab/endeavouros-pipa) | Arch | Unknown | - | ? | |
| [pipa-pkgs](https://github.com/thespider2/pipa-pkgs) | Multi-distro | Package repository | - | - | Arch, Fedora/Ultramarine and Ubuntu packages |
