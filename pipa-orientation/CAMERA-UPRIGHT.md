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

So the feasible route in this stack is a GStreamer bridge.

## Chosen design

`pipa-orientation` starts `pipa-camera-upright` (a small C helper) once per
camera when `PIPA_CAMERA_UPRIGHT` is enabled. The helper builds:

```
pipewiresrc target-object=<camera>
  ! videoconvert
  ! capsfilter video/x-raw,format=RGBA,width=<src>,height=<src>,framerate=<src>
  ! videorate
  ! videoflip video-direction=<combined 0..7>
  ! tee
      ! queue (max 3 buffers, leaky downstream)
      ! videoconvert
      ! pipewiresink mode=provide
          stream-properties=props,media.class=Video/Source,
                           node.name=pipa-camera-upright-<front|back>,
                           node.description=Upright_<Front|Back>_Camera,
                           media.role=Camera,priority.session=2000
      ! queue (keepalive, leaky downstream)
      ! fakesink sync=false
      ! queue (optional V4L2 branch)
      ! videoconvert
      ! v4l2sink device=/dev/videoN
```

Stability details:

- Output caps are pinned to RGBA with the source width, height and framerate.
  The helper starts with `format=RGBA`, then refreshes the capsfilter from the
  `pipewiresrc` src pad's `notify::caps` (the caps are parsed for width,
  height and framerate).
- `videorate` keeps the framerate fixed; the leaky queues drop old frames
  instead of accumulating latency if a consumer stalls.
- `pipewiresink` runs with `async=false` and `sync=false`; the camera is the
  clock. The always-linked fakesink branch prevents `pipewiresrc` from
  reporting `not-linked` when no app is consuming the virtual camera yet.
- The V4L2 branch is optional and isolated behind its own queue. If the
  loopback device disappears, the helper keeps the PipeWire output running.

The direction is not taken from `videoflip auto` / the `image-orientation`
tag. `pipa-orientation` computes one combined `GstVideoOrientationMethod`
value from the live display transform and writes it as a decimal line to the
helper's stdin whenever the transform changes. The helper sets
`video-direction` on the single `videoflip` element in the main loop. The
pipeline is not restarted on rotation.

Package dependencies for the opt-in path: `gstreamer`, `gst-plugin-pipewire`,
`gst-plugins-base`, `gst-plugins-good`. The V4L2 output additionally needs a
`v4l2loopback` kernel module and `v4l-utils` for inspection.

## Discord Phoenix, Electron and Chromium camera paths

Public sources checked: Arch Wiki Discord page, AUR `discord-phoenix`,
Electron issue #45058, Chromium `media/capture/capture_switches.cc`,
Vesktop issue #574, PipeWire/GStreamer documentation. Discord does not publish
its camera backend or build flags, so only the following is verifiable:

- "Discord Phoenix" is Discord's development desktop client. Unrelated
  community projects use the same name (for example RoxasYTB/project-phoenix,
  a native Rust/GPUI client), and Vesktop is a separate Electron client. The
  AUR package bundles Discord's distro build; the Arch Wiki notes that Phoenix
  uses the native PipeWire protocol for audio.
- For Electron/Chromium builds, PipeWire camera capture is compiled only when
  Chromium is built with `WEBRTC_USE_PIPEWIRE` (GN `rtc_use_pipewire=true`) and
  runs on Wayland. Even then `WebRtcPipeWireCamera` is disabled by default in
  Chromium, so the app must pass
  `--enable-features=WebRtcPipeWireCamera`. Without it, Chromium enumerates
  V4L2 devices only.
- `WebRTCPipeWireCapturer` is the old screen-capture flag, not the camera flag;
  it has been removed from current Chromium. Use `WebRtcPipeWireCamera`.
- Vesktop is Electron. Its camera list is V4L2-only unless it passes that
  feature flag. Vesktop issue #574 confirms that Chromium/Electron only accept
  a v4l2loopback device when the module is loaded with `exclusive_caps=1`.
- Discord Phoenix's own flags/backend could not be verified from public
  sources. If it is the Chromium/Electron build, the flag and V4L2 rules above
  apply. If it is the native client, it has its own camera backend, and the
  V4L2 loopback still presents an ordinary `/dev/video` device to it.

Firefox uses PipeWire camera capture when the build enables it, and GNOME
Camera talks to PipeWire directly. Those apps can select the `Upright_*`
virtual cameras without the V4L2 fallback.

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

The `(rotation, mirror)` pair is converted to the single GStreamer enum:
`0 identity, 1 90r, 2 180, 3 90l, 4 horiz, 5 vert, 6 ul-lr, 7 ur-ll`.
With mirror applied after rotation, `M*R90 = ul-lr`, `M*R180 = vert`,
`M*R270 = ur-ll`.

## Opt-in switch

`PIPA_CAMERA_UPRIGHT=1` (also accepts `true`/`yes`) is read in
`camera_upright_enabled()`. Without it, no helper is spawned and no virtual
node is created. Example drop-in:

```
# ~/.config/systemd/user/pipa-orientation.service.d/upright.conf
[Service]
Environment=PIPA_CAMERA_UPRIGHT=1
# Optional V4L2 fallback, one distinct loopback device per camera:
# Environment=PIPA_CAMERA_UPRIGHT_V4L2_FRONT=/dev/video20
# Environment=PIPA_CAMERA_UPRIGHT_V4L2_BACK=/dev/video21
```

Then `systemctl --user daemon-reload && systemctl --user restart pipa-orientation`.

The virtual cameras are named `pipa-camera-upright-front` and
`pipa-camera-upright-back` (`Upright_Front_Camera`,
`Upright_Back_Camera` in `node.description`).

## V4L2 fallback (v4l2loopback)

v4l2loopback is not installed on pipa by default: there is no module and no
package, only the camss `/dev/video0-15` nodes. This is an optional extra for
Electron/Chromium apps that only enumerate V4L2.

Setup on the device:

1. Check availability: `pacman -Ss v4l2loopback`. If the pipa/ALARM repos have
   `v4l2loopback-dkms`, install it together with `linux-pipa-headers` (the
   linux-pipa split provides headers). Otherwise build v4l2loopback from
   upstream/AUR against the running `linux-pipa` kernel. Do not assume the
   package exists.
2. Load two devices with exclusive caps (required by Chromium/Electron):

   ```
   # /etc/modprobe.d/pipa-v4l2loopback.conf
   # Keep video_nr outside the camss range (/dev/video0-15).
   options v4l2loopback devices=2 video_nr=20,21 \
     card_label="Pipa-Upright-Front,Pipa-Upright-Back" exclusive_caps=1,1
   ```

   ```
   # /etc/modules-load.d/pipa-v4l2loopback.conf
   v4l2loopback
   ```

   Then `sudo modprobe v4l2loopback` and verify with
   `v4l2-ctl --list-devices`. If the module is already loaded, unload it first
   (`sudo modprobe -r v4l2loopback`) or use `v4l2loopback-ctl`.
3. Point the daemon at the devices with
   `PIPA_CAMERA_UPRIGHT_V4L2_FRONT=/dev/video20` and
   `PIPA_CAMERA_UPRIGHT_V4L2_BACK=/dev/video21`.

Graceful fallback: if a device is missing or not writable, the helper logs
`... is not writable, skipping the V4L2 output` and keeps the PipeWire
camera. If `v4l2sink` is unavailable, it logs and skips the branch. If the
device disappears later, only the V4L2 branch fails.

`libcamerify` from `libcamera-tools` already exists on pipa and is the
preferred quick V4L2 fallback when the only goal is "the app sees a camera":
run `libcamerify <app>`. It exposes libcamera's physical cameras to a
V4L2-only app without a kernel module. It bypasses this bridge, though, so it
does not apply the display/mount/mirror correction. Use the v4l2loopback
branch when the app must receive the upright frames.

## Hiding the original cameras

Status: not implemented automatically. It is only possible as a manual
WirePlumber rule followed by a WirePlumber restart; the risks are listed
below.

- `monitor.libcamera.rules` supports `node.disabled = true`. That removes the
  libcamera node before the bridge can capture it, so the result is no camera
  at all, not a hidden source.
- The same rules can change `media.class` at node creation, for example to
  `Video/Source/Internal`. This hides the node from normal app enumeration
  while `pipewiresrc target-object=<object.serial>` can still link to it.
  WirePlumber reads rules only at startup, so tying this to
  `PIPA_CAMERA_UPRIGHT` would require the daemon to rewrite a drop-in and
  restart WirePlumber (recreating every node) whenever the switch changes.
  It would also leave no camera if the bridge fails.
- `node.software-dsp.rules` with `hide-parent = true` hides a node by setting
  permissions to NONE for all clients. The shipped script has no per-client
  exemption, so it would hide the camera from the bridge too.

Decision: the bridge is opt-in and the upright nodes get
`priority.session=2000`, so default-camera pickers prefer them, but the
originals stay visible. A user who accepts the failure risk can add a manual
WirePlumber drop-in and restart WirePlumber:

```
monitor.libcamera.rules = [
  {
    matches = [ { node.name = "~libcamera_input.*" } ]
    actions = { update-props = { media.class = "Video/Source/Internal" } }
  }
]
```

Do not use `node.disabled` for this: the bridge needs the node.

## Limitations

- A bridge starts for each camera node once the display transform is known,
  even if no app is consuming the virtual camera. The camera is captured
  while the bridge runs. This is why the feature is opt-in.
- If `pipa-camera-upright` or a GStreamer plugin is missing, the daemon logs
  one failure per camera and keeps the normal cameras working.
- Restarting `pipa-orientation` restarts the bridges; consumers of the
  virtual camera see the stream disappear and must reconnect.
- The physical camera is still exposed unchanged. Apps must select the
  "Upright" camera unless the manual hiding rule above is used.
- The V4L2 fallback needs a separately installed kernel module and two free
  loopback devices; without them only the PipeWire outputs exist.

## Device test plan

Device: Xiaomi Pad 6 (pipa). Host-side build is done in this repo; run the
device steps over the usual console/SSH access.

1. Install the runtime deps and enable the switch with the drop-in above.
   Restart the user service and check:
   - `journalctl --user -u pipa-orientation -b | grep -E 'upright|method'`
     shows one "upright bridge started" per camera and a method value on
     each rotation.
   - `pw-cli ls Node | grep -A3 pipa-camera-upright` lists `Video/Source`
     nodes for front and back.
   - `pipa-camera-upright: output caps video/x-raw,format=RGBA,width=...`
     appears once per bridge, with the source width/height/framerate.
2. Rotate the tablet through all four `wl_output` transforms (auto-rotate on
   and locked). In each orientation open each app, select the Upright camera,
   and check:
   - Firefox: upright, not sideways; front preview is mirrored.
   - Discord Phoenix: record which devices are listed. If it uses the
     PipeWire/Chromium path, select `Upright_Front/Back_Camera`; if it only
     lists V4L2, test the loopback devices from step 3. Do not assume a flag
     name that Phoenix does not ship.
   - GNOME Camera: upright; check both front and back.
   Record the observed orientation and the logged method for each
   app/transform.
3. V4L2 fallback: with v4l2loopback loaded and the two env vars set, confirm
   `v4l2-ctl --list-devices` shows two loopback devices and the journal says
   `V4L2 output on /dev/videoN`. Then:
   - Vesktop: the loopback devices should appear in the camera dropdown.
     Verify upright and mirrored front. If nothing appears, confirm
     `exclusive_caps=1`, then restart Vesktop/WirePlumber and retry.
   - Discord Phoenix: same check if it is V4L2-only.
   - Firefox/GNOME Camera: confirm they can still use the PipeWire
     `Upright_*` nodes, and optionally the loopback device.
   - If v4l2loopback cannot be installed, try `libcamerify <app>` and record
     whether the camera appears. Expect no upright correction on that path.
4. Watch for glitching while rotating and while moving the tablet: the bridge
   PIDs should stay the same (no restart), and the image should not tear or
   freeze. If it does, check the logged caps and whether the source
   renegotiated.
5. Compare against the ordinary `Built-in Front/Back Camera` entries. They
   should keep the old metadata behaviour.
6. Graceful fallback: unset the V4L2 env vars or unload v4l2loopback, restart
   the service, and confirm the PipeWire Upright cameras still work with only
   a skip message.
7. Regression check: remove the drop-in, restart the service, confirm the
   Upright nodes disappear and the normal cameras still work.
8. If the front preview is consistently 180 degrees off in every orientation,
   re-check the mount sign: the formula adds the mount rotation
   (`(display + mount) mod 4`); a sensor whose mount is the rotation to undo
   needs it subtracted instead (`+3` and `-3` differ by 2 quarter turns). The
   back camera (mount 0) isolates the display term and should be checked
   first.
9. Optional hiding test (manual rule above): confirm apps list only the
   Upright cameras while `pw-cli ls Node` still shows the original nodes, and
   confirm the bridge can still link by serial.

Host verification in this repo:

```
cargo test --release --locked --offline
cargo clippy --release --locked --offline -- -D warnings
gcc -O2 -Wall -Wextra -Werror -o /tmp/pipa-camera-upright \
  pipa-camera-upright.c $(pkg-config --cflags --libs gstreamer-1.0)
```

The enum mapping was also checked on the host by pushing a 4x4 RGBA frame
through each single `videoflip` direction and through the corresponding
rotation-then-mirror pair. All eight combinations produced identical bytes.

The helper itself was run against a synthetic PipeWire source on the host: it
pinned the output to `RGBA 320x240@30/1`, applied direction changes
`1 -> 2 -> 6` received on stdin without restarting, and skipped a missing
`/dev/video99` V4L2 device while keeping the PipeWire output alive.


## Workaround switches (all default off)

These exist only to work around apps that ignore libcamera/PipeWire orientation
metadata; drop them once the ecosystem honours the transform.

| Switch | Effect |
|---|---|
| `PIPA_CAMERA_UPRIGHT=1` | Start the upright bridge virtual cameras (`pipa-camera-upright-front/back`). |
| `PIPA_CAMERA_UPRIGHT_V4L2_FRONT=/dev/videoN` | Also feed the front upright stream to a V4L2 loopback device. |
| `PIPA_CAMERA_UPRIGHT_V4L2_BACK=/dev/videoN` | Same for the back camera. |

Set them in the user manager (`systemctl --user set-environment ...`) or in a
`pipa-orientation` service drop-in. No switch is on by default.
