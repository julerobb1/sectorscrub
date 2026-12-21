#pragma once

#include "types.hpp"

#include <string>

namespace ss {

class SmartReader {
 public:
  virtual ~SmartReader() = default;
  virtual SmartSnapshot read() = 0;
};

class DeviceSmartReader : public SmartReader {
 public:
  explicit DeviceSmartReader(std::string path, int drive_index = -1);
  SmartSnapshot read() override;

 private:
  std::string path_;
  int drive_index_ = -1;
};

SmartSnapshot query_smart(const std::string& path, int drive_index = -1);

}  // namespace ss
