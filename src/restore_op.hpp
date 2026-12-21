#pragma once

#include "device.hpp"
#include "safety.hpp"
#include "smart.hpp"

#include <cstdint>
#include <string>

namespace ss {

struct RestoreOptions {
  uint32_t chunk_kb = 1024;
  uint32_t max_mbps = 0;
  uint32_t pace_ms = 0;
  uint32_t sector_retries = 3;
  uint32_t retry_delay_ms = 250;
  std::string log_path;
  bool quiet = false;
  WriteGate gate;
};

struct RestoreResult {
  bool ok = false;
  bool interrupted = false;
  std::string error;
  uint64_t sectors_written = 0;
  uint64_t sectors_verified = 0;
  uint64_t write_errors = 0;
  uint64_t verify_errors = 0;
};

RestoreResult run_restore(BlockDevice& image, BlockDevice& target, const RestoreOptions& opt,
                          SmartReader* smart);

}  // namespace ss
