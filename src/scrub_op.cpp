#include "scrub_op.hpp"

#include "interrupt.hpp"
#include "patterns.hpp"
#include "status.hpp"
#include "util.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_set>

namespace ss {
namespace {

struct ScrubMap {
  int pass_index = 0;
  uint64_t next_offset = 0;
  std::string phase = "write";
  uint64_t sectors_written = 0;
  uint64_t sectors_verified = 0;
  uint64_t write_errors = 0;
  uint64_t read_errors = 0;
  uint64_t mismatch_errors = 0;
  std::vector<uint64_t> recovered;
  std::vector<uint64_t> failed;
};

bool load_scrubmap(const std::string& path, ScrubMap& m) {
  std::string text;
  if (!read_text_file(path, text)) return false;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    line = trim_copy(line);
    if (line.empty() || line[0] == '#') continue;
    std::istringstream ls(line);
    std::string key;
    ls >> key;
    if (key == "pass_index") ls >> m.pass_index;
    else if (key == "next_offset") {
      std::string v;
      ls >> v;
      parse_u64(v, m.next_offset);
    } else if (key == "phase") ls >> m.phase;
    else if (key == "sectors_written") ls >> m.sectors_written;
    else if (key == "sectors_verified") ls >> m.sectors_verified;
    else if (key == "write_errors") ls >> m.write_errors;
    else if (key == "read_errors") ls >> m.read_errors;
    else if (key == "mismatch_errors") ls >> m.mismatch_errors;
    else if (key == "recovered_lba") {
      std::string v;
      ls >> v;
      uint64_t x = 0;
      if (parse_u64(v, x)) m.recovered.push_back(x);
    } else if (key == "failed_lba") {
      std::string v;
      ls >> v;
      uint64_t x = 0;
      if (parse_u64(v, x)) m.failed.push_back(x);
    }
  }
  return true;
}

bool save_scrubmap(const std::string& path, const ScrubMap& m) {
  if (path.empty()) return true;
  std::ostringstream os;
  os << "# sectorscrub scrubmap version 1\n";
  os << "pass_index " << m.pass_index << "\n";
  os << "next_offset " << format_hex(m.next_offset) << "\n";
  os << "phase " << m.phase << "\n";
  os << "sectors_written " << m.sectors_written << "\n";
  os << "sectors_verified " << m.sectors_verified << "\n";
  os << "write_errors " << m.write_errors << "\n";
  os << "read_errors " << m.read_errors << "\n";
  os << "mismatch_errors " << m.mismatch_errors << "\n";
  for (uint64_t lba : m.recovered) os << "recovered_lba " << lba << "\n";
  for (uint64_t lba : m.failed) os << "failed_lba " << lba << "\n";
  return write_atomic(path, os.str());
}

void log_line(const std::string& path, const std::string& line) {
  if (path.empty()) return;
  std::ofstream out(path, std::ios::app);
  if (out) out << line << '\n';
}

class ScrubEngine {
 public:
  ScrubEngine(BlockDevice& target, const ScrubOptions& opt, SmartReader* smart,
              std::vector<PatternKind> patterns, VerifyMode mode)
      : target_(target),
        opt_(opt),
        smart_(smart),
        patterns_(std::move(patterns)),
        mode_(mode),
        status_(!opt.quiet),
        sector_(target.logical_sector()),
        chunk_(align_down(std::max<uint64_t>(sector_, static_cast<uint64_t>(opt.chunk_kb) * 1024ULL),
                          sector_)),
        wbuf_(static_cast<size_t>(chunk_), kIoAlign),
        rbuf_(static_cast<size_t>(chunk_), kIoAlign) {}

  ScrubResult run() {
    ScrubResult result;
    t0_ = monotonic_seconds();
    last_save_ = t0_;
    last_smart_check_ = 0;

    GateResult gate = check_write_gates(target_.identity(), opt_.gate);
    if (!gate.ok) {
      result.error = gate.error;
      return result;
    }
    if (!gate.warning.empty()) status_.note("warning: " + gate.warning);

    std::string lock_err;
    if (!target_.lock_volumes(lock_err)) {
      result.error = lock_err.empty() ? "failed to lock target volumes" : lock_err;
      return result;
    }

    if (!opt_.scrubmap_path.empty() && file_exists(opt_.scrubmap_path)) {
      load_scrubmap(opt_.scrubmap_path, smap_);
      status_.note("resuming scrubmap at pass " + std::to_string(smap_.pass_index) + " offset " +
                   format_hex(smap_.next_offset));
    }

    refresh_smart(true);
    result.smart_before = smart_now_;
    peak_temp_ = smart_now_.available ? smart_now_.temp_f : 0.0;

    for (int pass = smap_.pass_index; pass < static_cast<int>(patterns_.size()); ++pass) {
      if (interrupted()) break;
      smap_.pass_index = pass;
      const PatternKind pat = patterns_[static_cast<size_t>(pass)];
      status_.note(std::string("scrub pass ") + std::to_string(pass + 1) + "/" +
                   std::to_string(patterns_.size()) + " pattern " + pattern_name(pat) +
                   (mode_ == VerifyMode::FullPass ? " verify=full-pass" : " verify=immediate"));

      if (mode_ == VerifyMode::Immediate) {
        smap_.phase = "write-verify";
        if (!run_immediate(pat, smap_.next_offset)) break;
      } else {
        if (smap_.phase != "verify") {
          smap_.phase = "write";
          if (!run_write_pass(pat, smap_.next_offset)) break;
          target_.flush();
          target_.drop_cache();
          smap_.phase = "verify";
          smap_.next_offset = 0;
          persist();
        }
        if (!run_verify_pass(pat, smap_.next_offset)) break;
      }
      smap_.next_offset = 0;
      smap_.phase = "write";
      persist();
    }

    persist();
    target_.flush();
    target_.unlock_volumes();

    refresh_smart(true);
    result.smart_after = smart_now_;
    result.peak_temp_f = peak_temp_;
    result.stats.sectors_written = smap_.sectors_written;
    result.stats.sectors_verified = smap_.sectors_verified;
    result.stats.write_errors = smap_.write_errors;
    result.stats.read_errors = smap_.read_errors;
    result.stats.mismatch_errors = smap_.mismatch_errors;
    result.stats.recovered_lbas = unique_sorted(smap_.recovered);
    result.stats.failed_lbas = unique_sorted(smap_.failed);
    result.interrupted = interrupted();
    result.ok = !result.interrupted;
    if (result.interrupted) result.error = "interrupted";
    print_report(result);
    return result;
  }

 private:
  static std::vector<uint64_t> unique_sorted(std::vector<uint64_t> v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
  }

  void persist() {
    last_save_ = monotonic_seconds();
    save_scrubmap(opt_.scrubmap_path, smap_);
  }

  void maybe_persist() {
    if (interrupted() || (monotonic_seconds() - last_save_) >= opt_.map_interval_sec) persist();
  }

  void refresh_smart(bool force) {
    if (!smart_) return;
    const double now = monotonic_seconds();
    if (!force && (now - last_smart_check_) < opt_.smart_interval_sec) return;
    last_smart_check_ = now;
    smart_now_ = smart_->read();
    if (smart_now_.available && smart_now_.temp_f > peak_temp_) peak_temp_ = smart_now_.temp_f;
  }

  bool thermal_guard() {
    refresh_smart(false);
    if (!smart_now_.available) return true;
    if (smart_now_.temp_f <= opt_.max_temp_f) return true;
    status_.note("temperature " + std::to_string(smart_now_.temp_f) +
                 " F exceeds max " + std::to_string(opt_.max_temp_f) + " F; cooling");
    while (!interrupted()) {
      sleep_ms(1000);
      last_smart_check_ = 0;
      refresh_smart(true);
      print_progress("cool", smap_.next_offset, true);
      if (smart_now_.available && smart_now_.temp_f <= opt_.resume_temp_f) {
        status_.note("temperature " + std::to_string(smart_now_.temp_f) + " F; resuming");
        return true;
      }
    }
    return false;
  }

  void pace(uint64_t bytes, double chunk_start) {
    const double used_ms = (monotonic_seconds() - chunk_start) * 1000.0;
    uint32_t extra = opt_.pace_ms;
    if (used_ms > 0) {
      if (latency_ema_ms_ <= 0) latency_ema_ms_ = used_ms;
      else latency_ema_ms_ = latency_ema_ms_ * 0.8 + used_ms * 0.2;
      if (used_ms > latency_ema_ms_ * 2.5 && used_ms > 50.0) extra += 15;
    }
    if (smart_now_.available && smart_now_.temp_f >= opt_.max_temp_f - 4.0) extra += 20;
    if (extra) sleep_ms(extra);
    if (opt_.max_mbps == 0) return;
    const double min_s = static_cast<double>(bytes) / (static_cast<double>(opt_.max_mbps) * 1024.0 * 1024.0);
    const double used = monotonic_seconds() - chunk_start;
    if (used < min_s) {
      sleep_ms(static_cast<uint32_t>((min_s - used) * 1000.0));
    }
  }

  void print_progress(const std::string& phase, uint64_t pos, bool force) {
    ProgressView v;
    v.phase = phase;
    const uint64_t total = target_.size_bytes() ? target_.size_bytes() : 1;
    const int npass = std::max(1, static_cast<int>(patterns_.size()));
    double pass_frac = static_cast<double>(pos) / static_cast<double>(total);
    if (mode_ == VerifyMode::FullPass) {
      pass_frac = (smap_.phase == "verify" ? 0.5 : 0.0) + 0.5 * pass_frac;
    }
    v.fraction = (static_cast<double>(smap_.pass_index) + pass_frac) / static_cast<double>(npass);
    v.elapsed_s = monotonic_seconds() - t0_;
    v.rate_bps = v.elapsed_s > 0 ? static_cast<double>(pos + smap_.pass_index * total) / v.elapsed_s : 0;
    const double remain_bytes =
        static_cast<double>((npass - smap_.pass_index) * total) - static_cast<double>(pos);
    v.eta_s = v.rate_bps > 1.0 ? remain_bytes / v.rate_bps : -1;
    v.rescued_bytes = smap_.sectors_verified * sector_;
    v.bad_sectors = smap_.failed.size();
    v.untried_sectors = (total - pos) / sector_;
    v.current_lba = pos / sector_;
    v.smart = smart_now_;
    status_.update(v, force);
  }

  bool write_bytes(uint64_t pos, const uint8_t* buf, size_t len) {
    double ms = 0;
    return target_.write(pos, buf, len, &ms);
  }

  bool read_bytes(uint64_t pos, uint8_t* buf, size_t len) {
    double ms = 0;
    return target_.read(pos, buf, len, &ms);
  }

  void mark_failed(uint64_t lba, const std::string& why) {
    smap_.failed.push_back(lba);
    log_line(opt_.log_path, "failed LBA " + std::to_string(lba) + " " + why);
  }

  void mark_recovered(uint64_t lba) {
    smap_.recovered.push_back(lba);
    log_line(opt_.log_path, "recovered LBA " + std::to_string(lba));
  }

  bool isolate_write(uint64_t pos, uint64_t len, PatternKind pat) {
    bool any_ok = false;
    for (uint64_t p = pos; p < pos + len; p += sector_) {
      if (interrupted()) return false;
      fill_pattern(pat, p, wbuf_.data(), sector_);
      bool wrote = false;
      for (uint32_t a = 0; a <= opt_.sector_retries; ++a) {
        if (a) sleep_ms(opt_.retry_delay_ms);
        if (write_bytes(p, wbuf_.data(), sector_)) {
          wrote = true;
          break;
        }
      }
      const uint64_t lba = p / sector_;
      if (!wrote) {
        ++smap_.write_errors;
        mark_failed(lba, "write");
      } else {
        any_ok = true;
        smap_.sectors_written += 1;
        if (len > sector_) mark_recovered(lba);
      }
    }
    target_.flush();
    return any_ok || true;
  }

  bool isolate_verify(uint64_t pos, uint64_t len, PatternKind pat) {
    for (uint64_t p = pos; p < pos + len; p += sector_) {
      if (interrupted()) return false;
      bool read_ok = false;
      bool match = false;
      for (uint32_t a = 0; a <= opt_.sector_retries; ++a) {
        if (a) sleep_ms(opt_.retry_delay_ms);
        if (!read_bytes(p, rbuf_.data(), sector_)) continue;
        read_ok = true;
        uint64_t mis = 0;
        if (verify_pattern(pat, p, rbuf_.data(), sector_, &mis)) {
          match = true;
          break;
        }
      }
      const uint64_t lba = p / sector_;
      if (match) {
        smap_.sectors_verified += 1;
        if (len > sector_) mark_recovered(lba);
      } else if (!read_ok) {
        ++smap_.read_errors;
        mark_failed(lba, "read");
      } else {
        ++smap_.mismatch_errors;
        mark_failed(lba, "mismatch");
      }
    }
    return true;
  }

  std::vector<uint64_t> probe_unreadable(uint64_t pos, uint64_t len) {
    std::vector<uint64_t> bad;
    if (read_bytes(pos, rbuf_.data(), static_cast<size_t>(len))) return bad;
    for (uint64_t p = pos; p < pos + len; p += sector_) {
      if (!read_bytes(p, rbuf_.data(), sector_)) bad.push_back(p / sector_);
    }
    return bad;
  }

  void note_recovered_after_verify(const std::vector<uint64_t>& previously_bad, PatternKind pat) {
    for (uint64_t lba : previously_bad) {
      const uint64_t p = lba * sector_;
      if (read_bytes(p, rbuf_.data(), sector_) &&
          verify_pattern(pat, p, rbuf_.data(), sector_, nullptr)) {
        mark_recovered(lba);
      }
    }
  }

  bool write_and_verify_chunk(uint64_t pos, uint64_t len, PatternKind pat, bool verify_now) {
    auto previously_bad = probe_unreadable(pos, len);
    fill_pattern(pat, pos, wbuf_.data(), static_cast<size_t>(len));
    if (!write_bytes(pos, wbuf_.data(), static_cast<size_t>(len))) {
      const bool wrote = isolate_write(pos, len, pat);
      if (!verify_now) return wrote;
      const bool verified = isolate_verify(pos, len, pat);
      note_recovered_after_verify(previously_bad, pat);
      return wrote && verified;
    }
    smap_.sectors_written += len / sector_;
    if (!verify_now) return true;
    target_.flush();
    if (!read_bytes(pos, rbuf_.data(), static_cast<size_t>(len))) {
      const bool verified = isolate_verify(pos, len, pat);
      note_recovered_after_verify(previously_bad, pat);
      return verified;
    }
    uint64_t mis = 0;
    if (!verify_pattern(pat, pos, rbuf_.data(), static_cast<size_t>(len), &mis)) {
      const bool verified = isolate_verify(pos, len, pat);
      note_recovered_after_verify(previously_bad, pat);
      return verified;
    }
    smap_.sectors_verified += len / sector_;
    note_recovered_after_verify(previously_bad, pat);
    return true;
  }

  bool run_immediate(PatternKind pat, uint64_t start) {
    uint64_t pos = start;
    const uint64_t total = target_.size_bytes();
    while (pos < total) {
      if (interrupted()) return false;
      if (!thermal_guard()) return false;
      const double t_chunk = monotonic_seconds();
      uint64_t len = std::min(chunk_, total - pos);
      len = align_down(len, sector_);
      if (len == 0) len = std::min<uint64_t>(sector_, total - pos);
      if (!write_and_verify_chunk(pos, len, pat, true)) return false;
      pos += len;
      smap_.next_offset = pos;
      pace(len, t_chunk);
      print_progress("scrub", pos, false);
      maybe_persist();
    }
    target_.flush();
    return true;
  }

  bool run_write_pass(PatternKind pat, uint64_t start) {
    uint64_t pos = start;
    const uint64_t total = target_.size_bytes();
    while (pos < total) {
      if (interrupted()) return false;
      if (!thermal_guard()) return false;
      const double t_chunk = monotonic_seconds();
      uint64_t len = std::min(chunk_, total - pos);
      len = align_down(len, sector_);
      if (len == 0) len = std::min<uint64_t>(sector_, total - pos);
      if (!write_and_verify_chunk(pos, len, pat, false)) return false;
      pos += len;
      smap_.next_offset = pos;
      pace(len, t_chunk);
      print_progress("write", pos, false);
      maybe_persist();
    }
    return true;
  }

  bool run_verify_pass(PatternKind pat, uint64_t start) {
    uint64_t pos = start;
    const uint64_t total = target_.size_bytes();
    target_.drop_cache();
    while (pos < total) {
      if (interrupted()) return false;
      if (!thermal_guard()) return false;
      const double t_chunk = monotonic_seconds();
      uint64_t len = std::min(chunk_, total - pos);
      len = align_down(len, sector_);
      if (len == 0) len = std::min<uint64_t>(sector_, total - pos);
      if (!read_bytes(pos, rbuf_.data(), static_cast<size_t>(len))) {
        if (!isolate_verify(pos, len, pat)) return false;
      } else {
        uint64_t mis = 0;
        if (!verify_pattern(pat, pos, rbuf_.data(), static_cast<size_t>(len), &mis)) {
          if (!isolate_verify(pos, len, pat)) return false;
        } else {
          smap_.sectors_verified += len / sector_;
        }
      }
      pos += len;
      smap_.next_offset = pos;
      pace(len, t_chunk);
      print_progress("verify", pos, false);
      maybe_persist();
    }
    return true;
  }

  void print_report(const ScrubResult& r) {
    std::ostringstream os;
    os << "\n=== scrub report ===\n";
    os << "sectors written:   " << r.stats.sectors_written << "\n";
    os << "sectors verified:  " << r.stats.sectors_verified << "\n";
    os << "write errors:      " << r.stats.write_errors << "\n";
    os << "read errors:       " << r.stats.read_errors << "\n";
    os << "mismatch errors:   " << r.stats.mismatch_errors << "\n";
    os << "recovered LBAs:    " << r.stats.recovered_lbas.size() << "\n";
    os << "failed LBAs:       " << r.stats.failed_lbas.size() << "\n";
    auto dump_smart = [&](const char* label, const SmartSnapshot& s) {
      os << label;
      if (!s.available) {
        os << " n/a\n";
        return;
      }
      os.setf(std::ios::fixed);
      os.precision(1);
      os << " temp " << s.temp_f << " F";
      os << "  05=" << s.reallocated << "  C5=" << s.pending << "  C6=" << s.uncorrectable << "\n";
    };
    dump_smart("SMART before:", r.smart_before);
    dump_smart("SMART after: ", r.smart_after);
    os.setf(std::ios::fixed);
    os.precision(1);
    os << "peak temp:         " << r.peak_temp_f << " F\n";
    if (r.smart_before.available && r.smart_after.available) {
      os << "delta C5:          " << (r.smart_after.pending - r.smart_before.pending) << "\n";
      os << "delta 05:          " << (r.smart_after.reallocated - r.smart_before.reallocated) << "\n";
      os << "delta C6:          " << (r.smart_after.uncorrectable - r.smart_before.uncorrectable)
         << "\n";
      os << "delta temp:        " << (r.smart_after.temp_f - r.smart_before.temp_f) << " F\n";
    }
    status_.finish(os.str());
  }

  BlockDevice& target_;
  ScrubOptions opt_;
  SmartReader* smart_ = nullptr;
  std::vector<PatternKind> patterns_;
  VerifyMode mode_ = VerifyMode::Immediate;
  StatusPrinter status_;
  uint32_t sector_ = 512;
  uint64_t chunk_ = 1024 * 1024;
  AlignedBuffer wbuf_;
  AlignedBuffer rbuf_;
  ScrubMap smap_;
  double t0_ = 0;
  double last_save_ = 0;
  double last_smart_check_ = 0;
  double peak_temp_ = 0;
  double latency_ema_ms_ = 0;
  SmartSnapshot smart_now_;
};

}  // namespace

ScrubResult run_scrub(BlockDevice& target, const ScrubOptions& opt, SmartReader* smart) {
  ScrubResult r;
  std::vector<PatternKind> patterns;
  std::string err;
  if (!parse_patterns(opt.patterns, patterns, err)) {
    r.error = err;
    return r;
  }
  VerifyMode mode = opt.verify_mode;
  if (!opt.verify_mode_set) {
    mode = (target.size_bytes() > 256ULL * 1024ULL * 1024ULL) ? VerifyMode::FullPass
                                                              : VerifyMode::Immediate;
  }
  ScrubEngine engine(target, opt, smart, std::move(patterns), mode);
  return engine.run();
}

}  // namespace ss
