#pragma once

#include "smart.hpp"
#include "types.hpp"

#include <cstdint>
#include <string>

namespace ss {

struct HostResources {
  int logical_cores = 1;
  uint64_t ram_bytes = 0;
  uint64_t avail_ram_bytes = 0;
};

struct HardwareSnapshot {
  std::string bus = "Unknown";
  std::string media = "unknown";  // HDD, SSD, unknown
  int rpm = 0;
  double temp_f = 0.0;
  bool temp_available = false;
  HostResources host;
  bool overridden = false;
};

struct BalancedParams {
  uint32_t chunk_kb = 1024;
  uint32_t skip_kb = 4096;
  uint32_t slow_ms = 2500;
  uint32_t pace_ms = 0;
  uint32_t max_mbps = 0;
  int compress_threads = 1;
  bool refuse_ssd_scrub = false;
};

void set_hardware_override(const HardwareSnapshot& snap);
void clear_hardware_override();
HostResources query_host_resources();
HardwareSnapshot detect_hardware(const DeviceIdentity& id, SmartReader* smart);
BalancedParams balance_params(const HardwareSnapshot& hw, bool profile_auto);
std::string format_hardware_profile(const HardwareSnapshot& hw, const BalancedParams& p);

}  // namespace ss
