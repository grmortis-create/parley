// parley-capture: grabs a monitor or window on the GPU, encodes it with the encoder the user picked
// (NVENC, Quick Sync, AMF, x264, x265) and writes length-prefixed packets to stdout.
//
//   parley-capture probe
//   parley-capture wait                                      get everything ready, then read the "stream" options from stdin,
//                                                            one line, separated by tabs
//   parley-capture mux <out.mp4> <h264|hevc|av1> <w> <h>     packets on stdin -> MP4, no re-encoding (used for clips)
//   parley-capture stream --monitor <HMONITOR> | --window <HWND>  --encoders a,b,c  --height 1080 --fps 60
//                         --bitrate 12000 --preset latency|balanced|quality --cursor 1 [--gop 10]
// stdin while streaming:  "k" = key frame now, "b <kbps>" = new bitrate, "f <fps>" = new frame rate,
//                          "h <height>" = new resolution, "q" or EOF = quit
//
// Packet: u32 payloadLen | u8 type | u8 flags | u16 reserved | i64 captureWallUs | u32 encodeUs | payload
//   type 0 = JSON info, 1 = video access unit (Annex B / OBU; flags bit0 = key), 2 = JSON error or notice
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <avrt.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <fcntl.h>
#include <io.h>
#include <roapi.h>
#include <timeapi.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <winstring.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavformat/avformat.h>
#include <libavfilter/buffersink.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
}

static std::mutex g_out;
static HANDLE g_stdout;
static std::string g_lastLog;
static std::mutex g_logMx;

static void logCb(void *, int level, const char *fmt, va_list vl) {
  if (level > AV_LOG_WARNING) return;
  char b[1024];
  vsnprintf(b, sizeof b, fmt, vl);
  fputs(b, stderr);
  if (level <= AV_LOG_ERROR) {
    std::lock_guard<std::mutex> l(g_logMx);
    g_lastLog = b;
    while (!g_lastLog.empty() && (g_lastLog.back() == '\n' || g_lastLog.back() == '\r')) g_lastLog.pop_back();
  }
}
static std::string takeLog() {
  std::lock_guard<std::mutex> l(g_logMx);
  std::string s;
  s.swap(g_lastLog);
  return s;
}
static std::string jsonEsc(const std::string &s) {
  std::string o;
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c < 32 || c > 126) o += ' ';
    else o += (char)c;
  }
  return o;
}
static std::string averr(int e) {
  char b[128];
  av_strerror(e, b, sizeof b);
  return b;
}

static void emit(uint8_t type, uint8_t flags, int64_t capUs, uint32_t encUs, const uint8_t *data, uint32_t len) {
  static std::vector<uint8_t> buf;
  std::lock_guard<std::mutex> l(g_out);
  buf.resize(20 + len);
  memcpy(&buf[0], &len, 4);
  buf[4] = type; buf[5] = flags; buf[6] = buf[7] = 0;
  memcpy(&buf[8], &capUs, 8);
  memcpy(&buf[16], &encUs, 4);
  if (len) memcpy(&buf[20], data, len);
  size_t off = 0;
  while (off < buf.size()) {
    DWORD w = 0;
    if (!WriteFile(g_stdout, buf.data() + off, (DWORD)(buf.size() - off), &w, nullptr)) ExitProcess(0);
    off += w;
  }
}
static void emitJson(uint8_t type, const std::string &s) { emit(type, 0, av_gettime(), 0, (const uint8_t *)s.data(), (uint32_t)s.size()); }

// ---------------------------------------------------------------- options

struct Opts {
  unsigned long long monitor = 0, window = 0;
  int height = 1080, fps = 60, bitrate = 12000, gop = 10, cursor = 1, monitorIdx = 0;
  std::string encoders = "h264_nvenc,h264_qsv,h264_amf,libx264", preset = "latency";
};

static bool has(const std::string &s, const char *n) { return s.find(n) != std::string::npos; }

static void setRate(AVCodecContext *c, const std::string &name, int kbps, int fps) {
  c->bit_rate = kbps * 1000LL;
  c->rc_max_rate = c->bit_rate;
  // A tight buffer (about 1.5 frames) keeps every frame small enough to leave the machine within one frame time.
  double frames = has(name, "x26") ? 2.0 : 1.5;
  c->rc_buffer_size = (int)std::min<int64_t>(INT_MAX, (int64_t)(c->bit_rate / fps * frames));
}

static AVCodecContext *openEncoder(const std::string &name, int w, int h, int fps, int kbps, const std::string &preset, int gopSec, AVPixelFormat fmt,
                                   AVBufferRef *frames, std::string &err) {
  const AVCodec *codec = avcodec_find_encoder_by_name(name.c_str());
  if (!codec) { err = "not built in"; return nullptr; }
  AVCodecContext *c = avcodec_alloc_context3(codec);
  c->width = w; c->height = h;
  c->time_base = {1, 1000000};
  c->framerate = {fps, 1};
  c->pix_fmt = fmt;
  c->gop_size = fps * gopSec;
  c->max_b_frames = 0;
  c->flags |= AV_CODEC_FLAG_LOW_DELAY;
  c->color_range = AVCOL_RANGE_MPEG;
  c->colorspace = AVCOL_SPC_BT709; c->color_primaries = AVCOL_PRI_BT709; c->color_trc = AVCOL_TRC_BT709;
  setRate(c, name, kbps, fps);
  if (frames) c->hw_frames_ctx = av_buffer_ref(frames);
  auto set = [&](const char *k, const char *v) { av_opt_set(c->priv_data, k, v, 0); };
  int q = preset == "quality" ? 2 : preset == "balanced" ? 1 : 0;
  if (has(name, "nvenc")) {
    const char *p[] = {"p2", "p4", "p6"};
    set("preset", p[q]); set("tune", "ull"); set("rc", "cbr"); set("zerolatency", "1"); set("delay", "0"); set("forced-idr", "1");
    if (q >= 1) set(has(name, "h264") ? "spatial-aq" : "spatial_aq", "1");
    if (q == 2) set("multipass", "qres");
    if (has(name, "h264")) set("profile", "high");
  } else if (has(name, "amf")) {
    const char *p[] = {"speed", "balanced", "quality"};
    set("usage", "ultralowlatency"); set("quality", p[q]); set("rc", "cbr"); set("forced_idr", "1"); set("filler_data", "0"); set("latency", "1");
    set("header_insertion_mode", "idr"); set("query_timeout", "50");
  } else if (has(name, "qsv")) {
    const char *p[] = {"veryfast", "faster", "medium"};
    set("preset", p[q]); set("async_depth", "1"); set("forced_idr", "1"); set("low_delay_brc", "1"); set("scenario", "displayremoting"); set("look_ahead", "0");
  } else if (name == "libx264") {
    // Half of the processor at most. The rest is for your game and your voice.
    c->thread_count = std::clamp((int)std::thread::hardware_concurrency() / 2, 1, 12);
    const char *p[] = {"ultrafast", "superfast", "veryfast"};
    set("preset", p[q]); set("tune", "zerolatency"); set("forced-idr", "1"); set("profile", q ? "high" : "main");
  } else if (name == "libx265") {
    const char *p[] = {"ultrafast", "ultrafast", "superfast"};
    set("preset", p[q]); set("tune", "zerolatency"); set("forced-idr", "1"); set("x265-params", "log-level=error:repeat-headers=1:scenecut=0:hrd=0");
  }
  int r = avcodec_open2(c, codec, nullptr);
  if (r < 0) {
    err = takeLog();
    if (err.empty()) err = averr(r);
    avcodec_free_context(&c);
    return nullptr;
  }
  return c;
}

// ---------------------------------------------------------------- capture graph

struct Graph {
  AVFilterGraph *g = nullptr;
  AVFilterContext *sink = nullptr;
  bool open(const std::string &desc, std::string &err) {
    g = avfilter_graph_alloc();
    AVFilterInOut *in = nullptr, *out = nullptr;
    int r = avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, g);
    if (r >= 0) {
      in = avfilter_inout_alloc();
      in->name = av_strdup("out"); in->filter_ctx = sink; in->pad_idx = 0; in->next = nullptr;
      r = avfilter_graph_parse_ptr(g, (desc + "[out]").c_str(), &in, &out, nullptr);
    }
    if (r >= 0) r = avfilter_graph_config(g, nullptr);
    avfilter_inout_free(&in); avfilter_inout_free(&out);
    if (r < 0) {
      err = takeLog();
      if (err.empty()) err = averr(r);
      close();
      return false;
    }
    return true;
  }
  void close() { avfilter_graph_free(&g); sink = nullptr; }
};

static int64_t qpc100ns() {
  static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return (int64_t)((double)t.QuadPart * 1e7 / (double)f.QuadPart);
}

static void boostGpuPriority() {
  // Same trick OBS and Sunshine use so capture keeps its frame rate while a game saturates the GPU.
  if (HMODULE gdi = LoadLibraryW(L"gdi32.dll")) {
    typedef LONG(WINAPI * Fn)(HANDLE, int);
    if (auto fn = (Fn)(void *)GetProcAddress(gdi, "D3DKMTSetProcessSchedulingPriorityClass")) fn(GetCurrentProcess(), 4 /* HIGH */);
  }
  SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
}

// ---------------------------------------------------------------- codec strings for WebCodecs

static std::vector<uint8_t> unescape(const uint8_t *p, size_t n) {
  std::vector<uint8_t> o;
  for (size_t i = 0; i < n && o.size() < 64; i++) {
    if (i + 2 < n && p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 3) { o.push_back(0); o.push_back(0); i += 2; continue; }
    o.push_back(p[i]);
  }
  return o;
}
static std::string codecString(const std::string &enc, const uint8_t *d, size_t n) {
  char b[64];
  if (has(enc, "av1")) return "av01.0.13M.08";
  bool hevc = has(enc, "hevc") || has(enc, "x265");
  for (size_t i = 0; i + 6 < n; i++) {
    if (d[i] || d[i + 1] || d[i + 2] != 1) continue;
    const uint8_t *nal = d + i + 3;
    if (!hevc && (nal[0] & 31) == 7) { snprintf(b, sizeof b, "avc1.%02x%02x%02x", nal[1], nal[2], nal[3]); return b; }
    if (hevc && ((nal[0] >> 1) & 63) == 33) {
      auto s = unescape(nal, n - i - 3);
      if (s.size() > 14) { snprintf(b, sizeof b, "hev1.%d.6.L%d.B0", s[3] & 31, s[14]); return b; }
    }
  }
  return hevc ? "hev1.1.6.L153.B0" : "avc1.640033";
}

// ---------------------------------------------------------------- probe

static int probe() {
  const char *names[] = {"h264_nvenc", "hevc_nvenc", "av1_nvenc", "h264_qsv", "hevc_qsv", "av1_qsv", "h264_amf", "hevc_amf", "av1_amf", "libx264", "libx265"};
  std::string out = "[";
  for (const char *n : names) {
    std::string err;
    const AVPixelFormat fmt = strcmp(n, "libx265") ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
    int64_t t0 = av_gettime_relative();
    AVCodecContext *c = openEncoder(n, 1280, 720, 60, 6000, "latency", 2, fmt, nullptr, err);
    bool ok = false;
    double ms = 0;
    if (c) {
      AVFrame *f = av_frame_alloc();
      f->format = fmt; f->width = 1280; f->height = 720;
      av_frame_get_buffer(f, 0);
      AVPacket *p = av_packet_alloc();
      int64_t t = 0; int got = 0;
      for (int i = 0; i < 30; i++) {
        av_frame_make_writable(f);
        for (int y = 0; y < 720; y++) for (int x = 0; x < 1280; x++) f->data[0][y * f->linesize[0] + x] = (uint8_t)(x + y + i * 5);
        for (int pl = 1; pl < 4 && f->data[pl]; pl++) memset(f->data[pl], 128, (size_t)f->linesize[pl] * 360);
        f->pts = i * 16667;
        int64_t a = av_gettime_relative();
        if (avcodec_send_frame(c, f) < 0) break;
        while (avcodec_receive_packet(c, p) >= 0) { got++; av_packet_unref(p); }
        if (i >= 10) t += av_gettime_relative() - a;
      }
      ok = got > 0;
      ms = t / 20.0 / 1000.0;
      if (!ok) err = takeLog();
      av_packet_free(&p); av_frame_free(&f); avcodec_free_context(&c);
    }
    char b[512];
    snprintf(b, sizeof b, "%s{\"name\":\"%s\",\"ok\":%s,\"encodeMs\":%.2f,\"openMs\":%.0f,\"error\":\"%s\"}", out.size() > 1 ? "," : "", n, ok ? "true" : "false", ms,
             (av_gettime_relative() - t0) / 1000.0, jsonEsc(ok ? "" : err).substr(0, 300).c_str());
    out += b;
  }
  out += "]\n";
  fputs(out.c_str(), stdout);
  return 0;
}

// ---------------------------------------------------------------- stream

static std::atomic<bool> g_key{true};
static std::atomic<int> g_kbps{0};
static std::atomic<int> g_fps{0}, g_height{0};

static void sourceSize(const Opts &o, int &w, int &h) {
  RECT r{};
  if (o.window) {
    HWND wnd = (HWND)(uintptr_t)o.window;
    if (IsIconic(wnd)) ShowWindow(wnd, SW_SHOWNOACTIVATE);
    if (FAILED(DwmGetWindowAttribute(wnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof r))) GetWindowRect(wnd, &r);
    // The capture leaves the title bar and borders out; with their height counted, a black strip stays at the bottom.
    RECT in{};
    if (GetClientRect(wnd, &in) && in.right > 0 && in.bottom > 0) r = in;
  } else {
    MONITORINFO mi{};
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW((HMONITOR)(uintptr_t)o.monitor, &mi)) r = mi.rcMonitor;
  }
  w = r.right - r.left; h = r.bottom - r.top;
  if (w <= 0 || h <= 0) { w = 1920; h = 1080; }
}

static bool isSoftware(const std::string &name) { return name.rfind("libx", 0) == 0; }

/// Leaves out encoders whose graphics card is not in this PC. Trying them for real means opening the screen capture over
/// and over, which takes many seconds on a slow PC.
static bool hardwareHere(const std::string &name) {
  const wchar_t *dll = has(name, "nvenc") ? L"nvEncodeAPI64.dll" : has(name, "amf") ? L"amfrt64.dll" : nullptr;
  if (dll) {
    HMODULE m = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (m) FreeLibrary(m);
    return m != nullptr;
  }
  if (has(name, "qsv")) {
    IDXGIFactory1 *f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&f))) return true;
    bool intel = false;
    IDXGIAdapter1 *a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; i++) {
      DXGI_ADAPTER_DESC1 d{};
      if (SUCCEEDED(a->GetDesc1(&d)) && d.VendorId == 0x8086) intel = true;
      a->Release();
    }
    f->Release();
    return intel;
  }
  return true;
}

/// The screen being captured. Its thread always keeps just the newest picture.
struct Capture {
  Graph graph;
  bool gfx = true;  // Windows Graphics Capture, else desktop duplication
  std::mutex mx;
  std::condition_variable cv;
  AVFrame *latest = nullptr;
  uint64_t seq = 0;
  bool ended = false, done = false;
  int endErr = 0;
  std::atomic<bool> stop{false};

  static void run(std::shared_ptr<Capture> c) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    DWORD task = 0;
    AvSetMmThreadCharacteristicsW(L"Capture", &task);
    int slow = 0, r = 0;
    while (!c->stop) {
      AVFrame *f = av_frame_alloc();
      r = av_buffersink_get_frame(c->graph.sink, f);
      if (r < 0) av_frame_free(&f);
      if (r == AVERROR(EAGAIN)) continue;
      // A PC under full load can miss the one second FFmpeg waits for. That is a hiccup, not the end of the stream.
      if (r == AVERROR(ETIMEDOUT) && ++slow < 10) continue;
      if (r < 0) break;
      slow = 0;
      std::lock_guard<std::mutex> l(c->mx);
      int64_t age = c->gfx ? std::max<int64_t>(0, (qpc100ns() - f->pts) / 10) : 0;
      f->pkt_dts = av_gettime() - age;  // wall clock of capture
      if (c->latest) av_frame_free(&c->latest);
      c->latest = f;
      c->seq++;
      c->cv.notify_all();
    }
    std::lock_guard<std::mutex> l(c->mx);
    c->ended = c->done = true;
    c->endErr = r;
    c->cv.notify_all();
  }
  /// Waits for the thread. Should it hang inside Windows, its memory is left alone rather than pulled away under it.
  void close() {
    stop = true;
    std::unique_lock<std::mutex> l(mx);
    if (latest) av_frame_free(&latest);
    if (!cv.wait_for(l, std::chrono::milliseconds(2500), [&] { return done; })) return;
    if (latest) av_frame_free(&latest);
    l.unlock();
    graph.close();
  }
};

struct Session {
  std::shared_ptr<Capture> cap;
  AVCodecContext *enc = nullptr;
  std::string used, path;
  AVPixelFormat fmt = AV_PIX_FMT_NONE;
  size_t source = 0;
  int fps = 0;
};

/// Finds the first encoder and capture method that work together.
static bool openSession(Session &s, const Opts &o, const std::vector<std::string> &names, const std::vector<std::string> &sources, std::vector<bool> &bad, std::string &errors) {
  for (const auto &name : names) {
    struct Try { std::string tail; const char *label; };
    std::vector<Try> tries;
    if (has(name, "nvenc")) tries.push_back({"", "gpu"});
    if (has(name, "amf")) tries.push_back({",scale_d3d11=format=nv12", "gpu"});
    if (has(name, "qsv")) tries.push_back({",scale_d3d11=format=nv12,hwmap=derive_device=qsv,format=qsv", "gpu"});
    const std::string sw = name == "libx265" ? ",format=nv12,scale,format=yuv420p" : ",format=nv12";
    tries.push_back({",scale_d3d11=format=nv12,hwdownload" + sw, "copy"});
    tries.push_back({",hwdownload,format=bgra,scale=out_color_matrix=bt709:out_range=tv,format=" + std::string(name == "libx265" ? "yuv420p" : "nv12"), "cpu"});
    bool hopeless = false;
    for (size_t i = 0; i < sources.size() && !hopeless; i++) {
      if (bad[i]) continue;
      bool captured = false;
      for (const auto &t : tries) {
        std::string err;
        auto cap = std::make_shared<Capture>();
        if (!cap->graph.open(sources[i] + t.tail, err)) { errors += name + "/" + t.label + " capture: " + err + "; "; continue; }
        captured = true;
        AVFilterContext *k = cap->graph.sink;
        s.fmt = (AVPixelFormat)av_buffersink_get_format(k);
        s.enc = openEncoder(name, av_buffersink_get_w(k), av_buffersink_get_h(k), s.fps, o.bitrate, o.preset, o.gop, s.fmt, av_buffersink_get_hw_frames_ctx(k), err);
        if (s.enc) {
          s.cap = cap; s.used = name; s.source = i;
          s.path = std::string(t.label) + (i ? "+dda" : "");
          cap->gfx = i == 0;
          return true;
        }
        errors += name + "/" + t.label + ": " + err + "; ";
        cap->graph.close();
        // It refuses plain pictures from memory too, so no other way of capturing will change its mind.
        if (strcmp(t.label, "gpu")) { hopeless = true; break; }
      }
      if (!captured) bad[i] = true;
    }
  }
  return false;
}

static void fatal(const std::string &message, const std::string &detail) {
  emitJson(2, "{\"fatal\":true,\"message\":\"" + jsonEsc(message) + "\",\"detail\":\"" + jsonEsc(detail).substr(0, 1500) + "\"}");
}

enum class End { Closed, NoPicture, CaptureLost, EncoderLost, Resize };

static int stream(const Opts &first) {
  boostGpuPriority();
  timeBeginPeriod(1);
  Opts o = first;  // resolution and frame rate can change while streaming
  int sw, sh, W, H;
  std::vector<std::string> sources;
  auto size = [&] {
    sourceSize(o, sw, sh);
    double k = std::min({1.0, (double)o.height / sh, 4096.0 / sw});
    W = std::max(128, (int)(sw * k + 0.5)) & ~1;
    H = std::max(128, (int)(sh * k + 0.5)) & ~1;
    char src[512];
    std::string target = o.window ? "hwnd=" + std::to_string(o.window) : "hmonitor=" + std::to_string(o.monitor);
    snprintf(src, sizeof src, "gfxcapture=%s:capture_cursor=%d:display_border=0:max_framerate=240:width=%d:height=%d:resize_mode=scale_aspect:scale_mode=%s", target.c_str(),
             o.cursor, W, H, k < 0.999 ? "bicubic" : "point");
    char dda[256];
    snprintf(dda, sizeof dda, "ddagrab=output_idx=%d:draw_mouse=%d:framerate=%d:dup_frames=0,scale_d3d11=width=%d:height=%d", o.monitorIdx, o.cursor, o.fps, W, H);
    sources = {src};
    if (!o.window) sources.push_back(dda);
  };
  size();

  std::vector<std::string> names;
  std::string errors;
  for (size_t p = 0; p < o.encoders.size();) {
    size_t e = o.encoders.find(',', p);
    if (e == std::string::npos) e = o.encoders.size();
    std::string n = o.encoders.substr(p, e - p);
    if (hardwareHere(n)) names.push_back(n); else errors += n + ": not in this PC; ";
    p = e + 1;
  }

  std::thread([] {
    char line[64];
    while (fgets(line, sizeof line, stdin)) {
      if (line[0] == 'k') g_key = true;
      else if (line[0] == 'b') g_kbps = std::max(200, atoi(line + 1));
      else if (line[0] == 'f') g_fps = std::clamp(atoi(line + 1), 5, 240);
      else if (line[0] == 'h') g_height = std::clamp(atoi(line + 1), 240, 4320);
      else if (line[0] == 'q') break;
    }
    ExitProcess(0);
  }).detach();

  AVPacket *pkt = av_packet_alloc();
  std::vector<bool> bad(sources.size(), false);
  Session s;
  s.fps = o.fps;
  int kbps = o.bitrate, restarts = 0;
  bool wasLive = false;

  for (;;) {
    if (!openSession(s, o, names, sources, bad, errors)) {
      // Right after a display change nothing opens for a moment.
      if (wasLive && ++restarts <= 8) { std::fill(bad.begin(), bad.end(), false); av_usleep(500000); continue; }
      bool captureFailed = std::all_of(bad.begin(), bad.end(), [](bool b) { return b; });
      fatal(captureFailed ? (o.window ? "Windows does not allow capturing that window. Try sharing the whole screen." : "Windows would not let Parley capture that screen.") : "No video encoder works on this PC.", errors);
      return 2;
    }
    const bool soft = isSoftware(s.used);
    // On the processor the stream shares its cores with your voice, so it does not push ahead quite as hard.
    SetPriorityClass(GetCurrentProcess(), soft ? ABOVE_NORMAL_PRIORITY_CLASS : HIGH_PRIORITY_CLASS);
    DWORD task = 0;
    HANDLE mm = soft ? nullptr : AvSetMmThreadCharacteristicsW(L"Games", &task);
    W = s.enc->width; H = s.enc->height;
    if (kbps != o.bitrate) g_kbps = kbps;
    g_key = true;
    std::thread(Capture::run, s.cap).detach();

    AVFrame *cur = nullptr;
    uint64_t seen = 0;
    int64_t start = av_gettime_relative(), nextDue = start, lastEnc = 0, lastPts = -1, interval = 1000000 / s.fps;
    int idle = 0, failures = 0, late = 0, timed = 0;
    bool infoSent = false;
    End end = End::Closed;
    std::string why;

    auto reopen = [&](int fps, int rate) {
      std::string err;
      AVBufferRef *hw = s.enc->hw_frames_ctx ? av_buffer_ref(s.enc->hw_frames_ctx) : nullptr;
      AVCodecContext *n = openEncoder(s.used, W, H, fps, rate, o.preset, o.gop, s.fmt, hw, err);
      av_buffer_unref(&hw);
      if (!n) return false;
      avcodec_free_context(&s.enc);
      s.enc = n;
      return true;
    };

    for (;;) {
      bool fresh = false;
      {
        std::unique_lock<std::mutex> l(s.cap->mx);
        s.cap->cv.wait_for(l, std::chrono::milliseconds(15), [&] { return s.cap->seq != seen || s.cap->ended; });
        if (s.cap->ended) {
          end = s.cap->endErr == AVERROR_EOF ? End::Closed : End::CaptureLost;
          why = averr(s.cap->endErr);
          break;
        }
        if (s.cap->seq != seen) {
          int64_t now = av_gettime_relative();
          if (now < nextDue - interval / 8) {
            // Faster source than the chosen frame rate: wait for the slot, then take the newest frame.
            int64_t wait = nextDue - now;
            l.unlock();
            av_usleep((unsigned)std::min<int64_t>(wait, interval));
            l.lock();
          }
          seen = s.cap->seq;
          if (cur) av_frame_free(&cur);
          cur = av_frame_clone(s.cap->latest);
          fresh = true;
        }
      }
      if (!cur) {
        if (av_gettime_relative() - start > 5000000) { end = End::NoPicture; break; }
        continue;
      }
      int64_t now = av_gettime_relative();
      bool key = g_key.load();
      if (fresh) idle = 0;
      else {
        // Static picture: send a few extra passes so text sharpens up, then go silent until something moves.
        if (!key && (idle >= 12 || now - lastEnc < 60000)) continue;
        idle++;
      }
      if (int h = g_height.exchange(0); h && h != o.height) {
        o.height = h;
        end = End::Resize;
        break;
      }
      if (int f = g_fps.exchange(0); f && f != s.fps) {
        o.fps = f;
        // The older capture method has the rate built in; the newer one takes any rate.
        if (s.source != 0) { end = End::Resize; break; }
        if (reopen(f, kbps)) {
          s.fps = f;
          interval = 1000000 / f;
          key = true;
          infoSent = false;
          late = timed = 0;
        }
      }
      nextDue = std::max(nextDue + interval, now - interval / 2);
      if (int want = g_kbps.exchange(0); want && want != kbps) {
        kbps = want;
        setRate(s.enc, s.used, kbps, s.fps);
        if ((has(s.used, "amf") || has(s.used, "x265")) && reopen(s.fps, kbps)) key = true;
      }
      // Three seconds in which encoding took nearly all the time there was: fewer frames, but a stream that flows.
      if (late > 2 * s.fps && s.fps > 20) {
        int fps = s.fps > 60 ? 60 : s.fps > 30 ? 30 : 20;
        if (reopen(fps, kbps)) {
          emitJson(2, "{\"fatal\":false,\"message\":\"encoding is too slow, going from " + std::to_string(s.fps) + " to " + std::to_string(fps) + " fps\"}");
          s.fps = fps;
          interval = 1000000 / fps;
          key = true;
          infoSent = false;
        }
        late = timed = 0;
      } else if (timed >= 3 * s.fps) late = timed = 0;
      g_key = false;
      int64_t capUs = fresh ? cur->pkt_dts : av_gettime();
      cur->pts = std::max(lastPts + 1, now - start);
      lastPts = cur->pts;
      cur->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
      if (key) cur->flags |= AV_FRAME_FLAG_KEY; else cur->flags &= ~AV_FRAME_FLAG_KEY;
      int64_t t0 = av_gettime_relative();
      int r = avcodec_send_frame(s.enc, cur);
      if (r < 0 && r != AVERROR(EAGAIN)) {
        if (++failures > 30) { end = End::EncoderLost; why = takeLog() + " " + averr(r); break; }
        g_key = true;
        continue;
      }
      failures = 0;
      while (avcodec_receive_packet(s.enc, pkt) >= 0) {
        uint32_t encUs = (uint32_t)(av_gettime_relative() - t0);
        bool isKey = pkt->flags & AV_PKT_FLAG_KEY;
        if (!infoSent) {
          const uint8_t *d = pkt->data; size_t n = (size_t)pkt->size;
          char b[512];
          snprintf(b, sizeof b, "{\"encoder\":\"%s\",\"path\":\"%s\",\"codec\":\"%s\",\"width\":%d,\"height\":%d,\"fps\":%d,\"sourceWidth\":%d,\"sourceHeight\":%d,\"kbps\":%d}",
                   s.used.c_str(), s.path.c_str(), codecString(s.used, d, n).c_str(), W, H, s.fps, sw, sh, kbps);
          emitJson(0, b);
          infoSent = wasLive = true;
        }
        emit(1, isKey ? 1 : 0, capUs, encUs, pkt->data, (uint32_t)pkt->size);
        av_packet_unref(pkt);
      }
      lastEnc = av_gettime_relative();
      if (soft) {
        timed++;
        late += lastEnc - t0 > interval * 8 / 10;
      }
    }

    if (cur) av_frame_free(&cur);
    const bool longRun = av_gettime_relative() - start > 30000000;
    avcodec_free_context(&s.enc);
    s.cap->close();
    s.cap.reset();
    if (mm) AvRevertMmThreadCharacteristics(mm);
    if (end == End::Closed) { fatal("The shared window was closed.", ""); return 0; }
    if (end == End::Resize) {
      s.fps = o.fps;
      size();
      std::fill(bad.begin(), bad.end(), false);
      continue;
    }
    errors = s.used + "/" + s.path + ": " + (end == End::NoPicture ? "no picture in 5 seconds" : why) + "; ";
    emitJson(2, "{\"fatal\":false,\"message\":\"starting over: " + jsonEsc(errors) + "\"}");
    if (longRun) restarts = 0;
    if (++restarts > 8) { fatal("The screen capture keeps stopping. Try another encoder in the share window.", errors); return 3; }
    if (end == End::NoPicture) bad[s.source] = true;
    if (end == End::EncoderLost && names.size() > 1) names.erase(std::remove(names.begin(), names.end(), s.used), names.end());
    if (end == End::CaptureLost) av_usleep(200000);
  }
}

// ---------------------------------------------------------------- clips

// Parameter sets at the start of a key frame: everything before the first picture NAL.
static size_t headerBytes(const std::string &codec, const std::vector<uint8_t> &d) {
  if (codec == "av1") return d.size();
  for (size_t i = 0; i + 3 < d.size(); i++) {
    if (d[i] || d[i + 1] || d[i + 2] != 1) continue;
    int t = codec == "h264" ? d[i + 3] & 31 : (d[i + 3] >> 1) & 63;
    if (codec == "h264" ? t >= 1 && t <= 5 : t < 32) return i && !d[i - 1] ? i - 1 : i;
  }
  return 0;
}

static int mux(const char *out, const std::string &codec, int w, int h) {
  _setmode(_fileno(stdin), _O_BINARY);
  AVFormatContext *fc = nullptr;
  if (avformat_alloc_output_context2(&fc, nullptr, "mp4", out) < 0) return 2;
  AVStream *st = avformat_new_stream(fc, nullptr);
  AVPacket *pkt = av_packet_alloc();
  int64_t first = 0, last = -1;
  bool open = false;
  for (;;) {
    uint8_t hd[20];
    if (fread(hd, 1, 20, stdin) != 20) break;
    uint32_t len; int64_t cap;
    memcpy(&len, hd, 4); memcpy(&cap, hd + 8, 8);
    std::vector<uint8_t> d(len);
    if (len > (64u << 20) || fread(d.data(), 1, len, stdin) != len) break;
    if (hd[4] != 1) continue;
    if (!open) {
      if (!(hd[5] & 1)) continue;
      size_t n = headerBytes(codec, d);
      AVCodecParameters *p = st->codecpar;
      p->codec_type = AVMEDIA_TYPE_VIDEO;
      p->codec_id = codec == "h264" ? AV_CODEC_ID_H264 : codec == "hevc" ? AV_CODEC_ID_HEVC : AV_CODEC_ID_AV1;
      p->width = w; p->height = h;
      if (codec == "hevc") p->codec_tag = MKTAG('h', 'v', 'c', '1');
      p->extradata = (uint8_t *)av_mallocz(n + AV_INPUT_BUFFER_PADDING_SIZE);
      memcpy(p->extradata, d.data(), n);
      p->extradata_size = (int)n;
      st->time_base = {1, 90000};
      if (avio_open(&fc->pb, out, AVIO_FLAG_WRITE) < 0 || avformat_write_header(fc, nullptr) < 0) { fputs(takeLog().c_str(), stderr); return 3; }
      first = cap; open = true;
    }
    int64_t ts = std::max(last + 1, av_rescale_q(cap - first, {1, 1000000}, st->time_base));
    last = ts;
    av_new_packet(pkt, (int)len);
    memcpy(pkt->data, d.data(), len);
    pkt->pts = pkt->dts = ts; pkt->stream_index = 0;
    if (hd[5] & 1) pkt->flags |= AV_PKT_FLAG_KEY;
    if (av_write_frame(fc, pkt) < 0) return 4;
    av_packet_unref(pkt);
  }
  if (!open) return 5;
  av_write_trailer(fc);
  avio_closep(&fc->pb);
  return 0;
}

/// The first capture of a process takes Windows almost two seconds, the next ones next to nothing. So this is done while
/// the user is still choosing what to share.
static void warmUp() {
  using Item = ABI::Windows::Graphics::Capture::IGraphicsCaptureItem;
  if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) return;
  const wchar_t name[] = L"Windows.Graphics.Capture.GraphicsCaptureItem";
  HSTRING s = nullptr;
  IGraphicsCaptureItemInterop *f = nullptr;
  Item *item = nullptr;
  if (SUCCEEDED(WindowsCreateString(name, (UINT32)wcslen(name), &s)) && SUCCEEDED(RoGetActivationFactory(s, __uuidof(IGraphicsCaptureItemInterop), (void **)&f)))
    f->CreateForMonitor(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), __uuidof(Item), (void **)&item);
  // Kept until the process ends: letting go of it would undo the work.
  WindowsDeleteString(s);
}

int main(int argc, char **argv) {
  _setmode(_fileno(stdout), _O_BINARY);
  g_stdout = GetStdHandle(STD_OUTPUT_HANDLE);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  av_log_set_callback(logCb);
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "probe") return probe();
  if (mode == "mux" && argc == 6) return mux(argv[2], argv[3], atoi(argv[4]), atoi(argv[5]));
  std::vector<std::string> args(argv + std::min(argc, 2), argv + argc);
  if (mode == "wait") {
    std::thread warm(warmUp);
    std::string line;
    for (int ch; (ch = fgetc(stdin)) != '\n';) {
      if (ch == EOF) ExitProcess(0);
      line += (char)ch;
    }
    for (size_t p = 0; p < line.size();) {
      size_t e = std::min(line.find('\t', p), line.size());
      args.push_back(line.substr(p, e - p));
      p = e + 1;
    }
    warm.join();
  } else if (mode != "stream") { fputs("usage: parley-capture probe | stream ...\n", stderr); return 1; }
  Opts o;
  for (size_t i = 0; i + 1 < args.size(); i += 2) {
    const std::string &a = args[i], &v = args[i + 1];
    if (a == "--monitor") o.monitor = strtoull(v.c_str(), nullptr, 10);
    else if (a == "--monitor-idx") o.monitorIdx = atoi(v.c_str());
    else if (a == "--window") o.window = strtoull(v.c_str(), nullptr, 10);
    else if (a == "--height") o.height = std::clamp(atoi(v.c_str()), 240, 4320);
    else if (a == "--fps") o.fps = std::clamp(atoi(v.c_str()), 5, 240);
    else if (a == "--bitrate") o.bitrate = std::clamp(atoi(v.c_str()), 300, 200000);
    else if (a == "--gop") o.gop = std::clamp(atoi(v.c_str()), 1, 60);
    else if (a == "--cursor") o.cursor = atoi(v.c_str()) ? 1 : 0;
    else if (a == "--encoders") o.encoders = v;
    else if (a == "--preset") o.preset = v;
  }
  return stream(o);
}
