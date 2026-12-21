#pragma once

#include <cstdint>
#include <string>

namespace ss {

struct MemoryStatus {
  uint64_t total_bytes = 0;
  uint64_t avail_bytes = 0;
};

struct BufferBudget {
  uint64_t bytes = 128ULL * 1024ULL * 1024ULL;
  uint32_t mib = 128;
  bool automatic = true;
};

MemoryStatus query_memory_status();
void set_memory_status_override(const MemoryStatus& status);
void clear_memory_status_override();

// "auto" or a positive MiB count. Auto uses ~25% of available RAM, leaves
// headroom for the OS, and clamps to [128, 12288] MiB.
bool choose_buffer_budget(const std::string& spec, BufferBudget& out, std::string& error);

uint64_t process_rss_bytes();

}  // namespace ss
