#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ss {

uint64_t query_free_bytes(const std::string& path);
void set_free_bytes_override(const std::string& path, uint64_t bytes);
void clear_free_bytes_overrides();

struct DestVolume {
  std::string path;
  uint64_t free_bytes = 0;
  uint64_t usable_bytes = 0;
};

bool plan_destinations(const std::vector<std::string>& dsts, uint64_t reserve_bytes,
                       uint64_t needed_bytes, std::vector<DestVolume>& out, std::string& error);

}  // namespace ss
