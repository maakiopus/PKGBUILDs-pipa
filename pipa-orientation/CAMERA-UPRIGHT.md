# Upright camera bridge (opt-in)

Goal: give apps that ignore `SPA_META_VideoTransform` already-upright camera
frames, without changing the default camera behaviour and without holding the
camera when nobody is using it.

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

So the feasible route in this stack is a GStreamer user-space bridge.

## Chosen design

`pipa-orientation` starts one `pipa-camera-upright` helper per camera when
`PIPA_CAMERA_UPRIGHT` is enabled. The helper has two pipelines:

Provider (always running, no camera access):

```
appsrc is-live=true format=time
  ! queue (leaky)
  ! tee
      ! queue ! videoconvert
      ! pipewiresink mode=provide async=false sync=false
          stream-properties=props,media.class=Video/Source,
                           node.name=pipa-camera-upright-<front|back>,
                           node.description=Upright_<Front|Back>_Camera,
                           media.role=Camera,priority.session=2000
      ! queue ! fakesink sync=false
      ! queue ! videoconvert ! v4l2sink device=/dev/videoN   (optional)
```

Capture (created on demand, camera access only here):

```
pipewiresrc target-object=<camera> node.dont-fallback=true
  ! videoconvert
  ! capsfilter video/x-raw,format=RGBA
  ! videorate
  ! videoflip video-direction=<combined 0..7>
  ! videoscale
  ! capsfilter video/x-raw,format=RGBA,width=1280,height=720,framerate=30/1
  ! appsink emit-signals=true max-buffers=2 drop=true sync=false
```

`appsink` pushes samples into the provider's `appsrc`. The provider format is
fixed at 1280x720@30 RGBA, so the virtual camera negotiates once and does not
change caps when capture starts, stops, or the physical camera renegotiates.
The capture side converts and scales to that format.

The direction is not taken from `videoflip auto` / the `image-orientation`
tag. `pipa-orientation` computes one combined `GstVideoOrientationMethod`
value from the live display transform and writes it as a decimal line to the
helper's stdin whenever the transform changes. The helper sets
`video-direction` on the capture `videoflip`. The pipeline is not restarted
on rotation.

## On-demand lifecycle

The provider process stays alive so the virtual camera remains visible in
Firefox, GNOME Camera and other pickers. It holds no camera and pushes no
frames while idle. The capture pipeline is set to `NULL` until needed.

`pipa-orientation` watches the PipeWire registry:

- `Link` globals with `link.output.node` equal to the upright provider node id
  count as consumers. A link is created when an app opens the virtual camera.
- The last link removal stops capture.

For the V4L2 loopback there is no PipeWire link. The daemon scans
`/proc/<pid>/fd` every two seconds for readers of
`PIPA_CAMERA_UPRIGHT_V4L2_*`, excluding itself and the helper. A reader starts
capture; the last reader closes it.

Capture start/stop is sent to the helper over stdin as `start` / `stop`.
Stopping sets the capture pipeline to `NULL`, which closes `pipewiresrc` and
releases the camera, so the privacy indicator turns off. The provider and
`v4l2sink` stay open so the nodes remain discoverable; with v4l2loopback
`exclusive_caps=1` the capture side must have a producer attached.

A pure "no helper process at all" design would require implementing the
provider node inside `pipa-orientation` itself. The current design keeps one
lightweight provider process per camera; the end-to-end test asserts that no
capture pipeline or camera holder exists while idle.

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

## Opt-in switches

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

v4l2loopback is not installed on pipa by default. On the current device it is
loaded after reboot and `/dev/video20`/`/dev/video21` exist with a udev rule
granting the user access. This is still an optional extra for
Electron/Chromium apps that only enumerate V4L2.

Setup:

1. Check availability: `pacman -Ss v4l2loopback`. If the pipa/ALARM repos have
   `v4l2loopback-dkms`, install it with `linux-pipa-headers`. Otherwise build
   v4l2loopback from upstream/AUR against the running `linux-pipa` kernel. Do
   not assume the package exists.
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
does not apply the display/mount/mirror correction. Use v4l2loopback when the
app must receive the upright frames.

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

Decision: the upright nodes get `priority.session=2000`, so default-camera
pickers prefer them, but the originals stay visible. A user who accepts the
failure risk can add a manual WirePlumber drop-in and restart WirePlumber:

```
monitor.libcamera.rules = [
  {
    matches = [ { node.name = "~libcamera_input.*" } ]
    actions = { update-props = { media.class = "Video/Source/Internal" } }
  }
]
```

Do not use `node.disabled` for this: the bridge needs the node.

## Tests

Host end-to-end test (`tests/upright-e2e.py`) uses a synthetic PipeWire
source and a normal `pipewiresrc` consumer linked with `pw-link`:

```
python3 tests/upright-e2e.py
python3 tests/upright-e2e.py --v4l2-device /dev/video20   # on device
```

It asserts:

- idle: the helper is in `capture idle` and never logged `capture started`;
- consumer attached: `capture started` and the consumer file grows;
- direction update: `direction <n>` is applied live;
- consumer still attached but `stop`: `capture stopped` and the file stops
  growing;
- restart: frames flow again;
- V4L2 path (when a device is supplied): a reader of the loopback device
  starts capture and frames arrive.

Unit tests in `main.rs` cover the rotation tables, the orientation enum
mapping, upright consumer counting and the `/proc` reader scan (with an
excluded pid).

## Device test plan

Device: Xiaomi Pad 6 (pipa). Host-side build is done in this repo; run the
device steps over the usual console/SSH access.

1. Enable the switch and restart the user service. Check
   `journalctl --user -u pipa-orientation -b | grep -E 'upright|method|capture'`:
   each camera logs `upright bridge started` and the helper logs
   `capture idle`. Confirm the camera privacy indicator is off.
2. Open Firefox, choose `Upright_Front_Camera` (or Back) in a
   `getUserMedia` test page. Expect `capture started`, indicator on, upright
   and mirrored front preview. Close the camera tab: expect
   `capture stopped` and indicator off. Repeat for GNOME Camera.
3. Rotate the tablet through all four `wl_output` transforms while a preview
   is open. The logged method should change, the image should stay upright,
   and the helper PID should not change (no pipeline restart).
4. Discord Phoenix: record which devices are listed. If it exposes the
   PipeWire camera, select `Upright_*`; if it only lists V4L2, test
   `/dev/video20`/`21`. Do not assume a flag name that Phoenix does not ship.
5. Vesktop: it is Electron, so expect only V4L2 devices. Verify
   `/dev/video20` appears with `exclusive_caps=1`, select it, and check the
   preview. If it does not appear, restart Vesktop/WirePlumber and retry. If
   v4l2loopback is unavailable, try `libcamerify vesktop` and expect a camera
   without upright correction.
6. Direct V4L2 reader:
   `gst-launch-1.0 v4l2src device=/dev/video20 num-buffers=10 ! fakesink`.
   Within two seconds the daemon should log `capture start requested`, the
   indicator should turn on, and it should stop when the reader exits.
7. Idle CPU check: with no preview open, `pidstat -p <helper-pid> 1 5` (or
   `top -p`) should show near-zero CPU and no `pipewiresrc` capture threads.
8. Compare against the ordinary `Built-in Front/Back Camera` entries. They
   should keep the old metadata behaviour.
9. Regression: remove the drop-in, restart the service, confirm the Upright
   nodes disappear and the normal cameras still work.
10. If the front preview is consistently 180 degrees off in every
    orientation, re-check the mount sign: the formula adds the mount rotation
    (`(display + mount) mod 4`); a sensor whose mount is the rotation to undo
    needs it subtracted instead (`+3` and `-3` differ by 2 quarter turns). The
    back camera (mount 0) isolates the display term and should be checked
    first.
11. Optional hiding test (manual rule above): confirm apps list only the
    Upright cameras while `pw-cli ls Node` still shows the original nodes, and
    confirm the bridge can still link by serial.

## Limitations

- One lightweight provider process per camera remains while opted in; it
  owns the virtual nodes but holds no camera and does no frame processing
  while idle. A helper-free design would need the provider node implemented
  inside `pipa-orientation`.
- The V4L2 device stays attached while the provider runs, so
  `exclusive_caps=1` keeps advertising capture; the camera itself is only
  opened by the capture pipeline.
- If `pipa-camera-upright` or a GStreamer plugin is missing, the daemon logs
  one failure per camera and keeps the normal cameras working.
- Restarting `pipa-orientation` restarts the providers; consumers of the
  virtual camera see the stream disappear and must reconnect.
- The physical camera is still exposed unchanged. Apps must select the
  "Upright" camera unless the manual hiding rule above is used.

## Host verification

```
cargo test --release --locked --offline
cargo clippy --release --locked --offline -- -D warnings
python3 tests/upright-e2e.py
gcc -O2 -Wall -Wextra -Werror -o /tmp/pipa-camera-upright \
  pipa-camera-upright.c \
  $(pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0)
```

The enum mapping was also checked on the host by pushing a 4x4 RGBA frame
through each single `videoflip` direction and through the corresponding
rotation-then-mirror pair. All eight combinations produced identical bytes.
