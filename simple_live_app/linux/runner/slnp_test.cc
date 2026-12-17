// SPDX-License-Identifier: GPL-3.0-only
// c++ -std=c++17 slnp_test.cc $(pkg-config --cflags --libs glib-2.0) -o slnp_test
#include "slnp_protocol.h"

#include <iostream>

using namespace slnp;

template <class F> void rejects(F test) {
  try {
    test();
  } catch (const std::runtime_error&) {
    return;
  }
  throw std::runtime_error("expected invalid input to be rejected");
}

int main() {
  const std::string settings = "SLNP1\t32\t400\t10000\t600\t8\t800\t0\t0\t50\t1\t1";
  Request req;
  require(!req.consume(settings));
  require(req.settings.rows == 8 && req.settings.alpha == 600 && req.settings.hardware);
  require(!req.consume("H\tX-Check\tYSxi"));
  require(req.headers.at(0) == "X-Check: a,b");
  require(req.consume("OPEN\taHR0cHM6Ly9leGFtcGxlLm9yZw=="));
  require(req.url == "https://example.org" && !req.live_recovery);
  Request live;
  require(!live.consume(settings));
  require(!live.consume("EMBED\t12345") && live.parent == 12345);
  require(live.consume("OPEN\taHR0cHM6Ly9leGFtcGxlLm9yZw==\tLIVE") && live.live_recovery);
  rejects([&] { Request r; r.consume(settings); r.consume("EMBED\t0"); });
  rejects([&] { Request r; r.consume(settings); r.consume("EMBED\t-2"); });
  rejects([&] { Request r; r.consume(settings); r.consume("EMBED\t1"); r.consume("EMBED\t2"); });
  rejects([&] { Request r; r.consume(settings); r.consume("OPEN\taHR0cHM6Ly9leGFtcGxlLm9yZw==\tBAD"); });
  rejects([] { stream_url("ZmlsZTovLy8="); });
  rejects([&] { req.consume(settings); });
  rejects([&] { Request r; r.consume(settings); r.consume("OPEN\tZmlsZTovLy8="); });
  rejects([&] { Request r; r.consume(settings); r.consume("H\tName\teA0KeQ=="); });
  rejects([&] { Request r; r.consume(settings); r.consume("H\tBad:Name\teA=="); });
  rejects([&] { Request r; r.consume(settings); r.consume(std::string(kMaxLine + 1, 'x')); });
  rejects([] { number("8.0", 0, 10); });
  rejects([] { number("9999999999999999999", 0, 10); });
  rejects([] { Message::parse(fields("D\t16777216\teA==")); });
  rejects([] { Message::parse(fields("D\t1\tAAAA")); });
  rejects([] { Message::parse(fields("D\t1\t%%%%")); });
  const auto msg = Message::parse(fields("D\t255\t5by55bmV"));
  require(msg.content == "弹幕" && msg.rgb == 255);

  // The same wall-clock position at 30, 60 or 120 Hz, even after a late tick.
  for (int hz : {30, 60, 120}) {
    const double half = (5 * hz) * 1000.0 / hz;
    require(position(3840, 240, half, 10000) == 1800);
    require(position(3840, 240, 10000, 10000) == -240);
    require(position(3840, 240, 12000, 10000) == -240);
  }
  require(!fits(1000, 100, 100, 100, 10000, 10));
  require(!fits(1000, 100, 1200, 600, 10000, 10));
  require(fits(1000, 100, 5000, 600, 10000, 10));
  std::cout << "PASS: bounds, protocol, UTF-8, motion and lane separation\n";
}
