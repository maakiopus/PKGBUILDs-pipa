This repository hosts
[PKGBUILDs](https://wiki.archlinux.org/index.php/PKGBUILD) packages for xiaomi-pipa (also known as Xiaomi Pad 6) running Arch Linux ARM (alarm)
Packages here are tailored specific to pipa and a hosted repo can be found at [pipa-alarm](https://github.com/maakiopus/pipa-alarm/)

These packages are meant to be built on Arch Linux ARM, found at
http://archlinuxarm.org

## Layout
New packages should be placed in the correct locations, with the package's base
folder name reflecting the 'pkgname' for single-package PKGBUILDs, or 'pkgbase'
for multiple-package PKGBUILDs.

## Contribution
Please create issues for out of date packages or send a PR

PR's are absolutely welcome.

## CI
`packages.txt` is the build manifest. Dependencies are listed above the
packages that require them; each `# requires:` annotation is validated before
a build starts so cycles and misordering fail fast.

Two workflows run on `ubuntu-24.04-arm` inside `menci/archlinuxarm:base-devel`:

- `update-packages.yml` builds artifacts with `PKGEXT=.pkg.tar.xz`, stages a
  `repo-add` database, commits the result to `maakiopus/pipa-alarm` and skips
  its own CI via `[skip ci]`.
- `build-base-images.yml` runs after a successful package update (or weekly /
  manually) and releases `boot.img`, a zstd-compressed ext4 `rootfs.img` and a
  combined GPT `base.img` to `maakiopus/pipa-alarm`.

Both publishing steps need a `PIPA_ALARM_TOKEN` repository secret with write
access to `maakiopus/pipa-alarm`. Without it, artifacts are uploaded to the
workflow but not pushed.

Images are built without mounts or chroots. Pacman hooks are stripped from the
staged rootfs so `flashkernel.sh` can never flash a host device during image
generation. Flash `boot.img` and the rootfs to their own partitions; do not
flash the combined disk image over a running device.
