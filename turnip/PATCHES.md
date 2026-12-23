# turnip-pipa patches

What this package carries and why, one entry per patch. How each patch works is in its header.

## Base

One pinned Mesa main snapshot, named in the PKGBUILD. The build is installed outside the
default Vulkan search path, so it is only used when a game is pointed at its `icd.json`.

## Carried

- **0011** Games limited by GPU memory bandwidth can run faster: DXVK-style mutable-format
  images (and emulator output images) stay tiled and UBWC-compressed instead of going linear.
  Off unless the game sets `TU_Z_MUTABLE=2`; 1 = tiled without UBWC, 0 = upstream. Applies to
  GPUs without `ubwc_all_formats_compatible` (Adreno 650 included). Trap: on Adreno 740 it
  needs 0012 or overlays and water render black or white. Keep its behaviour identical to
  mesa-pipa's pair.
- **0012** With 0011 on, overlays and water keep their colour and storage images stop flashing
  blue tiles: copies decode a UBWC mutable image in the format it was written in, and
  740-class GPUs drop UBWC on mutable storage images. Needs: 0011. Drop: with 0011.

## Retired numbers

0001.
