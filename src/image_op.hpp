#pragma once

#include "container.hpp"
#include "device.hpp"
#include "mapfile.hpp"
#include "smart.hpp"

#include <cstdint>
#include <string>

namespace ss {

struct ImageOptions {
  uint32_t chunk_kb = 1024;
  uint32_t skip_kb = 4096;
  uint32_t max_skip_kb = 65536;
  uint32_t slow_ms = 2500;
  uint32_t max_retries = 3;
  uint32_t retry_delay_ms = 250;
  uint32_t map_interval_sec = 15;
  uint32_t smart_interval_sec = 60;
  bool no_scrape = false;
  bool quiet = false;
  std::string log_path;
  uint64_t buffer_bytes = 0;
  uint32_t buffer_mib = 0;
};

struct ImageResult {
  bool ok = false;
  bool interrupted = false;
  std::string error;
  uint64_t rescued_bytes = 0;
  uint64_t bad_sectors = 0;
  uint64_t untried_sectors = 0;
};

ImageResult run_image(BlockDevice& src, BlockDevice& dst, MapFile& map, const std::string& map_path,
                      const ImageOptions& opt, SmartReader* smart);
ImageResult run_image_sink(BlockDevice& src, ImageSink& dst, MapFile& map, const std::string& map_path,
                           const ImageOptions& opt, SmartReader* smart);

}  // namespace ss
