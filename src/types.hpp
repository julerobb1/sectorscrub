#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ss {

enum class MapStatus : char {
  Untried = '?',
  NonTrimmed = '*',
  NonScraped = '/',
  Bad = '-',
  Finished = '+',
};

inline const char* map_status_name(MapStatus s) {
  switch (s) {
    case MapStatus::Untried: return "untried";
    case MapStatus::NonTrimmed: return "non-trimmed";
    case MapStatus::NonScraped: return "non-scraped";
    case MapStatus::Bad: return "bad";
    case MapStatus::Finished: return "finished";
  }
  return "unknown";
}

inline bool parse_map_status(char c, MapStatus& out) {
  switch (c) {
    case '?': out = MapStatus::Untried; return true;
    case '*': out = MapStatus::NonTrimmed; return true;
    case '/': out = MapStatus::NonScraped; return true;
    case '-': out = MapStatus::Bad; return true;
    case '+': out = MapStatus::Finished; return true;
    default: return false;
  }
}

struct Extent {
  uint64_t pos = 0;
  uint64_t size = 0;
  MapStatus status = MapStatus::Untried;
};

struct DeviceIdentity {
  std::string path;
  std::string model;
  std::string serial;
  std::string bus;
  uint64_t size_bytes = 0;
  uint32_t logical_sector = 512;
  uint32_t physical_sector = 512;
  bool is_boot = false;
  bool is_file = false;
  int index = -1;
  std::vector<std::string> mounts;
};

struct SmartSnapshot {
  bool available = false;
  double temp_f = 0.0;
  int64_t reallocated = -1;   // 05
  int64_t pending = -1;       // C5
  int64_t uncorrectable = -1; // C6
  std::string source;
};

enum class PatternKind {
  Zero,
  Ones,
  Alt,
  Prng,
};

enum class VerifyMode {
  Immediate,
  FullPass,
};

enum class OpenMode {
  ReadOnly,
  ReadWrite,
};

}  // namespace ss
