# Contributing

Thanks for stopping by! This is a personal project that keeps a Xiaomi Pad 6
(`pipa`, Qualcomm SM8250) running Arch Linux ARM, and it is much better for the
issues, test results and patches people send. There is no obligation - help in
any shape is genuinely appreciated.

Published packages live in the [pipa-alarm repository](https://maakiopus.github.io/pipa-alarm/repo/).

Some easy ways to help:

- Report a package that is out of date or broken.
- Test a change on real hardware and share what you saw.
- Improve the docs or a PKGBUILD.
- Send a patch, big or small.

## Layout

- One directory per package, named after its `pkgname` or `pkgbase`.
- `packages.txt` is the build manifest: a package comes after everything it depends on.
- `scripts/` holds the local helpers (chroot entry, kernel cross build, image assembly).

## Changing a package

1. Edit the `PKGBUILD` and any local source files.
2. Bump `pkgver` or `pkgrel`. The `Check package bumps` workflow fails a PR otherwise.
3. Build it:
   - On the tablet or another aarch64 host: `makepkg -f`
   - Repack-only packages on x86_64: `makepkg --ignorearch --nodeps -f`
   - Kernel: `scripts/build-kernel-cross.sh`
4. Test what the change touches. Anything hardware-facing needs a check on the device; say what you ran in the PR.
5. Open a PR with one behaviour per commit.

## CI and pipelines

`packages.txt` is the build manifest. Each package is listed after its dependencies, and every
`# requires:` entry is checked before the build starts so cycles and misordering fail early.

Two workflows run on `ubuntu-24.04-arm` in `menci/archlinuxarm:base-devel`:

- `update-packages.yml` builds with `PKGEXT=.pkg.tar.xz`, stages a `repo-add` database, commits the
  result to `maakiopus/pipa-alarm`, and marks the commit `[skip ci]`.
- `build-base-images.yml` runs after a successful package update, weekly, or manually. It releases
  `boot.img`, a zstd-compressed ext4 `rootfs.img`, and a combined GPT `base.img` to
  `maakiopus/pipa-alarm`.

Both publishing steps need the `PIPA_ALARM_TOKEN` repository secret with write access to
`maakiopus/pipa-alarm`. Without it the workflows upload artifacts but do not push them.

Also:

- `check-package-bumps.yml` runs on PRs that touch a PKGBUILD.
- `update-upstream.yml` bumps tag-tracked upstream packages weekly.
- `update-firefox.yml` bumps Firefox daily.

Images are built without mounts or chroots. Pacman hooks are stripped from the staged rootfs so
`pipa-boot-update` cannot flash a host device during image generation. Flash `boot.img` and the rootfs
to their own partitions; do not flash the combined image over a running device.

## Commit conventions

Title: `Area: behaviour as it now is`

Body sections: `Why`, `How`, `How tested`, and:

- `Sources:` external evidence used for the change (URLs, datasheet section, register map, file
  paths, measured data).
- `Verified by:` who or what checked it (device test, independent verification, second-model
  review) and the outcome.

Keep claims checked only against documentation separate from claims verified on hardware.

## Where changes go

- **Board-specific hardware**: `device-xiaomi-pipa` is the BSP hub. Put udev rules, systemd units, firmware wiring, UCM, and sensor/audio/display quirks there.
- **Kernel**: open a PR in `linux-pipa-patches` first. After the patch series release exists, bump it in `linux-pipa`/`linux-pipa-dev` here and open a PR in this repo.
- **Everything else**: the package that owns the software. `pipa-alarm` is first in `pacman.conf`, so same-name packages override ALARM's.

## Packaging notes

- Give every local source file a real checksum, never `SKIP`.
- Start PKGBUILDs with `# Maintainer: Name <email>`.
- If you port packaging from another project, credit it in the PR description.
- Put config files under `backup=()`.
- Prefer `optdepends` over `depends` for things the binary only loads at runtime.

The detailed rules agents follow are in `AGENTS.md`.
