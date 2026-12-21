# Pipa PKGBUILDs

Arch Linux ARM packages for the Xiaomi Pad 6 (pipa). Built packages are
published in [pipa-alarm](https://github.com/maakiopus/pipa-alarm/).

Build these on Arch Linux ARM: http://archlinuxarm.org.

## Layout

Name each package directory after `pkgname` for a single-package PKGBUILD, or
after `pkgbase` for split packages.

## Contributing

Open an issue if a package is out of date, or send a PR.

## CI

`packages.txt` is the build manifest. Each package is listed after its
dependencies, and every `# requires:` entry is checked before the build starts
so cycles and misordering fail early.

Two workflows run on `ubuntu-24.04-arm` in `menci/archlinuxarm:base-devel`:

- `update-packages.yml` builds with `PKGEXT=.pkg.tar.xz`, stages a `repo-add`
  database, commits the result to `maakiopus/pipa-alarm`, and marks the commit
  `[skip ci]`.
- `build-base-images.yml` runs after a successful package update, weekly, or
  manually. It releases `boot.img`, a zstd-compressed ext4 `rootfs.img`, and a
  combined GPT `base.img` to `maakiopus/pipa-alarm`.

Both publishing steps need the `PIPA_ALARM_TOKEN` repository secret with write
access to `maakiopus/pipa-alarm`. Without it, the workflows upload artifacts
but do not push them.

Images are built without mounts or chroots. Pacman hooks are stripped from the
staged rootfs so `flashkernel.sh` cannot flash a host device during image
generation. Flash `boot.img` and the rootfs to their own partitions; do not
flash the combined image over a running device.

## Commit conventions

Commit bodies use `Why` / `How` / `How tested` and additionally:

- `Sources:` - external evidence used for the change (URLs, datasheet
  section, register map, file paths, measured data).
- `Verified by:` - who or what checked it (device test, independent
  verification, second-model review) and the outcome.

Keep claims that were only checked against documentation separate from
claims verified on hardware.
