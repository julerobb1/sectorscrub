#include "list_op.hpp"

#include "device.hpp"
#include "smart.hpp"
#include "util.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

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
      auto snap = std::make_shared<SmartSnapshot>();
      auto done = std::make_shared<std::atomic<bool>>(false);
      std::string path = d.path;
      int index = d.index;
      std::thread worker([snap, done, path, index] {
        *snap = query_smart(path, index);
        done->store(true);
      });
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
      while (!done->load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      if (done->load()) {
        worker.join();
        if (snap->available) {
          std::cout << "temp:       " << snap->temp_f << " F\n";
          std::cout << "SMART:      05=" << snap->reallocated << " C5=" << snap->pending
                    << " C6=" << snap->uncorrectable << "\n";
        }
      } else {
        worker.detach();
      }
    }
    std::cout << "\n";
  }
  return 0;
}

}  // namespace ss
