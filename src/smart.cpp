#include "smart.hpp"

#include "util.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#include <ntddscsi.h>
#else
#include <fcntl.h>
#include <linux/hdreg.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace ss {
namespace {

std::string run_capture(const std::string& cmd) {
  std::string out;
#ifdef _WIN32
  FILE* pipe = _popen(cmd.c_str(), "r");
#else
  FILE* pipe = popen(cmd.c_str(), "r");
#endif
  if (!pipe) return out;
  char buf[4096];
  while (std::fgets(buf, sizeof(buf), pipe)) out += buf;
#ifdef _WIN32
  _pclose(pipe);
#else
  pclose(pipe);
#endif
  return out;
}

bool extract_number_after(const std::string& json, const std::string& key, size_t from, double& out,
                          size_t* found_at = nullptr) {
  size_t p = json.find(key, from);
  if (p == std::string::npos) return false;
  p = json.find(':', p + key.size());
  if (p == std::string::npos) return false;
  ++p;
  while (p < json.size() && (json[p] == ' ' || json[p] == '\t')) ++p;
  try {
    size_t idx = 0;
    out = std::stod(json.substr(p), &idx);
    if (found_at) *found_at = p;
    return idx > 0;
  } catch (...) {
    return false;
  }
}

int64_t find_ata_attr_raw(const std::string& json, int id) {
  const std::string needle = "\"id\"";
  size_t pos = 0;
  while (true) {
    size_t p = json.find(needle, pos);
    if (p == std::string::npos) return -1;
    double v = 0;
    size_t at = 0;
    if (extract_number_after(json, needle, p, v, &at) && static_cast<int>(v) == id) {
      size_t raw = json.find("\"raw\"", at);
      size_t next_id = json.find("\"id\"", at + 1);
      if (raw != std::string::npos && (next_id == std::string::npos || raw < next_id)) {
        double rawv = 0;
        if (extract_number_after(json, "\"value\"", raw, rawv)) {
          return static_cast<int64_t>(rawv);
        }
      }
    }
    pos = p + needle.size();
  }
}

SmartSnapshot parse_smartctl_json(const std::string& json) {
  SmartSnapshot s;
  if (json.find("\"smartctl\"") == std::string::npos && json.find("temperature") == std::string::npos) {
    return s;
  }
  double temp_c = 0;
  bool have_temp = false;
  size_t tpos = json.find("\"temperature\"");
  if (tpos != std::string::npos) {
    size_t brace = json.find('{', tpos);
    size_t colon = json.find(':', tpos);
    if (brace != std::string::npos && brace < tpos + 40) {
      if (extract_number_after(json, "\"current\"", brace, temp_c)) have_temp = true;
    } else if (colon != std::string::npos) {
      if (extract_number_after(json, "\"temperature\"", tpos, temp_c)) have_temp = true;
    }
  }
  if (have_temp) {
    if (temp_c > 200.0) temp_c -= 273.15;  // Kelvin
    s.temp_f = celsius_to_fahrenheit(temp_c);
    s.available = true;
  }
  s.reallocated = find_ata_attr_raw(json, 5);
  s.pending = find_ata_attr_raw(json, 197);
  s.uncorrectable = find_ata_attr_raw(json, 198);
  if (s.reallocated >= 0 || s.pending >= 0 || s.uncorrectable >= 0) s.available = true;
  if (s.available) s.source = "smartctl";
  return s;
}

SmartSnapshot try_smartctl(const std::string& path, int drive_index) {
#ifndef _WIN32
  (void)drive_index;
#endif
  std::vector<std::string> cmds;
#ifdef _WIN32
  if (drive_index >= 0) {
    cmds.push_back("smartctl -j -a pd" + std::to_string(drive_index) + " 2>NUL");
    cmds.push_back("smartctl -j -a /dev/pd" + std::to_string(drive_index) + " 2>NUL");
  }
  cmds.push_back("smartctl -j -a \"" + path + "\" 2>NUL");
#else
  cmds.push_back("smartctl -j -a \"" + path + "\" 2>/dev/null");
#endif
  for (const auto& cmd : cmds) {
    std::string json = run_capture(cmd);
    SmartSnapshot s = parse_smartctl_json(json);
    if (s.available) return s;
  }
  return {};
}

void parse_ata_smart_block(const uint8_t* data, SmartSnapshot& s) {
  for (int i = 0; i < 30; ++i) {
    const uint8_t* e = data + 2 + i * 12;
    const uint8_t id = e[0];
    if (id == 0) continue;
    const uint64_t raw = static_cast<uint64_t>(e[5]) |
                         (static_cast<uint64_t>(e[6]) << 8) |
                         (static_cast<uint64_t>(e[7]) << 16) |
                         (static_cast<uint64_t>(e[8]) << 24);
    if (id == 5) s.reallocated = static_cast<int64_t>(raw);
    if (id == 197) s.pending = static_cast<int64_t>(raw);
    if (id == 198) s.uncorrectable = static_cast<int64_t>(raw);
    if (id == 194 || id == 190) {
      const double c = static_cast<double>(e[5]);
      s.temp_f = celsius_to_fahrenheit(c);
      s.available = true;
    }
  }
  if (s.reallocated >= 0 || s.pending >= 0 || s.uncorrectable >= 0) s.available = true;
}

#ifdef _WIN32
SmartSnapshot try_windows_ata(const std::string& path) {
  SmartSnapshot s;
  HANDLE h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                    OPEN_EXISTING, 0, nullptr);
  }
  if (h == INVALID_HANDLE_VALUE) return s;

  std::array<uint8_t, sizeof(ATA_PASS_THROUGH_EX) + 512> buf{};
  auto* apt = reinterpret_cast<ATA_PASS_THROUGH_EX*>(buf.data());
  apt->Length = sizeof(ATA_PASS_THROUGH_EX);
  apt->AtaFlags = ATA_FLAGS_DATA_IN | ATA_FLAGS_DRDY_REQUIRED;
  apt->DataTransferLength = 512;
  apt->TimeOutValue = 5;
  apt->DataBufferOffset = sizeof(ATA_PASS_THROUGH_EX);
  apt->CurrentTaskFile[0] = 0xD0;
  apt->CurrentTaskFile[1] = 1;
  apt->CurrentTaskFile[3] = 0x4F;
  apt->CurrentTaskFile[4] = 0xC2;
  apt->CurrentTaskFile[5] = 0xA0;
  apt->CurrentTaskFile[6] = 0xB0;

  DWORD ret = 0;
  BOOL ok = DeviceIoControl(h, IOCTL_ATA_PASS_THROUGH, buf.data(), static_cast<DWORD>(buf.size()),
                            buf.data(), static_cast<DWORD>(buf.size()), &ret, nullptr);
  CloseHandle(h);
  if (!ok) return s;
  parse_ata_smart_block(buf.data() + sizeof(ATA_PASS_THROUGH_EX), s);
  if (s.available) s.source = "ata-ioctl";
  return s;
}
#else
SmartSnapshot try_linux_ata(const std::string& path) {
  SmartSnapshot s;
  int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);
  if (fd < 0) return s;
  uint8_t args[4 + 512] = {};
  args[0] = 0xB0;
  args[1] = 0xD0;
  args[2] = 1;
  if (ioctl(fd, HDIO_DRIVE_CMD, args) == 0) {
    parse_ata_smart_block(args + 4, s);
    if (s.available) s.source = "hdio";
  }
  ::close(fd);
  return s;
}

SmartSnapshot try_linux_hwmon(const std::string& path) {
  SmartSnapshot s;
  std::string name = path;
  auto slash = name.find_last_of('/');
  if (slash != std::string::npos) name = name.substr(slash + 1);
  // /sys/block/sda/device/hwmon/hwmon*/temp1_input is millidegrees C
  std::string base = "/sys/block/" + name + "/device/hwmon";
  // Best-effort: try a few hwmon nodes.
  for (int i = 0; i < 8; ++i) {
    std::string p = base + "/hwmon" + std::to_string(i) + "/temp1_input";
    std::string txt;
    if (!read_text_file(p, txt)) continue;
    try {
      double milli = std::stod(trim_copy(txt));
      s.temp_f = celsius_to_fahrenheit(milli / 1000.0);
      s.available = true;
      s.source = "hwmon";
      return s;
    } catch (...) {
    }
  }
  return s;
}
#endif

}  // namespace

DeviceSmartReader::DeviceSmartReader(std::string path, int drive_index)
    : path_(std::move(path)), drive_index_(drive_index) {}

SmartSnapshot DeviceSmartReader::read() {
  return query_smart(path_, drive_index_);
}

SmartSnapshot query_smart(const std::string& path, int drive_index) {
  SmartSnapshot s = try_smartctl(path, drive_index);
  if (s.available) return s;
#ifdef _WIN32
  s = try_windows_ata(path);
  if (s.available) return s;
#else
  if (path.rfind("/dev/", 0) == 0) {
    s = try_linux_ata(path);
    if (s.available) return s;
    s = try_linux_hwmon(path);
    if (s.available) return s;
  }
#endif
  return {};
}

}  // namespace ss
