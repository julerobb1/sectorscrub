#include "mapfile.hpp"

#include "util.hpp"

#include <algorithm>
#include <sstream>

namespace ss {

void MapFile::reset(uint64_t device_size, uint32_t sector_size) {
  device_size_ = device_size;
  sector_size_ = sector_size ? sector_size : 512;
  current_pos_ = 0;
  current_status_ = MapStatus::Untried;
  extents_.clear();
  if (device_size_ > 0) {
    extents_.push_back(Extent{0, device_size_, MapStatus::Untried});
  }
}

void MapFile::set_current(uint64_t pos, MapStatus st) {
  current_pos_ = pos;
  current_status_ = st;
}

void MapFile::clip_range(uint64_t& pos, uint64_t& size) const {
  if (pos >= device_size_) {
    size = 0;
    return;
  }
  if (pos + size < pos || pos + size > device_size_) {
    size = device_size_ - pos;
  }
}

void MapFile::merge() {
  if (extents_.empty()) return;
  std::vector<Extent> merged;
  merged.reserve(extents_.size());
  for (const auto& e : extents_) {
    if (e.size == 0) continue;
    if (!merged.empty() && merged.back().status == e.status &&
        merged.back().pos + merged.back().size == e.pos) {
      merged.back().size += e.size;
    } else {
      merged.push_back(e);
    }
  }
  extents_.swap(merged);
}

void MapFile::set_range(uint64_t pos, uint64_t size, MapStatus status) {
  clip_range(pos, size);
  if (size == 0 || extents_.empty()) return;
  const uint64_t end = pos + size;
  std::vector<Extent> next;
  next.reserve(extents_.size() + 2);
  for (const auto& e : extents_) {
    const uint64_t e_end = e.pos + e.size;
    if (e_end <= pos || e.pos >= end) {
      next.push_back(e);
      continue;
    }
    if (e.pos < pos) {
      next.push_back(Extent{e.pos, pos - e.pos, e.status});
    }
    const uint64_t mid_pos = std::max(e.pos, pos);
    const uint64_t mid_end = std::min(e_end, end);
    next.push_back(Extent{mid_pos, mid_end - mid_pos, status});
    if (e_end > end) {
      next.push_back(Extent{end, e_end - end, e.status});
    }
  }
  extents_.swap(next);
  merge();
}

MapStatus MapFile::status_at(uint64_t pos) const {
  for (const auto& e : extents_) {
    if (pos >= e.pos && pos < e.pos + e.size) return e.status;
  }
  return MapStatus::Untried;
}

bool MapFile::find_first(MapStatus status, uint64_t from, Extent& out) const {
  for (const auto& e : extents_) {
    if (e.status != status) continue;
    const uint64_t e_end = e.pos + e.size;
    if (e_end <= from) continue;
    out.pos = std::max(e.pos, from);
    out.size = e_end - out.pos;
    out.status = e.status;
    return true;
  }
  for (const auto& e : extents_) {
    if (e.status != status) continue;
    if (e.pos >= from) continue;
    out = e;
    return true;
  }
  return false;
}

std::vector<Extent> MapFile::extents_with(MapStatus status) const {
  std::vector<Extent> out;
  for (const auto& e : extents_) {
    if (e.status == status) out.push_back(e);
  }
  return out;
}

uint64_t MapFile::bytes_in(MapStatus status) const {
  uint64_t n = 0;
  for (const auto& e : extents_) {
    if (e.status == status) n += e.size;
  }
  return n;
}

uint64_t MapFile::sector_count(MapStatus status) const {
  if (sector_size_ == 0) return 0;
  return bytes_in(status) / sector_size_;
}

uint64_t MapFile::total_sectors() const {
  if (sector_size_ == 0) return 0;
  return device_size_ / sector_size_;
}

bool MapFile::covers_device() const {
  if (device_size_ == 0) return extents_.empty();
  uint64_t expect = 0;
  for (const auto& e : extents_) {
    if (e.pos != expect || e.size == 0) return false;
    expect += e.size;
  }
  return expect == device_size_;
}

std::string MapFile::serialize() const {
  std::ostringstream os;
  os << "# sectorscrub mapfile version 1\n";
  os << "# sector_size " << sector_size_ << "\n";
  os << "# device_size " << format_hex(device_size_) << "\n";
  os << "# current_pos current_status\n";
  os << format_hex(current_pos_, 12) << "     " << static_cast<char>(current_status_) << "\n";
  os << "#          pos              size  status\n";
  for (const auto& e : extents_) {
    os << format_hex(e.pos, 12) << "  " << format_hex(e.size, 12) << "  "
       << static_cast<char>(e.status) << "\n";
  }
  return os.str();
}

bool MapFile::save_atomic(const std::string& path, std::string& error) const {
  if (!write_atomic(path, serialize())) {
    error = "failed to write mapfile: " + path;
    return false;
  }
  return true;
}

bool MapFile::load(const std::string& path, std::string& error) {
  std::string text;
  if (!read_text_file(path, text)) {
    error = "cannot read mapfile: " + path;
    return false;
  }
  std::istringstream in(text);
  std::string line;
  uint32_t sector = 512;
  uint64_t dev_size = 0;
  uint64_t cur_pos = 0;
  MapStatus cur_st = MapStatus::Untried;
  bool saw_current = false;
  std::vector<Extent> loaded;

  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    line = trim_copy(line);
    if (line.empty()) continue;
    if (line[0] == '#') {
      std::istringstream hs(line.substr(1));
      std::string key;
      hs >> key;
      if (key == "sector_size") {
        uint64_t v = 0;
        if (hs >> v) sector = static_cast<uint32_t>(v);
      } else if (key == "device_size") {
        std::string v;
        if (hs >> v) parse_u64(v, dev_size);
      }
      continue;
    }
    std::istringstream ls(line);
    std::string a, b, c;
    ls >> a >> b;
    if (!(ls >> c)) {
      // current_pos current_status
      uint64_t pos = 0;
      if (!parse_u64(a, pos) || b.size() != 1) {
        error = "invalid mapfile current line: " + line;
        return false;
      }
      MapStatus st;
      if (!parse_map_status(b[0], st)) {
        error = "invalid mapfile status: " + b;
        return false;
      }
      cur_pos = pos;
      cur_st = st;
      saw_current = true;
      continue;
    }
    uint64_t pos = 0, size = 0;
    if (!parse_u64(a, pos) || !parse_u64(b, size) || c.size() != 1) {
      error = "invalid mapfile extent: " + line;
      return false;
    }
    MapStatus st;
    if (!parse_map_status(c[0], st)) {
      error = "invalid mapfile status: " + c;
      return false;
    }
    loaded.push_back(Extent{pos, size, st});
  }

  if (loaded.empty()) {
    error = "mapfile has no extents: " + path;
    return false;
  }
  std::sort(loaded.begin(), loaded.end(),
            [](const Extent& x, const Extent& y) { return x.pos < y.pos; });
  uint64_t expect = 0;
  for (const auto& e : loaded) {
    if (e.pos != expect) {
      error = "mapfile extents are not contiguous";
      return false;
    }
    expect += e.size;
  }
  if (dev_size == 0) dev_size = expect;
  if (expect != dev_size) {
    error = "mapfile size does not match extent coverage";
    return false;
  }

  device_size_ = dev_size;
  sector_size_ = sector;
  extents_.swap(loaded);
  merge();
  current_pos_ = saw_current ? cur_pos : 0;
  current_status_ = cur_st;
  return true;
}

}  // namespace ss
