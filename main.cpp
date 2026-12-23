// cam2rtsp — single-binary libcamera → H.264 → RTSP server.
//
// Equivalent to hosting this launch line behind gst-rtsp-server:
//   libcamerasrc ! video/x-raw,width=W,height=H,framerate=F/1,format=NV12 !
//   videoconvert ! x264enc tune=zerolatency speed-preset=ultrafast
//   bitrate=B key-int-max=F ! h264parse config-interval=-1 !
//   rtph264pay name=pay0 pt=96
//
// Serves rtsp://<host>:<port>/<mount>. The media factory is *shared*: one
// libcamera capture pipeline regardless of client count — libcamerasrc cannot
// open the sensor twice.
//
// Build: see CMakeLists.txt (requires gstreamer-rtsp-server-1.0 >= 1.18).
// Runtime: gstreamer1.0-libcamera (libcamerasrc), gstreamer1.0-plugins-ugly
// (x264enc) or a hardware encoder (see --encoder).

#include <gst/gst.h>
#include <gst/rtsp-server/rtsp-server.h>
#include <glib-unix.h>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace {

// println shim — <print> needs GCC 14 / Clang 18; keep GCC 13 toolchains happy.
template <typename... Args>
void println(std::FILE* f, std::format_string<Args...> fmt, Args&&... args) {
  std::fputs(std::format(fmt, std::forward<Args>(args)...).c_str(), f);
  std::fputc('\n', f);
}
template <typename... Args>
void println(std::format_string<Args...> fmt, Args&&... args) {
  println(stdout, fmt, std::forward<Args>(args)...);
}

// ---------------------------------------------------------------- RAII glue

struct GObjectDeleter {
  void operator()(void* p) const noexcept {
    if (p) g_object_unref(p);
  }
};

template <typename T>
using GRef = std::unique_ptr<T, GObjectDeleter>;

struct GMainLoopDeleter {
  void operator()(GMainLoop* l) const noexcept {
    if (l) g_main_loop_unref(l);
  }
};
using MainLoop = std::unique_ptr<GMainLoop, GMainLoopDeleter>;

// ----------------------------------------------------------------- options

struct EncoderProfile;  // encoder table entry; defined below

struct Options {
  int width = 1920;
  int height = 1080;
  int fps = 30;
  int bitrate_kbps = 4000;  // normalized unit; profiles convert to bps as needed
  const EncoderProfile* encoder = nullptr;  // resolved after parsing (see main)
  bool encoder_auto = false;                // --encoder auto: probe at startup
  std::string camera;  // libcamerasrc camera-name; empty = first camera
  std::string address = "0.0.0.0";  // interface to bind; 0.0.0.0 = all
  std::string port = "8554";
  std::string mount = "/cam";
  bool help = false;
  bool list_modes = false;  // --list-modes: probe camera + encoder, then exit
  bool camera_check = true;  // --no-camera-check: serve without a test frame
};

// ------------------------------------------------------- encoder profiles
//
// Each target SoC exposes H.264 encoding through a different GStreamer element
// with its own property names and bitrate unit. A profile hides those
// differences behind a common interface: adding a target is one table row plus
// a stage_*() builder, and `--encoder auto` picks the first element actually
// installed on the box.

struct EncoderProfile {
  std::string_view name;    // --encoder token
  const char* factory;      // element that must be present (probed for `auto`)
  std::string (*stage)(const Options&);  // builds the encode fragment
  const char* bitrate_prop; // element property holding the bitrate, for
                            // --list-modes; null if set via a V4L2 control
  const char* bitrate_unit; // "kbps" or "bps" — the unit of bitrate_prop
};

// Universal software fallback: CPU videoconvert + x264. x264enc bitrate is kbps.
// key-int-max = fps → one IDR per second, matching the reference launch line.
std::string stage_x264(const Options& o) {
  return std::format(
      "videoconvert ! "
      "x264enc tune=zerolatency speed-preset=ultrafast "
      "bitrate={} key-int-max={}",
      o.bitrate_kbps, o.fps);
}

// Pi 4 / generic V4L2 stateful encoder. Bitrate is bps here.
std::string stage_v4l2(const Options& o) {
  return std::format(
      "v4l2convert ! "
      "v4l2h264enc extra-controls=\"controls,"
      "video_bitrate={},h264_i_frame_period={}\" ! "
      "video/x-h264,level=(string)4",
      o.bitrate_kbps * 1000, o.fps);
}

// Rockchip (gstreamer-rockchip). NV12 passes straight through, no videoconvert
// on the hot path. Bitrate is bps.
std::string stage_mpp(const Options& o) {
  return std::format("mpph264enc bps={} gop={} rc-mode=cbr",
                     o.bitrate_kbps * 1000, o.fps);
}

// NVIDIA Jetson (L4T). nvvidconv uploads NV12 into NVMM memory for the hardware
// encoder. Bitrate is bps; iframeinterval is the GOP length in frames;
// control-rate=1 is constant bitrate. insert-sps-pps re-sends parameter sets so
// late-joining RTSP clients can start decoding.
std::string stage_nvenc(const Options& o) {
  return std::format(
      "nvvidconv ! video/x-raw(memory:NVMM),format=NV12 ! "
      "nvv4l2h264enc bitrate={} iframeinterval={} "
      "control-rate=1 insert-sps-pps=true",
      o.bitrate_kbps * 1000, o.fps);
}

// Intel / AMD VA-API via the modern `va` plugin. vapostproc uploads to a VA
// surface. Unlike the V4L2/MPP/NVENC encoders, vah264enc's bitrate is kbps.
std::string stage_vaapi(const Options& o) {
  return std::format(
      "vapostproc ! "
      "vah264enc bitrate={} key-int-max={} rate-control=cbr",
      o.bitrate_kbps, o.fps);
}

// Probed in this order for `--encoder auto`: hardware encoders first, x264 last
// as the universal fallback. Adding a target is a new row plus a stage_*()
// builder — no changes to the parser or server.
const EncoderProfile kEncoders[] = {
    {"mpp", "mpph264enc", stage_mpp, "bps", "bps"},
    {"nvenc", "nvv4l2h264enc", stage_nvenc, "bitrate", "bps"},
    {"vaapi", "vah264enc", stage_vaapi, "bitrate", "kbps"},
    {"v4l2", "v4l2h264enc", stage_v4l2, nullptr, "bps"},
    {"x264", "x264enc", stage_x264, "bitrate", "kbps"},
};

const EncoderProfile* find_encoder(std::string_view name) {
  for (const auto& p : kEncoders)
    if (p.name == name) return &p;
  return nullptr;
}

// True if the profile's GStreamer element is registered on this system.
bool encoder_available(const EncoderProfile& p) {
  if (GstElementFactory* f = gst_element_factory_find(p.factory)) {
    gst_object_unref(f);
    return true;
  }
  return false;
}

// First installed encoder in table (priority) order, or null if none present.
const EncoderProfile* autodetect_encoder() {
  for (const auto& p : kEncoders)
    if (encoder_available(p)) return &p;
  return nullptr;
}

std::expected<int, std::string> parse_int(std::string_view s) {
  int v{};
  auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc{} || ptr != s.data() + s.size())
    return std::unexpected(std::format("not an integer: '{}'", s));
  return v;
}

// Dimensions, framerate and bitrate must be positive: a non-positive value
// yields nonsensical caps (framerate=0/1, width=-5) that fail deep inside
// negotiation with an opaque message. Reject it up front.
std::expected<int, std::string> parse_positive(std::string_view s) {
  return parse_int(s).and_then(
      [s](int v) -> std::expected<int, std::string> {
        if (v <= 0)
          return std::unexpected(std::format("must be positive: '{}'", s));
        return v;
      });
}

void usage(std::FILE* f, std::string_view argv0) {
  println(f,
               "usage: {} [--size WxH] [--fps N] [--bitrate KBPS]\n"
               "          [--encoder auto|x264|v4l2|mpp|nvenc|vaapi]\n"
               "          [--camera NAME]\n"
               "          [--address IP] [--port N] [--mount /path]\n"
               "          [--list-modes] [--no-camera-check] [-h|--help]",
               argv0);
}

std::expected<Options, std::string> parse_args(std::span<char*> args) {
  Options o;
  for (size_t i = 1; i < args.size(); ++i) {
    const std::string_view a{args[i]};
    auto next = [&]() -> std::expected<std::string_view, std::string> {
      if (++i >= args.size())
        return std::unexpected(std::format("{} requires a value", a));
      return std::string_view{args[i]};
    };
    if (a == "-h" || a == "--help") {
      o.help = true;
      return o;
    }
    if (a == "--list-modes") {
      o.list_modes = true;
      continue;
    }
    if (a == "--no-camera-check") {
      o.camera_check = false;
      continue;
    }
    if (a == "--size") {
      auto v = next();
      if (!v) return std::unexpected(v.error());
      const auto x = v->find('x');
      if (x == std::string_view::npos)
        return std::unexpected("--size expects WxH, e.g. 1920x1080");
      auto w = parse_positive(v->substr(0, x));
      auto h = parse_positive(v->substr(x + 1));
      if (!w || !h) return std::unexpected(w ? h.error() : w.error());
      o.width = *w;
      o.height = *h;
    } else if (a == "--fps") {
      auto v = next().and_then(parse_positive);
      if (!v) return std::unexpected(v.error());
      o.fps = *v;
    } else if (a == "--bitrate") {
      auto v = next().and_then(parse_positive);
      if (!v) return std::unexpected(v.error());
      o.bitrate_kbps = *v;
    } else if (a == "--encoder") {
      auto v = next();
      if (!v) return std::unexpected(v.error());
      if (*v == "auto") {
        o.encoder_auto = true;
      } else if (const EncoderProfile* p = find_encoder(*v)) {
        o.encoder = p;
      } else {
        return std::unexpected(std::format("unknown encoder '{}'", *v));
      }
    } else if (a == "--camera") {
      auto v = next();
      if (!v) return std::unexpected(v.error());
      o.camera = *v;
    } else if (a == "--address") {
      auto v = next();
      if (!v) return std::unexpected(v.error());
      o.address = *v;
    } else if (a == "--port") {
      auto v = next();
      if (!v) return std::unexpected(v.error());
      o.port = *v;
    } else if (a == "--mount") {
      auto v = next();
      if (!v) return std::unexpected(v.error());
      o.mount = *v;
      if (!o.mount.starts_with('/')) o.mount.insert(0, 1, '/');
    } else {
      return std::unexpected(std::format("unknown argument '{}'", a));
    }
  }
  return o;
}

// ------------------------------------------------------------ launch string

// The camera and the frames asked of it; what the encoder is fed.
std::string capture_stage(const Options& o) {
  const std::string src =
      o.camera.empty()
          ? std::string{"libcamerasrc"}
          : std::format("libcamerasrc camera-name=\"{}\"", o.camera);
  return std::format(
      "{} ! video/x-raw,width={},height={},framerate={}/1,format=NV12", src,
      o.width, o.height, o.fps);
}

std::string build_launch(const Options& o) {
  // config-interval=-1: SPS/PPS re-sent with every IDR, so late-joining RTSP
  // clients (and any downstream hardware decoder) always get parameter sets.
  return std::format(
      "( {} ! "
      "{} ! "
      "h264parse config-interval=-1 ! "
      "rtph264pay name=pay0 pt=96 aggregate-mode=zero-latency )",
      capture_stage(o), o.encoder->stage(o));
}

// ------------------------------------------------------------ camera check

// How long the camera has to deliver its first frame.
constexpr int kCameraCheckSeconds = 5;

// Asks the camera for one frame as the stream will. Some cameras accept a
// size and then deliver nothing, with no error (a UVC webcam at a size its
// USB link cannot carry, for one). The server would start, and answer every
// client with 503 once the media gave up waiting for a frame.
std::expected<void, std::string> check_camera(const Options& o) {
  GError* err = nullptr;
  GRef<GstElement> pipeline{gst_parse_launch(
      std::format("{} ! fakesink num-buffers=1 sync=false", capture_stage(o))
          .c_str(),
      &err)};
  if (!pipeline || err) {
    std::string why = err ? err->message : "no pipeline";
    g_clear_error(&err);
    return std::unexpected(std::move(why));
  }
  GRef<GstBus> bus{gst_element_get_bus(pipeline.get())};
  gst_element_set_state(pipeline.get(), GST_STATE_PLAYING);
  // The sink posts EOS after its one frame.
  GstMessage* msg = gst_bus_timed_pop_filtered(
      bus.get(), kCameraCheckSeconds * GST_SECOND,
      static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
  std::expected<void, std::string> result;
  if (!msg) {
    result = std::unexpected(
        std::format("no frame in {} s", kCameraCheckSeconds));
  } else if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
    gchar* dbg = nullptr;
    gst_message_parse_error(msg, &err, &dbg);
    result = std::unexpected(std::format("{}: {}", GST_OBJECT_NAME(msg->src),
                                         err->message));
    g_clear_error(&err);
    g_free(dbg);
  }
  if (msg) gst_message_unref(msg);
  // Releases the camera for the stream's own pipeline.
  gst_element_set_state(pipeline.get(), GST_STATE_NULL);
  return result;
}

// ------------------------------------------------------------------ server

// Log asynchronous pipeline errors/warnings on a live shared media — e.g. the
// camera disappearing or the encoder faulting after hours of streaming — which
// otherwise leave clients stalled with nothing in the server log. (Errors
// during initial media construction are already reported to the client as an
// RTSP 5xx; gst-rtsp-server consumes those before this async watch dispatches.)
gboolean on_bus_message(GstBus*, GstMessage* msg, gpointer) {
  GError* err = nullptr;
  gchar* dbg = nullptr;
  switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR:
      gst_message_parse_error(msg, &err, &dbg);
      println(stderr, "pipeline error from {}: {} ({})",
              GST_OBJECT_NAME(msg->src), err->message, dbg ? dbg : "no detail");
      break;
    case GST_MESSAGE_WARNING:
      gst_message_parse_warning(msg, &err, &dbg);
      println(stderr, "pipeline warning from {}: {}",
              GST_OBJECT_NAME(msg->src), err->message);
      break;
    default:
      return G_SOURCE_CONTINUE;
  }
  g_clear_error(&err);
  g_free(dbg);
  return G_SOURCE_CONTINUE;
}

// A media that never gets its first frame gives up (after 20 s by default)
// and the client is answered 503, with nothing on the bus to log. The media
// is then unprepared without ever having been prepared: say so.
constexpr char kPreparedKey[] = "cam2rtsp-prepared";

void on_media_prepared(GstRTSPMedia* media, gpointer) {
  g_object_set_data(G_OBJECT(media), kPreparedKey, GINT_TO_POINTER(1));
}

void on_media_unprepared(GstRTSPMedia* media, gpointer data) {
  if (g_object_get_data(G_OBJECT(media), kPreparedKey) != nullptr) return;
  const auto* o = static_cast<const Options*>(data);
  println(stderr,
          "error: the stream did not start at {}x{} and {} fps, and the "
          "client was refused (503): no frame from the camera, or the "
          "encoder failed. --list-modes shows what the camera offers",
          o->width, o->height, o->fps);
}

// Keep the shared media alive (and the camera warm) across client churn:
// no suspend on pause, no teardown on EOS from a departing client.
void on_media_configure(GstRTSPMediaFactory*,
                        GstRTSPMedia* media,
                        gpointer options) {
  gst_rtsp_media_set_suspend_mode(media, GST_RTSP_SUSPEND_MODE_NONE);
  gst_rtsp_media_set_reusable(media, TRUE);
  gst_rtsp_media_set_shared(media, TRUE);
  // Route this media's pipeline bus to the log. gst-rtsp-server uses a sync
  // handler internally, so an async watch here coexists with it.
  GRef<GstElement> element{gst_rtsp_media_get_element(media)};
  if (element) {
    GRef<GstBus> bus{gst_element_get_bus(element.get())};
    if (bus) gst_bus_add_watch(bus.get(), on_bus_message, nullptr);
  }
  g_signal_connect(media, "prepared", G_CALLBACK(on_media_prepared), nullptr);
  g_signal_connect(media, "unprepared", G_CALLBACK(on_media_unprepared),
                   options);
}

gboolean on_signal(gpointer loop) {
  println("shutting down");
  g_main_loop_quit(static_cast<GMainLoop*>(loop));
  return G_SOURCE_REMOVE;
}

// Periodic expiry of session state for disconnected clients.
gboolean on_session_cleanup(gpointer server) {
  GRef<GstRTSPSessionPool> pool{
      gst_rtsp_server_get_session_pool(static_cast<GstRTSPServer*>(server))};
  gst_rtsp_session_pool_cleanup(pool.get());
  return G_SOURCE_CONTINUE;
}

// ------------------------------------------------------------- capabilities

using SizeFps = std::map<std::pair<int, int>, std::string>;

// Query the V4L2 capture node for per-size framerates. libcamera does not carry
// framerate in its caps or (for UVC) its FrameDurationLimits control, but its
// uvcvideo pipeline handler reads intervals straight from the V4L2 node via
// VIDIOC_ENUM_FRAMEINTERVALS — so we go to that same origin. Only raw
// (uncompressed) formats are consulted: MJPEG often advertises higher rates
// than the sensor delivers uncompressed, which is not what our NV12 pipeline
// gets. Returns the node label used (e.g. "/dev/video0 (MX Brio)"), or empty if
// no capture node exposed discrete intervals (typical for CSI sensors, whose
// timing lives on the sensor subdev rather than the capture node).
std::string query_v4l2_framerates(SizeFps& out) {
  for (int n = 0; n < 64; ++n) {
    const std::string path = std::format("/dev/video{}", n);
    const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK);
    if (fd < 0) continue;

    v4l2_capability cap{};
    if (::ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
      ::close(fd);
      continue;
    }
    const std::uint32_t dcaps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                                    ? cap.device_caps
                                    : cap.capabilities;
    if (!(dcaps &
          (V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_VIDEO_CAPTURE_MPLANE))) {
      ::close(fd);
      continue;
    }

    // size -> framerates present at that size, unioned across raw formats.
    std::map<std::pair<int, int>, std::set<double, std::greater<double>>> fps;
    v4l2_fmtdesc fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (fmt.index = 0; ::ioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0; ++fmt.index) {
      if (fmt.flags & V4L2_FMT_FLAG_COMPRESSED) continue;  // skip MJPEG/H264
      v4l2_frmsizeenum fs{};
      fs.pixel_format = fmt.pixelformat;
      for (fs.index = 0; ::ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) == 0;
           ++fs.index) {
        if (fs.type != V4L2_FRMSIZE_TYPE_DISCRETE) continue;
        const int w = fs.discrete.width, h = fs.discrete.height;
        v4l2_frmivalenum iv{};
        iv.pixel_format = fmt.pixelformat;
        iv.width = w;
        iv.height = h;
        for (iv.index = 0; ::ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &iv) == 0;
             ++iv.index) {
          // Interval is seconds/frame (numerator/denominator); fps inverts it.
          if (iv.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
            if (iv.discrete.numerator)
              fps[{w, h}].insert(static_cast<double>(iv.discrete.denominator) /
                                 iv.discrete.numerator);
          } else if (iv.stepwise.min.numerator && iv.stepwise.max.numerator) {
            fps[{w, h}].insert(static_cast<double>(iv.stepwise.min.denominator) /
                               iv.stepwise.min.numerator);  // fastest
            fps[{w, h}].insert(static_cast<double>(iv.stepwise.max.denominator) /
                               iv.stepwise.max.numerator);  // slowest
            break;
          }
        }
      }
    }
    ::close(fd);

    if (!fps.empty()) {
      for (const auto& [size, rates] : fps) {
        std::string s;
        for (double f : rates)
          s += (s.empty() ? "" : ", ") + std::format("{:g}", f);
        out[size] = s;
      }
      return std::format("{} ({})", path,
                         reinterpret_cast<const char*>(cap.card));
    }
  }
  return {};
}

// Print each distinct size the libcamera GstDevice advertises, annotated with
// the framerates valid at that size (from the V4L2 origin). Sizes come deduped
// and numerically sorted.
void print_camera_modes(GstDevice* dev) {
  // GstCaps is a GstMiniObject, not a GObject — unref with gst_caps_unref.
  GstCaps* caps = gst_device_get_caps(dev);
  if (!caps) {
    println("  (no caps advertised)");
    return;
  }
  std::set<std::pair<int, int>> sizes;
  for (guint i = 0; i < gst_caps_get_size(caps); ++i) {
    GstStructure* s = gst_caps_get_structure(caps, i);
    gint w = 0, h = 0;
    if (gst_structure_get_int(s, "width", &w) &&
        gst_structure_get_int(s, "height", &h))
      sizes.emplace(w, h);
  }
  gst_caps_unref(caps);

  SizeFps v4l2fps;
  const std::string node = query_v4l2_framerates(v4l2fps);

  if (node.empty())
    println("  sizes (--size WxH):");
  else
    println("  sizes (--size WxH) @ framerates (--fps), from V4L2 {}:", node);
  for (const auto& [w, h] : sizes) {
    if (auto it = v4l2fps.find({w, h}); it != v4l2fps.end())
      println("    {}x{}  @  {}", w, h, it->second);
    else
      println("    {}x{}", w, h);
  }
  if (node.empty())
    println(
        "  (framerates not exposed by libcamera here; pass --fps and the "
        "sensor clamps it. CSI sensors report a continuous range only.)");
}

int list_modes(const Options& o) {
  // The libcamera *device provider* reports concrete sensor modes with real
  // resolutions; the libcamerasrc element pad only exposes template caps until
  // it negotiates, so query the provider directly.
  GstDeviceProvider* provider =
      gst_device_provider_factory_get_by_name("libcameraprovider");
  if (!provider) {
    println(stderr, "error: libcamera device provider not available");
    return 1;
  }
  GList* devices = gst_device_provider_get_devices(provider);
  bool matched = false;
  for (GList* l = devices; l; l = l->next) {
    GstDevice* dev = GST_DEVICE(l->data);
    gchar* name = gst_device_get_display_name(dev);
    if (o.camera.empty() || o.camera == name) {
      matched = true;
      println("camera: {}", name);
      print_camera_modes(dev);
    }
    g_free(name);
  }
  g_list_free_full(devices, gst_object_unref);
  gst_object_unref(provider);
  if (!matched) {
    println(stderr, "error: no libcamera camera{} found",
            o.camera.empty() ? std::string{}
                             : std::format(" named '{}'", o.camera));
    return 1;
  }

  // Encoder bitrate range, reported in kbps (the unit --bitrate expects).
  println("");
  println("encoder: {} ({})", o.encoder->name, o.encoder->factory);
  GRef<GstElement> enc{gst_element_factory_make(o.encoder->factory, nullptr)};
  if (!enc) {
    println("  (element not installed here — cannot query bitrate range)");
    return 0;
  }
  if (!o.encoder->bitrate_prop) {
    println("  bitrate: set via V4L2 extra-controls (no static range)");
    return 0;
  }
  GParamSpec* ps = g_object_class_find_property(G_OBJECT_GET_CLASS(enc.get()),
                                                o.encoder->bitrate_prop);
  if (!ps) {
    println("  bitrate: property '{}' not found", o.encoder->bitrate_prop);
    return 0;
  }
  const bool bps = std::string_view{o.encoder->bitrate_unit} == "bps";
  auto kbps = [bps](gint64 v) { return bps ? v / 1000 : v; };
  if (G_IS_PARAM_SPEC_UINT(ps)) {
    GParamSpecUInt* u = G_PARAM_SPEC_UINT(ps);
    println("  --bitrate range: {}..{} kbps", kbps(u->minimum),
            kbps(u->maximum));
  } else if (G_IS_PARAM_SPEC_INT(ps)) {
    GParamSpecInt* n = G_PARAM_SPEC_INT(ps);
    println("  --bitrate range: {}..{} kbps", kbps(n->minimum),
            kbps(n->maximum));
  } else {
    println("  bitrate: property '{}' has an unexpected type",
            o.encoder->bitrate_prop);
  }
  return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
  gst_init(&argc, &argv);

  auto parsed = parse_args(std::span{argv, static_cast<size_t>(argc)});
  if (!parsed) {
    println(stderr, "error: {}", parsed.error());
    usage(stderr, argv[0]);
    return 1;
  }
  if (parsed->help) {
    usage(stdout, argv[0]);
    return 0;
  }
  Options opts = std::move(*parsed);

  // Resolve the encoder now that gst_init has registered the plugins: probe for
  // --encoder auto, otherwise default to x264 and warn if the chosen element is
  // missing (which would otherwise surface only as a client-side RTSP 5xx).
  if (opts.encoder_auto) {
    opts.encoder = autodetect_encoder();
    if (!opts.encoder) {
      std::string tried;
      for (const auto& p : kEncoders)
        tried += (tried.empty() ? "" : ", ") + std::string{p.name};
      println(stderr,
              "error: --encoder auto found no installed H.264 encoder "
              "(tried {})",
              tried);
      return 1;
    }
    println("auto-selected encoder: {} ({})", opts.encoder->name,
            opts.encoder->factory);
  } else {
    if (!opts.encoder) opts.encoder = find_encoder("x264");
    if (!encoder_available(*opts.encoder))
      println(stderr,
              "warning: encoder element '{}' not found; the pipeline will "
              "likely fail to start",
              opts.encoder->factory);
  }

  if (opts.list_modes) return list_modes(opts);

  if (opts.camera_check) {
    if (const auto ok = check_camera(opts); !ok) {
      println(stderr,
              "error: the camera did not deliver {}x{} at {} fps: {}\n"
              "  --list-modes shows the sizes it offers; --no-camera-check "
              "serves anyway",
              opts.width, opts.height, opts.fps, ok.error());
      return 1;
    }
  }

  const std::string launch = build_launch(opts);
  println("pipeline: {}", launch);

  MainLoop loop{g_main_loop_new(nullptr, FALSE)};

  GRef<GstRTSPServer> server{gst_rtsp_server_new()};
  gst_rtsp_server_set_address(server.get(), opts.address.c_str());
  gst_rtsp_server_set_service(server.get(), opts.port.c_str());

  GstRTSPMediaFactory* factory = gst_rtsp_media_factory_new();
  gst_rtsp_media_factory_set_launch(factory, launch.c_str());
  // One camera → one pipeline, fanned out to every client.
  gst_rtsp_media_factory_set_shared(factory, TRUE);
  gst_rtsp_media_factory_set_latency(factory, 0);
  gst_rtsp_media_factory_set_enable_rtcp(factory, TRUE);
  // opts outlives the main loop, and so every media.
  g_signal_connect(factory, "media-configure",
                   G_CALLBACK(on_media_configure), &opts);

  {
    GRef<GstRTSPMountPoints> mounts{
        gst_rtsp_server_get_mount_points(server.get())};
    // mount points takes ownership of the factory.
    gst_rtsp_mount_points_add_factory(mounts.get(), opts.mount.c_str(),
                                      factory);
  }

  if (gst_rtsp_server_attach(server.get(), nullptr) == 0) {
    println(stderr, "error: failed to attach RTSP server on port {}",
                 opts.port);
    return 1;
  }

  g_unix_signal_add(SIGINT, on_signal, loop.get());
  g_unix_signal_add(SIGTERM, on_signal, loop.get());
  g_timeout_add_seconds(10, on_session_cleanup, server.get());

  println("serving rtsp://{}:{}{}", opts.address, opts.port, opts.mount);
  g_main_loop_run(loop.get());
  return 0;
}
