#pragma once

#include "container.hpp"
#include "mapfile.hpp"
#include "types.hpp"

#include <memory>
#include <string>
#include <vector>

namespace ss {

struct BackupRef {
  std::string image;
  std::string manifest;
  std::string map;
  bool allow_partial = false;
};

struct BackupCheck {
  bool ok = false;
  std::string error;
  std::string warning;
  ImageManifest manifest;
};

std::string physical_disk_id_for_path(const std::string& path);
bool backup_on_same_disk(const DeviceIdentity& target, const std::vector<std::string>& backup_paths,
                         std::string& error);
BackupCheck verify_rescue_backup(const DeviceIdentity& target, const BackupRef& ref);
std::unique_ptr<BlockDevice> open_backup_reader(const ImageManifest& manifest, const std::string& image,
                                                std::string& error);

}  // namespace ss
