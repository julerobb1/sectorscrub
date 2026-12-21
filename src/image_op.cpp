#include "image_op.hpp"

#include "interrupt.hpp"
#include "membudget.hpp"
#include "ringbuf.hpp"
#include "status.hpp"
#include "util.hpp"

#include <algorithm>
#include <deque>
#include <fstream>
#include <iostream>
#include <memory>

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

    std::string err;
    if (!start_pipe(err)) {
      result.error = err.empty() ? "failed to start image buffer" : err;
      fill_counts(result);
      return result;
    }

    if (!sweep()) {
      stop_pipe();
      result.interrupted = interrupted();
      result.error = result.interrupted ? "interrupted" : (pipe_error_.empty() ? "sweep failed" : pipe_error_);
      persist();
      fill_counts(result);
      return result;
    }
    if (interrupted()) {
      stop_pipe();
      persist();
      result.interrupted = true;
      result.error = "interrupted";
      fill_counts(result);
      return result;
    }
    if (!trim()) {
      stop_pipe();
      persist();
      result.interrupted = interrupted();
      result.error = result.interrupted ? "interrupted" : "trim failed";
      fill_counts(result);
      return result;
    }
    if (!opt_.no_scrape) {
      if (!scrape()) {
        stop_pipe();
        persist();
        result.interrupted = interrupted();
        result.error = result.interrupted ? "interrupted" : "scrape failed";
        fill_counts(result);
        return result;
      }
    }
    stop_pipe();
    persist();
    {
      std::string ferr;
      if (!dst_.flush(ferr) || !dst_.finalize(map_, src_.identity(), ferr)) {
        result.error = ferr.empty() ? "failed to finalize image" : ferr;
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
  struct PendingRead {
    uint64_t pos = 0;
    uint64_t len = 0;
  };

  bool start_pipe(std::string& error) {
    uint64_t budget = opt_.buffer_bytes;
    if (budget == 0) {
      BufferBudget b;
      if (!choose_buffer_budget("auto", b, error)) return false;
      budget = b.bytes;
    }
    uint64_t slot = std::max(chunk_, uint64_t{1024 * 1024});
    slot = align_up(slot, sector_);
    const uint64_t useful = align_up(src_.size_bytes(), slot) + slot * 2;
    if (budget > useful) budget = useful;
    if (budget < slot * 2) budget = slot * 2;
    pipe_ = std::make_unique<ImagePipe>(src_, dst_, slot, budget);
    return pipe_->start(error);
  }

  void stop_pipe() {
    if (!pipe_) return;
    std::string err;
    pipe_->drain(err);
    pipe_->stop();
    pipe_.reset();
  }

  bool drain_pipe() {
    if (!pipe_) return true;
    std::string err;
    if (!pipe_->drain(err)) {
      pipe_error_ = err;
      return false;
    }
    while (!pending_.empty()) {
      PipeDone d;
      if (!pipe_->wait_one(d, err)) {
        pipe_error_ = err;
        return false;
      }
      PendingRead p = pending_.front();
      pending_.pop_front();
      if (d.read_ok && d.write_ok) {
        map_.set_range(p.pos, p.len, MapStatus::Finished);
      }
    }
    return true;
  }

  bool persist() {
    drain_pipe();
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

  uint64_t untried_run(uint64_t pos) const {
    uint64_t run = 0;
    while (pos + run < map_.device_size() && map_.status_at(pos + run) == MapStatus::Untried &&
           run < chunk_) {
      run += sector_;
    }
    return run;
  }

  bool submit_read(uint64_t pos, uint64_t len) {
    if (!pipe_) return false;
    std::string err;
    if (!pipe_->submit(pos, static_cast<size_t>(len), opt_.slow_ms, err)) {
      pipe_error_ = err;
      return false;
    }
    pending_.push_back(PendingRead{pos, len});
    return true;
  }

  bool take_done(PipeDone& done, PendingRead& pending) {
    if (!pipe_ || pending_.empty()) return false;
    std::string err;
    if (!pipe_->wait_one(done, err)) {
      pipe_error_ = err;
      return false;
    }
    pending = pending_.front();
    pending_.pop_front();
    bytes_read_ += done.read_ok ? pending.len : 0;
    return true;
  }

  bool sweep() {
    uint64_t skip = skip0_;
    uint64_t pos = map_.current_pos();
    if (pos > map_.device_size()) pos = 0;
    map_.set_current(pos, MapStatus::Untried);

    auto skip_ahead = [&](uint64_t from) {
      mark_untried_as(from, skip, MapStatus::NonTrimmed);
      pos = std::min(map_.device_size(), from + skip);
      skip = std::min(max_skip_, skip * 2);
      map_.set_current(pos, MapStatus::Untried);
    };

    while (pos < map_.device_size() || !pending_.empty()) {
      if (interrupted()) {
        drain_pipe();
        return false;
      }
      if (pending_.empty()) {
        if (map_.status_at(pos) != MapStatus::Untried) {
          Extent e;
          if (!map_.find_first(MapStatus::Untried, pos, e)) break;
          pos = e.pos;
          continue;
        }
        uint64_t run = untried_run(pos);
        if (run == 0) {
          pos += sector_;
          continue;
        }
        if (!submit_read(pos, run)) {
          drain_pipe();
          return false;
        }
        pos += run;
        const uint32_t window = pipe_ ? std::max(2u, pipe_->slot_count() / 2) : 2u;
        while (pending_.size() < window && pos < map_.device_size() &&
               map_.status_at(pos) == MapStatus::Untried) {
          uint64_t more = untried_run(pos);
          if (more == 0) break;
          if (!submit_read(pos, more)) {
            drain_pipe();
            return false;
          }
          pos += more;
        }
      }

      PipeDone done;
      PendingRead cur;
      if (!take_done(done, cur)) {
        drain_pipe();
        return false;
      }
      if (done.read_ok && done.write_ok && !done.slow) {
        map_.set_range(cur.pos, cur.len, MapStatus::Finished);
        skip = skip0_;
      } else if (done.read_ok && done.write_ok && done.slow) {
        map_.set_range(cur.pos, cur.len, MapStatus::Finished);
        if (!drain_pipe()) return false;
        skip_ahead(cur.pos + cur.len);
        status_.note("slow read at LBA " + std::to_string((cur.pos + cur.len) / sector_) +
                     ", skipping ahead");
      } else if (!done.read_ok) {
        map_.set_range(cur.pos, cur.len, MapStatus::NonTrimmed);
        if (!drain_pipe()) return false;
        skip_ahead(cur.pos + cur.len);
      } else {
        pipe_error_ = "destination write failed";
        drain_pipe();
        return false;
      }
      print_progress("sweep", cur.pos + cur.len, false);
      maybe_persist();
    }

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
    return drain_pipe();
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
  std::unique_ptr<ImagePipe> pipe_;
  std::deque<PendingRead> pending_;
  std::string pipe_error_;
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
  ImageOptions local = opt;
  if (local.buffer_bytes == 0) {
    BufferBudget b;
    std::string err;
    if (choose_buffer_budget("auto", b, err)) {
      local.buffer_bytes = b.bytes;
      local.buffer_mib = b.mib;
    }
  }
  ImageEngine engine(src, dst, map, map_path, local, smart);
  return engine.run();
}

ImageResult run_image(BlockDevice& src, BlockDevice& dst, MapFile& map, const std::string& map_path,
                      const ImageOptions& opt, SmartReader* smart) {
  RawDeviceSink sink(dst);
  return run_image_sink(src, sink, map, map_path, opt, smart);
}

}  // namespace ss
