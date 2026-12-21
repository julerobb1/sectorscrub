#pragma once

#include <cstdint>
#include <string>

namespace ss {

class Sha256 {
 public:
  Sha256();
  void update(const void* data, size_t len);
  void finish(uint8_t out[32]);
  std::string finish_hex();

 private:
  void transform(const uint8_t block[64]);
  uint32_t state_[8];
  uint64_t bitlen_ = 0;
  uint8_t buf_[64];
  size_t buflen_ = 0;
};

std::string sha256_hex(const void* data, size_t len);
std::string sha256_file(const std::string& path, std::string& error);
std::string to_hex(const uint8_t* data, size_t len);
bool parse_hex32(const std::string& hex, uint8_t out[32]);

}  // namespace ss
