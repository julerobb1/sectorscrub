#include "space.hpp"

#include "util.hpp"

#include <filesystem>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/statvfs.h>
#endif

namespace ss {
namespace fs = std::filesystem;

namespace {
std::unordered_map<std::string, uint64_t> g_free_override;
}

void set_free_bytes_override(const std::string& path, uint64_t bytes) {
  g_free_override[absolute_path(path)] = bytes;
}

void clear_free_bytes_overrides() { g_free_override.clear(); }

uint64_t query_free_bytes(const std::string& path) {
  std::string key = absolute_path(path);
  auto it = g_free_override.find(key);
  if (it != g_free_override.end()) return it->second;
  for (const auto& kv : g_free_override) {
    if (key.rfind(kv.first, 0) == 0) return kv.second;
  }
#ifdef _WIN32
  ULARGE_INTEGER avail{};
  std::string probe = path;
  if (!file_exists(probe)) {
    fs::path p(probe);
    if (p.has_parent_path()) probe = p.parent_path().string();
  }
  if (GetDiskFreeSpaceExA(probe.c_str(), &avail, nullptr, nullptr)) {
    return static_cast<uint64_t>(avail.QuadPart);
  }
  return 0;
#else
  std::string probe = path;
  std::error_code ec;
  if (!fs::exists(probe, ec)) {
    fs::path p(probe);
    if (p.has_parent_path()) probe = p.parent_path().string();
  }
  struct statvfs st {};
  if (statvfs(probe.c_str(), &st) != 0) return 0;
  return static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize);
#endif
}

bool plan_destinations(const std::vector<std::string>& dsts, uint64_t reserve_bytes,
                       uint64_t needed_bytes, std::vector<DestVolume>& out, std::string& error) {
  out.clear();
  uint64_t total_usable = 0;
  for (const auto& d : dsts) {
    DestVolume v;
    v.path = d;
    v.free_bytes = query_free_bytes(d);
    v.usable_bytes = v.free_bytes > reserve_bytes ? v.free_bytes - reserve_bytes : 0;
    total_usable += v.usable_bytes;
    out.push_back(v);
  }
  if (out.empty()) {
    error = "no destination paths";
    return false;
  }
  if (needed_bytes > 0 && total_usable < needed_bytes) {
    error = "insufficient destination space: usable " + format_size_dual(total_usable) +
            " after reserve, need " + format_size_dual(needed_bytes);
    return false;
  }
  return true;
}

}  // namespace ss
