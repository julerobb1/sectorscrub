#include "list_op.hpp"

#include "device.hpp"
#include "smart.hpp"
#include "util.hpp"

#include <iostream>

namespace ss {

int run_list(bool verbose) {
  std::string error;
  auto devices = list_devices(error);
  if (devices.empty()) {
    std::cerr << (error.empty() ? "no devices found" : error) << "\n";
    return 1;
  }
  for (const auto& d : devices) {
    std::cout << "device:     " << d.path << "\n";
    if (d.index >= 0) std::cout << "index:      " << d.index << "\n";
    std::cout << "model:      " << d.model << "\n";
    std::cout << "serial:     " << d.serial << "\n";
    std::cout << "size:       " << format_size_dual(d.size_bytes) << "\n";
    std::cout << "sector:     logical " << d.logical_sector << "  physical " << d.physical_sector
              << "\n";
    std::cout << "bus:        " << d.bus << "\n";
    std::cout << "boot/os:    " << (d.is_boot ? "yes" : "no") << "\n";
    std::cout << "mounts:     " << (d.mounts.empty() ? "-" : join_comma(d.mounts)) << "\n";
    if (verbose) {
      SmartSnapshot s = query_smart(d.path, d.index);
      if (s.available) {
        std::cout << "temp:       " << s.temp_f << " F\n";
        std::cout << "SMART:      05=" << s.reallocated << " C5=" << s.pending
                  << " C6=" << s.uncorrectable << "\n";
      }
    }
    std::cout << "\n";
  }
  return 0;
}

}  // namespace ss
