#include "cli.hpp"

#include "backup.hpp"
#include "container.hpp"
#include "device.hpp"
#include "hardware.hpp"
#include "image_op.hpp"
#include "interrupt.hpp"
#include "list_op.hpp"
#include "mapfile.hpp"
#include "membudget.hpp"
#include "restore_op.hpp"
#include "safety.hpp"
#include "scrub_op.hpp"
#include "smart.hpp"
#include "space.hpp"
#include "util.hpp"

#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace ss {
namespace fs = std::filesystem;
namespace {

void print_help() {
  std::cout
      << "sectorscrub - rescue imaging and controlled full-disk scrub\n\n"
      << "Usage:\n"
      << "  sectorscrub list [--verbose]\n"
      << "  sectorscrub image --src <device|file> --dst <path|dir[,dir...]> --map <backup.map>\n"
      << "  sectorscrub scrub --target <device|file> --image <backup> --map <backup.map>\n"
      << "                    --confirm-serial <SERIAL> --i-understand-this-erases-target\n"
      << "  sectorscrub restore --src <backup> --target <device|file>\n"
      << "                      --confirm-serial <SERIAL> --i-understand-this-erases-target\n"
      << "  sectorscrub rescue-and-scrub --src <device> --dst <path> --map <backup.map>\n"
      << "                               --confirm-serial <SERIAL> --i-understand-this-erases-target\n"
      << "                               [--restore]\n\n"
      << "Image options:\n"
      << "  --format raw|container  default raw for a single .img path\n"
      << "  --compress auto|fast|none\n"
      << "  --split-gb N            start a new part after N GiB\n"
      << "  --reserve-gb N          free-space headroom per destination (default 5)\n"
      << "  --manifest PATH         container or raw hash manifest\n"
      << "  --chunk-kb N            override automatic chunk size\n"
      << "  --buffer-mb auto|N      RAM read buffer (default auto, max 12288)\n"
      << "  --skip-kb N             skip after error/slow read\n"
      << "  --max-skip-kb N         skip ceiling (default 65536)\n"
      << "  --slow-ms N             slow-read threshold\n"
      << "  --max-retries N         scrape retries (default 3)\n"
      << "  --retry-delay-ms N      delay between retries (default 250)\n"
      << "  --no-scrape             skip the scrape pass\n"
      << "  --profile auto|manual   default auto\n"
      << "  --log PATH              append bad LBAs\n\n"
      << "Scrub / restore options:\n"
      << "  --image PATH            verified rescue image or container prefix\n"
      << "  --manifest PATH         hash manifest (defaults beside --image)\n"
      << "  --map PATH              completed rescue mapfile\n"
      << "  --allow-file-target     permit image-file targets\n"
      << "  --allow-partial-image   proceed if the map still has bad sectors\n"
      << "  --allow-ssd             permit scrub of SSD/NVMe media\n"
      << "  --patterns LIST         zero,ones,alt,prng or comma list (default zero)\n"
      << "  --verify-mode MODE      immediate | full-pass\n"
      << "  --max-mbps N            bandwidth cap\n"
      << "  --pace-ms N             pause between chunks\n"
      << "  --smart-interval-sec N  SMART poll interval (default 60)\n"
      << "  --max-temp-f N          pause above this temperature (default 118)\n"
      << "  --resume-temp-f N       resume below this temperature (default 110)\n"
      << "  --sector-retries N      per-sector retries (default 3)\n"
      << "  --scrubmap PATH         resumable scrub progress file\n"
      << "  --log PATH              recovered/failed LBA log\n";
}

struct Args {
  std::string cmd;
  std::map<std::string, std::string> kv;
  std::vector<std::string> flags;
};

bool parse_args(int argc, char** argv, Args& out, std::string& error) {
  if (argc < 2) {
    error = "missing subcommand";
    return false;
  }
  out.cmd = argv[1];
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-h" || a == "--help") {
      out.flags.push_back("help");
      continue;
    }
    if (a.rfind("--", 0) != 0) {
      error = "unexpected argument: " + a;
      return false;
    }
    std::string key = a.substr(2);
    std::string val;
    auto eq = key.find('=');
    if (eq != std::string::npos) {
      val = key.substr(eq + 1);
      key = key.substr(0, eq);
      out.kv[key] = val;
      continue;
    }
    const bool boolean =
        key == "verbose" || key == "no-scrape" || key == "i-understand-this-erases-target" ||
        key == "allow-file-target" || key == "allow-partial-image" || key == "restore" ||
        key == "quiet" || key == "allow-ssd";
    if (boolean) {
      out.flags.push_back(key);
      continue;
    }
    if (i + 1 >= argc) {
      error = "missing value for --" + key;
      return false;
    }
    out.kv[key] = argv[++i];
  }
  return true;
}

bool has_flag(const Args& a, const std::string& f) {
  for (const auto& x : a.flags)
    if (x == f) return true;
  return false;
}

bool has_key(const Args& a, const std::string& k) { return a.kv.find(k) != a.kv.end(); }

std::string get(const Args& a, const std::string& k, const std::string& def = "") {
  auto it = a.kv.find(k);
  return it == a.kv.end() ? def : it->second;
}

uint32_t get_u32(const Args& a, const std::string& k, uint32_t def) {
  auto it = a.kv.find(k);
  if (it == a.kv.end()) return def;
  uint64_t v = 0;
  if (!parse_u64(it->second, v)) return def;
  return static_cast<uint32_t>(v);
}

double get_f64(const Args& a, const std::string& k, double def) {
  auto it = a.kv.find(k);
  if (it == a.kv.end()) return def;
  try {
    return std::stod(it->second);
  } catch (...) {
    return def;
  }
}

bool profile_auto(const Args& a) {
  return to_lower_ascii(get(a, "profile", "auto")) != "manual";
}

void apply_profile(const Args& a, const DeviceIdentity& id, SmartReader* smart, ImageOptions* image,
                   ScrubOptions* scrub, int* compress_threads) {
  HardwareSnapshot hw = detect_hardware(id, smart);
  BalancedParams p = balance_params(hw, profile_auto(a));
  if (!has_flag(a, "quiet")) std::cout << format_hardware_profile(hw, p);
  if (image) {
    if (!has_key(a, "chunk-kb")) image->chunk_kb = p.chunk_kb;
    if (!has_key(a, "skip-kb")) image->skip_kb = p.skip_kb;
    if (!has_key(a, "slow-ms")) image->slow_ms = p.slow_ms;
  }
  if (scrub) {
    if (!has_key(a, "chunk-kb")) scrub->chunk_kb = p.chunk_kb;
    if (!has_key(a, "pace-ms")) scrub->pace_ms = p.pace_ms;
  }
  if (compress_threads) *compress_threads = p.compress_threads;
}

WriteGate gate_from_args(const Args& a) {
  WriteGate g;
  g.confirm_serial = get(a, "confirm-serial");
  g.understand_erases = has_flag(a, "i-understand-this-erases-target");
  g.allow_file_target = has_flag(a, "allow-file-target");
  g.require_image = get(a, "image");
  if (g.require_image.empty()) g.require_image = get(a, "require-image");
  g.require_map = get(a, "map");
  if (g.require_map.empty()) g.require_map = get(a, "require-map");
  g.manifest = get(a, "manifest");
  g.allow_partial_image = has_flag(a, "allow-partial-image");
  g.allow_ssd = has_flag(a, "allow-ssd");
  g.require_backup = true;
  return g;
}

ImageOptions image_opts_from_args(const Args& a) {
  ImageOptions o;
  o.chunk_kb = get_u32(a, "chunk-kb", 1024);
  o.skip_kb = get_u32(a, "skip-kb", 4096);
  o.max_skip_kb = get_u32(a, "max-skip-kb", 65536);
  o.slow_ms = get_u32(a, "slow-ms", 2500);
  o.max_retries = get_u32(a, "max-retries", 3);
  o.retry_delay_ms = get_u32(a, "retry-delay-ms", 250);
  o.no_scrape = has_flag(a, "no-scrape");
  o.quiet = has_flag(a, "quiet");
  o.log_path = get(a, "log");
  o.smart_interval_sec = get_u32(a, "smart-interval-sec", 60);
  return o;
}

bool want_container(const Args& a, const std::vector<std::string>& dsts) {
  const std::string fmt = to_lower_ascii(get(a, "format"));
  if (fmt == "container") return true;
  if (fmt == "raw") return false;
  if (has_key(a, "compress") || has_key(a, "split-gb") || dsts.size() > 1) return true;
  if (dsts.size() == 1) {
    std::error_code ec;
    if (fs::is_directory(dsts[0], ec)) return true;
    std::string low = to_lower_ascii(dsts[0]);
    if (low.size() >= 6 && low.substr(low.size() - 6) == ".ssimg") return true;
  }
  return false;
}

int cmd_image(const Args& a) {
  const std::string src = get(a, "src");
  const std::string dst = get(a, "dst");
  const std::string map_path = get(a, "map");
  if (src.empty() || dst.empty() || map_path.empty()) {
    std::cerr << "image requires --src --dst --map\n";
    return 2;
  }
  std::string err;
  OpenRequest sreq;
  sreq.path = src;
  sreq.mode = OpenMode::ReadOnly;
  sreq.unbuffered = true;
  auto src_dev = open_block_device(sreq, err);
  if (!src_dev) {
    std::cerr << err << "\n";
    return 1;
  }

  DeviceSmartReader smart(src, src_dev->identity().index);
  ImageOptions iopt = image_opts_from_args(a);
  int compress_threads = 1;
  apply_profile(a, src_dev->identity(), &smart, &iopt, nullptr, &compress_threads);
  BufferBudget budget;
  std::string budget_err;
  if (!choose_buffer_budget(get(a, "buffer-mb", "auto"), budget, budget_err)) {
    std::cerr << budget_err << "\n";
    return 2;
  }
  iopt.buffer_bytes = budget.bytes;
  iopt.buffer_mib = budget.mib;
  if (!has_flag(a, "quiet")) {
    std::cout << "image buffer:     " << budget.mib << " MiB"
              << (budget.automatic ? " (auto)" : "") << "\n";
  }

  MapFile map;
  if (file_exists(map_path)) {
    if (!map.load(map_path, err)) {
      std::cerr << err << "\n";
      return 1;
    }
    if (map.device_size() != src_dev->size_bytes()) {
      std::cerr << "mapfile size does not match source\n";
      return 1;
    }
    std::cout << "resuming mapfile " << map_path << "\n";
  } else {
    map.reset(src_dev->size_bytes(), src_dev->logical_sector());
  }

  auto dsts = split_csv(dst);
  ImageResult r;
  if (want_container(a, dsts)) {
    ContainerOptions copt;
    copt.chunk_size = iopt.chunk_kb * 1024;
    copt.compress_threads = compress_threads;
    copt.reserve_bytes = static_cast<uint64_t>(get_u32(a, "reserve-gb", 5)) * 1024ULL * 1024ULL * 1024ULL;
    if (has_key(a, "split-gb")) {
      copt.split_bytes = static_cast<uint64_t>(get_u32(a, "split-gb", 0)) * 1024ULL * 1024ULL * 1024ULL;
    }
    CompressMode cm = CompressMode::Auto;
    if (has_key(a, "compress") && !parse_compress_mode(get(a, "compress"), cm)) {
      std::cerr << "unknown --compress mode\n";
      return 2;
    }
    if (!has_key(a, "compress")) cm = CompressMode::Auto;
    copt.compress = cm;
    for (const auto& d : dsts) {
      std::error_code ec;
      if (fs::is_directory(d, ec)) {
        copt.dest_dirs.push_back(d);
      } else {
        fs::path p(d);
        copt.dest_dirs.push_back(p.has_parent_path() ? p.parent_path().string() : ".");
        if (copt.prefix.empty()) copt.prefix = p.filename().string();
      }
    }
    if (copt.prefix.empty()) {
      copt.prefix = fs::path(map_path).stem().string();
      if (copt.prefix.empty()) copt.prefix = "backup";
    }
    copt.manifest_path = get(a, "manifest");
    if (copt.manifest_path.empty()) {
      copt.manifest_path = (fs::path(copt.dest_dirs.front()) / (copt.prefix + ".manifest.json")).string();
    }
    std::vector<DestVolume> plan;
    if (!plan_destinations(copt.dest_dirs, copt.reserve_bytes, 0, plan, err)) {
      std::cerr << err << "\n";
      return 1;
    }
    uint64_t usable = 0;
    for (const auto& v : plan) usable += v.usable_bytes;
    if (usable == 0) {
      std::cerr << "insufficient destination space after reserve margin\n";
      return 1;
    }
    ContainerSink sink(src_dev->size_bytes(), src_dev->logical_sector(), copt);
    if (!sink.open_existing(err)) {
      std::cerr << err << "\n";
      return 1;
    }
    r = run_image_sink(*src_dev, sink, map, map_path, iopt, &smart);
    if (r.ok) std::cout << "manifest " << copt.manifest_path << "\n";
  } else {
    OpenRequest dreq;
    dreq.path = dst;
    dreq.mode = OpenMode::ReadWrite;
    dreq.unbuffered = false;
    dreq.allow_create = true;
    if (!file_exists(dst) || file_size_bytes(dst) < src_dev->size_bytes()) {
      dreq.create_size = src_dev->size_bytes();
    }
    auto dst_dev = open_block_device(dreq, err);
    if (!dst_dev) {
      std::cerr << err << "\n";
      return 1;
    }
    if (dst_dev->size_bytes() < src_dev->size_bytes()) {
      std::cerr << "destination image is smaller than source\n";
      return 1;
    }
    RawDeviceSink sink(*dst_dev);
    sink.set_image_path(dst);
    std::string man = get(a, "manifest");
    if (man.empty()) man = default_manifest_path(dst);
    sink.set_manifest_path(man);
    sink.set_chunk_size(iopt.chunk_kb * 1024);
    r = run_image_sink(*src_dev, sink, map, map_path, iopt, &smart);
    if (r.ok) std::cout << "manifest " << man << "\n";
  }

  if (r.interrupted) {
    std::cerr << "image interrupted; map saved to " << map_path << "\n";
    return 130;
  }
  if (!r.ok) {
    std::cerr << (r.error.empty() ? "image failed" : r.error) << "\n";
    return 1;
  }
  return 0;
}

bool refuse_ssd_if_needed(const Args& a, const DeviceIdentity& id, SmartReader* smart) {
  HardwareSnapshot hw = detect_hardware(id, smart);
  BalancedParams p = balance_params(hw, profile_auto(a));
  if (p.refuse_ssd_scrub && !has_flag(a, "allow-ssd")) {
    std::cerr << "refusing to scrub SSD/NVMe media without --allow-ssd\n";
    return true;
  }
  return false;
}

int cmd_scrub(const Args& a, const std::string& target_override = "") {
  const std::string target = target_override.empty() ? get(a, "target") : target_override;
  if (target.empty()) {
    std::cerr << "scrub requires --target\n";
    return 2;
  }
  WriteGate gate = gate_from_args(a);
  if (gate.require_image.empty() && gate.manifest.empty()) {
    std::cerr << "scrub requires --image or --manifest\n";
    return 2;
  }
  if (gate.require_map.empty()) {
    std::cerr << "scrub requires --map\n";
    return 2;
  }
  std::string err;
  OpenRequest req;
  req.path = target;
  req.mode = OpenMode::ReadWrite;
  req.unbuffered = true;
  auto dev = open_block_device(req, err);
  if (!dev) {
    std::cerr << err << "\n";
    return 1;
  }

  DeviceSmartReader smart(target, dev->identity().index);
  if (refuse_ssd_if_needed(a, dev->identity(), &smart)) return 1;

  ScrubOptions opt;
  opt.chunk_kb = get_u32(a, "chunk-kb", 1024);
  opt.max_mbps = get_u32(a, "max-mbps", 0);
  opt.pace_ms = get_u32(a, "pace-ms", 0);
  opt.smart_interval_sec = get_u32(a, "smart-interval-sec", 60);
  opt.max_temp_f = get_f64(a, "max-temp-f", 118.0);
  opt.resume_temp_f = get_f64(a, "resume-temp-f", 110.0);
  opt.sector_retries = get_u32(a, "sector-retries", 3);
  opt.retry_delay_ms = get_u32(a, "retry-delay-ms", 250);
  opt.patterns = get(a, "patterns", "zero");
  opt.log_path = get(a, "log");
  opt.scrubmap_path = get(a, "scrubmap");
  if (opt.scrubmap_path.empty()) opt.scrubmap_path = target + ".scrubmap";
  opt.quiet = has_flag(a, "quiet");
  opt.gate = gate;
  opt.gate.target_path = target;
  apply_profile(a, dev->identity(), &smart, nullptr, &opt, nullptr);
  const std::string vm = get(a, "verify-mode");
  if (!vm.empty()) {
    opt.verify_mode_set = true;
    if (vm == "full-pass") opt.verify_mode = VerifyMode::FullPass;
    else if (vm == "immediate") opt.verify_mode = VerifyMode::Immediate;
    else {
      std::cerr << "unknown --verify-mode\n";
      return 2;
    }
  }

  ScrubResult r = run_scrub(*dev, opt, &smart);
  if (!r.error.empty() && !r.ok) {
    std::cerr << r.error << "\n";
    return r.interrupted ? 130 : 1;
  }
  return (r.stats.write_errors || r.stats.read_errors || r.stats.mismatch_errors) ? 1 : 0;
}

int cmd_restore(const Args& a, const std::string& target_override = "",
                const std::string& src_override = "") {
  const std::string src = src_override.empty() ? get(a, "src") : src_override;
  const std::string target = target_override.empty() ? get(a, "target") : target_override;
  if (src.empty() || target.empty()) {
    std::cerr << "restore requires --src and --target\n";
    return 2;
  }
  std::string err;
  OpenRequest treq;
  treq.path = target;
  treq.mode = OpenMode::ReadWrite;
  treq.unbuffered = true;
  auto dev = open_block_device(treq, err);
  if (!dev) {
    std::cerr << err << "\n";
    return 1;
  }

  WriteGate gate = gate_from_args(a);
  if (gate.require_image.empty()) gate.require_image = src;
  if (gate.require_map.empty()) {
    // restore can proceed with manifest verification even if map is omitted,
    // but scrub-quality restore still verifies hashes.
    gate.require_backup = false;
  }
  BackupRef ref;
  ref.image = src;
  ref.manifest = get(a, "manifest");
  ref.map = gate.require_map;
  ref.allow_partial = true;
  ImageManifest man;
  std::string man_path = ref.manifest.empty() ? default_manifest_path(src) : ref.manifest;
  if (!file_exists(man_path) && looks_like_container(src)) man_path = src;
  if (!load_manifest(man_path, man, err)) {
    std::cerr << "restore requires a verified manifest: " << err << "\n";
    return 1;
  }
  if (man.source_size != dev->size_bytes()) {
    std::cerr << "manifest size does not match target size\n";
    return 1;
  }
  if (!verify_manifest_payloads(man, err)) {
    std::cerr << err << "\n";
    return 1;
  }
  std::vector<std::string> backup_paths = {src, man_path};
  for (const auto& part : man.parts) backup_paths.push_back(part.path);
  if (ss::backup_on_same_disk(dev->identity(), backup_paths, err)) {
    std::cerr << err << "\n";
    return 1;
  }
  auto img = open_backup_reader(man, src, err);
  if (!img) {
    std::cerr << err << "\n";
    return 1;
  }

  RestoreOptions opt;
  opt.chunk_kb = get_u32(a, "chunk-kb", 1024);
  opt.max_mbps = get_u32(a, "max-mbps", 0);
  opt.pace_ms = get_u32(a, "pace-ms", 0);
  opt.sector_retries = get_u32(a, "sector-retries", 3);
  opt.retry_delay_ms = get_u32(a, "retry-delay-ms", 250);
  opt.log_path = get(a, "log");
  opt.quiet = has_flag(a, "quiet");
  opt.gate = gate;
  opt.gate.require_backup = false;
  opt.gate.require_image.clear();
  opt.gate.require_map.clear();
  opt.gate.manifest.clear();
  DeviceSmartReader smart(target, dev->identity().index);
  apply_profile(a, dev->identity(), &smart, nullptr, nullptr, nullptr);
  RestoreResult r = run_restore(*img, *dev, opt, &smart);
  if (!r.ok) {
    std::cerr << (r.error.empty() ? "restore failed" : r.error) << "\n";
    return r.interrupted ? 130 : 1;
  }
  return 0;
}

int cmd_rescue_and_scrub(const Args& a) {
  const std::string src = get(a, "src");
  if (src.empty() || get(a, "dst").empty() || get(a, "map").empty()) {
    std::cerr << "rescue-and-scrub requires --src --dst --map\n";
    return 2;
  }
  std::cout << "phase 1: image\n";
  int rc = cmd_image(a);
  if (rc != 0) {
    std::cerr << "stopping: image phase failed\n";
    return rc;
  }

  Args scrub_args = a;
  scrub_args.kv["target"] = src;
  auto dsts = split_csv(get(a, "dst"));
  if (want_container(a, dsts)) {
    std::string prefix = dsts[0];
    std::error_code ec;
    if (fs::is_directory(dsts[0], ec)) {
      prefix = (fs::path(dsts[0]) / fs::path(get(a, "map")).stem()).string();
    }
    scrub_args.kv["image"] = prefix;
    if (get(scrub_args, "manifest").empty()) {
      scrub_args.kv["manifest"] = default_manifest_path(prefix);
      if (fs::is_directory(dsts[0], ec)) {
        scrub_args.kv["manifest"] =
            (fs::path(dsts[0]) / (fs::path(get(a, "map")).stem().string() + ".manifest.json")).string();
      }
    }
  } else {
    scrub_args.kv["image"] = get(a, "dst");
  }
  scrub_args.kv["map"] = get(a, "map");
  std::cout << "phase 2: scrub\n";
  rc = cmd_scrub(scrub_args, src);
  if (rc != 0) {
    std::cerr << "stopping: scrub phase failed\n";
    return rc;
  }

  if (has_flag(a, "restore")) {
    std::cout << "phase 3: restore\n";
    rc = cmd_restore(a, src, scrub_args.kv["image"]);
    if (rc != 0) {
      std::cerr << "stopping: restore phase failed\n";
      return rc;
    }
  }
  return 0;
}

}  // namespace

int run_cli(int argc, char** argv) {
  install_interrupt_handler();
  Args args;
  std::string error;
  if (argc >= 2 && (std::string(argv[1]) == "-h" || std::string(argv[1]) == "--help")) {
    print_help();
    return 0;
  }
  if (!parse_args(argc, argv, args, error)) {
    std::cerr << error << "\n";
    print_help();
    return 2;
  }
  if (has_flag(args, "help")) {
    print_help();
    return 0;
  }
  if (args.cmd == "list") return run_list(has_flag(args, "verbose"));
  if (args.cmd == "image") return cmd_image(args);
  if (args.cmd == "scrub") return cmd_scrub(args);
  if (args.cmd == "restore") return cmd_restore(args);
  if (args.cmd == "rescue-and-scrub") return cmd_rescue_and_scrub(args);
  std::cerr << "unknown subcommand: " << args.cmd << "\n";
  print_help();
  return 2;
}

}  // namespace ss
