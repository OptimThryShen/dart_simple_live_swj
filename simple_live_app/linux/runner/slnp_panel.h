// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "slnp_controls.h"

namespace slnp {

// A small, cached texture in the same X11 window as the video. Only labels
// and indices belong here; stream credentials stay out of the menu.
class PlaybackPanel {
 public:
  enum class Kind { NoneSelected, PickQuality, PickLine, Style };
  struct Event { Kind kind; int index; int value; };
  ~PlaybackPanel() { if (id_) glDeleteTextures(1, &id_); }
  bool open() const { return open_; }
  int quality() const { return quality_; }
  int line() const { return line_; }
  int count() const { return static_cast<int>(qualities_.size()); }
  int lines() const { return lines_; }
  int pixel_size() const { return std::clamp(int(std::lround(font_ * ratio_)), 6, 256); }
  void resize(int w, int h) {
    scale_ = std::min({std::clamp(std::min(w / 1920., h / 1080.), 1., 3.),
                       std::max(1, w - 16) / double(kW), std::max(1, h - 12) / double(kH+126)});
    left_ = (w - kW*scale_)*.5 + std::max(0., std::min(184.*scale_, (w-kW*scale_)*.5-8));
    top_ = h - (kH+118)*scale_;
    stale_ = true;
  }
  void configure(const std::vector<std::string_view>& f) {
    require(f.size() == 7);
    const auto blob = text(f[6], 16384);
    size_t start = 0;
    std::vector<std::string> labels;
    for (;;) {
      const auto end = blob.find('\n', start);
      auto label = blob.substr(start, end-start);
      require(labels.size() < 128 && !label.empty() && printable(label));
      labels.push_back(std::move(label));
      if (end == std::string::npos) break;
      start = end+1;
    }
    qualities_ = std::move(labels);
    ratio_ = number(f[4], 250, 8000) / 1000.;
    font_ = number(f[5], 8, 180);
    const int n = number(f[3], 1, 512);
    applied(number(f[1], 0, count()-1), number(f[2], 0, n-1), n);
  }
  void applied(int q, int l, int n) {
    quality_ = q; line_ = l; lines_ = n;
    page_ = (tab_ == 0 ? q : l) / kPerPage;
    note("");
  }
  void note(std::string value) { notice_ = std::move(value); stale_ = true; }
  void toggle() {
    open_ = !open_; hover_ = -1; stale_ = true;
    if (open_) page_ = (tab_ == 0 ? quality_ : line_) / kPerPage;
  }
  bool contains(int x, int y) const {
    return open_ && x >= left_ && y >= top_ && x < left_ + kW*scale_ && y < top_ + kH*scale_;
  }
  bool hand() const { return open_ && hover_ >= 0; }
  bool hover(int x, int y) {
    const int next = hit(x,y);
    if (hover_ == next) return false;
    hover_ = next; stale_ = true; return true;
  }
  Event press(int x, int y, int wheel, Settings& settings) {
    const Event no{Kind::NoneSelected,0,0};
    const int target = hit(x,y);
    stale_ = true;
    if (wheel && tab_ != 2) {
      page_ = std::clamp(page_ - wheel, 0, last_page());
      return no;
    }
    if (wheel) return no;
    if (target < 0) return no;
    if (target == 3) { toggle(); return no; }
    if (target < 3) {
      tab_ = target;
      page_ = (tab_ == 0 ? quality_ : line_) / kPerPage;
      return no;
    }
    if (target == 4 || target == 5) {
      page_ = std::clamp(page_ + (target == 4 ? -1 : 1), 0, last_page());
      return no;
    }
    if (tab_ != 2) {
      const int index = page_*kPerPage + target-10;
      if (index >= options() || index == selected()) return no;
      return {tab_ == 0 ? Kind::PickQuality : Kind::PickLine, index, 0};
    }
    const int row = (target-10)/2, delta = (target%2 == 0 ? -1 : 1);
    int value = 0;
    switch (row) {
      case 0: value = settings.alpha = std::clamp(settings.alpha + delta*100, 100, 1000); break;
      case 1:
        value = font_ = std::clamp(font_ + delta, 8, 180);
        settings.font_px = pixel_size();
        break;
      case 2: value = settings.duration_ms = std::clamp(settings.duration_ms + delta*1000, 1000, 30000); break;
      case 3: value = settings.rows = std::clamp(settings.rows + delta, 0, 40); break;
      case 4: value = settings.area = std::clamp(settings.area + delta*100, 100, 1000); break;
      default: return no;
    }
    return {Kind::Style,row,value};
  }
  void draw(const Settings& settings) {
    if (!open_) return;
    if (stale_) paint(settings);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glColor4f(1,1,1,1);
    quad(id_,left_,top_,kW*scale_,kH*scale_,false);
    glDisable(GL_BLEND);
  }

 private:
  static constexpr int kW = 408, kH = 344, kPerPage = 8;
  int quality_ = 0, line_ = 0, lines_ = 1, font_ = 16;
  std::vector<std::string> qualities_{"当前画质"};
  double ratio_ = 1, scale_ = 1, left_ = 0, top_ = 0;
  bool open_ = false, stale_ = true;
  int tab_ = 0, page_ = 0, hover_ = -1;
  std::string notice_;
  GLuint id_ = 0;
  int selected() const { return tab_ == 0 ? quality_ : line_; }
  int options() const { return tab_ == 0 ? count() : lines_; }
  int last_page() const { return (options()-1)/kPerPage; }
  int hit(int x, int y) const {
    if (!contains(x,y)) return -1;
    const int u = int((x-left_)/scale_), v = int((y-top_)/scale_);
    if (v >= 10 && v < 54) {
      if (u >= 356 && u < 398) return 3;
      if (u >= 12 && u < 342) return (u-12)/110;
    }
    if (tab_ == 2) {
      if (v < 72 || v >= 292 || (v-72)%44 >= 38) return -1;
      const int base = 10+2*((v-72)/44);
      if (u >= 204 && u < 246) return base;
      if (u >= 346 && u < 388) return base+1;
    } else {
      if (v >= 76 && v < 276 && u >= 16 && u < 392 &&
          (v-76)%50 < 42 && (u-16)%188 < 180) {
        const int cell = (v-76)/50*2 + (u-16)/188;
        if (page_*kPerPage+cell < options()) return 10+cell;
      }
      if (last_page() && v >= 294 && v < 334) {
        if (u >= 14 && u < 86) return 4;
        if (u >= 322 && u < 394) return 5;
      }
    }
    return -1;
  }
  void paint(const Settings& s) {
    const int w = int(std::ceil(kW*scale_)), h = int(std::ceil(kH*scale_));
    std::vector<uint32_t> buf(static_cast<size_t>(w)*h);
    auto* surface = cairo_image_surface_create_for_data(reinterpret_cast<unsigned char*>(buf.data()),
                                                        CAIRO_FORMAT_ARGB32,w,h,4*w);
    auto* c = cairo_create(surface);
    cairo_scale(c,scale_,scale_);
    auto* layout = pango_cairo_create_layout(c);
    auto* font = pango_font_description_from_string("Sans Medium");
    pango_font_description_set_absolute_size(font,15*PANGO_SCALE);
    pango_layout_set_font_description(layout,font);
    pango_layout_set_single_paragraph_mode(layout,TRUE);
    pango_layout_set_ellipsize(layout,PANGO_ELLIPSIZE_END);
    Controls::rect(c,1,1,kW-2,kH-2,20);
    cairo_set_source_rgba(c,.042,.057,.085,.96); cairo_fill_preserve(c);
    cairo_set_source_rgba(c,1,1,1,.22); cairo_set_line_width(c,1); cairo_stroke(c);
    auto label = [&](const std::string& text, int x, int y, int available, bool active=false) {
      if (active) Controls::accent(c); else cairo_set_source_rgb(c,.92,.95,1);
      pango_layout_set_width(layout,available*PANGO_SCALE);
      pango_layout_set_alignment(layout,PANGO_ALIGN_CENTER);
      pango_layout_set_text(layout,text.c_str(),-1);
      int height=0; pango_layout_get_pixel_size(layout,nullptr,&height);
      cairo_move_to(c,x-available*.5,y-height*.5);
      pango_cairo_show_layout(c,layout);
    };
    auto button = [&](int id, int x, int y, int width, int height,
                      const std::string& text, bool active=false) {
      Controls::rect(c,x,y,width,height,10);
      if (active) cairo_set_source_rgba(c,.24,.85,.76,hover_==id ? .29 : .16);
      else cairo_set_source_rgba(c,1,1,1,hover_==id ? .16 : .045);
      cairo_fill(c);
      label(text,x+width/2,y+height/2,width-8,active);
    };
    const char* tabs[]={"画质","线路","弹幕"};
    for (int i=0;i<3;++i) button(i,14+110*i,12,106,40,tabs[i],tab_==i);
    button(3,356,12,39,40,"×");
    if (tab_ == 2) {
      const char* names[]={"不透明度","字号","滚动时长","显示行数","显示区域"};
      const std::string values[]={std::to_string(s.alpha/10)+"%",std::to_string(font_),
          std::to_string(s.duration_ms/1000)+" 秒",std::to_string(s.rows),std::to_string(s.area/10)+"%"};
      for (int i=0;i<5;++i) {
        const int y=72+44*i;
        label(names[i],76,y+19,124);
        button(10+i*2,204,y,42,38,"−");
        label(values[i],296,y+19,94,true);
        button(11+i*2,346,y,42,38,"+");
      }
      label("自动保存  ·  滚动时长越短，弹幕越快",204,315,380);
    } else {
      for (int i=0;i<kPerPage && i+page_*kPerPage<options();++i) {
        const int index=i+page_*kPerPage;
        std::string name=tab_==0 ? qualities_[index] : "线路 " + std::to_string(index+1);
        if (index==selected()) name="✓  "+name;
        button(10+i,16+i%2*188,76+i/2*50,180,42,name,index==selected());
      }
      if (last_page()) {
        button(4,14,294,72,38,"上一页"); button(5,322,294,72,38,"下一页");
      }
      const auto info=last_page() ? std::to_string(page_+1)+" / "+std::to_string(last_page()+1)
                                  : "点击选项切换 · 点击面板外关闭";
      label(notice_.empty() ? info : notice_,204,313,last_page() ? 226 : 372,true);
    }
    pango_font_description_free(font);g_object_unref(layout);
    cairo_destroy(c);cairo_surface_flush(surface);cairo_surface_destroy(surface);
    if (id_) glDeleteTextures(1,&id_);
    id_=texture(w,h,buf.data());stale_=false;
  }
};
}  // namespace slnp
