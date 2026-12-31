# mangohud patches

What this package carries and why, one entry per patch. How each patch works is in its header.

## Base

v0.8.4, one shared untuned build.

## Carried

### Readouts on Qualcomm

- **0001** MangoHud reads the Qualcomm GPU.
- **0002** The GPU devfreq node is found at runtime: kgsl-3d0, else the first
  `/sys/class/devfreq/*.gpu`.
- **0003** The battery shows its name.
- **0004** Battery power comes from power_now.
- **0005** RAM shows its name.
- **0007** GPU temperature is the hottest hwmon zone whose name has `gpu`.

### mangoapp

- **0006** mangoapp paces its redraws to gamescope's frame messages instead of free-running.
  Drop: at a release carrying upstream 2c1dc528.
- **0008** An unreadable fdinfo skips that process instead of aborting mangoapp.
- **0009** mangoapp sets its overlay/focus atoms before mapping and resizes its window
  to gamescope's reported output size every frame. Backport of upstream `432c828`
  (PR #2238, post-v0.8.4); drop at a release containing it.

## Not taken

- SM8750 battery time: it changes the readout on every board exposing
  `time_to_empty_avg`.
- Active upscaler: it needs gamescope's extended mangoapp message.

## Retired numbers

None.
