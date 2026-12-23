# Pipa PKGBUILDs

Arch Linux ARM packages for the Xiaomi Pad 6 (pipa). Built packages are
published in [pipa-alarm](https://github.com/maakiopus/pipa-alarm/).

Build these on Arch Linux ARM: http://archlinuxarm.org.

## Package repository

The repository is served from <https://alarm.maaki.cc/repo/>. The older GitHub
Pages repository (<https://maakiopus.github.io/pipa-alarm/repo/>) is no longer
updated.

Trust the repository key once:

```bash
curl -fsSLO https://alarm.maaki.cc/repo/pipa-alarm.gpg
sudo pacman-key --add pipa-alarm.gpg
sudo pacman-key --lsign-key EE38C665B60ABB17D5C225E66609F7308409D3AF
```

Then add it to `/etc/pacman.conf`:

```ini
[pipa-alarm]
SigLevel = Required DatabaseRequired
Server = https://alarm.maaki.cc/repo/
```

## Layout

Name each package directory after `pkgname` for a single-package PKGBUILD, or
after `pkgbase` for split packages.

## Contributing

Issues and pull requests are very welcome - see
[CONTRIBUTING.md](CONTRIBUTING.md) for building, testing, CI, the package
pipeline and commit conventions. There is no obligation, but every report and
patch helps.
