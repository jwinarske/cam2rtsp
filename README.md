# cam2rtsp

A single, small C++23 binary that turns a [libcamera](https://libcamera.org/)
sensor into an H.264 RTSP stream. It hosts one GStreamer capture pipeline
behind [`gst-rtsp-server`](https://gstreamer.freedesktop.org/documentation/rtspserver/)
and fans it out to every connected client — the sensor is opened exactly once
regardless of client count.

It is the equivalent of hosting this launch line behind an RTSP server:

```
libcamerasrc ! video/x-raw,width=W,height=H,framerate=F/1,format=NV12 !
videoconvert ! x264enc tune=zerolatency speed-preset=ultrafast bitrate=B
key-int-max=F ! h264parse config-interval=-1 ! rtph264pay name=pay0 pt=96
```

## Dependencies

Build:

- CMake ≥ 3.25 and a C++23 compiler (GCC 13+ / Clang 16+)
- `gstreamer-1.0` ≥ 1.18 and `gstreamer-rtsp-server-1.0` ≥ 1.18 (dev packages)

Runtime GStreamer plugins:

- `libcamerasrc` — from `gstreamer1.0-libcamera` (Debian/Ubuntu) or
  `libcamera-gstreamer` (Fedora)
- an H.264 encoder for the chosen `--encoder`:
  - `x264` → `x264enc` (`gstreamer1.0-plugins-ugly`) — software, works anywhere
  - `v4l2` → `v4l2h264enc` — stateful V4L2 encoder (Raspberry Pi 4, etc.)
  - `mpp` → `mpph264enc` (`gstreamer-rockchip`) — Rockchip hardware encoder

Install the build dependencies, e.g. on Fedora:

```sh
sudo dnf install cmake gcc-c++ gstreamer1-devel \
    gstreamer1-rtsp-server-devel libcamera-gstreamer gstreamer1-plugins-ugly
```

or on Debian/Ubuntu:

```sh
sudo apt install cmake g++ libgstreamer1.0-dev \
    libgstrtspserver-1.0-dev gstreamer1.0-libcamera gstreamer1.0-plugins-ugly
```

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
```

The binary is `build/cam2rtsp`.

## Usage

```
cam2rtsp [--size WxH] [--fps N] [--bitrate KBPS]
         [--encoder auto|x264|v4l2|mpp|nvenc|vaapi] [--camera NAME]
         [--address IP] [--port N] [--mount /path]
         [--list-modes] [--no-camera-check] [-h|--help]
```

| Option | Default | Notes |
|---|---|---|
| `--size WxH` | `1920x1080` | Capture resolution requested from the sensor (NV12). |
| `--fps N` | `30` | Frame rate; also sets the H.264 keyframe interval (one IDR/sec). |
| `--bitrate KBPS` | `4000` | Target bitrate in kbit/s. |
| `--encoder` | `x264` | `auto`, `x264`, `v4l2`, or `mpp` (see [Hardware encoding](#hardware-encoding)). |
| `--camera NAME` | first camera | `libcamerasrc` camera-name; list with `cam -l`. |
| `--address IP` | `0.0.0.0` | Interface to bind. Use `127.0.0.1` to restrict to localhost. |
| `--port N` | `8554` | RTSP service port. |
| `--mount /path` | `/cam` | Stream mount point (a leading `/` is added if omitted). |
| `--list-modes` | — | Print the camera's supported sizes/framerates and the encoder's bitrate range, then exit (see [Querying capabilities](#querying-capabilities)). |
| `--no-camera-check` | — | Skip the test frame taken at startup (see [Camera check](#camera-check)). |

`--size`, `--fps` and `--bitrate` must be positive.

### Example

```sh
# Serve the default camera at 1280x720/30 on rtsp://<host>:8554/cam
./build/cam2rtsp --size 1280x720 --fps 30 --bitrate 3000
```

Play it from another machine (or the same one):

```sh
# ffplay
ffplay -rtsp_transport tcp rtsp://<host>:8554/cam

# GStreamer
gst-launch-1.0 rtspsrc location=rtsp://<host>:8554/cam protocols=tcp latency=100 ! \
    rtph264depay ! h264parse ! avdec_h264 ! autovideosink

# VLC
vlc rtsp://<host>:8554/cam
```

## Querying capabilities

Before choosing `--size`, `--fps` and `--bitrate`, ask the target what it
supports:

```sh
./build/cam2rtsp --list-modes                 # default camera + default encoder
./build/cam2rtsp --list-modes --encoder vaapi # bitrate range for a specific encoder
./build/cam2rtsp --list-modes --camera NAME   # a specific camera
```

It prints the camera's supported sizes — each annotated with the framerates
valid at that size — and the resolved encoder's valid `--bitrate` range in kbps,
then exits:

```
camera: \_SB_.PCI0.../046d:0944
  sizes (--size WxH) @ framerates (--fps), from V4L2 /dev/video0 (MX Brio):
    1280x720   @  60, 30, 24, 20, 15, 10, 7.5, 5
    1920x1080  @  60, 30, 24, 20, 15, 10, 7.5, 5
    2560x1440  @  30, 24, 20, 15, 10, 7.5, 5
    3840x2160  @  15, 10, 7.5, 5

encoder: vaapi (vah264enc)
  --bitrate range: 0..2048000 kbps
```

Note how larger sizes cap at lower framerates — the kind of per-size detail you
need before picking `--size`/`--fps`.

**Where the framerates come from.** libcamera does not carry framerate in its
GStreamer caps, and (for UVC cameras) does not populate its `FrameDurationLimits`
control either. But libcamera's `uvcvideo` pipeline handler reads intervals
straight from the V4L2 capture node — so cam2rtsp queries that same origin
(`VIDIOC_ENUM_FRAMEINTERVALS`, raw formats only; MJPEG rates are excluded as
they overstate what the sensor delivers uncompressed). For **CSI sensors** the
capture node has no discrete intervals — framerate is a continuous range on the
sensor subdev — so `--list-modes` prints sizes only, with a note to pass `--fps`
(which the sensor clamps).

## Camera check

Before it serves, cam2rtsp asks the camera for one frame at the size and rate
given, and exits with an error if none arrives within 5 seconds. Some cameras
accept a size and then deliver nothing, with no error; the server would start
and answer every client with `503 Service Unavailable`.

```
error: the camera did not deliver 1280x720 at 30 fps: no frame in 5 s
  --list-modes shows the sizes it offers; --no-camera-check serves anyway
```

`--no-camera-check` skips this, for a camera that is attached later. A stream
that then fails to start is reported when a client asks for it.

## Hardware encoding

Different targets expose H.264 encoding through different GStreamer elements,
each with its own property names and bitrate unit. cam2rtsp models this with a
small table of encoder *profiles* (see `kEncoders` in `main.cpp`); each profile
declares the element to use and builds the encode fragment of the pipeline.

| `--encoder` | Element | Target |
|---|---|---|
| `x264` | `x264enc` | Software (any host); universal fallback |
| `v4l2` | `v4l2h264enc` | Raspberry Pi 4 / generic V4L2 stateful encoders |
| `mpp` | `mpph264enc` | Rockchip (`gstreamer-rockchip`) |
| `nvenc` | `nvv4l2h264enc` | NVIDIA Jetson (L4T); uploads to NVMM via `nvvidconv` |
| `vaapi` | `vah264enc` | Intel / AMD VA-API (`va` plugin); uploads via `vapostproc` |

Bitrate units differ per element and are handled in each profile: `x264enc`
and `vah264enc` take **kbps**, while `v4l2h264enc`, `mpph264enc` and
`nvv4l2h264enc` take **bps**. `--bitrate` is always given in kbps.

`--encoder auto` probes these in order — **hardware first, `x264` last** — and
selects the first element that is actually installed, logging its choice:

```
$ cam2rtsp --encoder auto
auto-selected encoder: x264 (x264enc)
```

This makes a single binary do the right thing across a mixed fleet without a
per-target rebuild. When an explicit `--encoder` names an element that isn't
installed, cam2rtsp warns at startup rather than letting it fail later as an
opaque client-side RTSP error.

**Adding a target** (e.g. an i.MX VPU element) is a new row in `kEncoders` plus
a `stage_*()` builder that emits that element's fragment with the correct
bitrate unit and keyframe property — no changes to the argument parser or
server code.

## Security

The RTSP stream is **unauthenticated** and, by default, bound to all
interfaces (`0.0.0.0`). Anyone who can reach the port can view the camera.
Run it only on a trusted network, restrict it with `--address 127.0.0.1`
(e.g. behind an SSH tunnel or reverse proxy), or firewall the port.

## Notes

- The media factory is **shared**: `libcamerasrc` cannot open the sensor
  twice, so all clients receive the same single capture pipeline. The camera
  is kept warm across client connect/disconnect churn.
- `h264parse config-interval=-1` re-sends SPS/PPS with every IDR, so
  late-joining clients and downstream hardware decoders always get the
  parameter sets.
- If a client's `DESCRIBE`/`SETUP` fails with `503 Service Unavailable`, the
  capture pipeline could not be built — check that `libcamerasrc` and the
  selected encoder plugin are installed and that the camera isn't already in
  use. Asynchronous errors on a running stream are logged to stderr.
- Stop with `Ctrl-C` (SIGINT) or SIGTERM for a clean shutdown.

## License

MIT — see [LICENSE](LICENSE).
