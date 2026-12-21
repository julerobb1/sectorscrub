#include "image_op.hpp"

#include "interrupt.hpp"
#include "status.hpp"
#include "util.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>

namespace ss {
namespace {

uint64_t chunk_bytes(const ImageOptions& opt, uint32_t sector) {
  uint64_t n = static_cast<uint64_t>(opt.chunk_kb) * 1024ULL;
  if (n < sector) n = sector;
  return align_down(n, sector);
}

uint64_t kb_bytes(uint32_t kb, uint32_t sector) {
  uint64_t n = static_cast<uint64_t>(kb) * 1024ULL;
  if (n < sector) n = sector;
  return align_up(n, sector);
}

bool save_map(const MapFile& map, const std::string& path, std::string& error) {
  if (path.empty()) return true;
  return map.save_atomic(path, error);
}

void append_log(const std::string& path, const std::string& line) {
  if (path.empty()) return;
  std::ofstream out(path, std::ios::app);
  if (out) out << line << '\n';
}

class ImageEngine {
 public:
  ImageEngine(BlockDevice& src, ImageSink& dst, MapFile& map, const std::string& map_path,
              const ImageOptions& opt, SmartReader* smart)
      : src_(src),
        dst_(dst),
        map_(map),
        map_path_(map_path),
        opt_(opt),
        smart_(smart),
        status_(!opt.quiet),
        sector_(src.logical_sector()),
        chunk_(chunk_bytes(opt, src.logical_sector())),
        skip0_(kb_bytes(opt.skip_kb, src.logical_sector())),
        max_skip_(kb_bytes(opt.max_skip_kb ? opt.max_skip_kb : opt.skip_kb, src.logical_sector())),
        buf_(static_cast<size_t>(std::max({chunk_, max_skip_, uint64_t{1024 * 1024}})), kIoAlign) {
    if (max_skip_ < skip0_) max_skip_ = skip0_;
  }

  ImageResult run() {
    ImageResult result;
    t0_ = monotonic_seconds();
    last_save_ = t0_;
    last_smart_ = 0;
    refresh_smart(true);

    if (!sweep()) {
      result.interrupted = interrupted();
      result.error = result.interrupted ? "interrupted" : "sweep failed";
      persist();
      fill_counts(result);
      return result;
    }
    if (interrupted()) {
      persist();
      result.interrupted = true;
      result.error = "interrupted";
      fill_counts(result);
      return result;
    }
    if (!trim()) {
      persist();
      result.interrupted = interrupted();
      result.error = result.interrupted ? "interrupted" : "trim failed";
      fill_counts(result);
      return result;
    }
    if (!opt_.no_scrape) {
      if (!scrape()) {
        persist();
        result.interrupted = interrupted();
        result.error = result.interrupted ? "interrupted" : "scrape failed";
        fill_counts(result);
        return result;
      }
    }
    persist();
    {
      std::string err;
      if (!dst_.flush(err) || !dst_.finalize(map_, src_.identity(), err)) {
        result.error = err.empty() ? "failed to finalize image" : err;
        fill_counts(result);
        return result;
      }
    }
    fill_counts(result);
    result.ok = !interrupted();
    result.interrupted = interrupted();
    if (result.interrupted) result.error = "interrupted";
    print_progress("done", map_.device_size(), true);
    status_.finish(summary_line(result));
    return result;
  }

 private:
  bool persist() {
    std::string err;
    last_save_ = monotonic_seconds();
    dst_.flush(err);
    return save_map(map_, map_path_, err);
  }

  void maybe_persist() {
    if (interrupted() || (monotonic_seconds() - last_save_) >= opt_.map_interval_sec) persist();
  }

  void refresh_smart(bool force) {
    if (!smart_) return;
    const double now = monotonic_seconds();
    if (!force && (now - last_smart_) < opt_.smart_interval_sec) return;
    last_smart_ = now;
    smart_now_ = smart_->read();
  }

  void fill_counts(ImageResult& r) const {
    r.rescued_bytes = map_.bytes_in(MapStatus::Finished);
    r.bad_sectors = map_.sector_count(MapStatus::Bad);
    r.untried_sectors = map_.sector_count(MapStatus::Untried);
  }

  std::string summary_line(const ImageResult& r) const {
    return "image complete: rescued " + format_size_dual(r.rescued_bytes) + "  bad sectors " +
           std::to_string(r.bad_sectors) + "  untried " + std::to_string(r.untried_sectors);
  }

  void print_progress(const std::string& phase, uint64_t pos, bool force) {
    refresh_smart(false);
    ProgressView v;
    v.phase = phase;
    const uint64_t total = map_.device_size() ? map_.device_size() : 1;
    const uint64_t done = map_.bytes_in(MapStatus::Finished) + map_.bytes_in(MapStatus::Bad);
    v.fraction = static_cast<double>(done) / static_cast<double>(total);
    const double elapsed = monotonic_seconds() - t0_;
    v.elapsed_s = elapsed;
    const uint64_t rescued = map_.bytes_in(MapStatus::Finished);
    v.rate_bps = elapsed > 0 ? static_cast<double>(rescued) / elapsed : 0;
    const uint64_t remain = total > done ? total - done : 0;
    v.eta_s = (v.rate_bps > 1.0) ? static_cast<double>(remain) / v.rate_bps : -1;
    v.rescued_bytes = rescued;
    v.bad_sectors = map_.sector_count(MapStatus::Bad);
    v.untried_sectors = map_.sector_count(MapStatus::Untried);
    v.current_lba = pos / sector_;
    v.smart = smart_now_;
    status_.update(v, force);
  }

  bool read_src(uint64_t pos, size_t len, bool* slow) {
    double ms = 0;
    bool ok = src_.read(pos, buf_.data(), len, &ms);
    if (slow) *slow = ms > static_cast<double>(opt_.slow_ms);
    bytes_read_ += ok ? len : 0;
    return ok;
  }

  bool write_dst(uint64_t pos, size_t len) {
    std::string err;
    return dst_.write(pos, buf_.data(), len, err);
  }

  bool copy_range(uint64_t pos, uint64_t len, bool* slow) {
    if (len == 0) return true;
    if (len > buf_.size()) {
      bool any_slow = false;
      uint64_t done = 0;
      while (done < len) {
        uint64_t n = std::min<uint64_t>(buf_.size(), len - done);
        n = align_down(n, sector_);
        if (n == 0) n = sector_;
        bool piece_slow = false;
        if (!copy_range(pos + done, n, &piece_slow)) return false;
        any_slow = any_slow || piece_slow;
        done += n;
      }
      if (slow) *slow = any_slow;
      return true;
    }
    if (!read_src(pos, static_cast<size_t>(len), slow)) return false;
    return write_dst(pos, static_cast<size_t>(len));
  }

  void mark_untried_as(uint64_t pos, uint64_t size, MapStatus st) {
    if (size == 0 || pos >= map_.device_size()) return;
    if (pos + size > map_.device_size()) size = map_.device_size() - pos;
    const uint64_t end = pos + size;
    auto extents = map_.extents();
    for (const auto& e : extents) {
      if (e.status != MapStatus::Untried) continue;
      const uint64_t a = std::max(e.pos, pos);
      const uint64_t b = std::min(e.pos + e.size, end);
      if (b > a) map_.set_range(a, b - a, st);
    }
  }

  bool sweep() {
    uint64_t skip = skip0_;
    uint64_t pos = map_.current_pos();
    if (pos > map_.device_size()) pos = 0;
    map_.set_current(pos, MapStatus::Untried);

    while (pos < map_.device_size()) {
      if (interrupted()) return false;
      if (map_.status_at(pos) != MapStatus::Untried) {
        Extent e;
        if (!map_.find_first(MapStatus::Untried, pos, e)) break;
        pos = e.pos;
        continue;
      }
      uint64_t run = 0;
      while (pos + run < map_.device_size() && map_.status_at(pos + run) == MapStatus::Untried &&
             run < chunk_) {
        run += sector_;
      }
      if (run == 0) {
        pos += sector_;
        continue;
      }
      bool slow = false;
      const bool ok = copy_range(pos, run, &slow);
      if (ok && !slow) {
        map_.set_range(pos, run, MapStatus::Finished);
        skip = skip0_;
        pos += run;
      } else if (ok && slow) {
        map_.set_range(pos, run, MapStatus::Finished);
        const uint64_t skip_from = pos + run;
        mark_untried_as(skip_from, skip, MapStatus::NonTrimmed);
        pos = std::min(map_.device_size(), skip_from + skip);
        skip = std::min(max_skip_, skip * 2);
        status_.note("slow read at LBA " + std::to_string(pos / sector_) + ", skipping ahead");
      } else {
        map_.set_range(pos, run, MapStatus::NonTrimmed);
        const uint64_t skip_from = pos + run;
        mark_untried_as(skip_from, skip, MapStatus::NonTrimmed);
        pos = std::min(map_.device_size(), skip_from + skip);
        skip = std::min(max_skip_, skip * 2);
      }
      map_.set_current(pos, MapStatus::Untried);
      print_progress("sweep", pos, false);
      maybe_persist();
    }

    // Remaining untried holes get a second sequential pass without skipping.
    Extent hole;
    while (map_.find_first(MapStatus::Untried, 0, hole)) {
      if (interrupted()) return false;
      uint64_t p = hole.pos;
      const uint64_t end = hole.pos + hole.size;
      while (p < end) {
        if (interrupted()) return false;
        uint64_t n = std::min(chunk_, end - p);
        n = align_down(n, sector_);
        if (n == 0) n = sector_;
        bool slow = false;
        if (copy_range(p, n, &slow)) {
          map_.set_range(p, n, MapStatus::Finished);
        } else {
          map_.set_range(p, n, MapStatus::NonTrimmed);
        }
        p += n;
        print_progress("sweep", p, false);
        maybe_persist();
      }
    }
    return true;
  }

  bool trim_extent(const Extent& ext) {
    uint64_t lo = ext.pos;
    uint64_t hi = ext.pos + ext.size;

    while (lo < hi) {
      if (interrupted()) return false;
      bool slow = false;
      if (!copy_range(lo, sector_, &slow)) break;
      map_.set_range(lo, sector_, MapStatus::Finished);
      lo += sector_;
      print_progress("trim", lo, false);
      maybe_persist();
    }
    while (hi > lo) {
      if (interrupted()) return false;
      bool slow = false;
      if (!copy_range(hi - sector_, sector_, &slow)) break;
      map_.set_range(hi - sector_, sector_, MapStatus::Finished);
      hi -= sector_;
      print_progress("trim", hi, false);
      maybe_persist();
    }
    if (lo < hi) {
      if (!binary_trim(lo, hi)) return false;
    }
    return true;
  }

  bool binary_trim(uint64_t lo, uint64_t hi) {
    if (interrupted()) return false;
    if (lo >= hi) return true;
    const uint64_t len = hi - lo;
    if (len <= sector_) {
      bool slow = false;
      if (copy_range(lo, sector_, &slow)) {
        map_.set_range(lo, sector_, MapStatus::Finished);
      } else {
        map_.set_range(lo, sector_, MapStatus::NonScraped);
      }
      return true;
    }
    bool slow = false;
    if (copy_range(lo, len, &slow) && !slow) {
      map_.set_range(lo, len, MapStatus::Finished);
      return true;
    }
    uint64_t mid = lo + align_down(len / 2, sector_);
    if (mid <= lo) mid = lo + sector_;
    if (mid >= hi) {
      map_.set_range(lo, len, MapStatus::NonScraped);
      return true;
    }
    if (!binary_trim(lo, mid)) return false;
    if (!binary_trim(mid, hi)) return false;
    print_progress("trim", mid, false);
    maybe_persist();
    return true;
  }

  bool trim() {
    auto regions = map_.extents_with(MapStatus::NonTrimmed);
    for (const auto& e : regions) {
      if (interrupted()) return false;
      if (!trim_extent(e)) return false;
    }
    return true;
  }

  bool scrape_sector(uint64_t pos) {
    for (uint32_t attempt = 0; attempt <= opt_.max_retries; ++attempt) {
      if (interrupted()) return false;
      if (attempt > 0) sleep_ms(opt_.retry_delay_ms);
      bool slow = false;
      if (copy_range(pos, sector_, &slow)) {
        map_.set_range(pos, sector_, MapStatus::Finished);
        return true;
      }
    }
    map_.set_range(pos, sector_, MapStatus::Bad);
    append_log(opt_.log_path, "bad LBA " + std::to_string(pos / sector_) + " offset " +
                                 format_hex(pos));
    return true;
  }

  bool scrape() {
    auto regions = map_.extents_with(MapStatus::NonScraped);
    auto bad = map_.extents_with(MapStatus::Bad);
    regions.insert(regions.end(), bad.begin(), bad.end());
    std::sort(regions.begin(), regions.end(),
              [](const Extent& a, const Extent& b) { return a.pos < b.pos; });
    for (const auto& e : regions) {
      for (uint64_t p = e.pos; p < e.pos + e.size; p += sector_) {
        if (interrupted()) return false;
        if (!scrape_sector(p)) return false;
        print_progress("scrape", p, false);
        maybe_persist();
      }
    }
    return true;
  }

  BlockDevice& src_;
  ImageSink& dst_;
  MapFile& map_;
  std::string map_path_;
  ImageOptions opt_;
  SmartReader* smart_ = nullptr;
  StatusPrinter status_;
  uint32_t sector_ = 512;
  uint64_t chunk_ = 1024 * 1024;
  uint64_t skip0_ = 4096 * 1024;
  uint64_t max_skip_ = 65536 * 1024;
  AlignedBuffer buf_;
  double t0_ = 0;
  double last_save_ = 0;
  double last_smart_ = 0;
  uint64_t bytes_read_ = 0;
  SmartSnapshot smart_now_;
};

}  // namespace

ImageResult run_image_sink(BlockDevice& src, ImageSink& dst, MapFile& map, const std::string& map_path,
                           const ImageOptions& opt, SmartReader* smart) {
  ImageResult r;
  if (src.size_bytes() == 0) {
    r.error = "source size is zero";
    return r;
  }
  if (dst.size_bytes() < src.size_bytes()) {
    r.error = "destination is smaller than source";
    return r;
  }
  if (map.device_size() == 0) {
    map.reset(src.size_bytes(), src.logical_sector());
  } else if (map.device_size() != src.size_bytes()) {
    r.error = "mapfile size does not match source";
    return r;
  }
  ImageEngine engine(src, dst, map, map_path, opt, smart);
  return engine.run();
}

ImageResult run_image(BlockDevice& src, BlockDevice& dst, MapFile& map, const std::string& map_path,
                      const ImageOptions& opt, SmartReader* smart) {
  RawDeviceSink sink(dst);
  return run_image_sink(src, sink, map, map_path, opt, smart);
}

}  // namespace ss
