#include "status.hpp"

#include "util.hpp"

#include <cstdio>
#include <iostream>
#include <sstream>

namespace ss {

StatusPrinter::StatusPrinter(bool enabled) : enabled_(enabled), tty_(is_tty_stdout()) {}

void StatusPrinter::update(const ProgressView& view, bool force) {
  if (!enabled_) return;
  const double now = monotonic_seconds();
  if (!force && (now - last_print_s_) < 0.25) return;
  last_print_s_ = now;

  std::ostringstream os;
  os.setf(std::ios::fixed);
  os.precision(2);
  os << view.phase << "  " << (view.fraction * 100.0) << "%  "
     << format_rate_mbs(view.rate_bps) << "  elapsed " << format_duration(view.elapsed_s);
  if (view.eta_s >= 0) {
    os << "  ETA " << format_duration(view.eta_s);
  }
  os << "  rescued " << format_size_dual(view.rescued_bytes)
     << "  bad " << view.bad_sectors
     << "  untried " << view.untried_sectors
     << "  LBA " << format_hex(view.current_lba);
  if (view.smart.available) {
    os.precision(1);
    os << "  temp " << view.smart.temp_f << " F";
  } else {
    os << "  temp n/a";
  }

  const std::string line = os.str();
  if (tty_) {
    std::string padded = line;
    if (static_cast<int>(padded.size()) < last_width_) {
      padded.append(static_cast<size_t>(last_width_ - static_cast<int>(padded.size())), ' ');
    }
    last_width_ = static_cast<int>(line.size());
    std::cout << '\r' << padded << std::flush;
  } else {
    std::cout << line << '\n';
  }
}

void StatusPrinter::finish(const std::string& line) {
  if (!enabled_) return;
  if (tty_ && last_width_ > 0) {
    std::cout << '\r' << std::string(static_cast<size_t>(last_width_), ' ') << '\r';
  }
  std::cout << line << std::endl;
  last_width_ = 0;
}

void StatusPrinter::note(const std::string& line) {
  if (!enabled_) return;
  if (tty_ && last_width_ > 0) {
    std::cout << '\r' << std::string(static_cast<size_t>(last_width_), ' ') << '\r';
    last_width_ = 0;
  }
  std::cout << line << std::endl;
}

}  // namespace ss
