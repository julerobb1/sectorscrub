#include "membudget.hpp"

#include "util.hpp"

#include <algorithm>
#include <fstream>
#include <string>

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

constexpr uint64_t kMiB = 1024ULL * 1024ULL;
constexpr uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
constexpr uint32_t kMinAutoMiB = 128;
constexpr uint32_t kMaxMiB = 12288;

MemoryStatus g_override;
bool g_have_override = false;

}  // namespace

void set_memory_status_override(const MemoryStatus& status) {
  g_override = status;
  g_have_override = true;
}

void clear_memory_status_override() {
  g_have_override = false;
  g_override = MemoryStatus{};
}

MemoryStatus query_memory_status() {
  if (g_have_override) return g_override;
  MemoryStatus s;
#ifdef _WIN32
  MEMORYSTATUSEX ms{};
  ms.dwLength = sizeof(ms);
  if (GlobalMemoryStatusEx(&ms)) {
    s.total_bytes = static_cast<uint64_t>(ms.ullTotalPhys);
    s.avail_bytes = static_cast<uint64_t>(ms.ullAvailPhys);
  }
#else
  struct sysinfo info {};
  if (sysinfo(&info) == 0) {
    const uint64_t unit = info.mem_unit ? static_cast<uint64_t>(info.mem_unit) : 1;
    s.total_bytes = static_cast<uint64_t>(info.totalram) * unit;
    s.avail_bytes = static_cast<uint64_t>(info.freeram) * unit;
  }
  std::ifstream in("/proc/meminfo");
  std::string key;
  uint64_t kb = 0;
  std::string unit;
  while (in >> key >> kb >> unit) {
    if (key == "MemAvailable:") {
      s.avail_bytes = kb * 1024ULL;
      break;
    }
  }
#endif
  if (s.avail_bytes == 0) s.avail_bytes = s.total_bytes;
  return s;
}

bool choose_buffer_budget(const std::string& spec, BufferBudget& out, std::string& error) {
  out = BufferBudget{};
  const std::string v = to_lower_ascii(trim_copy(spec.empty() ? "auto" : spec));
  if (v != "auto") {
    uint64_t mib = 0;
    if (!parse_u64(v, mib) || mib == 0) {
      error = "invalid --buffer-mb value";
      return false;
    }
    if (mib > kMaxMiB) mib = kMaxMiB;
    out.automatic = false;
    out.mib = static_cast<uint32_t>(mib);
    out.bytes = mib * kMiB;
    return true;
  }

  const MemoryStatus mem = query_memory_status();
  uint64_t reserve = 4ULL * kGiB;
  if (mem.total_bytes > 0) {
    const uint64_t small = mem.total_bytes * 35ULL / 100ULL;
    if (small < reserve) reserve = small;
  }
  uint64_t target = mem.avail_bytes / 4ULL;
  uint64_t room = mem.avail_bytes > reserve ? mem.avail_bytes - reserve : 0;
  uint64_t bytes = std::min(target, room);
  uint64_t mib = bytes / kMiB;
  if (mib < kMinAutoMiB) mib = kMinAutoMiB;
  if (mib > kMaxMiB) mib = kMaxMiB;
  out.automatic = true;
  out.mib = static_cast<uint32_t>(mib);
  out.bytes = mib * kMiB;
  return true;
}

uint64_t process_rss_bytes() {
#ifdef _WIN32
  return 0;
#else
  std::ifstream in("/proc/self/statm");
  uint64_t pages = 0;
  uint64_t rss = 0;
  if (!(in >> pages >> rss)) return 0;
  long psz = sysconf(_SC_PAGESIZE);
  if (psz <= 0) psz = 4096;
  return rss * static_cast<uint64_t>(psz);
#endif
}

}  // namespace ss
