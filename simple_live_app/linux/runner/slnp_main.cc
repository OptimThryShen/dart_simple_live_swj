// SPDX-License-Identifier: GPL-3.0-only
// Optional Linux/X11 fullscreen companion. Build without Flutter:
// c++ -O2 -std=c++17 -pthread slnp_main.cc -o simple_live_native $(pkg-config --cflags --libs mpv epoxy x11 xpresent xrandr pangocairo)
// Escape/Q/right click: return to Simple Live. Space: pause. D: comments.
// M: mute. Up/Down: volume. I: statistics. R: retry a live source in-place.
#include "slnp_panel.h"

#include <epoxy/egl.h>
#include <X11/Xatom.h>
#include <X11/cursorfont.h>
#include <X11/Xutil.h>
#include <X11/extensions/Xpresent.h>
#include <X11/extensions/Xrandr.h>
#include <X11/keysym.h>
#include <mpv/client.h>
#include <mpv/render_gl.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstring>

namespace slnp {
using Clock = std::chrono::steady_clock;
static double now_ms() {
  return std::chrono::duration<double, std::milli>(Clock::now().time_since_epoch()).count();
}

// A pipe can split a UTF-8 message or deliver many commands in one read.
// Bound the unfinished line as well as the number of commands per tick.
class Pipe {
 public:
  Pipe() {
    const int f = fcntl(STDIN_FILENO, F_GETFL);
    require(f >= 0 && fcntl(STDIN_FILENO, F_SETFL, f | O_NONBLOCK) == 0);
  }
  bool next(std::string& line) {
    for (;;) {
      const size_t n = bytes_.find('\n');
      if (n != std::string::npos) {
        require(n <= kMaxLine);
        line.assign(bytes_, 0, n);
        bytes_.erase(0, n + 1);
        return true;
      }
      require(bytes_.size() <= kMaxLine);
      char buf[4096];
      ssize_t got = read(STDIN_FILENO, buf, sizeof(buf));
      if (got > 0) bytes_.append(buf, got);
      else if (got == 0) { eof = true; return false; }
      else if (errno == EAGAIN || errno == EWOULDBLOCK) return false;
      else require(errno == EINTR);
    }
  }
  Request handshake() {
    Request r;
    std::string line;
    const double deadline = now_ms() + 5000;
    while (!eof && now_ms() < deadline) {
      if (next(line)) {
        if (r.consume(line)) return r;
      } else if (!eof) {
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        poll(&fd, 1, 100);
      }
    }
    throw std::runtime_error("handshake timeout");
  }
  bool eof = false;
 private:
  std::string bytes_;
};

// One process, one EGL context, one rendering thread for the entire lifetime
// of mpv_render_context. Only the cached video texture and glyph quads are
// composited on a display tick; libmpv is called only for new video frames.
class Player {
 public:
  explicit Player(const Settings& settings)
      : overlay_(std::make_unique<Overlay>(settings)), settings_(settings),
        volume_(settings.volume) {}
  Player(const Player&) = delete;
  Player& operator=(const Player&) = delete;

  ~Player() {
    if (render_) {
      mpv_render_context_set_update_callback(render_, nullptr, nullptr);
      mpv_render_context_free(render_);
    }
    if (mpv_) {
      mpv_set_wakeup_callback(mpv_, nullptr, nullptr);
      mpv_terminate_destroy(mpv_);
    }
    if (wake_ >= 0) close(wake_);
    if (egl_ != EGL_NO_DISPLAY) {
      if (gl_ != EGL_NO_CONTEXT) {
        panel_.reset();
        controls_.reset();
        overlay_.reset();
        if (fbo_) glDeleteFramebuffers(1, &fbo_);
        if (video_) glDeleteTextures(1, &video_);
        eglMakeCurrent(egl_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(egl_, gl_);
      }
      if (surface_ != EGL_NO_SURFACE) eglDestroySurface(egl_, surface_);
      eglTerminate(egl_);
    }
    if (blank_cursor_) XFreeCursor(display_, blank_cursor_);
    if (hand_cursor_) XFreeCursor(display_, hand_cursor_);
    if (arrow_cursor_) XFreeCursor(display_, arrow_cursor_);
    if (window_) XDestroyWindow(display_, window_);
    if (colormap_) XFreeColormap(display_, colormap_);
    if (display_) XCloseDisplay(display_);
  }

  void init(const Request& request) {
    parent_ = request.parent;
    fullscreen_ = !parent_;
    create_window();
    wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    require(wake_ >= 0);
    mpv_ = mpv_create();
    require(mpv_);
    option("config", "no");
    option("load-scripts", "no");
    option("ytdl", "no");
    option("terminal", "no");
    option("input-default-bindings", "no");
    option("vo", "libmpv");
    option("hwdec", request.settings.hardware ? "auto-safe" : "no");
    option("video-sync", "audio");
    recoverable_ = request.live_recovery;
    controls_ = std::make_unique<Controls>();
    controls_->resize(width_, height_, recoverable_);
    controls_->fullscreen(fullscreen_);
    panel_ = std::make_unique<PlaybackPanel>();
    panel_->resize(width_, height_);
    source_ = request.url;
    option("idle", "yes");
    if (recoverable_) {
      // Keep the media core and GL surface alive when a live CDN closes.
      // A small reserve absorbs jitter; a dead connection must not hang
      // forever on the old URL. Only the parent can resolve a fresh one.
      option("cache", "yes");
      option("cache-pause", "yes");
      option("cache-pause-wait", "1.2");
      option("demuxer-readahead-secs", "3");
      option("demuxer-max-bytes", "32MiB");
      option("demuxer-max-back-bytes", "8MiB");
      option("network-timeout", "8");
      option("stream-lavf-o", "reconnect=1,reconnect_streamed=1,reconnect_on_network_error=1,reconnect_delay_max=2");
    }
    // Mesa's CPU-only llvmpipe backend can leave the multipass video FBO
    // black under Xvfb. Keep normal libmpv rendering on real GPUs.
    const auto* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    if (renderer && std::strstr(renderer, "llvmpipe")) option("gpu-dumb-mode", "yes");
    option("mute", "yes");  // unmute only after the parent confirms handoff
    option("volume", std::to_string(volume_).c_str());
    if (!request.headers.empty()) {
      std::vector<mpv_node> fields(request.headers.size());
      for (size_t i = 0; i < fields.size(); ++i) {
        fields[i].format = MPV_FORMAT_STRING;
        fields[i].u.string = const_cast<char*>(request.headers[i].c_str());
      }
      mpv_node_list list{static_cast<int>(fields.size()), fields.data(), nullptr};
      mpv_node root{};
      root.format = MPV_FORMAT_NODE_ARRAY;
      root.u.list = &list;
      require(mpv_set_option(mpv_, "http-header-fields", MPV_FORMAT_NODE, &root) >= 0);
    }
    require(mpv_initialize(mpv_) >= 0);
    mpv_opengl_init_params gl_init{[](void*, const char* name) -> void* {
      return reinterpret_cast<void*>(eglGetProcAddress(name));
    }, nullptr};
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_OPENGL)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init},
        {MPV_RENDER_PARAM_X11_DISPLAY, display_},
        {MPV_RENDER_PARAM_INVALID, nullptr}};
    require(mpv_render_context_create(&render_, mpv_, params) == 0);
    // Some libmpv builds publish video-out-params only after the first
    // render. Service that request immediately, even before size is known.
    resize_video(64, 64);
    mpv_set_wakeup_callback(mpv_, wake, this);
    mpv_render_context_set_update_callback(render_, wake, this);
    require(mpv_observe_property(mpv_, 1, "video-out-params", MPV_FORMAT_NODE) >= 0);
    mpv_observe_property(mpv_, 2, "hwdec-current", MPV_FORMAT_STRING);
    const char* args[] = {"loadfile", request.url.c_str(), "replace", nullptr};
    require(mpv_command_async(mpv_, 1, args) >= 0);
  }

  int run(Pipe& pipe, bool stats) {
    const double startup = now_ms();
    double next_fallback = startup;
    double last_present = startup;
    bool pending_video = false;
    while (!quit_) {
      std::string line;
      for (int i = 0; i < 128 && pipe.next(line); ++i) command(line);
      if (pipe.eof || quit_) break;
      uint64_t count;
      while (read(wake_, &count, sizeof(count)) > 0) {}
      pump_mpv();
      if (quit_) break;
      if (mpv_render_context_update(render_) & MPV_RENDER_UPDATE_FRAME) pending_video = true;
      if (pending_video && video_w_ > 0 && video_h_ > 0) {
        render_video();
        pending_video = false;
      }
      if (started_ && frames_ && !ready_) {
        ready_ = true;
        std::puts("READY");
        std::fflush(stdout);
      }
      const double now = now_ms();
      if (!active_ && now - startup > 14000) return 3;
      if (active_ && request_pending_ && now >= select_deadline_) {
        request_pending_ = false;
        panel_->note("获取超时，仍在播放原线路");
        dirty_ = true;
      }
      if (active_ && (recoverable_ || switching_)) service_recovery(now);
      const bool from_present = pump_x11();
      if (active_ && !panel_->open() && controls_->expire(now)) {
        apply_cursor();
        dirty_ = true;
      }
      bool tick = from_present;
      if (tick) last_present = now;
      // XPresent follows the window's actual output. If unavailable or stalled,
      // pace from the active RandR mode, never from the video FPS.
      if (mapped_ && (!present_ || now - last_present > 100) && now >= next_fallback) {
        tick = true;
        next_fallback = now + fallback_ms_;
      }
      if (tick && mapped_ && !quit_) {
        const double t = (paused_ ? pause_at_ : now) - frozen_ms_;
        const bool moving = !paused_ && overlay_->advance(width_, height_, t);
        if (show_stats_ && phase_ == Phase::Playing) update_stats(now, from_present);
        const bool status_changed = overlay_->update_status();
        if (moving || dirty_ || status_changed) present(t);
      }
      if (quit_) break;
      pollfd fds[] = {{STDIN_FILENO, POLLIN, 0}, {ConnectionNumber(display_), POLLIN, 0},
                      {wake_, POLLIN, 0}};
      const int timeout = !mapped_ || (present_ && now - last_present <= 100)
          ? 25 : static_cast<int>(std::clamp(std::ceil(next_fallback - now_ms()), 0., 25.));
      if (!XPending(display_)) poll(fds, 3, timeout);
    }
    if (stats) {
      std::printf("STATS video=%lu swaps=%lu uploads=%lu present=%d\n", frames_,
                  swaps_, overlay_->uploads, present_ ? 1 : 0);
    }
    return failed_ ? 4 : 0;
  }

 private:
  void create_window() {
    display_ = XOpenDisplay(nullptr);
    require(display_);
    const int screen = DefaultScreen(display_);
    Window root = RootWindow(display_, screen);
    width_ = parent_ ? 1 : DisplayWidth(display_, screen);
    height_ = parent_ ? 1 : DisplayHeight(display_, screen);
    // EGL also gives libmpv access to VA-API / DMA-BUF interop on Mesa.
    egl_ = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(display_));
    require(egl_ != EGL_NO_DISPLAY && eglInitialize(egl_, nullptr, nullptr));
    require(eglBindAPI(EGL_OPENGL_API));
    const EGLint attributes[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint count = 0, visual_id = 0;
    require(eglChooseConfig(egl_, attributes, &config, 1, &count) && count == 1);
    require(eglGetConfigAttrib(egl_, config, EGL_NATIVE_VISUAL_ID, &visual_id));
    XVisualInfo match{};
    match.visualid = visual_id;
    match.screen = screen;
    int matches = 0;
    auto* visual = XGetVisualInfo(display_, VisualIDMask | VisualScreenMask, &match, &matches);
    require(visual && matches);
    colormap_ = XCreateColormap(display_, root, visual->visual, AllocNone);
    XSetWindowAttributes attrs{};
    attrs.colormap = colormap_;
    attrs.event_mask = StructureNotifyMask | KeyPressMask | ButtonPressMask |
                       ButtonReleaseMask | PointerMotionMask | ExposureMask | FocusChangeMask;
    // Embedded playback is a real child of the GTK client, never an
    // always-on-top window. Moving, minimizing and clipping follow its parent.
    attrs.border_pixel = 0;
    window_ = XCreateWindow(display_, parent_ ? parent_ : root, 0, 0,
                            width_, height_, 0, visual->depth, InputOutput,
                            visual->visual, CWColormap | CWEventMask | CWBorderPixel, &attrs);
    XFree(visual);
    surface_ = eglCreateWindowSurface(egl_, config, window_, nullptr);
    gl_ = eglCreateContext(egl_, config, EGL_NO_CONTEXT, nullptr);
    require(surface_ != EGL_NO_SURFACE && gl_ != EGL_NO_CONTEXT &&
            eglMakeCurrent(egl_, surface_, surface_, gl_));
    require(epoxy_is_desktop_gl() && epoxy_gl_version() >= 30);
    XStoreName(display_, window_, parent_ ? "Simple Live - Native Video" :
                                         "Simple Live - Native Fullscreen");
    if (!parent_) {
      // Only the compatibility fullscreen path maps a separate toplevel.
      // Have the panel group it with the GTK launcher, not an unknown app.
      char desktop_id[] = "simple-live-native";
      XClassHint hint{desktop_id, desktop_id};
      XSetClassHint(display_, window_, &hint);
      wm_delete_ = XInternAtom(display_, "WM_DELETE_WINDOW", False);
      XSetWMProtocols(display_, window_, &wm_delete_, 1);
      Atom fullscreen = XInternAtom(display_, "_NET_WM_STATE_FULLSCREEN", False);
      XChangeProperty(display_, window_, XInternAtom(display_, "_NET_WM_STATE", False),
                      XA_ATOM, 32, PropModeReplace,
                      reinterpret_cast<unsigned char*>(&fullscreen), 1);
    }
    const char zero = 0;
    Pixmap blank = XCreateBitmapFromData(display_, window_, &zero, 1, 1);
    XColor black{};
    blank_cursor_ = XCreatePixmapCursor(display_, blank, blank, &black, &black, 0, 0);
    XFreePixmap(display_, blank);
    arrow_cursor_ = XCreateFontCursor(display_, XC_left_ptr);
    hand_cursor_ = XCreateFontCursor(display_, XC_hand2);
    int event = 0, error = 0;
    present_ = XPresentQueryExtension(display_, &present_opcode_, &event, &error);
    if (present_) XPresentSelectInput(display_, window_, PresentCompleteNotifyMask);
    if (XRRQueryExtension(display_, &event, &error)) {
      auto* screen_info = XRRGetScreenInfo(display_, root);
      if (screen_info) {
        const int rate = XRRConfigCurrentRate(screen_info);
        if (rate >= 24 && rate <= 500) fallback_ms_ = 1000. / rate;
        XRRFreeScreenConfigInfo(screen_info);
      }
    }
  }

  void option(const char* name, const char* value) {
    require(mpv_set_option_string(mpv_, name, value) >= 0);
  }
  static void wake(void* ctx) {
    const uint64_t one = 1;
    const auto ignored = write(static_cast<Player*>(ctx)->wake_, &one, sizeof(one));
    (void)ignored;
  }
  void flag(const char* name, bool value) {
    int x = value;
    require(mpv_set_property_async(mpv_, 0, name, MPV_FORMAT_FLAG, &x) >= 0);
  }
  void request_tick(uint64_t msc) {
    if (!present_) return;
    XPresentNotifyMSC(display_, window_, ++serial_, msc, 0, 0);
    XFlush(display_);
  }
  enum class Phase { Playing, Backoff, Resolving, Loading, Stopped };
  static constexpr int kMaxRetries = 3;

  void retry_later(double now) {
    if (request_pending_) {
      request_pending_ = false;
      panel_->note("线路已中断，请稍后重试");
    }
    if (switching_) {
      if (!rollback_) {
        rollback_ = true;
        panel_->note("新线路不可用，正在恢复");
        dirty_ = true;
        if (start_load(source_)) return;
      }
      rollback_ = switching_ = false;
      panel_->note("切换失败");
      if (!recoverable_) {
        phase_ = Phase::Stopped;
        overlay_->status("线路不可用 · 请重新选择画质或线路");
        dirty_ = true;
        return;
      }
    }
    if (attempt_ >= kMaxRetries) {
      phase_ = Phase::Stopped;
      overlay_->status("直播暂时中断 · R 重试 · Esc 返回");
      return;
    }
    phase_ = Phase::Backoff;
    deadline_ = now + (attempt_ == 0 ? 0 : attempt_ * 1200);
    overlay_->status("直播线路中断，正在重连 " + std::to_string(attempt_ + 1) +
                     "/" + std::to_string(kMaxRetries) + " · Esc 返回");
  }

  void interrupt_stream(double now) {
    const char* args[] = {"stop", nullptr};
    mpv_command_async(mpv_, 2, args);
    retry_later(now);
  }

  void service_recovery(double now) {
    if (paused_) return;
    switch (phase_) {
      case Phase::Playing:
        // A dead live connection can stay open without emitting END_FILE.
        // The timestamp is the last new picture, not a redraw or a HUD tick.
        if (now - last_frame_ms_ >= 3200) interrupt_stream(now);
        else if (now - playing_since_ >= 20000) attempt_ = 0;
        break;
      case Phase::Backoff:
        if (now >= deadline_) {
          phase_ = Phase::Resolving;
          deadline_ = now + 15000;
          std::printf("RENEW\t%d\t%d\n", ++request_id_, ++attempt_);
          std::fflush(stdout);
        }
        break;
      case Phase::Resolving:
        if (now >= deadline_) retry_later(now);
        break;
      case Phase::Loading:
        if (now >= deadline_) interrupt_stream(now);
        break;
      case Phase::Stopped:
        break;  // keep the last frame and the window until R or Esc
    }
  }

  void reply(const std::vector<std::string_view>& f) {
    require(recoverable_ && active_ && f.size() >= 2);
    const int id = number(f[1], 1, 2147483647);
    // Late replies, including successful ones, cannot resurrect a stale load.
    if (phase_ != Phase::Resolving || id != request_id_) return;
    if (f[0] == "MISS") {
      retry_later(now_ms());
      return;
    }
    require(f.size() == 3);
    source_ = stream_url(f[2]);
    if (!start_load(source_)) retry_later(now_ms());
  }

  bool start_load(const std::string& url) {
    phase_ = Phase::Loading;
    loaded_ = false;
    deadline_ = now_ms() + 12000;
    const char* args[] = {"loadfile", url.c_str(), "replace", nullptr};
    return mpv_command_async(mpv_, 1, args) >= 0;
  }

  void select_source(bool quality, int index) {
    if (request_pending_ || switching_ ||
        (phase_ != Phase::Playing && phase_ != Phase::Stopped)) {
      panel_->note("正在切换，请稍候");
      return;
    }
    if (paused_) { panel_->note("请先恢复播放"); return; }
    request_pending_ = true;
    select_deadline_ = now_ms()+15000;
    panel_->note("正在获取播放地址…");
    std::printf("SELECT\t%d\t%s\t%d\n", ++selection_id_, quality ? "Q" : "L", index);
    std::fflush(stdout);
  }

  void source_reply(const std::vector<std::string_view>& f) {
    if (f.size()<2 || !request_pending_ || number(f[1],1,2147483647)!=selection_id_) return;
    request_pending_ = false;
    dirty_ = true;
    if (f[0]=="UNAVAILABLE" || paused_ ||
        (phase_!=Phase::Playing && phase_!=Phase::Stopped)) {
      panel_->note("未能切换，已保留原选择");
      return;
    }
    require(f.size()==6);
    next_quality_=number(f[2],0,panel_->count()-1);
    next_count_=number(f[4],1,512);
    next_line_=number(f[3],0,next_count_-1);
    candidate_=stream_url(f[5]);
    switching_=true;
    rollback_=false;
    panel_->note("正在连接新线路…");
    if (!start_load(candidate_)) retry_later(now_ms());
  }

  void finish_selection() {
    if (!switching_) return;
    switching_=false;
    if (rollback_) {
      rollback_=false;
      panel_->note("切换失败，已恢复原线路");
    } else {
      source_=std::move(candidate_);
      panel_->applied(next_quality_,next_line_,next_count_);
      // Persist a selection only after the first actual frame, never on click.
      std::printf("APPLIED\t%d\n",selection_id_);
      std::fflush(stdout);
    }
  }

  void show_surface() {
    XMapRaised(display_, window_);
    mapped_ = true;
    request_tick(0);
    reveal_controls(-1,-1);
    XFlush(display_);
    dirty_ = true;
  }
  void place(const std::vector<std::string_view>& fields) {
    require(parent_ && active_ && fields.size() == 6);
    const int x = number(fields[1],0,32767), y = number(fields[2],0,32767);
    const int w = number(fields[3],1,16384), h = number(fields[4],1,16384);
    fullscreen_ = number(fields[5],0,1) != 0;
    controls_->fullscreen(fullscreen_);
    XMoveResizeWindow(display_,window_,x,y,w,h);
    if (!mapped_) show_surface();
    XFlush(display_);
    dirty_ = true;
  }
  void change_mode(bool full) {
    if (!parent_) { if (!full) quit_ = true; return; }
    if (full == fullscreen_) return;
    if (panel_->open()) panel_->toggle();
    last_click_ = 0;
    controls_->set_dragging(false);
    // GTK owns the top-level. It toggles fullscreen and sends new bounds
    // back without touching this process, its decoder or the current URI.
    std::puts(full ? "FULLSCREEN" : "WINDOWED");
    std::fflush(stdout);
  }
  void command(const std::string& line) {
    const auto f = fields(line);
    if (line == "QUIT") { quit_ = true; return; }
    if (line == "TAKE") {
      require(ready_ && !active_);
      flag("mute", false);
      active_ = true;
      if (!parent_) show_surface();
      last_frame_ms_ = playing_since_ = now_ms();
      dirty_ = true;
    } else if (f[0] == "PLACE") {
      place(f);
    } else if (line == "HIDE" && active_ && parent_) {
      if (mapped_) {
        controls_->set_dragging(false);
        mapped_ = false;
        XUnmapWindow(display_,window_);
        XFlush(display_);
      }
    } else if (f[0] == "KEY" && f.size() == 2 && active_ && parent_) {
      if (f[1] == "pause") key(XK_space);
      if (f[1] == "mute") key(XK_m);
      if (f[1] == "comments") key(XK_d);
      if (f[1] == "up") key(XK_Up);
      if (f[1] == "down") key(XK_Down);
      if (f[1] == "retry") key(XK_r);
      if (f[1] == "stats") key(XK_i);
    } else if (f[0] == "MENU" && active_) {
      panel_->configure(f);
      dirty_ = true;
    } else if ((f[0] == "SOURCE" || f[0] == "UNAVAILABLE") && active_) {
      source_reply(f);
    } else if (f[0] == "RELOAD" || f[0] == "MISS") {
      reply(f);
    } else if (f[0] == "D" && active_) {
      // A malformed chat event must never terminate a working video session.
      if (!paused_) {
        try { overlay_->add(Message::parse(f)); } catch (const std::runtime_error&) {}
      }
    } else {
      require(false);
    }
  }
  void apply_cursor() {
    const Cursor next = !controls_->visible() ? blank_cursor_ :
                        (controls_->hand() || panel_->hand()) ? hand_cursor_ : arrow_cursor_;
    if (cursor_ != next) {
      XDefineCursor(display_, window_, next);
      XFlush(display_);
      cursor_ = next;
    }
  }
  void reveal_controls(int x, int y) {
    if (controls_->reveal(now_ms(), x, y)) dirty_ = true;
    if (panel_->open() && panel_->hover(x, y)) dirty_ = true;
    apply_cursor();
  }
  void set_volume(double value) {
    volume_ = std::clamp(value, 0., 130.);
    mpv_set_property_async(mpv_, 0, "volume", MPV_FORMAT_DOUBLE, &volume_);
    if (volume_ > 0 && muted_) {
      muted_ = false;
      flag("mute", false);
    }
    controls_->invalidate();
    dirty_ = true;
  }
  void press(const XButtonEvent& ev) {
    using Action = Controls::Action;
    const bool was_visible = controls_->visible();
    reveal_controls(ev.x, ev.y);
    const auto hit = controls_->hit(ev.x, ev.y);
    if (ev.button != Button1 || hit != Action::Outside) last_click_ = 0;
    if (ev.button == Button3) {
      if (fullscreen_) change_mode(false);
      else { panel_->toggle(); dirty_ = true; }
      return;
    }
    if (panel_->open() && panel_->contains(ev.x, ev.y)) {
      last_click_ = 0;
      const int wheel = ev.button == Button4 ? 1 : (ev.button == Button5 ? -1 : 0);
      if (ev.button != Button1 && !wheel) return;
      const auto event = panel_->press(ev.x,ev.y,wheel,settings_);
      using Kind = PlaybackPanel::Kind;
      if (event.kind == Kind::PickQuality || event.kind == Kind::PickLine) {
        select_source(event.kind == Kind::PickQuality, event.index);
      } else if (event.kind == Kind::Style) {
        overlay_->restyle(settings_, height_, (paused_ ? pause_at_ : now_ms())-frozen_ms_);
        std::printf("STYLE\t%d\t%d\n",event.index,event.value);
        std::fflush(stdout);
      }
      apply_cursor();
      dirty_ = true;
      return;
    }
    if (ev.button == Button4 || ev.button == Button5) {
      set_volume(volume_ + (ev.button == Button4 ? 5. : -5.));
      return;
    }
    if (ev.button != Button1) return;
    if (hit == Action::Outside) {
      if (panel_->open()) {
        panel_->toggle();
        last_click_ = 0;
        dirty_ = true;
        return;
      }
      const auto t = static_cast<uint32_t>(ev.time);
      if (last_click_ && t - last_click_ <= 400 &&
          std::abs(ev.x - click_x_) <= 12 && std::abs(ev.y - click_y_) <= 12) {
        change_mode(!fullscreen_);
        return;
      }
      last_click_ = t;
      click_x_ = ev.x;
      click_y_ = ev.y;
      return;
    }
    // Never activate an invisible button on the first click after idle.
    if (!was_visible) return;
    switch (hit) {
      case Action::Play: key(XK_space); break;
      case Action::Mute: key(XK_m); break;
      case Action::Volume:
        controls_->set_dragging(true);
        set_volume(controls_->volume_at(ev.x));
        break;
      case Action::Comments: key(XK_d); break;
      case Action::Stats: key(XK_i); break;
      case Action::Retry: key(XK_r); break;
      case Action::Menus: panel_->toggle(); dirty_ = true; break;
      case Action::Exit: change_mode(!fullscreen_); break;
      default: break;
    }
  }
  void key(KeySym k) {
    controls_->invalidate();
    dirty_ = true;
    switch (k) {
      case XK_Escape: case XK_q:
        if (fullscreen_) change_mode(false);
        else if (panel_->open()) panel_->toggle();
        break;
      case XK_f: case XK_F11: change_mode(!fullscreen_); break;
      case XK_d: overlay_->visible = !overlay_->visible; dirty_ = true; break;
      case XK_m:
        if (volume_ == 0) set_volume(30.);
        else { muted_ = !muted_; flag("mute", muted_); }
        break;
      case XK_r:
        if (recoverable_ && active_ && !paused_ && !request_pending_ &&
            (phase_ == Phase::Playing || phase_ == Phase::Stopped)) {
          attempt_ = 0;
          interrupt_stream(now_ms());
        }
        break;
      case XK_i:
        show_stats_ = !show_stats_;
        if (phase_ != Phase::Playing) break;
        last_stats_ms_ = 0;
        overlay_->status(show_stats_ ? "Sampling..." : "");
        dirty_ = true;
        break;
      case XK_space:
        if (!paused_) pause_at_ = now_ms();
        else {
          const double elapsed = now_ms() - pause_at_;
          frozen_ms_ += elapsed;
          if (phase_ == Phase::Playing) {
            last_frame_ms_ = now_ms();
            playing_since_ += elapsed;
          } else if (phase_ != Phase::Backoff) {
            deadline_ += elapsed;
          }
        }
        paused_ = !paused_;
        flag("pause", paused_);
        dirty_ = true;
        break;
      case XK_Up: case XK_Down:
        set_volume(volume_ + (k == XK_Up ? 5. : -5.));
        break;
    }
  }
  bool pump_x11() {
    bool tick = false;
    while (XPending(display_)) {
      XEvent e;
      XNextEvent(display_, &e);
      if (e.type == DestroyNotify && e.xdestroywindow.window == window_) {
        window_ = 0;
        quit_ = true;
        return false;
      }
      if (wm_delete_ && e.type == ClientMessage &&
          static_cast<Atom>(e.xclient.data.l[0]) == wm_delete_) quit_ = true;
      if (e.type == KeyPress) key(XLookupKeysym(&e.xkey, 0));
      if (active_ && e.type == ButtonPress) press(e.xbutton);
      if (active_ && e.type == MotionNotify) {
        reveal_controls(e.xmotion.x, e.xmotion.y);
        if (controls_->dragging()) {
          const int v = controls_->volume_at(e.xmotion.x);
          if (v != volume_) set_volume(v);
        }
      }
      if (active_ && e.type == ButtonRelease && e.xbutton.button == Button1) {
        controls_->set_dragging(false);
        reveal_controls(e.xbutton.x, e.xbutton.y);
      }
      if (e.type == FocusOut) {
        controls_->set_dragging(false);
        last_click_ = 0;
      }
      if (e.type == Expose) dirty_ = true;
      if (e.type == ConfigureNotify) {
        width_ = std::max(1, e.xconfigure.width);
        height_ = std::max(1, e.xconfigure.height);
        controls_->resize(width_, height_, recoverable_);
        panel_->resize(width_, height_);
        dirty_ = true;
      }
      if (e.type == GenericEvent && e.xcookie.extension == present_opcode_ &&
          e.xcookie.evtype == PresentCompleteNotify && XGetEventData(display_, &e.xcookie)) {
        const auto* done = static_cast<XPresentCompleteNotifyEvent*>(e.xcookie.data);
        if (mapped_ && done->kind == PresentCompleteKindNotifyMSC && done->serial_number == serial_) {
          tick = true;
          request_tick(done->msc + 1);
        }
        XFreeEventData(display_, &e.xcookie);
      }
    }
    return tick;
  }
  void pump_mpv() {
    for (;;) {
      auto* e = mpv_wait_event(mpv_, 0);
      if (e->event_id == MPV_EVENT_NONE) return;
      if (e->event_id == MPV_EVENT_PLAYBACK_RESTART) started_ = true;
      if (e->event_id == MPV_EVENT_FILE_LOADED) loaded_ = true;
      if (e->event_id == MPV_EVENT_SHUTDOWN) {
        quit_ = failed_ = true;
        return;
      }
      if (e->event_id == MPV_EVENT_END_FILE ||
          (e->event_id == MPV_EVENT_COMMAND_REPLY && e->reply_userdata == 1 && e->error < 0)) {
        if (e->event_id == MPV_EVENT_END_FILE && e->data) {
          const auto reason = static_cast<mpv_event_end_file*>(e->data)->reason;
          if (reason == MPV_END_FILE_REASON_REDIRECT) continue;
          // Our own stop/loadfile transition is not another network failure.
          if (reason == MPV_END_FILE_REASON_STOP && active_) continue;
        }
        if (ready_ && (recoverable_ || switching_)) {
          // If EOF arrives between READY and TAKE, defer recovery until
          // TAKE instead of killing the handoff after Flutter has stopped.
          if (phase_ == Phase::Playing || phase_ == Phase::Loading) retry_later(now_ms());
          continue;
        }
        quit_ = failed_ = true;
        return;
      }
      if (e->event_id != MPV_EVENT_PROPERTY_CHANGE) continue;
      const auto* p = static_cast<const mpv_event_property*>(e->data);
      if (e->reply_userdata == 2) {
        const char* decoder = p && p->format == MPV_FORMAT_STRING && p->data
            ? *static_cast<const char* const*>(p->data) : nullptr;
        decoder_ = decoder ? decoder : "-";
        continue;
      }
      if (e->reply_userdata != 1 || !p || p->format != MPV_FORMAT_NODE || !p->data) continue;
      const auto* node = static_cast<const mpv_node*>(p->data);
      if (node->format != MPV_FORMAT_NODE_MAP) continue;
      const auto* list = node->u.list;
      int w = 0, h = 0, rotation = 0;
      for (int i = 0; i < list->num; ++i) {
        if (list->values[i].format != MPV_FORMAT_INT64) continue;
        const auto v = list->values[i].u.int64;
        if (!std::strcmp(list->keys[i], "dw")) w = static_cast<int>(v);
        if (!std::strcmp(list->keys[i], "dh")) h = static_cast<int>(v);
        if (!std::strcmp(list->keys[i], "rotate")) rotation = static_cast<int>(v);
      }
      if (rotation % 180) std::swap(w, h);
      if (w > 0 && h > 0) {
        if (w != video_w_ || h != video_h_) resize_video(w, h);
        size_known_ = true;
      }
    }
  }
  void resize_video(int w, int h) {
    require(w <= 16384 && h <= 16384 && int64_t(w) * h <= 67108864);
    if (video_) glDeleteTextures(1, &video_);
    if (!fbo_) glGenFramebuffers(1, &fbo_);
    video_ = texture(w, h, nullptr);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, video_, 0);
    require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    video_w_ = w;
    video_h_ = h;
  }
  void render_video() {
    const bool watching = active_ && (recoverable_ || switching_);
    bool fresh_frame = true;
    if (watching) {
      mpv_render_frame_info info{};
      if (mpv_render_context_get_info(render_, {MPV_RENDER_PARAM_NEXT_FRAME_INFO, &info}) >= 0) {
        fresh_frame = (info.flags & MPV_RENDER_FRAME_INFO_PRESENT) &&
                      !(info.flags & (MPV_RENDER_FRAME_INFO_REDRAW | MPV_RENDER_FRAME_INFO_REPEAT));
      }
      if (phase_ != Phase::Playing &&
          !(phase_ == Phase::Loading && loaded_ && fresh_frame)) {
        // Acknowledge mpv's requests without replacing the last good picture
        // with an idle/blank frame while the parent resolves a new URL.
        int skip = 1, block = 0;
        mpv_render_param skipped[] = {{MPV_RENDER_PARAM_SKIP_RENDERING, &skip},
            {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
            {MPV_RENDER_PARAM_INVALID, nullptr}};
        mpv_render_context_render(render_, skipped);
        return;
      }
    }
    mpv_opengl_fbo fbo{static_cast<int>(fbo_), video_w_, video_h_, GL_RGBA8};
    int flip = 1, block = 0;
    mpv_render_param params[] = {{MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
                                 {MPV_RENDER_PARAM_FLIP_Y, &flip},
                                 {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &block},
                                 {MPV_RENDER_PARAM_INVALID, nullptr}};
    require(mpv_render_context_render(render_, params) == 0);
    if (size_known_) {
      ++frames_;
      dirty_ = true;
      if (watching && fresh_frame) {
        last_frame_ms_ = now_ms();
        if (phase_ == Phase::Loading) {
          finish_selection();
          phase_ = Phase::Playing;
          playing_since_ = last_frame_ms_;
          last_stats_ms_ = 0;
          overlay_->status("");
        }
      }
    }
  }
  // Local diagnostics, not a claim about panel scanout or encoded source FPS.
  void update_stats(double now, bool from_present) {
    if (last_stats_ms_ == 0) {
      last_stats_ms_ = now;
      base_frames_ = frames_;
      base_swaps_ = swaps_;
      ticks_ = 0;
      return;
    }
    ++ticks_;
    const double seconds = (now - last_stats_ms_) / 1000.;
    if (seconds < 1.) return;
    char text[192];
    std::snprintf(text, sizeof(text),
                  "%s %.1f/s   Swap %.1f/s   Video %.1f/s   %dx%d   HW: %.24s",
                  from_present ? "XPresent" : "Timer", ticks_ / seconds,
                  (swaps_ - base_swaps_) / seconds, (frames_ - base_frames_) / seconds,
                  video_w_, video_h_, decoder_.c_str());
    overlay_->status(text);
    ticks_ = 0;
    base_swaps_ = swaps_;
    base_frames_ = frames_;
    last_stats_ms_ = now;
  }
  void present(double time_ms) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glUseProgram(0);
    glActiveTexture(GL_TEXTURE0);
    glViewport(0, 0, width_, height_);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, width_, height_, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glEnable(GL_TEXTURE_2D);
    glColor4f(1, 1, 1, 1);
    const double scale = std::min(double(width_) / video_w_, double(height_) / video_h_);
    const double w = video_w_ * scale, h = video_h_ * scale;
    quad(video_, (width_ - w) / 2., (height_ - h) / 2., w, h, true);
    overlay_->draw(width_, controls_->status_height(), time_ms);
    const bool can_retry = !paused_ && (phase_ == Phase::Playing || phase_ == Phase::Stopped);
    if (can_retry != retry_enabled_) {
      retry_enabled_ = can_retry;
      controls_->invalidate();
    }
    controls_->draw({paused_, muted_, overlay_->visible, show_stats_, can_retry,
                     static_cast<int>(volume_)});
    panel_->draw(settings_);
    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_TEXTURE_2D);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    require(eglSwapBuffers(egl_, surface_));
    ++swaps_;
    dirty_ = false;
  }

  std::unique_ptr<Overlay> overlay_;
  std::unique_ptr<Controls> controls_;
  Cursor blank_cursor_ = 0, hand_cursor_ = 0, arrow_cursor_ = 0, cursor_ = 0;
  uint32_t last_click_ = 0;
  int click_x_ = 0, click_y_ = 0;
  bool retry_enabled_ = false;
  Settings settings_;
  std::unique_ptr<PlaybackPanel> panel_;
  std::string source_, candidate_;
  bool request_pending_ = false, switching_ = false, rollback_ = false;
  int selection_id_ = 0, next_quality_ = 0, next_line_ = 0, next_count_ = 0;
  double select_deadline_ = 0;
  double volume_;
  Display* display_ = nullptr;
  Window window_ = 0, parent_ = 0;
  bool mapped_ = false, fullscreen_ = true;
  Colormap colormap_ = 0;
  EGLDisplay egl_ = EGL_NO_DISPLAY;
  EGLSurface surface_ = EGL_NO_SURFACE;
  EGLContext gl_ = EGL_NO_CONTEXT;
  Atom wm_delete_ = 0;
  int width_ = 0, height_ = 0, present_opcode_ = 0;
  bool present_ = false, ready_ = false, started_ = false, active_ = false;
  bool dirty_ = false, paused_ = false, muted_ = false, quit_ = false, failed_ = false;
  uint32_t serial_ = 0;
  double pause_at_ = 0, frozen_ms_ = 0, fallback_ms_ = 1000. / 60;
  int wake_ = -1;
  mpv_handle* mpv_ = nullptr;
  mpv_render_context* render_ = nullptr;
  bool size_known_ = false, loaded_ = false, recoverable_ = false;
  Phase phase_ = Phase::Playing;
  int request_id_ = 0, attempt_ = 0;
  double last_frame_ms_ = 0, playing_since_ = 0, deadline_ = 0;
  int video_w_ = 0, video_h_ = 0;
  GLuint fbo_ = 0, video_ = 0;
  unsigned long frames_ = 0, swaps_ = 0;
  bool show_stats_ = false;
  double last_stats_ms_ = 0;
  unsigned long ticks_ = 0, base_frames_ = 0, base_swaps_ = 0;
  std::string decoder_ = "-";
};
}  // namespace slnp

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  std::setlocale(LC_NUMERIC, "C");
  XInitThreads();
  try {
    slnp::Pipe pipe;
    const auto req = pipe.handshake();
    slnp::Player player(req.settings);
    player.init(req);
    return player.run(pipe, argc == 2 && !std::strcmp(argv[1], "--stats"));
  } catch (...) {
    // The error path must not print stream addresses, headers or messages.
    std::fputs("Native playback could not start or the parent pipe was invalid.\n", stderr);
    return 2;
  }
}
