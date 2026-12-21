#include "util.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace ss {
namespace fs = std::filesystem;

uint64_t align_down(uint64_t v, uint64_t a) {
  if (a == 0) return v;
  return v - (v % a);
}

uint64_t align_up(uint64_t v, uint64_t a) {
  if (a == 0) return v;
  uint64_t r = v % a;
  return r ? v + (a - r) : v;
}

double celsius_to_fahrenheit(double c) {
  return c * 9.0 / 5.0 + 32.0;
}

std::string format_bytes(uint64_t n) {
  std::ostringstream os;
  os << n;
  return os.str();
}

std::string format_size_dual(uint64_t n) {
  std::ostringstream os;
  os << n << " bytes (";
  if (n >= 1000000000000ULL) {
    os.setf(std::ios::fixed);
    os.precision(2);
    os << (static_cast<double>(n) / 1e12) << " TB)";
  } else if (n >= 1000000000ULL) {
    os.setf(std::ios::fixed);
    os.precision(2);
    os << (static_cast<double>(n) / 1e9) << " GB)";
  } else if (n >= 1000000ULL) {
    os.setf(std::ios::fixed);
    os.precision(2);
    os << (static_cast<double>(n) / 1e6) << " MB)";
  } else {
    os << n << " B)";
  }
  return os.str();
}

std::string format_hex(uint64_t n, int width) {
  std::ostringstream os;
  os << "0x" << std::hex << std::uppercase;
  if (width > 0) {
    os.width(width);
    os.fill('0');
  }
  os << n;
  return os.str();
}

std::string format_duration(double seconds) {
  if (seconds < 0) seconds = 0;
  int total = static_cast<int>(seconds + 0.5);
  int h = total / 3600;
  int m = (total % 3600) / 60;
  int s = total % 60;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, m, s);
  return buf;
}

std::string format_rate_mbs(double bytes_per_sec) {
  std::ostringstream os;
  os.setf(std::ios::fixed);
  os.precision(1);
  os << (bytes_per_sec / (1024.0 * 1024.0)) << " MB/s";
  return os.str();
}

std::string trim_copy(std::string s) {
  auto not_space = [](unsigned char c) { return c > 32; };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  return s;
}

std::string to_lower_ascii(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

bool parse_u64(const std::string& s, uint64_t& out) {
  if (s.empty()) return false;
  try {
    size_t idx = 0;
    int base = 10;
    std::string t = s;
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
      base = 16;
    }
    unsigned long long v = std::stoull(t, &idx, base);
    if (idx != t.size()) return false;
    out = static_cast<uint64_t>(v);
    return true;
  } catch (...) {
    return false;
  }
}

bool file_exists(const std::string& path) {
  std::error_code ec;
  return fs::exists(path, ec);
}

uint64_t file_size_bytes(const std::string& path) {
  std::error_code ec;
  auto n = fs::file_size(path, ec);
  if (ec) return 0;
  return static_cast<uint64_t>(n);
}

bool read_text_file(const std::string& path, std::string& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  out = ss.str();
  return true;
}

bool ensure_parent_dir(const std::string& path) {
  std::error_code ec;
  fs::path p(path);
  if (p.has_parent_path()) {
    fs::create_directories(p.parent_path(), ec);
  }
  return true;
}

bool write_atomic(const std::string& path, const std::string& content) {
  ensure_parent_dir(path);
  std::string tmp = path + ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    if (!out) return false;
  }
#ifdef _WIN32
  HANDLE h = CreateFileA(tmp.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    FlushFileBuffers(h);
    CloseHandle(h);
  }
  if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileA(path.c_str());
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      return false;
    }
  }
  return true;
#else
  FILE* f = std::fopen(tmp.c_str(), "rb");
  if (f) {
    int fd = fileno(f);
    if (fd >= 0) fsync(fd);
    std::fclose(f);
  }
  std::error_code ec;
  fs::rename(tmp, path, ec);
  return !ec;
#endif
}

std::string absolute_path(const std::string& path) {
  std::error_code ec;
  auto p = fs::absolute(path, ec);
  if (ec) return path;
  return p.lexically_normal().string();
}

double monotonic_seconds() {
  using clock = std::chrono::steady_clock;
  static const auto t0 = clock::now();
  return std::chrono::duration<double>(clock::now() - t0).count();
}

void sleep_ms(uint32_t ms) {
  if (ms == 0) return;
  std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

bool is_tty_stdout() {
#ifdef _WIN32
  return _isatty(_fileno(stdout)) != 0;
#else
  return isatty(fileno(stdout)) != 0;
#endif
}

std::string join_comma(const std::vector<std::string>& parts) {
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i) out += ",";
    out += parts[i];
  }
  return out;
}

AlignedBuffer::AlignedBuffer(size_t size, uint32_t align) {
  resize(size, align);
}

AlignedBuffer::~AlignedBuffer() { release(); }

AlignedBuffer::AlignedBuffer(AlignedBuffer&& other) noexcept
    : data_(other.data_), size_(other.size_), align_(other.align_) {
  other.data_ = nullptr;
  other.size_ = 0;
}

AlignedBuffer& AlignedBuffer::operator=(AlignedBuffer&& other) noexcept {
  if (this != &other) {
    release();
    data_ = other.data_;
    size_ = other.size_;
    align_ = other.align_;
    other.data_ = nullptr;
    other.size_ = 0;
  }
  return *this;
}

void AlignedBuffer::release() {
  if (!data_) return;
#ifdef _WIN32
  _aligned_free(data_);
#else
  std::free(data_);
#endif
  data_ = nullptr;
  size_ = 0;
}

void AlignedBuffer::resize(size_t size, uint32_t align) {
  release();
  if (size == 0) return;
  if (align < sizeof(void*)) align = static_cast<uint32_t>(sizeof(void*));
  align_ = align;
  size_ = size;
#ifdef _WIN32
  data_ = static_cast<uint8_t*>(_aligned_malloc(size, align));
#else
  void* p = nullptr;
  if (posix_memalign(&p, align, size) != 0) p = nullptr;
  data_ = static_cast<uint8_t*>(p);
#endif
  if (data_) std::memset(data_, 0, size);
}

}  // namespace ss
