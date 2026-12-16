// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "slnp_protocol.h"

#include <epoxy/gl.h>
#include <pango/pangocairo.h>

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace slnp {

struct Bitmap {
  int w = 0, h = 0;
  std::vector<uint32_t> pixels;
};

// Pango handles shaping and font fallback. Rasterization runs outside the
// display thread, once per message. Both queues are bounded for bursty rooms.
class Rasterizer {
 public:
  explicit Rasterizer(const Settings& s) : cfg_(s), worker_([this] { run(); }) {}
  ~Rasterizer() {
    {
      std::lock_guard<std::mutex> lock(mu_);
      stop_ = true;
    }
    cv_.notify_all();
    worker_.join();
  }

  void push(Message m) {
    std::lock_guard<std::mutex> lock(mu_);
    if (incoming_.size() == 128) incoming_.pop_front();
    incoming_.push_back(std::move(m));
    cv_.notify_one();
  }

  bool pop(Bitmap& out) {
    std::lock_guard<std::mutex> lock(mu_);
    if (ready_.empty()) return false;
    out = std::move(ready_.front());
    ready_.pop_front();
    cv_.notify_one();
    return true;
  }

 private:
  Bitmap paint(PangoLayout* layout, const Message& msg) {
    pango_layout_set_text(layout, msg.content.c_str(), -1);
    PangoRectangle ink{};
    pango_layout_get_pixel_extents(layout, &ink, nullptr);
    const int border = std::max(2, cfg_.font_px / 14);
    const int w = ink.width + 2 * border, h = ink.height + 2 * border;
    if (ink.width <= 0 || ink.height <= 0 || w > 4096 || h > 512) return {};
    Bitmap b{w, h, std::vector<uint32_t>(static_cast<size_t>(w) * h)};
    auto* surface = cairo_image_surface_create_for_data(
        reinterpret_cast<unsigned char*>(b.pixels.data()), CAIRO_FORMAT_ARGB32,
        w, h, 4 * w);
    auto* cr = cairo_create(surface);
    cairo_translate(cr, border - ink.x, border - ink.y);
    cairo_move_to(cr, 0, 0);
    pango_cairo_layout_path(cr, layout);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_set_line_width(cr, std::max(1.0, cfg_.font_px / 12.0));
    cairo_set_source_rgb(cr, 0, 0, 0);
    cairo_stroke(cr);
    cairo_move_to(cr, 0, 0);
    cairo_set_source_rgb(cr, (msg.rgb >> 16) / 255.,
                         ((msg.rgb >> 8) & 255) / 255., (msg.rgb & 255) / 255.);
    pango_cairo_show_layout(cr, layout);
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    cairo_surface_destroy(surface);
    return b;
  }

  void run() {
    auto* context = pango_font_map_create_context(pango_cairo_font_map_get_default());
    auto* layout = pango_layout_new(context);
    auto* font = pango_font_description_new();
    pango_font_description_set_family(font, "sans-serif");
    pango_font_description_set_absolute_size(font, cfg_.font_px * PANGO_SCALE);
    pango_font_description_set_weight(font, static_cast<PangoWeight>(cfg_.weight));
    pango_layout_set_font_description(layout, font);
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    pango_layout_set_width(layout, 4000 * PANGO_SCALE);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    for (;;) {
      Message msg;
      {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [this] { return stop_ || (!incoming_.empty() && ready_.size() < 8); });
        if (stop_) break;
        msg = std::move(incoming_.front());
        incoming_.pop_front();
      }
      auto b = paint(layout, msg);
      if (!b.pixels.empty()) {
        std::lock_guard<std::mutex> lock(mu_);
        ready_.push_back(std::move(b));
      }
    }
    pango_font_description_free(font);
    g_object_unref(layout);
    g_object_unref(context);
  }

  const Settings cfg_;
  std::mutex mu_;
  std::condition_variable cv_;
  bool stop_ = false;
  std::deque<Message> incoming_;
  std::deque<Bitmap> ready_;
  std::thread worker_;
};

inline GLuint texture(int w, int h, const void* pixels) {
  GLuint id = 0;
  glGenTextures(1, &id);
  glBindTexture(GL_TEXTURE_2D, id);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA,
               GL_UNSIGNED_INT_8_8_8_8_REV, pixels);
  glBindTexture(GL_TEXTURE_2D, 0);
  return id;
}

// EGL uses the desktop GL compatibility profile. Coordinates are
// physical window pixels, top left origin; the video FBO uses GL's Y axis.
inline void quad(GLuint id, double x, double y, double w, double h, bool flip) {
  const float a = flip ? 1.f : 0.f;
  glBindTexture(GL_TEXTURE_2D, id);
  glBegin(GL_QUADS);
  glTexCoord2f(0.f, a);       glVertex2d(x, y);
  glTexCoord2f(1.f, a);       glVertex2d(x + w, y);
  glTexCoord2f(1.f, 1.f - a); glVertex2d(x + w, y + h);
  glTexCoord2f(0.f, 1.f - a); glVertex2d(x, y + h);
  glEnd();
}

class Overlay {
 public:
  explicit Overlay(const Settings& s)
      : visible(s.visible), cfg_(s), raster_(std::make_unique<Rasterizer>(s)) {}

  void restyle(const Settings& next, int height, double now) {
    // Preserve normalized positions when the user changes scroll duration.
    if (next.duration_ms != cfg_.duration_ms) {
      const double ratio = next.duration_ms / double(cfg_.duration_ms);
      for (auto& item : items_) item.start = now - (now - item.start)*ratio;
    }
    if (next.font_px != cfg_.font_px) {
      // Only new comments need fresh glyphs. Existing ones finish their trip.
      raster_ = std::make_unique<Rasterizer>(next);
      next_ = {};
    }
    cfg_ = next;
    const double area = std::max(0, height - cfg_.top - cfg_.bottom)*cfg_.area/1000.;
    const int rows = std::min(cfg_.rows, int(area/(cfg_.font_px*1.15)));
    if (rows > 0) pitch_ = std::min(area / rows, cfg_.font_px * 3.6);
    for (auto it = items_.begin(); it != items_.end();) {
      if (it->row < rows) { ++it; continue; }
      bytes_ -= static_cast<size_t>(it->w) * it->h * 4;
      glDeleteTextures(1, &it->id);
      it = items_.erase(it);
    }
  }
  ~Overlay() {
    if (status_id_) glDeleteTextures(1, &status_id_);
    for (auto& item : items_) glDeleteTextures(1, &item.id);
  }
  void status(const std::string& message) {
    if (message.empty()) {
      if (status_id_) glDeleteTextures(1, &status_id_);
      status_id_ = 0;
      status_raster_.reset();
      return;
    }
    if (!status_raster_) {
      Settings hud = cfg_;
      hud.font_px = std::clamp(cfg_.font_px, 16, 32);
      hud.weight = 600;
      status_raster_ = std::make_unique<Rasterizer>(hud);
    }
    status_raster_->push({0xffffff, message});
  }
  bool update_status() {
    Bitmap b;
    if (!status_raster_ || !status_raster_->pop(b)) return false;
    if (status_id_) glDeleteTextures(1, &status_id_);
    status_id_ = texture(b.w, b.h, b.pixels.data());
    status_w_ = b.w;
    status_h_ = b.h;
    return true;
  }
  void add(Message msg) {
    if (visible && cfg_.rows > 0 && cfg_.alpha > 0) raster_->push(std::move(msg));
  }
  bool visible;
  unsigned long uploads = 0;

  bool advance(int width, int height, double time_ms) {
    const double duration = cfg_.duration_ms;
    const bool had_items = !items_.empty();
    while (!items_.empty() && time_ms - items_.front().start >= duration) {
      auto& first = items_.front();
      bytes_ -= static_cast<size_t>(first.w) * first.h * 4;
      glDeleteTextures(1, &first.id);
      items_.pop_front();
    }
    const int available = std::max(0, height - cfg_.top - cfg_.bottom);
    const double area = available * cfg_.area / 1000.;
    const int rows = std::min(cfg_.rows, int(area / (cfg_.font_px * 1.15)));
    if (rows > 0 && visible) {
      pitch_ = std::min(area / rows, cfg_.font_px * 3.6);
      // Limit upload work in a single refresh. Keep only one waiting bitmap
      // when lanes are full, so the render loop never blocks on shaping.
      for (int n = 0; n < 4; ++n) {
        if (next_.pixels.empty() && !raster_->pop(next_)) break;
        const int row = free_lane(width, rows, time_ms);
        if (row < 0 || items_.size() >= 512 ||
            bytes_ + next_.pixels.size() * 4 > 96 * 1024 * 1024) break;
        const GLuint id = texture(next_.w, next_.h, next_.pixels.data());
        items_.push_back({id, next_.w, next_.h, row, time_ms});
        ++uploads;
        bytes_ += next_.pixels.size() * 4;
        next_ = {};
      }
    }
    return had_items || !items_.empty();
  }

  void draw(int width, int height, double time_ms) const {
    if (!visible && !status_id_) return;
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    const float a = cfg_.alpha / 1000.f;
    glColor4f(a, a, a, a);  // premultiplied Cairo ARGB, including outline
    for (const auto& item : items_) {
      if (!visible) break;
      const double x = position(width, item.w, time_ms - item.start, cfg_.duration_ms);
      const double y = cfg_.top + item.row * pitch_ + std::max(0., (pitch_ - item.h) * .5);
      quad(item.id, x, y, item.w, item.h, false);
    }
    glColor4f(1, 1, 1, 1);
    if (status_id_) {
      const double scale = std::min(1., std::max(1, width - 32) / double(status_w_));
      quad(status_id_, 16, height - 16 - status_h_ * scale,
           status_w_ * scale, status_h_ * scale, false);
    }
    glDisable(GL_BLEND);
  }

 private:
  struct Item { GLuint id; int w, h, row; double start; };
  int free_lane(int width, int rows, double now) const {
    bool checked[40]{};
    int remaining = rows;
    for (auto i = items_.rbegin(); i != items_.rend() && remaining; ++i) {
      if (i->row >= rows || checked[i->row]) continue;
      checked[i->row] = true;
      --remaining;
      if (fits(width, i->w, now - i->start, next_.w,
               cfg_.duration_ms, cfg_.font_px * .5)) return i->row;
    }
    for (int r = 0; r < rows; ++r) if (!checked[r]) return r;
    return -1;
  }
  Settings cfg_;
  std::unique_ptr<Rasterizer> raster_;
  std::unique_ptr<Rasterizer> status_raster_;
  GLuint status_id_ = 0;
  int status_w_ = 0, status_h_ = 0;
  std::deque<Item> items_;
  Bitmap next_;
  double pitch_ = 0;
  size_t bytes_ = 0;
};

}  // namespace slnp
