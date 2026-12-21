#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ss {

constexpr uint32_t kIoAlign = 4096;

uint64_t align_down(uint64_t v, uint64_t a);
uint64_t align_up(uint64_t v, uint64_t a);
double celsius_to_fahrenheit(double c);
std::string format_bytes(uint64_t n);
std::string format_size_dual(uint64_t n);
std::string format_hex(uint64_t n, int width = 0);
std::string format_duration(double seconds);
std::string format_rate_mbs(double bytes_per_sec);
std::string trim_copy(std::string s);
std::string to_lower_ascii(std::string s);
bool parse_u64(const std::string& s, uint64_t& out);
bool file_exists(const std::string& path);
uint64_t file_size_bytes(const std::string& path);
bool read_text_file(const std::string& path, std::string& out);
bool write_atomic(const std::string& path, const std::string& content);
bool ensure_parent_dir(const std::string& path);
std::string absolute_path(const std::string& path);
double monotonic_seconds();
void sleep_ms(uint32_t ms);
bool is_tty_stdout();
std::string join_comma(const std::vector<std::string>& parts);

class AlignedBuffer {
 public:
  AlignedBuffer() = default;
  explicit AlignedBuffer(size_t size, uint32_t align = kIoAlign);
  ~AlignedBuffer();
  AlignedBuffer(const AlignedBuffer&) = delete;
  AlignedBuffer& operator=(const AlignedBuffer&) = delete;
  AlignedBuffer(AlignedBuffer&& other) noexcept;
  AlignedBuffer& operator=(AlignedBuffer&& other) noexcept;

  void resize(size_t size, uint32_t align = kIoAlign);
  uint8_t* data() { return data_; }
  const uint8_t* data() const { return data_; }
  size_t size() const { return size_; }

 private:
  void release();
  uint8_t* data_ = nullptr;
  size_t size_ = 0;
  uint32_t align_ = kIoAlign;
};

}  // namespace ss
