#pragma once

#include "types.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ss {

class BlockDevice {
 public:
  virtual ~BlockDevice() = default;

  virtual const DeviceIdentity& identity() const = 0;
  virtual uint64_t size_bytes() const = 0;
  virtual uint32_t logical_sector() const = 0;

  virtual bool read(uint64_t offset, void* buf, size_t len, double* elapsed_ms) = 0;
  virtual bool write(uint64_t offset, const void* buf, size_t len, double* elapsed_ms) = 0;
  virtual bool flush() = 0;
  virtual bool drop_cache() = 0;
  virtual bool lock_volumes(std::string& error) = 0;
  virtual void unlock_volumes() = 0;
  virtual bool writable() const = 0;
};

struct OpenRequest {
  std::string path;
  OpenMode mode = OpenMode::ReadOnly;
  bool unbuffered = true;
  bool allow_create = false;
  uint64_t create_size = 0;
  uint32_t file_sector = 512;
};

std::unique_ptr<BlockDevice> open_block_device(const OpenRequest& req, std::string& error);
std::vector<DeviceIdentity> list_devices(std::string& error);
bool looks_like_physical_disk(const std::string& path);
bool host_is_boot_target(const DeviceIdentity& id);

}  // namespace ss
