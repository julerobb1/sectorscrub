#include "safety.hpp"

#include "backup.hpp"
#include "device.hpp"
#include "mapfile.hpp"
#include "util.hpp"

#include <sstream>

namespace ss {

GateResult check_image_requirements(const DeviceIdentity& target, const WriteGate& gate) {
  GateResult r;
  r.ok = true;
  if (gate.require_image.empty() && gate.require_map.empty()) return r;
  if (gate.require_image.empty() || gate.require_map.empty()) {
    r.ok = false;
    r.error = "both --require-image and --require-map are required together";
    return r;
  }
  if (!file_exists(gate.require_image)) {
    r.ok = false;
    r.error = "required image does not exist: " + gate.require_image;
    return r;
  }
  if (!file_exists(gate.require_map)) {
    r.ok = false;
    r.error = "required mapfile does not exist: " + gate.require_map;
    return r;
  }
  const uint64_t img_size = file_size_bytes(gate.require_image);
  if (img_size != target.size_bytes) {
    r.ok = false;
    std::ostringstream os;
    os << "image size " << img_size << " does not match target size " << target.size_bytes;
    r.error = os.str();
    return r;
  }
  MapFile map;
  std::string err;
  if (!map.load(gate.require_map, err)) {
    r.ok = false;
    r.error = "cannot load required mapfile: " + err;
    return r;
  }
  if (map.device_size() != target.size_bytes) {
    r.ok = false;
    r.error = "mapfile device size does not match target size";
    return r;
  }
  const uint64_t bad = map.sector_count(MapStatus::Bad);
  const uint64_t unfinished = map.total_sectors() - map.sector_count(MapStatus::Finished);
  if ((bad > 0 || unfinished > 0) && !gate.allow_partial_image) {
    r.ok = false;
    std::ostringstream os;
    os << "image is incomplete: bad sectors=" << bad << " unfinished sectors=" << unfinished
       << " (pass --allow-partial-image to proceed)";
    r.error = os.str();
    return r;
  }
  if (bad > 0 || unfinished > 0) {
    std::ostringstream os;
    os << "proceeding with partial image: bad sectors=" << bad
       << " unfinished sectors=" << unfinished;
    r.warning = os.str();
  }
  return r;
}

GateResult check_write_gates(const DeviceIdentity& target, const WriteGate& gate) {
  GateResult r;
  if (!gate.understand_erases) {
    r.error = "refusing destructive write: pass --i-understand-this-erases-target";
    return r;
  }
  if (gate.confirm_serial.empty()) {
    r.error = "refusing destructive write: pass --confirm-serial matching the target serial";
    return r;
  }
  if (target.is_file && !gate.allow_file_target) {
    r.error = "file targets require --allow-file-target";
    return r;
  }
  if (target.is_boot || host_is_boot_target(target)) {
    r.error = "refusing to write the OS/boot drive";
    return r;
  }
  if (target.serial.empty()) {
    r.error = "target serial is empty; cannot confirm identity";
    return r;
  }
  if (gate.confirm_serial != target.serial) {
    r.error = "serial mismatch: --confirm-serial does not match target serial " + target.serial;
    return r;
  }
  if (gate.require_backup) {
    BackupRef ref;
    ref.image = gate.require_image;
    ref.manifest = gate.manifest;
    ref.map = gate.require_map;
    ref.allow_partial = gate.allow_partial_image;
    BackupCheck chk = verify_rescue_backup(target, ref);
    if (!chk.ok) {
      r.error = chk.error;
      return r;
    }
    r.ok = true;
    r.warning = chk.warning;
    return r;
  }
  GateResult img = check_image_requirements(target, gate);
  if (!img.ok) return img;
  r.ok = true;
  r.warning = img.warning;
  return r;
}

}  // namespace ss
