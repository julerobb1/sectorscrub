#include "sim_device.hpp"

#include "interrupt.hpp"

#include <cstring>

namespace ss {

SimDevice::SimDevice(uint64_t size_bytes, uint32_t sector, std::string serial, bool boot) {
  id_.path = "sim:" + serial;
  id_.model = "SimDisk";
  id_.serial = std::move(serial);
  id_.bus = "sim";
  id_.size_bytes = size_bytes;
  id_.logical_sector = sector;
  id_.physical_sector = sector;
  id_.is_boot = boot;
  id_.is_file = false;
  id_.index = 1;
  data_.assign(static_cast<size_t>(size_bytes), 0);
}

void SimDevice::fill_pattern_bytes(uint8_t seed) {
  for (size_t i = 0; i < data_.size(); ++i) {
    data_[i] = static_cast<uint8_t>(seed + (i * 131u) + (i >> 8));
  }
}

bool SimDevice::range_hits(const std::unordered_set<uint64_t>& set, uint64_t offset,
                           size_t len) const {
  const uint32_t sec = id_.logical_sector;
  const uint64_t first = offset / sec;
  const uint64_t last = (offset + len - 1) / sec;
  for (uint64_t lba = first; lba <= last; ++lba) {
    if (set.count(lba)) return true;
  }
  return false;
}

double SimDevice::range_slow_ms(uint64_t offset, size_t len) const {
  const uint32_t sec = id_.logical_sector;
  const uint64_t first = offset / sec;
  const uint64_t last = (offset + len - 1) / sec;
  double ms = 0.4;
  for (uint64_t lba = first; lba <= last; ++lba) {
    auto it = slow_.find(lba);
    if (it != slow_.end() && it->second > ms) ms = it->second;
  }
  return ms;
}

bool SimDevice::read(uint64_t offset, void* buf, size_t len, double* elapsed_ms) {
  ++reads_;
  if (interrupt_after_reads_ > 0 && reads_ >= interrupt_after_reads_) {
    request_interrupt();
  }
  if (elapsed_ms) *elapsed_ms = range_slow_ms(offset, len);
  if (offset + len > data_.size()) return false;

  const uint32_t sec = id_.logical_sector;
  const uint64_t first = offset / sec;
  const uint64_t last = (offset + len - 1) / sec;
  for (uint64_t lba = first; lba <= last; ++lba) {
    if (dead_.count(lba) || read_errors_.count(lba)) return false;
    if (weak_.count(lba) && !written_.count(lba)) return false;
  }

  std::memcpy(buf, data_.data() + offset, len);
  if (range_hits(corrupt_, offset, len)) {
    auto* p = static_cast<uint8_t*>(buf);
    for (uint64_t lba = first; lba <= last; ++lba) {
      if (!corrupt_.count(lba)) continue;
      const size_t off = static_cast<size_t>(lba * sec - offset);
      if (off < len) p[off] ^= 0xFF;
    }
  }
  return true;
}

bool SimDevice::write(uint64_t offset, const void* buf, size_t len, double* elapsed_ms) {
  ++writes_;
  if (elapsed_ms) *elapsed_ms = 0.3;
  if (!writable_) return false;
  if (offset + len > data_.size()) return false;
  if (range_hits(write_errors_, offset, len) || range_hits(dead_, offset, len)) return false;
  std::memcpy(data_.data() + offset, buf, len);
  const uint32_t sec = id_.logical_sector;
  const uint64_t first = offset / sec;
  const uint64_t last = (offset + len - 1) / sec;
  for (uint64_t lba = first; lba <= last; ++lba) written_.insert(lba);
  return true;
}

}  // namespace ss
