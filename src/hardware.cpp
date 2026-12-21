#include "hardware.hpp"

#include "util.hpp"

#include <algorithm>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/sysinfo.h>
#include <unistd.h>
#endif

namespace ss {
namespace {

HardwareSnapshot g_override;
bool g_have_override = false;

std::string infer_media(const DeviceIdentity& id) {
  std::string bus = to_lower_ascii(id.bus);
  std::string model = to_lower_ascii(id.model);
  if (bus.find("nvme") != std::string::npos) return "SSD";
  if (model.find("ssd") != std::string::npos || model.find("nvme") != std::string::npos) return "SSD";
#ifndef _WIN32
  if (!id.is_file && id.path.rfind("/dev/", 0) == 0) {
    std::string name = id.path.substr(5);
    std::string rot;
    if (read_text_file("/sys/block/" + name + "/queue/rotational", rot)) {
      return trim_copy(rot) == "0" ? "SSD" : "HDD";
    }
  }
#endif
  if (id.is_file) return "file";
  if (bus.find("usb") != std::string::npos) return "HDD";
  return "HDD";
}

}  // namespace

void set_hardware_override(const HardwareSnapshot& snap) {
  g_override = snap;
  g_override.overridden = true;
  g_have_override = true;
}

void clear_hardware_override() {
  g_have_override = false;
  g_override = HardwareSnapshot{};
}

HostResources query_host_resources() {
  HostResources h;
#ifdef _WIN32
  SYSTEM_INFO si{};
  GetSystemInfo(&si);
  h.logical_cores = si.dwNumberOfProcessors ? static_cast<int>(si.dwNumberOfProcessors) : 1;
  MEMORYSTATUSEX ms{};
  ms.dwLength = sizeof(ms);
  if (GlobalMemoryStatusEx(&ms)) {
    h.ram_bytes = static_cast<uint64_t>(ms.ullTotalPhys);
    h.avail_ram_bytes = static_cast<uint64_t>(ms.ullAvailPhys);
  }
#else
  long cores = sysconf(_SC_NPROCESSORS_ONLN);
  h.logical_cores = cores > 0 ? static_cast<int>(cores) : 1;
  struct sysinfo info {};
  if (sysinfo(&info) == 0) {
    const uint64_t unit = info.mem_unit ? static_cast<uint64_t>(info.mem_unit) : 1;
    h.ram_bytes = static_cast<uint64_t>(info.totalram) * unit;
    h.avail_ram_bytes = static_cast<uint64_t>(info.freeram) * unit;
  }
#endif
  return h;
}

HardwareSnapshot detect_hardware(const DeviceIdentity& id, SmartReader* smart) {
  if (g_have_override) {
    HardwareSnapshot s = g_override;
    if (s.host.logical_cores <= 0) s.host = query_host_resources();
    return s;
  }
  HardwareSnapshot s;
  s.bus = id.bus.empty() ? "Unknown" : id.bus;
  s.media = infer_media(id);
  s.host = query_host_resources();
  if (smart) {
    SmartSnapshot snap = smart->read();
    if (snap.available) {
      s.temp_available = true;
      s.temp_f = snap.temp_f;
    }
  }
  return s;
}

BalancedParams balance_params(const HardwareSnapshot& hw, bool profile_auto) {
  BalancedParams p;
  if (!profile_auto) return p;

  const std::string bus = to_lower_ascii(hw.bus);
  const std::string media = to_lower_ascii(hw.media);
  const bool usb = bus.find("usb") != std::string::npos;
  const bool ssd = media.find("ssd") != std::string::npos || bus.find("nvme") != std::string::npos;
  p.refuse_ssd_scrub = ssd;

  if (usb) {
    p.chunk_kb = 256;
    p.slow_ms = 1500;
    p.pace_ms = 8;
    p.skip_kb = 2048;
  } else if (ssd) {
    p.chunk_kb = 1024;
    p.slow_ms = 800;
    p.pace_ms = 0;
  } else {
    p.chunk_kb = 1024;
    if (hw.host.ram_bytes >= 8ULL * 1024 * 1024 * 1024) p.chunk_kb = 2048;
    p.slow_ms = 2500;
    p.pace_ms = 0;
  }

  if (hw.temp_available && hw.temp_f >= 110.0) {
    p.pace_ms = std::max(p.pace_ms, 10u);
    p.slow_ms = std::min(p.slow_ms, 1500u);
  }

  if (hw.host.ram_bytes > 0 && hw.host.ram_bytes < 2ULL * 1024 * 1024 * 1024) {
    p.chunk_kb = std::min(p.chunk_kb, 256u);
  } else if (hw.host.ram_bytes > 0 && hw.host.ram_bytes < 4ULL * 1024 * 1024 * 1024) {
    p.chunk_kb = std::min(p.chunk_kb, 512u);
  }

  int threads = hw.host.logical_cores / 3;
  if (threads < 1) threads = 1;
  if (threads > 2) threads = 2;
  p.compress_threads = threads;
  return p;
}

std::string format_hardware_profile(const HardwareSnapshot& hw, const BalancedParams& p) {
  std::ostringstream os;
  os << "hardware profile\n";
  os << "  bus:              " << hw.bus << "\n";
  os << "  media:            " << hw.media;
  if (hw.rpm > 0) os << "  " << hw.rpm << " RPM";
  os << "\n";
  os << "  cpu cores:        " << hw.host.logical_cores << "\n";
  os << "  ram:              " << format_size_dual(hw.host.ram_bytes) << "\n";
  if (hw.temp_available) {
    os.setf(std::ios::fixed);
    os.precision(1);
    os << "  smart temp:       " << hw.temp_f << " F\n";
  } else {
    os << "  smart temp:       n/a\n";
  }
  os << "balanced parameters\n";
  os << "  chunk-kb:         " << p.chunk_kb << "\n";
  os << "  skip-kb:          " << p.skip_kb << "\n";
  os << "  slow-ms:          " << p.slow_ms << "\n";
  os << "  pace-ms:          " << p.pace_ms << "\n";
  os << "  compress threads: " << p.compress_threads << "\n";
  return os.str();
}

}  // namespace ss
