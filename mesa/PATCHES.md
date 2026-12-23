# mesa-pipa patches

What this package carries and why, one entry per patch. How each patch works is in its header.

## Base

26.3.2 tarball. VERSION is rewritten to `-pipa<pkgrel>` so Chromium/CEF (steamwebhelper)
invalidates its GPU cache across rebuilds.

## Carried

- **0011** Games limited by GPU memory bandwidth can run faster: DXVK-style mutable-format
  images (and emulator output images) stay tiled and UBWC-compressed instead of going linear.
  Off unless the game sets `TU_Z_MUTABLE=2`; 1 = tiled without UBWC, 0 = upstream. Applies to
  GPUs without `ubwc_all_formats_compatible` (Adreno 650 included). Trap: on Adreno 740 it
  needs 0012 or overlays and water render black or white. Drop: when upstream keeps UBWC on
  these images.
- **0012** With 0011 on, overlays and water keep their colour and storage images stop flashing
  blue tiles: copies decode a UBWC mutable image in the format it was written in, and
  740-class GPUs drop UBWC on mutable storage images. Needs: 0011. Drop: with 0011.

## Retired numbers

0001, 0002.
