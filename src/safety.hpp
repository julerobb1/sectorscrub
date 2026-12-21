#pragma once

#include "types.hpp"

#include <string>

namespace ss {

struct WriteGate {
  std::string target_path;
  std::string confirm_serial;
  bool understand_erases = false;
  bool allow_file_target = false;
  std::string require_image;
  std::string require_map;
  std::string manifest;
  bool allow_partial_image = false;
  bool require_backup = false;
  bool allow_ssd = false;
};

struct GateResult {
  bool ok = false;
  std::string error;
  std::string warning;
};

GateResult check_write_gates(const DeviceIdentity& target, const WriteGate& gate);
GateResult check_image_requirements(const DeviceIdentity& target, const WriteGate& gate);

}  // namespace ss
