#pragma once

#include "device.hpp"
#include "smart.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ss {

class SimDevice : public BlockDevice {
 public:
  SimDevice(uint64_t size_bytes, uint32_t sector, std::string serial, bool boot = false);

  const DeviceIdentity& identity() const override { return id_; }
  uint64_t size_bytes() const override { return id_.size_bytes; }
  uint32_t logical_sector() const override { return id_.logical_sector; }
  bool writable() const override { return writable_; }
  void set_writable(bool v) { writable_ = v; }

  bool read(uint64_t offset, void* buf, size_t len, double* elapsed_ms) override;
  bool write(uint64_t offset, const void* buf, size_t len, double* elapsed_ms) override;
  bool flush() override { return true; }
  bool drop_cache() override { return true; }
  bool lock_volumes(std::string&) override { return true; }
  void unlock_volumes() override {}

  void fill_pattern_bytes(uint8_t seed);
  uint8_t* data() { return data_.data(); }
  const uint8_t* data() const { return data_.data(); }

  void add_read_error_lba(uint64_t lba) { read_errors_.insert(lba); }
  void add_write_error_lba(uint64_t lba) { write_errors_.insert(lba); }
  void add_slow_lba(uint64_t lba, double ms) { slow_[lba] = ms; }
  void add_weak_lba(uint64_t lba) { weak_.insert(lba); }
  void add_dead_lba(uint64_t lba) {
    dead_.insert(lba);
    read_errors_.insert(lba);
    write_errors_.insert(lba);
  }
  void add_corrupt_lba(uint64_t lba) { corrupt_.insert(lba); }

  void set_interrupt_after_reads(int n) { interrupt_after_reads_ = n; }
  int reads() const { return reads_; }
  int writes() const { return writes_; }

 private:
  bool range_hits(const std::unordered_set<uint64_t>& set, uint64_t offset, size_t len) const;
  double range_slow_ms(uint64_t offset, size_t len) const;

  DeviceIdentity id_;
  std::vector<uint8_t> data_;
  std::unordered_set<uint64_t> read_errors_;
  std::unordered_set<uint64_t> write_errors_;
  std::unordered_set<uint64_t> weak_;
  std::unordered_set<uint64_t> written_;
  std::unordered_set<uint64_t> dead_;
  std::unordered_set<uint64_t> corrupt_;
  std::unordered_map<uint64_t, double> slow_;
  bool writable_ = true;
  int reads_ = 0;
  int writes_ = 0;
  int interrupt_after_reads_ = -1;
};

class FakeSmart : public SmartReader {
 public:
  explicit FakeSmart(SmartSnapshot initial) : snap_(initial) { snap_.available = true; }
  SmartSnapshot read() override {
    ++reads_;
    if (cool_after_ > 0 && reads_ >= cool_after_) {
      snap_.temp_f = cool_temp_f_;
    }
    return snap_;
  }
  void set_temp_f(double t) { snap_.temp_f = t; }
  void set_pending(int64_t v) { snap_.pending = v; }
  void cool_after_reads(int n, double temp_f) {
    cool_after_ = n;
    cool_temp_f_ = temp_f;
  }
  int reads() const { return reads_; }

 private:
  SmartSnapshot snap_;
  int reads_ = 0;
  int cool_after_ = 0;
  double cool_temp_f_ = 100.0;
};

}  // namespace ss
