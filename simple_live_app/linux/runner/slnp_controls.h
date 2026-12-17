// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "slnp_overlay.h"
#include <array>

namespace slnp {

// One small cached ARGB surface. Moving through empty video only resets the
// hide deadline; the panel isn't rasterized again on every display tick.
class Controls {
 public:
  enum class Action { Outside, Panel, Play, Mute, Volume, Comments, Stats, Retry, Menus, Exit };
  struct State {
    bool paused, muted, comments, stats, can_retry;
    int volume;
  };
  ~Controls() { if (id_) glDeleteTextures(1, &id_); }

  void resize(int w, int h, bool live) {
    screen_h_ = h;
    const int extra = live ? 86 : 0;
    width_ = 822 + extra;
    scale_ = std::min({std::clamp(std::min(w / 1920., h / 1080.), 1., 3.),
                       std::max(1, w - 16) / double(width_), std::max(1, h) / double(kHeight)});
    left_ = (w - width_ * scale_) * .5;
    top_ = h - kHeight * scale_;
    buttons_ = {{{Action::Play, 12, 82}, {Action::Mute, 100, 84},
                 {Action::Volume, 188, 186}, {Action::Comments, 382, 82},
                 {Action::Stats, 470, 82}, {Action::Retry, 558, live ? 80 : 0},
                 {Action::Menus, 558 + extra, 122}, {Action::Exit, 686 + extra, 124}}};
    stale_ = true;
  }
  void fullscreen(bool value) {
    if (value != fullscreen_) { fullscreen_ = value; invalidate(); }
  }
  bool visible() const { return visible_; }
  bool hand() const { return visible_ && (drag_ || hover_ > Action::Panel); }
  bool dragging() const { return drag_; }
  int status_height() const {
    return visible_ ? std::max(1, int(top_)) : screen_h_;
  }
  void invalidate() { stale_ = true; }
  bool reveal(double now, int x, int y) {
    hide_at_ = now + 2800;
    const Action next = drag_ ? Action::Volume : hit(x, y);
    const bool changed = next != hover_ || !visible_;
    hover_ = next;
    visible_ = true;
    if (changed) invalidate();
    return changed;
  }
  bool expire(double now) {
    if (!visible_ || drag_ || now < hide_at_) return false;
    visible_ = false;
    return true;
  }
  void set_dragging(bool value) { drag_ = value; }
  Action hit(int x, int y) const {
    const double u = (x - left_) / scale_, v = (y - top_) / scale_;
    if (u < 0 || u >= width_ || v < 44 || v >= 108) return Action::Outside;
    for (auto b : buttons_) {
      if (u >= b.x && u < b.x + b.w && v >= 50 && v < 102) return b.action;
    }
    return Action::Panel;
  }
  int volume_at(int x) const {
    const double u = (x - left_) / scale_;
    return int(std::lround(std::clamp((u - kTrack) / kLength, 0., 1.) * 100));
  }
  void draw(const State& state) {
    if (!visible_) return;
    if (stale_) paint(state);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glColor4f(1, 1, 1, 1);
    quad(id_, left_, top_, width_ * scale_, kHeight * scale_, false);
    glDisable(GL_BLEND);
  }

 private:
  struct Button { Action action; int x, w; };
  static constexpr int kHeight = 124;
  static constexpr double kTrack = 198, kLength = 116;
  static constexpr double kPi = 3.141592653589793;
  std::array<Button, 8> buttons_{};
  int width_ = 822, screen_h_ = 0;
  double scale_ = 1, left_ = 0, top_ = 0, hide_at_ = 0;
  bool stale_ = true, visible_ = false, drag_ = false, fullscreen_ = true;
  GLuint id_ = 0;
  Action hover_ = Action::Outside;

 public:
  // Shared drawing primitives for the in-place settings panel.
  static void rect(cairo_t* c, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(c);
    cairo_arc(c, x+w-r, y+r, r, -kPi/2, 0);
    cairo_arc(c, x+w-r, y+h-r, r, 0, kPi/2);
    cairo_arc(c, x+r, y+h-r, r, kPi/2, kPi);
    cairo_arc(c, x+r, y+r, r, kPi, 1.5*kPi);
    cairo_close_path(c);
  }
  static void label(cairo_t* c, PangoLayout* layout, const char* txt, double x, double y) {
    pango_layout_set_text(layout, txt, -1);
    int width, height;
    pango_layout_get_pixel_size(layout, &width, &height);
    cairo_move_to(c, x-width*.5, y-height*.5);
    pango_cairo_show_layout(c, layout);
  }
  static void segment(cairo_t* c, double x, double y, double x2, double y2) {
    cairo_move_to(c, x, y);
    cairo_line_to(c, x2, y2);
  }
  static void accent(cairo_t* c) { cairo_set_source_rgb(c, .42, .91, .86); }
 private:
  const char* hint(Action a) const {
    switch (a) {
      case Action::Play: return "空格 · 暂停或继续";
      case Action::Mute: return "M · 切换静音";
      case Action::Volume: return "拖动或滚轮调整音量";
      case Action::Comments: return "D · 显示或隐藏弹幕";
      case Action::Stats: return "I · 播放统计";
      case Action::Retry: return "R · 重新获取直播线路";
      case Action::Menus: return "画质、线路、弹幕设置";
      case Action::Exit: return fullscreen_ ? "双击画面或按 Esc 返回" : "双击画面进入全屏";
      default: return nullptr;
    }
  }
  void icon(cairo_t* c, Action a, const State& s) const {
    cairo_new_path(c);  // Pango may have left a current point on a previous label.
    cairo_set_line_width(c, 1.9);
    cairo_set_line_cap(c, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(c, CAIRO_LINE_JOIN_ROUND);
    switch (a) {
      case Action::Play:
        if (s.paused) {
          segment(c,-5,-8,8,0); cairo_line_to(c,-5,8); cairo_close_path(c);
        } else {
          rect(c,-6,-8,4,16,1); rect(c,2,-8,4,16,1);
        }
        cairo_fill(c);
        break;
      case Action::Mute:
        segment(c,-9,-3,-5,-3); cairo_line_to(c,0,-8); cairo_line_to(c,0,8);
        cairo_line_to(c,-5,3); cairo_line_to(c,-9,3); cairo_close_path(c); cairo_fill(c);
        if (s.muted || !s.volume) {
          segment(c,4,-3,10,3); segment(c,4,3,10,-3);
        } else {
          cairo_arc(c,0,0,5,-.76,.76); cairo_new_sub_path(c); cairo_arc(c,0,0,9,-.77,.77);
        }
        break;
      case Action::Comments:
        rect(c,-9,-7,18,14,3); segment(c,-5,-2,1,-2); segment(c,-3,2,5,2);
        if (!s.comments) segment(c,-9,9,9,-9);
        break;
      case Action::Stats:
        for (int x : {-6,0,6}) segment(c,x,7,x,-3-x*.75);
        cairo_set_line_width(c,3.5);
        break;
      case Action::Retry:
        cairo_arc(c,0,0,8,-.7,4.95); segment(c,1,-12,5,-8); cairo_line_to(c,1,-4);
        break;
      case Action::Menus:
        for (int y : {-6,0,6}) {
          const int x = y == 0 ? 4 : -3;
          segment(c,-8,y,8,y); cairo_new_sub_path(c); cairo_arc(c,x,y,2,0,2*kPi);
        }
        break;
      case Action::Exit:
        for (int a : {-1,1}) for (int b : {-1,1}) {
          const int corner = fullscreen_ ? 3 : 8;
          const int end = fullscreen_ ? 8 : 3;
          segment(c,a*end,b*corner,a*corner,b*corner); cairo_line_to(c,a*corner,b*end);
        }
        break;
      default: break;
    }
    cairo_stroke(c);
  }
  void paint(const State& s) {
    const int w = int(std::ceil(width_*scale_)), h = int(std::ceil(kHeight*scale_));
    Bitmap b{w,h,std::vector<uint32_t>(static_cast<size_t>(w)*h)};
    auto* surface = cairo_image_surface_create_for_data(
        reinterpret_cast<unsigned char*>(b.pixels.data()), CAIRO_FORMAT_ARGB32, w, h, 4*w);
    auto* c = cairo_create(surface);
    cairo_scale(c, scale_, scale_);
    auto* layout = pango_cairo_create_layout(c);
    auto* font = pango_font_description_from_string("Sans Medium");
    pango_font_description_set_absolute_size(font, 15*PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    rect(c,1,44,width_-2,64,20);
    cairo_set_source_rgba(c,.042,.057,.085,.94); cairo_fill_preserve(c);
    cairo_set_source_rgba(c,1,1,1,.19); cairo_set_line_width(c,1); cairo_stroke(c);
    const double center = 76;
    for (auto btn : buttons_) {
      if (!btn.w) continue;
      const bool over = hover_ == btn.action;
      const bool disabled = btn.action == Action::Retry && !s.can_retry;
      const bool on = (btn.action == Action::Comments && s.comments) ||
                      (btn.action == Action::Stats && s.stats);
      if ((over && !disabled) || on) {
        rect(c,btn.x,55,btn.w,42,12);
        if (on) cairo_set_source_rgba(c,.24,.85,.76,over ? .26 : .13);
        else cairo_set_source_rgba(c,1,1,1,.14);
        cairo_fill(c);
      }
      if (btn.action == Action::Volume) {
        const double fraction = std::clamp(s.volume/100.,0.,1.);
        const double end = kTrack + kLength*fraction;
        cairo_set_line_cap(c,CAIRO_LINE_CAP_ROUND); cairo_set_line_width(c,4);
        cairo_set_source_rgba(c,1,1,1,.24);
        segment(c,kTrack,center,kTrack+kLength,center); cairo_stroke(c);
        if (s.muted) cairo_set_source_rgb(c,.65,.69,.73); else accent(c);
        segment(c,kTrack,center,end,center); cairo_stroke(c);
        cairo_arc(c,end,center,over ? 6 : 5,0,2*kPi); cairo_fill(c);
        cairo_set_source_rgb(c,1,1,1);
        label(c,layout,(std::to_string(s.volume)+"%").c_str(),344,center);
        continue;
      }
      if (on) accent(c); else cairo_set_source_rgba(c,1,1,1,disabled ? .42 : .96);
      const char* name = "";
      switch (btn.action) {
        case Action::Play: name = s.paused ? "播放" : "暂停"; break;
        case Action::Mute: name = s.muted || !s.volume ? "开声" : "静音"; break;
        case Action::Comments: name = "弹幕"; break;
        case Action::Stats: name = "统计"; break;
        case Action::Retry: name = "重连"; break;
        case Action::Menus: name = "播放设置"; break;
        case Action::Exit: name = fullscreen_ ? "退出全屏" : "全屏"; break;
        default: break;
      }
      cairo_save(c); cairo_translate(c,btn.x+btn.w*.5-(btn.w>100 ? 34 : 19),center);
      icon(c,btn.action,s); cairo_restore(c);
      label(c,layout,name,btn.x+btn.w*.5+13,center);
      if (over && hint(btn.action)) {
        const auto* title = hint(btn.action);
        pango_layout_set_text(layout,title,-1);
        int tw=0; pango_layout_get_pixel_size(layout,&tw,nullptr);
        const double half=tw*.5+14;
        const double mid=std::clamp(btn.x+btn.w*.5,half,width_-half);
        rect(c,mid-half,3,2*half,33,10);
        cairo_set_source_rgba(c,.042,.057,.085,.95); cairo_fill(c);
        cairo_set_source_rgb(c,1,1,1); label(c,layout,title,mid,19);
      }
    }
    pango_font_description_free(font);
    g_object_unref(layout);
    cairo_destroy(c); cairo_surface_flush(surface); cairo_surface_destroy(surface);
    if (id_) glDeleteTextures(1,&id_);
    id_=texture(w,h,b.pixels.data());
    stale_=false;
  }
};
}  // namespace slnp
