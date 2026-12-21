#pragma once

#include "container.hpp"
#include "device.hpp"

#include <cstdint>
#include <string>

namespace ss {

struct PipeDone {
  uint64_t offset = 0;
  size_t len = 0;
  bool read_ok = false;
  bool write_ok = false;
  bool slow = false;
};

class ImagePipe {
 public:
  ImagePipe(BlockDevice& src, ImageSink& dst, uint64_t slot_bytes, uint64_t budget_bytes);
  ~ImagePipe();

  ImagePipe(const ImagePipe&) = delete;
  ImagePipe& operator=(const ImagePipe&) = delete;

  bool start(std::string& error);
  bool submit(uint64_t offset, size_t len, uint32_t slow_ms, std::string& error);
  bool wait_one(PipeDone& out, std::string& error);
  bool drain(std::string& error);
  void stop();

  uint64_t buffered_bytes() const;
  uint64_t budget_bytes() const { return budget_bytes_; }
  uint32_t slot_count() const { return slot_count_; }
  uint64_t recycled_slots() const;

 private:
  struct Impl;
  Impl* impl_ = nullptr;
  uint64_t budget_bytes_ = 0;
  uint32_t slot_count_ = 0;
};

}  // namespace ss
