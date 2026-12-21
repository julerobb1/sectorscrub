#pragma once

#include "device.hpp"
#include "safety.hpp"
#include "smart.hpp"
#include "types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ss {

struct ScrubOptions {
  uint32_t chunk_kb = 1024;
  uint32_t max_mbps = 0;
  uint32_t pace_ms = 0;
  uint32_t smart_interval_sec = 60;
  double max_temp_f = 118.0;
  double resume_temp_f = 110.0;
  uint32_t sector_retries = 3;
  uint32_t retry_delay_ms = 250;
  uint32_t map_interval_sec = 15;
  std::string patterns = "zero";
  bool verify_mode_set = false;
  VerifyMode verify_mode = VerifyMode::Immediate;
  std::string log_path;
  std::string scrubmap_path;
  bool quiet = false;
  WriteGate gate;
};

struct ScrubStats {
  uint64_t sectors_written = 0;
  uint64_t sectors_verified = 0;
  uint64_t write_errors = 0;
  uint64_t read_errors = 0;
  uint64_t mismatch_errors = 0;
  std::vector<uint64_t> recovered_lbas;
  std::vector<uint64_t> failed_lbas;
};

struct ScrubResult {
  bool ok = false;
  bool interrupted = false;
  std::string error;
  ScrubStats stats;
  SmartSnapshot smart_before;
  SmartSnapshot smart_after;
  double peak_temp_f = 0.0;
};

ScrubResult run_scrub(BlockDevice& target, const ScrubOptions& opt, SmartReader* smart);

}  // namespace ss
