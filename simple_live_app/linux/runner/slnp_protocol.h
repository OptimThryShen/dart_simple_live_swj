// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <glib.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace slnp {

// SLNP1 is a private, line-oriented stdin pipe. Neither signed URLs nor HTTP
// headers are passed through argv, the environment, the clipboard or a file.
constexpr size_t kMaxLine = 65536;
constexpr size_t kMaxHandshake = 131072;

inline void require(bool ok) {
  if (!ok) throw std::runtime_error("invalid input");
}

inline std::vector<std::string_view> fields(std::string_view line) {
  std::vector<std::string_view> out;
  size_t start = 0;
  for (;;) {
    const auto end = line.find('\t', start);
    out.push_back(line.substr(start, end - start));
    require(out.size() <= 16);
    if (end == std::string_view::npos) return out;
    start = end + 1;
  }
}

inline int number(std::string_view s, int low, int high) {
  int n = 0;
  const auto end = s.data() + s.size();
  const auto r = std::from_chars(s.data(), end, n);
  require(r.ec == std::errc() && r.ptr == end && n >= low && n <= high);
  return n;
}

inline std::string text(std::string_view field, size_t limit) {
  require(!field.empty() && field.size() % 4 == 0 &&
          field.size() <= 4 * ((limit + 2) / 3));
  gsize size = 0;
  g_autofree guchar* bytes = g_base64_decode(std::string(field).c_str(), &size);
  require(bytes && size > 0 && size <= limit);
  g_autofree gchar* canonical = g_base64_encode(bytes, size);
  require(field == canonical &&
          g_utf8_validate(reinterpret_cast<const char*>(bytes), size, nullptr));
  return std::string(reinterpret_cast<const char*>(bytes), size);
}

inline bool printable(const std::string& s) {
  return std::none_of(s.begin(), s.end(), [](unsigned char c) {
    return c < 32 || c == 127;
  });
}

struct Settings {
  int font_px = 32;
  int weight = 400;
  int duration_ms = 10000;
  int alpha = 600;
  int rows = 8;
  int area = 800;
  int top = 0;
  int bottom = 0;
  int volume = 100;
  bool hardware = true;
  bool visible = true;

  static Settings parse(const std::vector<std::string_view>& f) {
    require(f.size() == 12 && f[0] == "SLNP1");
    return Settings{number(f[1], 6, 256), number(f[2], 100, 900),
                    number(f[3], 1000, 120000), number(f[4], 0, 1000),
                    number(f[5], 0, 40), number(f[6], 0, 1000),
                    number(f[7], 0, 16384), number(f[8], 0, 16384),
                    number(f[9], 0, 130), number(f[10], 0, 1) != 0,
                    number(f[11], 0, 1) != 0};
  }
};

inline std::string stream_url(std::string_view value) {
  auto url = text(value, 32768);
  require(printable(url) && (url.rfind("https://", 0) == 0 ||
                             url.rfind("http://", 0) == 0));
  return url;
}

struct Request {
  Settings settings;
  bool live_recovery = false;
  uint32_t parent = 0;
  std::vector<std::string> headers;
  std::string url;
  size_t received = 0;

  // One initial load. Only an opted-in live session can request a renewed
  // URL later, using a numbered request/reply on the existing parent pipe.
  bool consume(const std::string& line) {
    require(!line.empty() && line.size() <= kMaxLine && url.empty());
    const bool first = received == 0;
    received += line.size() + 1;
    require(received <= kMaxHandshake);
    const auto f = fields(line);
    if (first) {
      settings = Settings::parse(f);
    } else if (f[0] == "EMBED") {
      // The GTK application provides its own client XID once. Placement
      // messages can resize this child but never change its parent.
      require(f.size() == 2 && !parent);
      parent = number(f[1], 1, 0x7fffffff);
    } else if (f[0] == "H") {
      require(f.size() == 3 && headers.size() < 64 && !f[1].empty() &&
              f[1].size() <= 128);
      for (const unsigned char c : f[1]) {
        require(g_ascii_isalnum(c) || c == '-' || c == '_');
      }
      const auto value = text(f[2], 32768);
      require(printable(value));
      headers.push_back(std::string(f[1]) + ": " + value);
    } else {
      require(f[0] == "OPEN" && (f.size() == 2 ||
              (f.size() == 3 && f[2] == "LIVE")));
      live_recovery = f.size() == 3;
      url = stream_url(f[1]);
    }
    return !url.empty();
  }
};

struct Message {
  int rgb;
  std::string content;

  static Message parse(const std::vector<std::string_view>& f) {
    require(f.size() == 3 && f[0] == "D");
    Message m{number(f[1], 0, 0xffffff), text(f[2], 4096)};
    for (char& ch : m.content) {
      if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    }
    return m;
  }
};

// Positions are functions of elapsed time, never of video frame count.
inline double position(double width, double pixels, double age, double duration) {
  return width - (width + pixels) * std::clamp(age / duration, 0.0, 1.0);
}

// Positions are linear: a trailing message cannot catch its predecessor if
// they are separated now and when the predecessor's tail exits the viewport.
inline bool fits(double screen, double previous_width, double age,
                 double next_width, double duration, double gap) {
  if (age >= duration) return true;
  const double tail = position(screen, previous_width, age, duration) + previous_width;
  return screen - tail >= gap &&
         position(screen, next_width, duration - age, duration) >= gap;
}

}  // namespace slnp
