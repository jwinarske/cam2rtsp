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
         [--encoder x264|v4l2|mpp] [--camera NAME]
         [--address IP] [--port N] [--mount /path]
         [-h|--help]
```

| Option | Default | Notes |
|---|---|---|
| `--size WxH` | `1920x1080` | Capture resolution requested from the sensor (NV12). |
| `--fps N` | `30` | Frame rate; also sets the H.264 keyframe interval (one IDR/sec). |
| `--bitrate KBPS` | `4000` | Target bitrate in kbit/s. |
| `--encoder` | `x264` | `x264`, `v4l2`, or `mpp` (see Dependencies). |
| `--camera NAME` | first camera | `libcamerasrc` camera-name; list with `cam -l`. |
| `--address IP` | `0.0.0.0` | Interface to bind. Use `127.0.0.1` to restrict to localhost. |
| `--port N` | `8554` | RTSP service port. |
| `--mount /path` | `/cam` | Stream mount point (a leading `/` is added if omitted). |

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
