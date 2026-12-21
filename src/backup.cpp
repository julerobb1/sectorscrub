#include "backup.hpp"

#include "device.hpp"
#include "sha256.hpp"
#include "util.hpp"

#include <filesystem>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <fstream>
#include <sys/stat.h>
#endif

namespace ss {
namespace fs = std::filesystem;

std::string physical_disk_id_for_path(const std::string& path) {
  if (path.rfind("sim:", 0) == 0) return path;
#ifdef _WIN32
  std::string low = to_lower_ascii(path);
  auto pos = low.find("physicaldrive");
  if (pos != std::string::npos) {
    return "PhysicalDrive" + path.substr(pos + 13);
  }
  char full[MAX_PATH] = {};
  if (!GetFullPathNameA(path.c_str(), MAX_PATH, full, nullptr)) return "";
  char vol[MAX_PATH] = {};
  if (!GetVolumePathNameA(full, vol, MAX_PATH)) return "";
  std::string mount = vol;
  if (!mount.empty() && mount.back() == '\\') mount.pop_back();
  std::string letter_path = "\\\\.\\" + mount;
  if (mount.size() >= 2 && mount[1] == ':') letter_path = std::string("\\\\.\\") + mount[0] + ":";
  HANDLE h = CreateFileA(letter_path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return "";
  uint8_t buf[256] = {};
  DWORD ret = 0;
  BOOL ok = DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, buf, sizeof(buf),
                            &ret, nullptr);
  CloseHandle(h);
  if (!ok) return "";
  auto* ext = reinterpret_cast<VOLUME_DISK_EXTENTS*>(buf);
  if (ext->NumberOfDiskExtents < 1) return "";
  return "PhysicalDrive" + std::to_string(ext->Extents[0].DiskNumber);
#else
  std::error_code ec;
  fs::path p = fs::absolute(path, ec);
  std::string abs = ec ? path : p.string();
  if (abs.rfind("/dev/", 0) == 0) {
    std::string name = abs.substr(5);
    if (name.rfind("nvme", 0) == 0) {
      auto n = name.rfind('p');
      if (n != std::string::npos && n > 0) name = name.substr(0, n);
      return name;
    }
    while (!name.empty() && name.back() >= '0' && name.back() <= '9') name.pop_back();
    return name;
  }
  struct stat st {};
  std::string probe = abs;
  if (stat(probe.c_str(), &st) != 0) {
    auto parent = fs::path(probe).parent_path();
    probe = parent.string();
    if (stat(probe.c_str(), &st) != 0) return "";
  }
  std::ifstream in("/proc/mounts");
  std::string line, best_mnt, best_src;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string src, mnt;
    ls >> src >> mnt;
    if (abs.rfind(mnt, 0) == 0 && mnt.size() >= best_mnt.size()) {
      best_mnt = mnt;
      best_src = src;
    }
  }
  if (best_src.rfind("/dev/", 0) == 0) return physical_disk_id_for_path(best_src);
  return "dev:" + std::to_string(static_cast<unsigned long long>(st.st_dev));
#endif
}

bool backup_on_same_disk(const DeviceIdentity& target, const std::vector<std::string>& backup_paths,
                         std::string& error) {
  if (target.is_file) return false;
  std::string target_id = physical_disk_id_for_path(target.path);
  if (target.index >= 0 && !target.is_file) {
#ifdef _WIN32
    target_id = "PhysicalDrive" + std::to_string(target.index);
#else
    std::string name = target.path;
    auto slash = name.find_last_of('/');
    if (slash != std::string::npos) name = name.substr(slash + 1);
    target_id = name;
#endif
  }
  if (target_id.empty()) return false;
  for (const auto& p : backup_paths) {
    if (p.empty()) continue;
    std::string id = physical_disk_id_for_path(p);
    if (!id.empty() && id == target_id) {
      error = "backup path resides on the same physical disk as the target: " + p;
      return true;
    }
  }
  return false;
}

BackupCheck verify_rescue_backup(const DeviceIdentity& target, const BackupRef& ref) {
  BackupCheck r;
  if (ref.image.empty() && ref.manifest.empty()) {
    r.error = "scrub requires --image or --manifest plus --map";
    return r;
  }
  if (ref.map.empty()) {
    r.error = "scrub requires --map";
    return r;
  }
  std::string manifest_path = ref.manifest;
  if (manifest_path.empty()) manifest_path = default_manifest_path(ref.image);
  if (!file_exists(ref.map)) {
    r.error = "mapfile does not exist: " + ref.map;
    return r;
  }
  if (!file_exists(manifest_path)) {
    r.error = "backup manifest does not exist: " + manifest_path;
    return r;
  }
  std::string err;
  if (!load_manifest(manifest_path, r.manifest, err)) {
    r.error = err;
    return r;
  }
  if (r.manifest.source_size != target.size_bytes) {
    std::ostringstream os;
    os << "manifest size " << r.manifest.source_size << " does not match target size "
       << target.size_bytes;
    r.error = os.str();
    return r;
  }
  if (!target.is_file && !r.manifest.source_serial.empty() && !target.serial.empty() &&
      r.manifest.source_serial != target.serial) {
    r.error = "manifest serial " + r.manifest.source_serial + " does not match target serial " +
              target.serial;
    return r;
  }
  MapFile map;
  if (!map.load(ref.map, err)) {
    r.error = "cannot load mapfile: " + err;
    return r;
  }
  if (map.device_size() != target.size_bytes) {
    r.error = "mapfile device size does not match target size";
    return r;
  }
  const uint64_t unfinished = map.sector_count(MapStatus::Untried) +
                              map.sector_count(MapStatus::NonTrimmed) +
                              map.sector_count(MapStatus::NonScraped);
  const uint64_t bad = map.sector_count(MapStatus::Bad);
  if (unfinished > 0) {
    r.error = "mapfile still has unfinished sectors: " + std::to_string(unfinished);
    return r;
  }
  if (bad > 0 && !ref.allow_partial) {
    r.error = "mapfile has bad sectors: " + std::to_string(bad) +
              " (pass --allow-partial-image to proceed)";
    return r;
  }
  if (bad > 0) {
    r.warning = "proceeding with partial image: bad sectors=" + std::to_string(bad);
  }

  std::vector<std::string> paths = {ref.map, manifest_path};
  if (!ref.image.empty()) paths.push_back(ref.image);
  for (const auto& part : r.manifest.parts) paths.push_back(part.path);
  if (!r.manifest.raw_path.empty()) paths.push_back(r.manifest.raw_path);
  if (backup_on_same_disk(target, paths, r.error)) return r;

  if (r.manifest.raw_image) {
    const std::string img = !ref.image.empty() ? ref.image : r.manifest.raw_path;
    if (!file_exists(img)) {
      r.error = "raw image does not exist: " + img;
      return r;
    }
    if (file_size_bytes(img) != target.size_bytes) {
      r.error = "raw image size does not match target size";
      return r;
    }
  } else {
    for (const auto& part : r.manifest.parts) {
      if (!file_exists(part.path)) {
        r.error = "missing image part: " + part.path;
        return r;
      }
    }
  }
  if (!verify_manifest_payloads(r.manifest, r.error)) return r;
  r.ok = true;
  return r;
}

std::unique_ptr<BlockDevice> open_backup_reader(const ImageManifest& manifest, const std::string& image,
                                                std::string& error) {
  if (manifest.raw_image) {
    OpenRequest req;
    req.path = !image.empty() ? image : manifest.raw_path;
    req.mode = OpenMode::ReadOnly;
    req.unbuffered = true;
    return open_block_device(req, error);
  }
  auto reader = std::make_unique<ContainerReader>();
  if (!reader->open(manifest, error)) return nullptr;
  return reader;
}

}  // namespace ss
