#pragma once

#include "types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ss {

class MapFile {
 public:
  MapFile() = default;

  void reset(uint64_t device_size, uint32_t sector_size);
  bool load(const std::string& path, std::string& error);
  bool save_atomic(const std::string& path, std::string& error) const;
  std::string serialize() const;

  uint64_t device_size() const { return device_size_; }
  uint32_t sector_size() const { return sector_size_; }
  uint64_t current_pos() const { return current_pos_; }
  MapStatus current_status() const { return current_status_; }
  void set_current(uint64_t pos, MapStatus st);

  const std::vector<Extent>& extents() const { return extents_; }

  void set_range(uint64_t pos, uint64_t size, MapStatus status);
  MapStatus status_at(uint64_t pos) const;
  bool find_first(MapStatus status, uint64_t from, Extent& out) const;
  std::vector<Extent> extents_with(MapStatus status) const;

  uint64_t bytes_in(MapStatus status) const;
  uint64_t sector_count(MapStatus status) const;
  uint64_t total_sectors() const;

  bool covers_device() const;

 private:
  void merge();
  void clip_range(uint64_t& pos, uint64_t& size) const;

  uint64_t device_size_ = 0;
  uint32_t sector_size_ = 512;
  uint64_t current_pos_ = 0;
  MapStatus current_status_ = MapStatus::Untried;
  std::vector<Extent> extents_;
};

}  // namespace ss
