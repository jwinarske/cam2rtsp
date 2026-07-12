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

#include <charconv>
#include <cstdio>
#include <expected>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <string_view>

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

enum class Encoder { x264, v4l2, mpp };

struct Options {
  int width = 1920;
  int height = 1080;
  int fps = 30;
  int bitrate_kbps = 4000;  // x264enc "bitrate" property unit
  Encoder encoder = Encoder::x264;
  std::string camera;  // libcamerasrc camera-name; empty = first camera
  std::string address = "0.0.0.0";  // interface to bind; 0.0.0.0 = all
  std::string port = "8554";
  std::string mount = "/cam";
  bool help = false;
};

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
               "          [--encoder x264|v4l2|mpp] [--camera NAME]\n"
               "          [--address IP] [--port N] [--mount /path]\n"
               "          [-h|--help]",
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
      if (*v == "x264")
        o.encoder = Encoder::x264;
      else if (*v == "v4l2")
        o.encoder = Encoder::v4l2;
      else if (*v == "mpp")
        o.encoder = Encoder::mpp;
      else
        return std::unexpected(std::format("unknown encoder '{}'", *v));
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

std::string encoder_stage(const Options& o) {
  switch (o.encoder) {
    case Encoder::x264:
      // key-int-max = fps → one IDR per second, matching the reference line.
      return std::format(
          "videoconvert ! "
          "x264enc tune=zerolatency speed-preset=ultrafast "
          "bitrate={} key-int-max={}",
          o.bitrate_kbps, o.fps);
    case Encoder::v4l2:
      // Pi 4 / generic V4L2 stateful encoder. Bitrate is bps here.
      return std::format(
          "v4l2convert ! "
          "v4l2h264enc extra-controls=\"controls,"
          "video_bitrate={},h264_i_frame_period={}\" ! "
          "video/x-h264,level=(string)4",
          o.bitrate_kbps * 1000, o.fps);
    case Encoder::mpp:
      // Rockchip (gstreamer-rockchip). NV12 passes straight through, no
      // videoconvert on the hot path. Bitrate is bps.
      return std::format("mpph264enc bps={} gop={} rc-mode=cbr",
                         o.bitrate_kbps * 1000, o.fps);
  }
  return {};  // unreachable
}

std::string build_launch(const Options& o) {
  const std::string src =
      o.camera.empty()
          ? std::string{"libcamerasrc"}
          : std::format("libcamerasrc camera-name=\"{}\"", o.camera);

  // config-interval=-1: SPS/PPS re-sent with every IDR, so late-joining RTSP
  // clients (and any downstream hardware decoder) always get parameter sets.
  return std::format(
      "( {} ! "
      "video/x-raw,width={},height={},framerate={}/1,format=NV12 ! "
      "{} ! "
      "h264parse config-interval=-1 ! "
      "rtph264pay name=pay0 pt=96 aggregate-mode=zero-latency )",
      src, o.width, o.height, o.fps, encoder_stage(o));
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

// Keep the shared media alive (and the camera warm) across client churn:
// no suspend on pause, no teardown on EOS from a departing client.
void on_media_configure(GstRTSPMediaFactory*, GstRTSPMedia* media, gpointer) {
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

}  // namespace

int main(int argc, char* argv[]) {
  gst_init(&argc, &argv);

  const auto opts = parse_args(std::span{argv, static_cast<size_t>(argc)});
  if (!opts) {
    println(stderr, "error: {}", opts.error());
    usage(stderr, argv[0]);
    return 1;
  }
  if (opts->help) {
    usage(stdout, argv[0]);
    return 0;
  }

  const std::string launch = build_launch(*opts);
  println("pipeline: {}", launch);

  MainLoop loop{g_main_loop_new(nullptr, FALSE)};

  GRef<GstRTSPServer> server{gst_rtsp_server_new()};
  gst_rtsp_server_set_address(server.get(), opts->address.c_str());
  gst_rtsp_server_set_service(server.get(), opts->port.c_str());

  GstRTSPMediaFactory* factory = gst_rtsp_media_factory_new();
  gst_rtsp_media_factory_set_launch(factory, launch.c_str());
  // One camera → one pipeline, fanned out to every client.
  gst_rtsp_media_factory_set_shared(factory, TRUE);
  gst_rtsp_media_factory_set_latency(factory, 0);
  gst_rtsp_media_factory_set_enable_rtcp(factory, TRUE);
  g_signal_connect(factory, "media-configure",
                   G_CALLBACK(on_media_configure), nullptr);

  {
    GRef<GstRTSPMountPoints> mounts{
        gst_rtsp_server_get_mount_points(server.get())};
    // mount points takes ownership of the factory.
    gst_rtsp_mount_points_add_factory(mounts.get(), opts->mount.c_str(),
                                      factory);
  }

  if (gst_rtsp_server_attach(server.get(), nullptr) == 0) {
    println(stderr, "error: failed to attach RTSP server on port {}",
                 opts->port);
    return 1;
  }

  g_unix_signal_add(SIGINT, on_signal, loop.get());
  g_unix_signal_add(SIGTERM, on_signal, loop.get());
  g_timeout_add_seconds(10, on_session_cleanup, server.get());

  println("serving rtsp://{}:{}{}", opts->address, opts->port, opts->mount);
  g_main_loop_run(loop.get());
  return 0;
}
