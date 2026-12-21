#include "backup.hpp"
#include "container.hpp"
#include "device.hpp"
#include "hardware.hpp"
#include "image_op.hpp"
#include "interrupt.hpp"
#include "lz4.hpp"
#include "mapfile.hpp"
#include "membudget.hpp"
#include "patterns.hpp"
#include "ringbuf.hpp"
#include "restore_op.hpp"
#include "safety.hpp"
#include "scrub_op.hpp"
#include "sha256.hpp"
#include "sim_device.hpp"
#include "space.hpp"
#include "util.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifndef SECTORSCRUB_TEST_BINARY
#define SECTORSCRUB_TEST_BINARY "./sectorscrub"
#endif

namespace fs = std::filesystem;

static int g_fails = 0;
static int g_runs = 0;

#define CHECK(cond)                                                                          \
  do {                                                                                       \
    if (!(cond)) {                                                                           \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << "  " << #cond << "\n";           \
      ++g_fails;                                                                             \
      return;                                                                                \
    }                                                                                        \
  } while (0)

#define CHECK_MSG(cond, msg)                                                                 \
  do {                                                                                       \
    if (!(cond)) {                                                                           \
      std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << "  " << #cond << "  " << (msg)  \
                << "\n";                                                                     \
      ++g_fails;                                                                             \
      return;                                                                                \
    }                                                                                        \
  } while (0)

static fs::path temp_dir() {
  fs::path p = fs::temp_directory_path() / "sectorscrub-tests";
  fs::create_directories(p);
  return p;
}

static void write_file(const fs::path& p, const std::string& data) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

static std::string read_file(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

static int run_cli(const std::string& args) {
  std::string cmd = std::string("\"") + SECTORSCRUB_TEST_BINARY + "\" " + args;
  return std::system(cmd.c_str());
}

static void test_mapfile_roundtrip() {
  ++g_runs;
  ss::MapFile m;
  m.reset(4096, 512);
  m.set_range(0, 1024, ss::MapStatus::Finished);
  m.set_range(1024, 512, ss::MapStatus::NonTrimmed);
  m.set_range(1536, 512, ss::MapStatus::Bad);
  m.set_current(2048, ss::MapStatus::Untried);
  CHECK(m.covers_device());
  CHECK(m.bytes_in(ss::MapStatus::Finished) == 1024);
  CHECK(m.sector_count(ss::MapStatus::Bad) == 1);

  auto path = (temp_dir() / "round.map").string();
  std::string err;
  CHECK(m.save_atomic(path, err));
  ss::MapFile n;
  CHECK(n.load(path, err));
  CHECK(n.device_size() == 4096);
  CHECK(n.current_pos() == 2048);
  CHECK(n.status_at(0) == ss::MapStatus::Finished);
  CHECK(n.status_at(1024) == ss::MapStatus::NonTrimmed);
  CHECK(n.status_at(1536) == ss::MapStatus::Bad);
  CHECK(n.status_at(2048) == ss::MapStatus::Untried);
  CHECK(n.covers_device());
}

static void test_mapfile_merge_and_split() {
  ++g_runs;
  ss::MapFile m;
  m.reset(8192, 512);
  m.set_range(0, 8192, ss::MapStatus::Finished);
  CHECK(m.extents().size() == 1);
  m.set_range(2048, 1024, ss::MapStatus::Bad);
  CHECK(m.extents().size() == 3);
  m.set_range(2048, 1024, ss::MapStatus::Finished);
  CHECK(m.extents().size() == 1);
  CHECK(m.status_at(2500) == ss::MapStatus::Finished);
}

static void test_patterns() {
  ++g_runs;
  std::vector<ss::PatternKind> pats;
  std::string err;
  CHECK(ss::parse_patterns("zero,alt,zero", pats, err));
  CHECK(pats.size() == 3);
  uint8_t buf[64];
  ss::fill_pattern(ss::PatternKind::Alt, 0, buf, sizeof(buf));
  CHECK(buf[0] == 0xAA);
  CHECK(buf[1] == 0x55);
  CHECK(ss::verify_pattern(ss::PatternKind::Alt, 0, buf, sizeof(buf), nullptr));
  buf[3] ^= 1;
  CHECK(!ss::verify_pattern(ss::PatternKind::Alt, 0, buf, sizeof(buf), nullptr));
  ss::fill_pattern(ss::PatternKind::Prng, 4096, buf, sizeof(buf));
  CHECK(ss::verify_pattern(ss::PatternKind::Prng, 4096, buf, sizeof(buf), nullptr));
}

static void test_image_healthy() {
  ++g_runs;
  ss::clear_interrupt();
  const uint32_t sec = 512;
  const uint64_t size = 64 * 1024;
  ss::SimDevice src(size, sec, "SRC1");
  ss::SimDevice dst(size, sec, "DST1");
  src.fill_pattern_bytes(7);
  ss::MapFile map;
  ss::ImageOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  auto r = ss::run_image(src, dst, map, "", opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  CHECK(r.rescued_bytes == size);
  CHECK(r.bad_sectors == 0);
  CHECK(std::memcmp(src.data(), dst.data(), static_cast<size_t>(size)) == 0);
}

static void test_image_skip_trim_scrape() {
  ++g_runs;
  ss::clear_interrupt();
  const uint32_t sec = 512;
  const uint64_t size = 256 * 1024;
  ss::SimDevice src(size, sec, "SRC2");
  ss::SimDevice dst(size, sec, "DST2");
  src.fill_pattern_bytes(9);
  // One hard read error in the middle of a chunk, plus a slow sector nearby.
  src.add_read_error_lba(40);
  src.add_slow_lba(80, 4000);

  ss::MapFile map;
  auto map_path = (temp_dir() / "skip.map").string();
  ss::ImageOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;     // 8 sectors
  opt.skip_kb = 8;      // 16 sectors
  opt.max_skip_kb = 16;
  opt.slow_ms = 2500;
  opt.max_retries = 2;
  opt.retry_delay_ms = 0;
  auto r = ss::run_image(src, dst, map, map_path, opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  CHECK(r.bad_sectors == 1);
  CHECK(map.status_at(40 * sec) == ss::MapStatus::Bad);
  // Healthy sectors around the fault should still be recovered by trim/scrape.
  CHECK(map.status_at(0) == ss::MapStatus::Finished);
  CHECK(map.status_at(39 * sec) == ss::MapStatus::Finished);
  CHECK(map.status_at(41 * sec) == ss::MapStatus::Finished);
  CHECK(std::memcmp(src.data(), dst.data(), 39 * sec) == 0);
  CHECK(ss::file_exists(map_path));
}

static void test_image_slow_skip_keeps_data() {
  ++g_runs;
  ss::clear_interrupt();
  const uint32_t sec = 512;
  const uint64_t size = 128 * 1024;
  ss::SimDevice src(size, sec, "SRC3");
  ss::SimDevice dst(size, sec, "DST3");
  src.fill_pattern_bytes(3);
  src.add_slow_lba(10, 5000);
  ss::MapFile map;
  ss::ImageOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  opt.skip_kb = 8;
  opt.slow_ms = 2500;
  opt.retry_delay_ms = 0;
  auto r = ss::run_image(src, dst, map, "", opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  CHECK(r.bad_sectors == 0);
  CHECK(std::memcmp(src.data(), dst.data(), static_cast<size_t>(size)) == 0);
}

static void test_image_resume() {
  ++g_runs;
  ss::clear_interrupt();
  const uint32_t sec = 512;
  const uint64_t size = 128 * 1024;
  ss::SimDevice src(size, sec, "SRC4");
  ss::SimDevice dst(size, sec, "DST4");
  src.fill_pattern_bytes(11);
  src.set_interrupt_after_reads(6);

  auto map_path = (temp_dir() / "resume.map").string();
  ss::MapFile map;
  ss::ImageOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  opt.retry_delay_ms = 0;
  auto r1 = ss::run_image(src, dst, map, map_path, opt, nullptr);
  CHECK(r1.interrupted);
  CHECK(ss::file_exists(map_path));

  ss::clear_interrupt();
  src.set_interrupt_after_reads(-1);
  ss::MapFile map2;
  std::string err;
  CHECK(map2.load(map_path, err));
  CHECK(map2.bytes_in(ss::MapStatus::Finished) > 0);
  CHECK(map2.bytes_in(ss::MapStatus::Finished) < size);
  auto r2 = ss::run_image(src, dst, map2, map_path, opt, nullptr);
  CHECK_MSG(r2.ok, r2.error);
  CHECK(r2.rescued_bytes == size);
  CHECK(std::memcmp(src.data(), dst.data(), static_cast<size_t>(size)) == 0);
}

static void test_image_no_scrape_leaves_bad() {
  ++g_runs;
  ss::clear_interrupt();
  const uint32_t sec = 512;
  const uint64_t size = 64 * 1024;
  ss::SimDevice src(size, sec, "SRC5");
  ss::SimDevice dst(size, sec, "DST5");
  src.fill_pattern_bytes(1);
  src.add_read_error_lba(20);
  ss::MapFile map;
  ss::ImageOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  opt.skip_kb = 4;
  opt.no_scrape = true;
  opt.retry_delay_ms = 0;
  auto r = ss::run_image(src, dst, map, "", opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  CHECK(map.status_at(20 * sec) != ss::MapStatus::Finished);
}

static ss::WriteGate ok_gate(const std::string& serial) {
  ss::WriteGate g;
  g.confirm_serial = serial;
  g.understand_erases = true;
  return g;
}

static void test_safety_gates() {
  ++g_runs;
  ss::DeviceIdentity id;
  id.serial = "ABC123";
  id.size_bytes = 4096;
  id.is_boot = false;
  id.is_file = false;

  ss::WriteGate g;
  auto r = ss::check_write_gates(id, g);
  CHECK(!r.ok);

  g.understand_erases = true;
  r = ss::check_write_gates(id, g);
  CHECK(!r.ok);

  g.confirm_serial = "WRONG";
  r = ss::check_write_gates(id, g);
  CHECK(!r.ok);
  CHECK(r.error.find("serial mismatch") != std::string::npos);

  g.confirm_serial = "ABC123";
  r = ss::check_write_gates(id, g);
  CHECK(r.ok);

  id.is_boot = true;
  r = ss::check_write_gates(id, g);
  CHECK(!r.ok);
  CHECK(r.error.find("boot") != std::string::npos);

  id.is_boot = false;
  id.is_file = true;
  r = ss::check_write_gates(id, g);
  CHECK(!r.ok);
  g.allow_file_target = true;
  r = ss::check_write_gates(id, g);
  CHECK(r.ok);
}

static void test_require_image_gate() {
  ++g_runs;
  const uint32_t sec = 512;
  const uint64_t size = 16 * 1024;
  auto img = temp_dir() / "req.img";
  auto map_path = temp_dir() / "req.map";
  write_file(img, std::string(static_cast<size_t>(size), '\0'));

  ss::MapFile map;
  map.reset(size, sec);
  map.set_range(0, size, ss::MapStatus::Finished);
  map.set_range(1024, 512, ss::MapStatus::Bad);
  std::string err;
  CHECK(map.save_atomic(map_path.string(), err));

  ss::DeviceIdentity id;
  id.serial = "T1";
  id.size_bytes = size;
  ss::WriteGate g = ok_gate("T1");
  g.require_image = img.string();
  g.require_map = map_path.string();
  auto r = ss::check_write_gates(id, g);
  CHECK(!r.ok);

  g.allow_partial_image = true;
  r = ss::check_write_gates(id, g);
  CHECK(r.ok);

  write_file(img, std::string(100, '\0'));
  r = ss::check_write_gates(id, g);
  CHECK(!r.ok);
}

static void test_scrub_recovers_weak() {
  ++g_runs;
  ss::clear_interrupt();
  const uint32_t sec = 512;
  const uint64_t size = 32 * 1024;
  ss::SimDevice disk(size, sec, "WEAK1");
  disk.fill_pattern_bytes(4);
  disk.add_weak_lba(7);
  disk.add_weak_lba(8);

  ss::ScrubOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  opt.patterns = "zero";
  opt.verify_mode_set = true;
  opt.verify_mode = ss::VerifyMode::Immediate;
  opt.sector_retries = 2;
  opt.retry_delay_ms = 0;
  opt.gate = ok_gate("WEAK1");
  opt.log_path = (temp_dir() / "weak.log").string();
  opt.scrubmap_path = (temp_dir() / "weak.scrubmap").string();
  fs::remove(opt.scrubmap_path);

  auto r = ss::run_scrub(disk, opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  CHECK(r.stats.write_errors == 0);
  CHECK(r.stats.mismatch_errors == 0);
  bool saw7 = false, saw8 = false;
  for (auto lba : r.stats.recovered_lbas) {
    if (lba == 7) saw7 = true;
    if (lba == 8) saw8 = true;
  }
  CHECK(saw7);
  CHECK(saw8);
  double ms = 0;
  uint8_t buf[512];
  CHECK(disk.read(7 * sec, buf, sec, &ms));
}

static void test_scrub_isolates_dead_and_corrupt() {
  ++g_runs;
  ss::clear_interrupt();
  const uint32_t sec = 512;
  const uint64_t size = 32 * 1024;
  ss::SimDevice disk(size, sec, "DEAD1");
  disk.add_dead_lba(5);
  disk.add_corrupt_lba(12);

  ss::ScrubOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  opt.patterns = "alt";
  opt.verify_mode_set = true;
  opt.verify_mode = ss::VerifyMode::Immediate;
  opt.sector_retries = 1;
  opt.retry_delay_ms = 0;
  opt.gate = ok_gate("DEAD1");
  opt.log_path = (temp_dir() / "dead.log").string();
  opt.scrubmap_path = (temp_dir() / "dead.scrubmap").string();
  fs::remove(opt.log_path);
  fs::remove(opt.scrubmap_path);

  auto r = ss::run_scrub(disk, opt, nullptr);
  CHECK(r.ok);
  bool dead = false, corrupt = false;
  for (auto lba : r.stats.failed_lbas) {
    if (lba == 5) dead = true;
    if (lba == 12) corrupt = true;
  }
  CHECK(dead);
  CHECK(corrupt);
  CHECK(r.stats.write_errors >= 1);
  CHECK(r.stats.mismatch_errors >= 1);
  std::string log = read_file(opt.log_path);
  CHECK(log.find("failed LBA 5") != std::string::npos);
  CHECK(log.find("failed LBA 12") != std::string::npos);
}

static void test_scrub_full_pass_and_multipattern() {
  ++g_runs;
  ss::clear_interrupt();
  const uint32_t sec = 512;
  const uint64_t size = 16 * 1024;
  ss::SimDevice disk(size, sec, "FULL1");
  ss::ScrubOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  opt.patterns = "zero,alt,zero";
  opt.verify_mode_set = true;
  opt.verify_mode = ss::VerifyMode::FullPass;
  opt.retry_delay_ms = 0;
  opt.gate = ok_gate("FULL1");
  opt.scrubmap_path = (temp_dir() / "full.scrubmap").string();
  fs::remove(opt.scrubmap_path);
  auto r = ss::run_scrub(disk, opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  CHECK(r.stats.write_errors == 0);
  CHECK(r.stats.mismatch_errors == 0);
  uint8_t buf[512];
  double ms = 0;
  CHECK(disk.read(0, buf, 512, &ms));
  for (int i = 0; i < 512; ++i) CHECK(buf[i] == 0);
}

static void test_scrub_resume() {
  ++g_runs;
  ss::clear_interrupt();
  const uint32_t sec = 512;
  const uint64_t size = 32 * 1024;
  ss::SimDevice disk(size, sec, "RESU1");
  disk.set_interrupt_after_reads(3);
  ss::ScrubOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  opt.patterns = "ones";
  opt.verify_mode_set = true;
  opt.verify_mode = ss::VerifyMode::Immediate;
  opt.retry_delay_ms = 0;
  opt.gate = ok_gate("RESU1");
  opt.scrubmap_path = (temp_dir() / "resume.scrubmap").string();
  fs::remove(opt.scrubmap_path);
  auto r1 = ss::run_scrub(disk, opt, nullptr);
  CHECK(r1.interrupted);
  CHECK(ss::file_exists(opt.scrubmap_path));

  ss::clear_interrupt();
  disk.set_interrupt_after_reads(-1);
  auto r2 = ss::run_scrub(disk, opt, nullptr);
  CHECK_MSG(r2.ok, r2.error);
  uint8_t buf[512];
  double ms = 0;
  CHECK(disk.read(0, buf, 512, &ms));
  CHECK(buf[0] == 0xFF);
}

static void test_scrub_refuses_without_gates() {
  ++g_runs;
  ss::SimDevice disk(4096, 512, "GATE1");
  ss::ScrubOptions opt;
  opt.quiet = true;
  opt.gate.understand_erases = false;
  auto r = ss::run_scrub(disk, opt, nullptr);
  CHECK(!r.ok);

  opt.gate.understand_erases = true;
  opt.gate.confirm_serial = "NOPE";
  r = ss::run_scrub(disk, opt, nullptr);
  CHECK(!r.ok);

  ss::SimDevice boot(4096, 512, "BOOT1", true);
  opt.gate.confirm_serial = "BOOT1";
  r = ss::run_scrub(boot, opt, nullptr);
  CHECK(!r.ok);
}

static void test_thermal_pause() {
  ++g_runs;
  ss::clear_interrupt();
  ss::SimDevice disk(8 * 1024, 512, "TEMP1");
  ss::SmartSnapshot snap;
  snap.available = true;
  snap.temp_f = 122.0;
  snap.pending = 4;
  snap.reallocated = 1;
  snap.uncorrectable = 0;
  ss::FakeSmart smart(snap);
  smart.cool_after_reads(3, 108.0);

  ss::ScrubOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  opt.patterns = "zero";
  opt.verify_mode_set = true;
  opt.verify_mode = ss::VerifyMode::Immediate;
  opt.smart_interval_sec = 0;
  opt.max_temp_f = 118.0;
  opt.resume_temp_f = 110.0;
  opt.retry_delay_ms = 0;
  opt.gate = ok_gate("TEMP1");
  opt.scrubmap_path = (temp_dir() / "temp.scrubmap").string();
  fs::remove(opt.scrubmap_path);
  auto r = ss::run_scrub(disk, opt, &smart);
  CHECK_MSG(r.ok, r.error);
  CHECK(smart.reads() >= 3);
  CHECK(r.peak_temp_f >= 122.0);
}

static void test_restore() {
  ++g_runs;
  ss::clear_interrupt();
  const uint64_t size = 16 * 1024;
  ss::SimDevice image(size, 512, "IMG");
  ss::SimDevice target(size, 512, "TGT");
  image.fill_pattern_bytes(21);
  ss::RestoreOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  opt.retry_delay_ms = 0;
  opt.gate = ok_gate("TGT");
  auto r = ss::run_restore(image, target, opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  CHECK(std::memcmp(image.data(), target.data(), static_cast<size_t>(size)) == 0);
}

static void test_cli_list_and_help() {
  ++g_runs;
  CHECK(run_cli("--help") == 0);
  CHECK(run_cli("list") == 0);
}

static void test_cli_file_image_and_safety() {
  ++g_runs;
  auto dir = temp_dir();
  auto src = dir / "cli-src.bin";
  auto dst = dir / "cli-dst.img";
  auto map = dir / "cli-dst.map";
  std::string payload(32 * 1024, '\0');
  for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i * 17);
  write_file(src, payload);
  fs::remove(dst);
  fs::remove(map);

  std::string image_cmd = "image --src \"" + src.string() + "\" --dst \"" + dst.string() +
                          "\" --map \"" + map.string() + "\" --chunk-kb 4 --quiet";
  CHECK(run_cli(image_cmd) == 0);
  CHECK(ss::file_exists(dst.string()));
  CHECK(ss::file_size_bytes(dst.string()) == payload.size());
  CHECK(read_file(dst) == payload);

  // Missing confirmation flags.
  std::string scrub_bad = "scrub --target \"" + dst.string() + "\" --quiet --allow-file-target";
  CHECK(run_cli(scrub_bad) != 0);

  auto target = dir / "cli-target.bin";
  write_file(target, payload);
  std::string serial = "FILE:" + ss::absolute_path(target.string());
  std::string scrub_mismatch =
      "scrub --target \"" + target.string() +
      "\" --allow-file-target --i-understand-this-erases-target --confirm-serial WRONG --quiet "
      "--verify-mode immediate --chunk-kb 4 --retry-delay-ms 0 --image \"" +
      dst.string() + "\" --map \"" + map.string() + "\" --scrubmap \"" +
      (dir / "cli.scrubmap").string() + "\"";
  CHECK(run_cli(scrub_mismatch) != 0);

  std::string scrub_no_image =
      "scrub --target \"" + target.string() +
      "\" --allow-file-target --i-understand-this-erases-target --confirm-serial \"" + serial +
      "\" --quiet";
  CHECK(run_cli(scrub_no_image) != 0);

  std::string scrub_ok =
      "scrub --target \"" + target.string() +
      "\" --allow-file-target --i-understand-this-erases-target --confirm-serial \"" + serial +
      "\" --quiet --verify-mode immediate --chunk-kb 4 --retry-delay-ms 0 --patterns zero "
      "--image \"" +
      dst.string() + "\" --map \"" + map.string() + "\" --scrubmap \"" +
      (dir / "cli.scrubmap").string() + "\"";
  CHECK(run_cli(scrub_ok) == 0);
  std::string wiped = read_file(target);
  CHECK(wiped.size() == payload.size());
  CHECK(wiped != payload);
  for (unsigned char c : wiped) CHECK(c == 0);
  CHECK(read_file(dst) == payload);

  std::string restore_cmd =
      "restore --src \"" + dst.string() + "\" --target \"" + target.string() +
      "\" --allow-file-target --i-understand-this-erases-target --confirm-serial \"" + serial +
      "\" --quiet --chunk-kb 4 --retry-delay-ms 0";
  CHECK(run_cli(restore_cmd) == 0);
  CHECK(read_file(target) == payload);
}

static void test_cli_boot_refusal_linux() {
  ++g_runs;
  // Opening the root disk for write may fail without privileges; the safety gate
  // still has to reject a confirmed boot device when the node is visible.
  std::string err;
  auto devices = ss::list_devices(err);
  const ss::DeviceIdentity* boot = nullptr;
  for (const auto& d : devices) {
    if (d.is_boot) {
      boot = &d;
      break;
    }
  }
  if (!boot) return;
  std::string cmd = "scrub --target \"" + boot->path +
                    "\" --i-understand-this-erases-target --confirm-serial \"" + boot->serial +
                    "\" --quiet";
  CHECK(run_cli(cmd) != 0);
}

static void test_sha256_and_lz4() {
  ++g_runs;
  CHECK(ss::sha256_hex("", 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  const char* abc = "abc";
  CHECK(ss::sha256_hex(abc, 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  std::vector<uint8_t> src(4096);
  for (size_t i = 0; i < src.size(); ++i) src[i] = static_cast<uint8_t>(i % 17);
  auto packed = ss::lz4_compress(src.data(), src.size());
  CHECK(!packed.empty());
  CHECK(packed.size() < src.size());
  std::vector<uint8_t> out(src.size());
  CHECK(ss::lz4_decompress(packed.data(), packed.size(), out.data(), out.size()));
  CHECK(out == src);
  CHECK(ss::chunk_is_zero(std::vector<uint8_t>(128, 0).data(), 128));
}

static void test_container_zero_compress_roundtrip() {
  ++g_runs;
  ss::clear_interrupt();
  auto dir = temp_dir() / "ctr";
  fs::create_directories(dir);
  const uint32_t sec = 512;
  const uint64_t size = 32 * 1024;
  ss::SimDevice src(size, sec, "CTRSRC");
  std::memset(src.data(), 0, static_cast<size_t>(size));
  for (size_t i = 0; i < 4096; ++i) src.data()[i] = static_cast<uint8_t>(i * 3);
  ss::ContainerOptions copt;
  copt.dest_dirs = {dir.string()};
  copt.prefix = "rescue";
  copt.manifest_path = (dir / "rescue.manifest.json").string();
  copt.chunk_size = 4096;
  copt.compress = ss::CompressMode::Fast;
  copt.reserve_bytes = 0;
  ss::ContainerSink sink(size, sec, copt);
  ss::MapFile map;
  ss::ImageOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  auto r = ss::run_image_sink(src, sink, map, (dir / "rescue.map").string(), opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  ss::ImageManifest man;
  std::string err;
  CHECK(ss::load_manifest(copt.manifest_path, man, err));
  CHECK(ss::verify_manifest_payloads(man, err));
  bool saw_zero = false;
  bool saw_lz4 = false;
  uint64_t stored = 0;
  for (const auto& c : man.chunks) {
    stored += c.stored_size;
    if (c.kind == ss::ChunkKind::Zero) saw_zero = true;
    if (c.kind == ss::ChunkKind::Lz4) saw_lz4 = true;
  }
  CHECK(saw_zero);
  CHECK(saw_lz4);
  CHECK(stored < size);
  ss::ContainerReader reader;
  CHECK(reader.open(man, err));
  std::vector<uint8_t> back(static_cast<size_t>(size));
  double ms = 0;
  CHECK(reader.read(0, back.data(), back.size(), &ms));
  CHECK(std::memcmp(back.data(), src.data(), back.size()) == 0);
}

static void test_container_spanning() {
  ++g_runs;
  ss::clear_interrupt();
  ss::clear_free_bytes_overrides();
  auto d1 = temp_dir() / "span1";
  auto d2 = temp_dir() / "span2";
  fs::create_directories(d1);
  fs::create_directories(d2);
  ss::set_free_bytes_override(d1.string(), 20 * 1024);
  ss::set_free_bytes_override(d2.string(), 64 * 1024);
  const uint64_t size = 48 * 1024;
  ss::SimDevice src(size, 512, "SPAN");
  src.fill_pattern_bytes(5);
  ss::ContainerOptions copt;
  copt.dest_dirs = {d1.string(), d2.string()};
  copt.prefix = "span";
  copt.manifest_path = (d1 / "span.manifest.json").string();
  copt.chunk_size = 4096;
  copt.compress = ss::CompressMode::None;
  copt.reserve_bytes = 0;
  ss::ContainerSink sink(size, 512, copt);
  ss::MapFile map;
  ss::ImageOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 4;
  auto r = ss::run_image_sink(src, sink, map, (d1 / "span.map").string(), opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  ss::ImageManifest man;
  std::string err;
  CHECK(ss::load_manifest(copt.manifest_path, man, err));
  CHECK(man.parts.size() >= 2);
  bool on_d2 = false;
  for (const auto& p : man.parts) {
    if (p.path.find("span2") != std::string::npos) on_d2 = true;
  }
  CHECK(on_d2);
  CHECK(ss::verify_manifest_payloads(man, err));
  ss::clear_free_bytes_overrides();
}

static void test_backup_verify_and_tamper() {
  ++g_runs;
  auto dir = temp_dir();
  auto src = dir / "tamper-src.bin";
  auto img = dir / "tamper.img";
  auto map = dir / "tamper.map";
  std::string payload(16 * 1024, 'Q');
  write_file(src, payload);
  CHECK(run_cli("image --src \"" + src.string() + "\" --dst \"" + img.string() + "\" --map \"" +
                map.string() + "\" --chunk-kb 4 --quiet") == 0);
  ss::DeviceIdentity target;
  target.path = "sim:TAMPER";
  target.serial = "TAMPER";
  target.size_bytes = payload.size();
  target.is_file = true;
  ss::BackupRef ref;
  ref.image = img.string();
  ref.map = map.string();
  auto ok = ss::verify_rescue_backup(target, ref);
  CHECK_MSG(ok.ok, ok.error);

  std::fstream io(img, std::ios::in | std::ios::out | std::ios::binary);
  char b = 0;
  io.seekg(100);
  io.read(&b, 1);
  b = static_cast<char>(b ^ 0x5A);
  io.seekp(100);
  io.write(&b, 1);
  io.close();
  auto bad = ss::verify_rescue_backup(target, ref);
  CHECK(!bad.ok);
  CHECK(bad.error.find("SHA-256") != std::string::npos);
}

static void test_same_disk_refusal() {
  ++g_runs;
  ss::DeviceIdentity target;
  target.path = "/dev/vdc";
  target.serial = "UNKNOWN:vdc";
  target.size_bytes = 4096;
  target.is_file = false;
  target.index = 0;
  std::string err;
  std::vector<std::string> paths = {"/tmp/sectorscrub-tests/cli-src.bin"};
  CHECK(ss::backup_on_same_disk(target, paths, err));
  CHECK(err.find("same physical disk") != std::string::npos);
}

static void test_hardware_profiles() {
  ++g_runs;
  ss::HardwareSnapshot sata;
  sata.bus = "SATA";
  sata.media = "HDD";
  sata.host.logical_cores = 8;
  sata.host.ram_bytes = 16ULL * 1024 * 1024 * 1024;
  auto p = ss::balance_params(sata, true);
  CHECK(p.chunk_kb == 2048);
  CHECK(p.compress_threads == 2);
  CHECK(!p.refuse_ssd_scrub);

  ss::HardwareSnapshot usb;
  usb.bus = "USB";
  usb.media = "HDD";
  usb.host.logical_cores = 8;
  usb.host.ram_bytes = 16ULL * 1024 * 1024 * 1024;
  p = ss::balance_params(usb, true);
  CHECK(p.chunk_kb == 256);
  CHECK(p.slow_ms == 1500);
  CHECK(p.pace_ms >= 8);

  ss::HardwareSnapshot ssd;
  ssd.bus = "NVMe";
  ssd.media = "SSD";
  ssd.host.logical_cores = 2;
  ssd.host.ram_bytes = 1024ULL * 1024 * 1024;
  p = ss::balance_params(ssd, true);
  CHECK(p.refuse_ssd_scrub);
  CHECK(p.chunk_kb <= 256);
  CHECK(p.compress_threads == 1);

  ss::HardwareSnapshot low;
  low.bus = "SATA";
  low.media = "HDD";
  low.host.logical_cores = 1;
  low.host.ram_bytes = 1500ULL * 1024 * 1024;
  p = ss::balance_params(low, true);
  CHECK(p.chunk_kb <= 256);
  CHECK(p.compress_threads == 1);
  ss::clear_hardware_override();
}

static void test_cli_container_roundtrip() {
  ++g_runs;
  auto dir = temp_dir() / "cli-ctr";
  fs::create_directories(dir);
  auto src = dir / "src.bin";
  auto target = dir / "target.bin";
  auto map = dir / "rescue.map";
  std::string payload(24 * 1024, '\0');
  for (size_t i = 0; i < 8192; ++i) payload[i] = static_cast<char>(i * 9);
  write_file(src, payload);
  write_file(target, payload);
  CHECK(run_cli("image --src \"" + src.string() + "\" --dst \"" + dir.string() + "\" --map \"" +
                map.string() + "\" --format container --compress fast --chunk-kb 4 --reserve-gb 0 --quiet") == 0);
  std::string serial = "FILE:" + ss::absolute_path(target.string());
  std::string prefix = (dir / "rescue").string();
  CHECK(run_cli("scrub --target \"" + target.string() +
                "\" --allow-file-target --i-understand-this-erases-target --confirm-serial \"" +
                serial + "\" --image \"" + prefix + "\" --map \"" + map.string() +
                "\" --verify-mode immediate --chunk-kb 4 --retry-delay-ms 0 --quiet") == 0);
  CHECK(run_cli("restore --src \"" + prefix + "\" --target \"" + target.string() +
                "\" --allow-file-target --i-understand-this-erases-target --confirm-serial \"" +
                serial + "\" --quiet --chunk-kb 4 --retry-delay-ms 0") == 0);
  CHECK(read_file(target) == payload);
}

static void test_buffer_budget_auto() {
  ++g_runs;
  ss::MemoryStatus big;
  big.total_bytes = 64ULL * 1024 * 1024 * 1024;
  big.avail_bytes = 48ULL * 1024 * 1024 * 1024;
  ss::set_memory_status_override(big);
  ss::BufferBudget b;
  std::string err;
  CHECK(ss::choose_buffer_budget("auto", b, err));
  CHECK(b.automatic);
  CHECK(b.mib == 12288);

  ss::MemoryStatus small;
  small.total_bytes = 8ULL * 1024 * 1024 * 1024;
  small.avail_bytes = 5ULL * 1024 * 1024 * 1024;
  ss::set_memory_status_override(small);
  CHECK(ss::choose_buffer_budget("auto", b, err));
  CHECK(b.mib >= 128);
  CHECK(b.mib <= 12288);
  CHECK(b.mib == 1280);

  CHECK(ss::choose_buffer_budget("256", b, err));
  CHECK(!b.automatic);
  CHECK(b.mib == 256);
  CHECK(!ss::choose_buffer_budget("0", b, err));
  ss::clear_memory_status_override();
}

static void test_container_memory_bounded() {
  ++g_runs;
  ss::clear_interrupt();
  auto dir = temp_dir() / "membound";
  fs::remove_all(dir);
  fs::create_directories(dir);
  const uint32_t sec = 512;
  const uint64_t size = 256ULL * 1024ULL * 1024ULL;
  ss::SimDevice src(size, sec, "MEMSRC");
  src.fill_pattern_bytes(13);

  ss::ContainerOptions copt;
  copt.dest_dirs = {dir.string()};
  copt.prefix = "mem";
  copt.manifest_path = (dir / "mem.manifest.json").string();
  copt.chunk_size = 1024 * 1024;
  copt.compress = ss::CompressMode::Auto;
  copt.reserve_bytes = 0;
  ss::ContainerSink sink(size, sec, copt);

  const uint64_t rss_before = ss::process_rss_bytes();
  uint64_t peak_resident = 0;
  uint64_t peak_rss = rss_before;
  std::vector<uint8_t> buf(static_cast<size_t>(copt.chunk_size));
  std::string err;
  for (uint64_t off = 0; off < size; off += copt.chunk_size) {
    std::memcpy(buf.data(), src.data() + off, buf.size());
    CHECK_MSG(sink.write(off, buf.data(), buf.size(), err), err);
    peak_resident = std::max(peak_resident, sink.resident_bytes());
    if ((off / copt.chunk_size) % 16 == 0) {
      peak_rss = std::max(peak_rss, ss::process_rss_bytes());
    }
  }
  CHECK_MSG(peak_resident <= 4ULL * 1024ULL * 1024ULL,
            "container resident payload grew without bound");
  CHECK(sink.released_chunks() >= 250);
  CHECK(sink.resident_bytes() <= 4ULL * 1024ULL * 1024ULL);
  if (rss_before > 0) {
    CHECK_MSG(peak_rss < rss_before + 96ULL * 1024ULL * 1024ULL,
              "process RSS climbed while imaging the synthetic stream");
  }

  ss::MapFile map;
  map.reset(size, sec);
  map.set_range(0, size, ss::MapStatus::Finished);
  CHECK(sink.flush(err));
  CHECK(sink.finalize(map, src.identity(), err));
  CHECK(sink.resident_bytes() == 0);

  ss::ImageManifest man;
  CHECK(ss::load_manifest(copt.manifest_path, man, err));
  CHECK(ss::verify_manifest_payloads(man, err));
  ss::ContainerReader reader;
  CHECK(reader.open(man, err));
  std::vector<uint8_t> back(static_cast<size_t>(copt.chunk_size));
  double ms = 0;
  CHECK(reader.read(0, back.data(), back.size(), &ms));
  CHECK(std::memcmp(back.data(), src.data(), back.size()) == 0);
  CHECK(reader.read(size - back.size(), back.data(), back.size(), &ms));
  CHECK(std::memcmp(back.data(), src.data() + (size - back.size()), back.size()) == 0);

  auto img_dir = temp_dir() / "membound-image";
  fs::remove_all(img_dir);
  fs::create_directories(img_dir);
  ss::ContainerOptions iopt = copt;
  iopt.dest_dirs = {img_dir.string()};
  iopt.manifest_path = (img_dir / "mem.manifest.json").string();
  ss::ContainerSink sink2(size, sec, iopt);
  ss::MapFile map2;
  ss::ImageOptions opt;
  opt.quiet = true;
  opt.chunk_kb = 1024;
  opt.buffer_bytes = 8ULL * 1024ULL * 1024ULL;
  opt.buffer_mib = 8;
  auto r = ss::run_image_sink(src, sink2, map2, (img_dir / "mem.map").string(), opt, nullptr);
  CHECK_MSG(r.ok, r.error);
  CHECK(map2.bytes_in(ss::MapStatus::Finished) == size);
  ss::ImageManifest man2;
  CHECK(ss::load_manifest(iopt.manifest_path, man2, err));
  CHECK(ss::verify_manifest_payloads(man2, err));
  ss::ContainerReader reader2;
  CHECK(reader2.open(man2, err));
  CHECK(reader2.read(4096, back.data(), 4096, &ms));
  CHECK(std::memcmp(back.data(), src.data() + 4096, 4096) == 0);
}

static void test_ssd_refusal_profile() {
  ++g_runs;
  ss::DeviceIdentity id;
  id.bus = "NVMe";
  id.model = "Samsung SSD";
  id.is_file = false;
  ss::HardwareSnapshot hw = ss::detect_hardware(id, nullptr);
  auto p = ss::balance_params(hw, true);
  CHECK(p.refuse_ssd_scrub);
}

int main() {
  test_mapfile_roundtrip();
  test_mapfile_merge_and_split();
  test_patterns();
  test_image_healthy();
  test_image_skip_trim_scrape();
  test_image_slow_skip_keeps_data();
  test_image_resume();
  test_image_no_scrape_leaves_bad();
  test_safety_gates();
  test_require_image_gate();
  test_scrub_recovers_weak();
  test_scrub_isolates_dead_and_corrupt();
  test_scrub_full_pass_and_multipattern();
  test_scrub_resume();
  test_scrub_refuses_without_gates();
  test_thermal_pause();
  test_restore();
  test_cli_list_and_help();
  test_cli_file_image_and_safety();
  test_cli_boot_refusal_linux();
  test_sha256_and_lz4();
  test_container_zero_compress_roundtrip();
  test_container_spanning();
  test_backup_verify_and_tamper();
  test_same_disk_refusal();
  test_hardware_profiles();
  test_cli_container_roundtrip();
  test_buffer_budget_auto();
  test_container_memory_bounded();
  test_ssd_refusal_profile();

  if (g_fails) {
    std::cerr << g_fails << " check(s) failed across " << g_runs << " tests\n";
    return 1;
  }
  std::cout << "all " << g_runs << " tests passed\n";
  return 0;
}
