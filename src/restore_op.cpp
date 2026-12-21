#include "restore_op.hpp"

#include "interrupt.hpp"
#include "status.hpp"
#include "util.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace ss {
namespace {

void log_line(const std::string& path, const std::string& line) {
  if (path.empty()) return;
  std::ofstream out(path, std::ios::app);
  if (out) out << line << '\n';
}

}  // namespace

RestoreResult run_restore(BlockDevice& image, BlockDevice& target, const RestoreOptions& opt,
                          SmartReader* smart) {
  RestoreResult result;
  GateResult gate = check_write_gates(target.identity(), opt.gate);
  if (!gate.ok) {
    result.error = gate.error;
    return result;
  }
  if (image.size_bytes() != target.size_bytes()) {
    result.error = "image size does not match target size";
    return result;
  }

  std::string lock_err;
  if (!target.lock_volumes(lock_err)) {
    result.error = lock_err.empty() ? "failed to lock target volumes" : lock_err;
    return result;
  }

  StatusPrinter status(!opt.quiet);
  if (!gate.warning.empty()) status.note("warning: " + gate.warning);

  const uint32_t sector = target.logical_sector();
  const uint64_t chunk =
      align_down(std::max<uint64_t>(sector, static_cast<uint64_t>(opt.chunk_kb) * 1024ULL), sector);
  AlignedBuffer src(static_cast<size_t>(chunk), kIoAlign);
  AlignedBuffer back(static_cast<size_t>(chunk), kIoAlign);
  const uint64_t total = target.size_bytes();
  const double t0 = monotonic_seconds();
  SmartSnapshot snap;
  if (smart) snap = smart->read();

  uint64_t pos = 0;
  while (pos < total) {
    if (interrupted()) {
      result.interrupted = true;
      result.error = "interrupted";
      target.unlock_volumes();
      return result;
    }
    uint64_t len = std::min(chunk, total - pos);
    len = align_down(len, sector);
    if (len == 0) len = std::min<uint64_t>(sector, total - pos);

    double ms = 0;
    if (!image.read(pos, src.data(), static_cast<size_t>(len), &ms)) {
      result.error = "failed to read image at offset " + format_hex(pos);
      target.unlock_volumes();
      return result;
    }

    bool wrote = target.write(pos, src.data(), static_cast<size_t>(len), &ms);
    if (!wrote) {
      for (uint64_t p = pos; p < pos + len; p += sector) {
        bool sector_ok = false;
        for (uint32_t a = 0; a <= opt.sector_retries; ++a) {
          if (a) sleep_ms(opt.retry_delay_ms);
          if (target.write(p, src.data() + (p - pos), sector, &ms)) {
            sector_ok = true;
            break;
          }
        }
        if (sector_ok) {
          ++result.sectors_written;
        } else {
          ++result.write_errors;
          log_line(opt.log_path, "restore write failed LBA " + std::to_string(p / sector));
        }
      }
    } else {
      result.sectors_written += len / sector;
    }

    target.flush();
    bool matched = target.read(pos, back.data(), static_cast<size_t>(len), &ms) &&
                   std::memcmp(src.data(), back.data(), static_cast<size_t>(len)) == 0;
    if (!matched) {
      for (uint64_t p = pos; p < pos + len; p += sector) {
        bool ok = false;
        for (uint32_t a = 0; a <= opt.sector_retries; ++a) {
          if (a) sleep_ms(opt.retry_delay_ms);
          if (target.read(p, back.data(), sector, &ms) &&
              std::memcmp(src.data() + (p - pos), back.data(), sector) == 0) {
            ok = true;
            break;
          }
        }
        if (ok) ++result.sectors_verified;
        else {
          ++result.verify_errors;
          log_line(opt.log_path, "restore verify failed LBA " + std::to_string(p / sector));
        }
      }
    } else {
      result.sectors_verified += len / sector;
    }

    pos += len;
    if (opt.pace_ms) sleep_ms(opt.pace_ms);
    if (opt.max_mbps) {
      // simple pacing handled by caller options; keep sequential flow
    }

    ProgressView v;
    v.phase = "restore";
    v.fraction = static_cast<double>(pos) / static_cast<double>(total ? total : 1);
    v.elapsed_s = monotonic_seconds() - t0;
    v.rate_bps = v.elapsed_s > 0 ? static_cast<double>(pos) / v.elapsed_s : 0;
    v.eta_s = v.rate_bps > 1 ? static_cast<double>(total - pos) / v.rate_bps : -1;
    v.rescued_bytes = result.sectors_verified * sector;
    v.bad_sectors = result.verify_errors + result.write_errors;
    v.current_lba = pos / sector;
    v.smart = snap;
    status.update(v, false);
  }

  target.flush();
  target.unlock_volumes();
  result.ok = result.write_errors == 0 && result.verify_errors == 0 && !interrupted();
  if (!result.ok && result.error.empty()) result.error = "restore completed with errors";
  status.finish("restore complete: written " + std::to_string(result.sectors_written) +
                " verified " + std::to_string(result.sectors_verified) + " write_errors " +
                std::to_string(result.write_errors) + " verify_errors " +
                std::to_string(result.verify_errors));
  return result;
}

}  // namespace ss
