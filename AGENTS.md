# AGENTS.md

Working notes for AI agents in this repository. These rules come from the project owner's
instructions across sessions; keep them when editing this file.

## Context

- PKGBUILDs for the Xiaomi Pad 6 (`pipa`, SM8250) on Arch Linux ARM.
- Related repos: `pipa-alarm` (published package repo and docs) and `linux-pipa-patches` (kernel series).
- Target device: `ssh ximipad` (aarch64, user `maaki`, passwordless sudo). Check it is reachable before claiming a device test.
- `pipa-alarm` is first in `pacman.conf`, so a same-name package here overrides ALARM's.

## Packaging

- `device-xiaomi-pipa` is the BSP hub. Put udev rules, units, firmware wiring, UCM, sensor/audio/display quirks and device-specific config there. Keep it isolated and guard optional hardware so other ALARM installs stay usable.
- Every pipa package should be reachable from the device package's dependency graph. Pin variants through virtual provides (for example `pipa-sensors`).
- Naming: `pipa-` prefix for device-specific packages; upstream software keeps its upstream name (`steam`, `proton-arm`, `firefox`).
- Directory name is `pkgname` for single packages, `pkgbase` for splits.
- Bump `pkgver` or `pkgrel` for every content change. CI checks it.
- Local sources need real sha512 sums, refreshed for every changed file. `SKIP` only for git sources.
- Prefer upstream/default configuration over manual overrides. If an override is unavoidable, say why.
- `packages.txt` must match the package directories, list each package after its dependencies, and keep every `# requires:` entry valid.
- Do not duplicate a package that already exists in ALARM `extra`; override only with a reason.
- Start PKGBUILDs with `# Maintainer: Hemanth <maaki@duck.com>`.

## Kernel

- Kernel changes go to `linux-pipa-patches` first: open a PR there. Then bump the patch release in `linux-pipa`/`linux-pipa-dev` here and open a PR in this repo.
- Only merge kernel PRs after end-to-end verification, and batch them to save GitHub Actions minutes.
- Keep patches that are conditional USB/DSI/DPU or logging-related; drop MST/eDP/power/inert/unreachable ones.
- Categorize patches (pipa-specific / chipset-specific / mainline), credit sources, keep `PATCHES.md` detailed and `README.md` short.
- Build and test locally before the device; verify checksums.

## Git and PRs

- Never push to origin unless explicitly asked.
- Open a PR only once the work builds and works.
- Do not merge PRs. Merging tested PRs is the user's decision.
- Group similar packages in one PR; individual PRs are preferred.
- Commit body: `Why`, `How`, `How tested`, plus `Sources:` and `Verified by:`. Keep documentation-only claims separate from hardware-verified claims.
- One behaviour per commit.
- Credit upstream sources in PR descriptions.
- Fix conflicts in your PRs and rebase on main.

## Testing

- Build locally before spending CI minutes.
- For hardware changes: install on the device, reboot, and test suspend/resume where relevant. Record evidence (logs, return codes).
- Validate packaging on a fresh ALARM rootfs when dependencies change.
- Keep audio test tones quiet and short.

## Agents and subagents

- Subagents may change only explicitly assigned files, never shared files outside that boundary.
- Subagents do not commit or push.
- Keep scratch work under the assigned directory, use separate build trees, and announce device flashing or reboots.
- Send code-review agents at PRs before merging.
- At most five active agents globally, nested ones included.
