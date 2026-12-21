#pragma once

#include "smart.hpp"

#include <cstdint>
#include <string>

namespace ss {

struct ProgressView {
  std::string phase;
  double fraction = 0.0;
  double rate_bps = 0.0;
  double elapsed_s = 0.0;
  double eta_s = -1.0;
  uint64_t rescued_bytes = 0;
  uint64_t bad_sectors = 0;
  uint64_t untried_sectors = 0;
  uint64_t current_lba = 0;
  SmartSnapshot smart;
};

class StatusPrinter {
 public:
  explicit StatusPrinter(bool enabled = true);
  void update(const ProgressView& view, bool force = false);
  void finish(const std::string& line);
  void note(const std::string& line);

 private:
  bool enabled_ = true;
  bool tty_ = false;
  double last_print_s_ = 0.0;
  int last_width_ = 0;
};

}  // namespace ss
