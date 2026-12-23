# Upright camera bridge (opt-in)

Goal: give apps that ignore `SPA_META_VideoTransform` (Firefox, Discord/Electron)
already-upright camera frames, without changing the default camera behaviour.

## What PipeWire 1.6 offers

Checked against the 1.6.12 packages used by this project:

- `libpipewire-module-filter-chain` is audio-only. Its node properties are
  `audio.channels`, `audio.format`, `audio.layout`, `audio.position`,
  `audio.rate`; its graph nodes are LADSPA/LV2/builtin/sofa audio plugins.
  There is no video branch to put a `videoconvert`/`videoflip` in.
- The SPA `videoconvert` plugin exposes `video.adapt` and
  `video.convert.dummy`; it converts formats but has no flip/rotate factory.
- Our libcamera source patch can only stamp the orientation metadata. Doing the
  pixel transform inside the source would need a converter in the source and a
  stream renegotiation on every rotation. That is more fragile than a bridge.

So the feasible route in this stack is the GStreamer bridge:

```
pipewiresrc target-object=<camera>
  ! videoconvert
  ! videoflip video-direction=auto        # display term, live
  ! videoflip video-direction=<mount>     # sensor mount, static
  ! videoflip video-direction=horiz      # front selfie mirror only
  ! videoconvert
  ! pipewiresink mode=provide
      stream-properties=props,media.class=Video/Source,
                       node.name=pipa-camera-upright-<front|back>,
                       node.description=Upright_<Front|Back>_Camera,
                       media.role=Camera
```

`video-direction=auto` consumes the `image-orientation` tag that
`pipewiresrc` derives from `SPA_META_VideoTransform`. The existing
`pipa-orientation` prop updates therefore keep working live; the bridge does
not need a restart when the tablet rotates. The mount rotation and the mirror
are fixed per sensor and are added as separate `videoflip` elements.

Package dependencies for the opt-in path: `gstreamer`, `gst-plugin-pipewire`,
`gst-plugins-base`, `gst-plugins-good`.

## Rotation math

Values are 90-degree clockwise quarter turns (`0..3`).

- `display(t, sensor)`: the calibrated table from `main.rs`.
  - back: `(t + 1) mod 4`
  - front: `(1 - t) mod 4`
- `mount(sensor)`: libcamera `api.libcamera.rotation`, clockwise.
  - front: `270` -> `3`
  - back: `0`
- `mirror(sensor)`: horizontal flip after the image is upright.
  - front: true (selfie preview)
  - back: false

Rotations around the optical axis commute and compose by addition:

```
rotation(t, sensor) = (display(t, sensor) + mount(sensor)) mod 4
```

The front table counts backwards because a horizontal mirror reverses the
sense of rotation: one physical rotation of the tablet looks like the
opposite rotation in a mirrored image. That is why the calibrated front row
is `(1 - t)` while the back row is `(t + 1)`. The mirror is applied last, so
it does not change the rotation value.

Resulting tables:

| sensor | t=0 | t=1 | t=2 | t=3 | mirror |
|--------|-----|-----|-----|-----|--------|
| back   | 1   | 2   | 3   | 0   | no     |
| front  | 0   | 3   | 2   | 1   | yes    |

`sensor_transform` in the old metadata path is unchanged: back `1,2,3,0`,
front `1,0,3,2`.

## Opt-in switch

`PIPA_CAMERA_UPRIGHT=1` (also accepts `true`/`yes`) is read in
`camera_upright_enabled()`. Without it, no process is spawned and no virtual
node is created. Example drop-in:

```
# ~/.config/systemd/user/pipa-orientation.service.d/upright.conf
[Service]
Environment=PIPA_CAMERA_UPRIGHT=1
```

Then `systemctl --user daemon-reload && systemctl --user restart pipa-orientation`.

The virtual cameras are named `pipa-camera-upright-front` and
`pipa-camera-upright-back` (`Upright_Front_Camera`,
`Upright_Back_Camera` in `node.description`).

## Limitations

- A bridge starts for each camera node once the display transform is known,
  even if no app is consuming the virtual camera. The camera is captured
  while the bridge runs. This is why the feature is opt-in.
- If `gst-launch-1.0` or a plugin is missing, the daemon logs one failure per
  camera and keeps the normal cameras working.
- Restarting `pipa-orientation` restarts the bridges; consumers of the virtual
  camera see the stream disappear and must reconnect.
- The physical camera is still exposed unchanged. Apps must select the
  "Upright" camera.

## Device test plan

Device: Xiaomi Pad 6 (pipa). Host-side build is done in this repo; run the
device steps over the usual console/SSH access.

1. Install the runtime deps and enable the switch with the drop-in above.
   Restart the user service and check:
   - `journalctl --user -u pipa-orientation -b | grep -E 'upright|bridge'`
     shows one "upright bridge started" per camera.
   - `pw-cli ls Node | grep -A3 pipa-camera-upright` lists `Video/Source`
     nodes for front and back.
2. Rotate the tablet through all four `wl_output` transforms (auto-rotate on
   and locked). In each orientation open each app, select the Upright camera,
   and check:
   - Firefox: upright, not sideways; front preview is mirrored.
   - Discord (Electron): upright, not upside down; front preview is mirrored.
   - GNOME Camera: upright; check both front and back.
   Record the observed orientation for each app/transform.
3. Compare against the ordinary `Built-in Front/Back Camera` entries. They
   should keep the old metadata behaviour.
4. Regression check: remove the drop-in, restart the service, confirm the
   Upright nodes disappear and the normal cameras still work.
5. If the front preview is consistently 180 degrees off in every orientation,
   re-check the mount sign: the formula adds the mount rotation
   (`(display + mount) mod 4`); a sensor whose mount is the rotation to undo
   needs it subtracted instead (`+3` and `-3` differ by 2 quarter turns). The
   back camera (mount 0) isolates the display term and should be checked first.

Host verification in this repo: `cargo test --release --locked --offline`
(rotation tables and mirror direction) and `cargo clippy --release --locked
--offline -- -D warnings`. The exact GStreamer element chain was also run on
the host with `videotestsrc` instead of the camera:

```
gst-launch-1.0 -q videotestsrc num-buffers=5 ! videoconvert \
  ! videoflip video-direction=auto ! videoflip video-direction=90l \
  ! videoflip video-direction=horiz ! fakesink
```
