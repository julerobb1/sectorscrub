#include "container.hpp"

#include "json.hpp"
#include "lz4.hpp"
#include "sha256.hpp"
#include "space.hpp"
#include "util.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <atomic>
#include <sstream>
#include <thread>

namespace ss {
namespace fs = std::filesystem;

namespace {

constexpr char kPartMagic[8] = {'S', 'S', 'I', 'M', 'G', '1', '\0', '\0'};

std::string part_name(const std::string& prefix, uint32_t index) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), ".%03u", index);
  return prefix + buf;
}

bool read_file_bytes(const std::string& path, uint64_t offset, void* buf, size_t len) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  in.seekg(static_cast<std::streamoff>(offset));
  in.read(static_cast<char*>(buf), static_cast<std::streamsize>(len));
  return static_cast<size_t>(in.gcount()) == len;
}

}  // namespace

bool parse_compress_mode(const std::string& s, CompressMode& out) {
  std::string v = to_lower_ascii(s);
  if (v == "auto") {
    out = CompressMode::Auto;
    return true;
  }
  if (v == "fast") {
    out = CompressMode::Fast;
    return true;
  }
  if (v == "none") {
    out = CompressMode::None;
    return true;
  }
  return false;
}

const char* compress_mode_name(CompressMode m) {
  switch (m) {
    case CompressMode::Auto: return "auto";
    case CompressMode::Fast: return "fast";
    case CompressMode::None: return "none";
  }
  return "auto";
}

std::vector<std::string> split_csv(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == ',') {
      cur = trim_copy(cur);
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  cur = trim_copy(cur);
  if (!cur.empty()) out.push_back(cur);
  return out;
}

std::string default_manifest_path(const std::string& image_or_prefix) {
  if (image_or_prefix.size() >= 14 &&
      image_or_prefix.substr(image_or_prefix.size() - 14) == ".manifest.json") {
    return image_or_prefix;
  }
  return image_or_prefix + ".manifest.json";
}

bool looks_like_container(const std::string& path) {
  std::string p = to_lower_ascii(path);
  if (p.find(".manifest.json") != std::string::npos) return true;
  if (p.size() >= 6 && p.substr(p.size() - 6) == ".ssimg") return true;
  std::string man = default_manifest_path(path);
  if (!file_exists(man)) return false;
  ImageManifest m;
  std::string err;
  return load_manifest(man, m, err) && !m.raw_image;
}

bool save_manifest(const std::string& path, const ImageManifest& m, std::string& error) {
  std::ostringstream os;
  os << "{\n";
  os << "  \"format\": \"" << json_escape(m.format) << "\",\n";
  os << "  \"version\": " << m.version << ",\n";
  os << "  \"raw_image\": " << (m.raw_image ? "true" : "false") << ",\n";
  os << "  \"raw_path\": \"" << json_escape(m.raw_path) << "\",\n";
  os << "  \"source_size\": " << m.source_size << ",\n";
  os << "  \"source_serial\": \"" << json_escape(m.source_serial) << "\",\n";
  os << "  \"source_model\": \"" << json_escape(m.source_model) << "\",\n";
  os << "  \"logical_sector\": " << m.logical_sector << ",\n";
  os << "  \"chunk_size\": " << m.chunk_size << ",\n";
  os << "  \"compress\": \"" << json_escape(m.compress) << "\",\n";
  os << "  \"data_sha256\": \"" << json_escape(m.data_sha256) << "\",\n";
  os << "  \"parts\": [\n";
  for (size_t i = 0; i < m.parts.size(); ++i) {
    const auto& p = m.parts[i];
    os << "    {\"index\": " << p.index << ", \"path\": \"" << json_escape(p.path)
       << "\", \"size\": " << p.size << "}";
    os << (i + 1 < m.parts.size() ? ",\n" : "\n");
  }
  os << "  ],\n  \"chunks\": [\n";
  for (size_t i = 0; i < m.chunks.size(); ++i) {
    const auto& c = m.chunks[i];
    os << "    {\"index\": " << c.index << ", \"offset\": " << c.offset
       << ", \"raw_size\": " << c.raw_size << ", \"stored_size\": " << c.stored_size
       << ", \"kind\": " << static_cast<uint32_t>(c.kind) << ", \"sha256\": \"" << c.sha256
       << "\", \"part\": " << c.part << ", \"part_offset\": " << c.part_offset << "}";
    os << (i + 1 < m.chunks.size() ? ",\n" : "\n");
  }
  os << "  ]\n}\n";
  if (!write_atomic(path, os.str())) {
    error = "failed to write manifest: " + path;
    return false;
  }
  return true;
}

bool load_manifest(const std::string& path, ImageManifest& out, std::string& error) {
  std::string json;
  if (!read_text_file(path, json)) {
    error = "cannot read manifest: " + path;
    return false;
  }
  out = ImageManifest{};
  json_get_string(json, "format", out.format);
  uint64_t v = 0;
  if (json_get_u64(json, "version", v)) out.version = static_cast<int>(v);
  if (json_get_u64(json, "source_size", v)) out.source_size = v;
  json_get_string(json, "source_serial", out.source_serial);
  json_get_string(json, "source_model", out.source_model);
  if (json_get_u64(json, "logical_sector", v)) out.logical_sector = static_cast<uint32_t>(v);
  if (json_get_u64(json, "chunk_size", v)) out.chunk_size = static_cast<uint32_t>(v);
  json_get_string(json, "compress", out.compress);
  json_get_string(json, "data_sha256", out.data_sha256);
  json_get_string(json, "raw_path", out.raw_path);
  out.raw_image = json.find("\"raw_image\": true") != std::string::npos ||
                  json.find("\"raw_image\":true") != std::string::npos;
  for (const auto& obj : json_get_object_array(json, "parts")) {
    PartRecord p;
    if (json_get_u64(obj, "index", v)) p.index = static_cast<uint32_t>(v);
    json_get_string(obj, "path", p.path);
    json_get_u64(obj, "size", p.size);
    out.parts.push_back(p);
  }
  for (const auto& obj : json_get_object_array(json, "chunks")) {
    ChunkRecord c;
    json_get_u64(obj, "index", c.index);
    json_get_u64(obj, "offset", c.offset);
    if (json_get_u64(obj, "raw_size", v)) c.raw_size = static_cast<uint32_t>(v);
    if (json_get_u64(obj, "stored_size", v)) c.stored_size = static_cast<uint32_t>(v);
    if (json_get_u64(obj, "kind", v)) c.kind = static_cast<ChunkKind>(v);
    json_get_string(obj, "sha256", c.sha256);
    if (json_get_u64(obj, "part", v)) c.part = static_cast<uint32_t>(v);
    json_get_u64(obj, "part_offset", c.part_offset);
    out.chunks.push_back(c);
  }
  if (out.source_size == 0 || out.chunk_size == 0) {
    error = "manifest is missing source_size or chunk_size";
    return false;
  }
  return true;
}

bool write_raw_manifest(const std::string& image_path, const std::string& manifest_path,
                        const DeviceIdentity& src, uint32_t chunk_size, std::string& error) {
  std::ifstream in(image_path, std::ios::binary);
  if (!in) {
    error = "cannot open image for hashing: " + image_path;
    return false;
  }
  ImageManifest m;
  m.format = "sectorscrub-raw";
  m.raw_image = true;
  m.raw_path = absolute_path(image_path);
  m.source_size = src.size_bytes;
  m.source_serial = src.serial;
  m.source_model = src.model;
  m.logical_sector = src.logical_sector;
  m.chunk_size = chunk_size ? chunk_size : 1024 * 1024;
  m.compress = "none";
  Sha256 overall;
  std::vector<uint8_t> buf(m.chunk_size);
  uint64_t offset = 0;
  uint64_t index = 0;
  while (offset < m.source_size) {
    uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(m.chunk_size, m.source_size - offset));
    in.read(reinterpret_cast<char*>(buf.data()), n);
    if (static_cast<uint32_t>(in.gcount()) != n) {
      error = "short read while hashing image";
      return false;
    }
    overall.update(buf.data(), n);
    ChunkRecord c;
    c.index = index++;
    c.offset = offset;
    c.raw_size = n;
    c.stored_size = n;
    c.kind = chunk_is_zero(buf.data(), n) ? ChunkKind::Zero : ChunkKind::Raw;
    c.sha256 = sha256_hex(buf.data(), n);
    c.part = 0;
    c.part_offset = offset;
    m.chunks.push_back(c);
    offset += n;
  }
  m.data_sha256 = overall.finish_hex();
  PartRecord p;
  p.index = 0;
  p.path = m.raw_path;
  p.size = file_size_bytes(image_path);
  m.parts.push_back(p);
  return save_manifest(manifest_path, m, error);
}

bool verify_manifest_payloads(const ImageManifest& m, std::string& error) {
  Sha256 overall;
  std::vector<uint8_t> raw;
  std::vector<uint8_t> stored;
  for (const auto& c : m.chunks) {
    raw.assign(c.raw_size, 0);
    if (m.raw_image) {
      const std::string& path = m.parts.empty() ? m.raw_path : m.parts[0].path;
      if (!read_file_bytes(path, c.offset, raw.data(), c.raw_size)) {
        error = "cannot read raw image chunk " + std::to_string(c.index);
        return false;
      }
    } else if (c.kind != ChunkKind::Zero) {
      if (c.part >= m.parts.size()) {
        error = "chunk refers to missing part";
        return false;
      }
      stored.resize(c.stored_size);
      if (c.stored_size &&
          !read_file_bytes(m.parts[c.part].path, c.part_offset, stored.data(), c.stored_size)) {
        error = "cannot read container chunk " + std::to_string(c.index);
        return false;
      }
      if (c.kind == ChunkKind::Raw) {
        if (c.stored_size != c.raw_size) {
          error = "raw chunk size mismatch";
          return false;
        }
        std::memcpy(raw.data(), stored.data(), c.raw_size);
      } else if (c.kind == ChunkKind::Lz4) {
        if (!lz4_decompress(stored.data(), stored.size(), raw.data(), raw.size())) {
          error = "lz4 decompress failed for chunk " + std::to_string(c.index);
          return false;
        }
      } else {
        error = "unknown chunk kind";
        return false;
      }
    }
    const std::string hex = sha256_hex(raw.data(), raw.size());
    if (hex != c.sha256) {
      error = "SHA-256 mismatch for chunk " + std::to_string(c.index);
      return false;
    }
    overall.update(raw.data(), raw.size());
  }
  if (!m.data_sha256.empty() && overall.finish_hex() != m.data_sha256) {
    error = "SHA-256 mismatch for overall image data";
    return false;
  }
  return true;
}

bool RawDeviceSink::write(uint64_t offset, const void* buf, size_t len, std::string& error) {
  double ms = 0;
  if (!dev_.write(offset, buf, len, &ms)) {
    error = "destination write failed";
    return false;
  }
  return true;
}

bool RawDeviceSink::flush(std::string& error) {
  if (!dev_.flush()) {
    error = "destination flush failed";
    return false;
  }
  return true;
}

bool RawDeviceSink::finalize(const MapFile&, const DeviceIdentity& src, std::string& error) {
  if (!flush(error)) return false;
  if (manifest_path_.empty() || image_path_.empty()) return true;
  return write_raw_manifest(image_path_, manifest_path_, src, chunk_size_, error);
}

ContainerSink::ContainerSink(uint64_t source_size, uint32_t sector, ContainerOptions opt)
    : source_size_(source_size), sector_(sector ? sector : 512), opt_(std::move(opt)) {
  if (opt_.chunk_size < sector_) opt_.chunk_size = sector_;
  const uint64_t nchunks = (source_size_ + opt_.chunk_size - 1) / opt_.chunk_size;
  dirty_.resize(static_cast<size_t>(nchunks));
  dest_written_.assign(opt_.dest_dirs.size(), 0);
  manifest_.source_size = source_size_;
  manifest_.logical_sector = sector_;
  manifest_.chunk_size = opt_.chunk_size;
  manifest_.compress = compress_mode_name(opt_.compress);
  manifest_.format = "sectorscrub-container";
}

ContainerSink::~ContainerSink() = default;

bool ContainerSink::ensure_dirs(std::string& error) {
  for (const auto& d : opt_.dest_dirs) {
    std::error_code ec;
    fs::create_directories(d, ec);
    if (ec) {
      error = "cannot create destination directory: " + d;
      return false;
    }
  }
  if (opt_.dest_dirs.empty()) {
    error = "no destination directories";
    return false;
  }
  return true;
}

bool ContainerSink::open_existing(std::string& error) {
  if (!file_exists(opt_.manifest_path)) return true;
  if (!load_manifest(opt_.manifest_path, manifest_, error)) return false;
  if (manifest_.source_size != source_size_) {
    error = "existing manifest size does not match source";
    return false;
  }
  if (!manifest_.parts.empty()) {
    current_part_ = manifest_.parts.back().index;
    current_part_size_ = manifest_.parts.back().size;
  }
  return true;
}

ContainerSink::DirtyChunk& ContainerSink::chunk_slot(uint64_t index) {
  auto& slot = dirty_[static_cast<size_t>(index)];
  if (slot.data.empty()) {
    uint64_t offset = index * opt_.chunk_size;
    uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(opt_.chunk_size, source_size_ - offset));
    slot.data.assign(n, 0);
    slot.written.assign(n, 0);
  }
  return slot;
}

bool ContainerSink::write(uint64_t offset, const void* buf, size_t len, std::string& error) {
  if (offset + len > source_size_) {
    error = "container write past end of source";
    return false;
  }
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  uint64_t done = 0;
  while (done < len) {
    uint64_t abs = offset + done;
    uint64_t index = abs / opt_.chunk_size;
    uint64_t inner = abs % opt_.chunk_size;
    auto& slot = chunk_slot(index);
    size_t n = static_cast<size_t>(std::min<uint64_t>(len - done, slot.data.size() - inner));
    std::memcpy(slot.data.data() + inner, p + done, n);
    std::memset(slot.written.data() + inner, 1, n);
    slot.dirty = true;
    done += n;
  }
  return true;
}

bool ContainerSink::choose_part(uint64_t need, std::string& error) {
  if (!ensure_dirs(error)) return false;
  if (dest_written_.size() != opt_.dest_dirs.size()) dest_written_.assign(opt_.dest_dirs.size(), 0);
  auto usable = [&](size_t i) -> uint64_t {
    uint64_t freeb = query_free_bytes(opt_.dest_dirs[i]);
    uint64_t used = i < dest_written_.size() ? dest_written_[i] : 0;
    if (freeb > used) freeb -= used;
    else freeb = 0;
    return freeb > opt_.reserve_bytes ? freeb - opt_.reserve_bytes : 0;
  };

  auto create_part = [&](size_t dest, uint32_t index) -> bool {
    current_dest_ = dest;
    current_part_ = index;
    PartRecord p;
    p.index = index;
    p.path = part_name((fs::path(opt_.dest_dirs[dest]) / opt_.prefix).string(), index);
    std::ofstream out(p.path, std::ios::binary | std::ios::trunc);
    if (!out) {
      error = "cannot create part " + p.path;
      return false;
    }
    out.write(kPartMagic, 8);
    p.size = 8;
    manifest_.parts.push_back(p);
    current_part_size_ = 8;
    return true;
  };

  if (manifest_.parts.empty()) {
    for (size_t i = 0; i < opt_.dest_dirs.size(); ++i) {
      if (usable(i) >= need + 8) return create_part(i, 0);
    }
    error = "destination volumes are out of space after reserve margin";
    return false;
  }

  const bool split = opt_.split_bytes > 0 && current_part_size_ + need > opt_.split_bytes;
  if (!split && usable(current_dest_) >= need) return true;

  for (size_t step = 1; step <= opt_.dest_dirs.size(); ++step) {
    size_t i = (current_dest_ + step) % opt_.dest_dirs.size();
    if (usable(i) < need + 8) continue;
    return create_part(i, manifest_.parts.back().index + 1);
  }
  if (!split && usable(current_dest_) >= need) return true;
  error = "destination volumes are out of space after reserve margin";
  return false;
}

bool ContainerSink::append_record(const ChunkRecord& rec, const uint8_t* payload, std::string& error) {
  const uint64_t need = 32 + rec.stored_size;
  if (!choose_part(need, error)) return false;
  auto& part = manifest_.parts.back();
  std::ofstream out(part.path, std::ios::binary | std::ios::app);
  if (!out) {
    error = "cannot append to " + part.path;
    return false;
  }
  uint32_t hdr[4] = {static_cast<uint32_t>(rec.kind), rec.raw_size, rec.stored_size, rec.part};
  uint64_t index = rec.index;
  uint64_t offset = rec.offset;
  out.write(reinterpret_cast<char*>(&index), 8);
  out.write(reinterpret_cast<char*>(&offset), 8);
  out.write(reinterpret_cast<char*>(hdr), 16);
  if (rec.stored_size && payload) {
    out.write(reinterpret_cast<const char*>(payload), rec.stored_size);
  }
  if (!out) {
    error = "failed writing chunk payload";
    return false;
  }
  current_part_size_ += need;
  part.size = current_part_size_;
  if (current_dest_ < dest_written_.size()) dest_written_[current_dest_] += need;
  return true;
}

ContainerSink::EncodedChunk ContainerSink::encode_chunk(uint64_t index) {
  auto& slot = chunk_slot(index);
  const uint8_t* data = slot.data.data();
  uint32_t n = static_cast<uint32_t>(slot.data.size());
  EncodedChunk out;
  out.rec.index = index;
  out.rec.offset = index * opt_.chunk_size;
  out.rec.raw_size = n;
  out.rec.sha256 = sha256_hex(data, n);
  if (chunk_is_zero(data, n)) {
    out.rec.kind = ChunkKind::Zero;
    out.rec.stored_size = 0;
  } else {
    bool try_lz4 = opt_.compress != CompressMode::None;
    if (opt_.compress == CompressMode::Auto && chunk_looks_incompressible(data, n)) try_lz4 = false;
    if (try_lz4) out.payload = lz4_compress(data, n);
    if (!out.payload.empty()) {
      out.rec.kind = ChunkKind::Lz4;
      out.rec.stored_size = static_cast<uint32_t>(out.payload.size());
    } else {
      out.rec.kind = ChunkKind::Raw;
      out.rec.stored_size = n;
      out.payload.assign(data, data + n);
    }
  }
  return out;
}

bool ContainerSink::store_chunk(uint64_t index, std::string& error) {
  return store_chunks({index}, error);
}

bool ContainerSink::store_chunks(const std::vector<uint64_t>& indices, std::string& error) {
  if (indices.empty()) return true;
  std::vector<EncodedChunk> encoded(indices.size());
  int threads = opt_.compress_threads;
  if (threads < 1) threads = 1;
  if (threads > 4) threads = 4;
  if (threads == 1 || indices.size() == 1) {
    for (size_t i = 0; i < indices.size(); ++i) encoded[i] = encode_chunk(indices[i]);
  } else {
    std::atomic<size_t> next{0};
    auto worker = [&]() {
      while (true) {
        size_t i = next.fetch_add(1);
        if (i >= indices.size()) break;
        encoded[i] = encode_chunk(indices[i]);
      }
    };
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t) pool.emplace_back(worker);
    for (auto& th : pool) th.join();
  }
  for (size_t i = 0; i < indices.size(); ++i) {
    auto& rec = encoded[i].rec;
    rec.part = current_part_;
    if (!append_record(rec, encoded[i].payload.empty() ? nullptr : encoded[i].payload.data(), error)) {
      return false;
    }
    rec.part = manifest_.parts.back().index;
    rec.part_offset = manifest_.parts.back().size - rec.stored_size;
    bool replaced = false;
    for (auto& old : manifest_.chunks) {
      if (old.index == rec.index) {
        old = rec;
        replaced = true;
        break;
      }
    }
    if (!replaced) manifest_.chunks.push_back(rec);
    dirty_[static_cast<size_t>(rec.index)].dirty = false;
  }
  return true;
}

bool ContainerSink::save_manifest(std::string& error) {
  std::sort(manifest_.chunks.begin(), manifest_.chunks.end(),
            [](const ChunkRecord& a, const ChunkRecord& b) { return a.index < b.index; });
  return ss::save_manifest(opt_.manifest_path, manifest_, error);
}

bool ContainerSink::flush(std::string& error) {
  if (!ensure_dirs(error)) return false;
  std::vector<uint64_t> dirty;
  for (uint64_t i = 0; i < dirty_.size(); ++i) {
    if (dirty_[static_cast<size_t>(i)].dirty) dirty.push_back(i);
  }
  if (!store_chunks(dirty, error)) return false;
  return save_manifest(error);
}

bool ContainerSink::finalize(const MapFile&, const DeviceIdentity& src, std::string& error) {
  manifest_.source_serial = src.serial;
  manifest_.source_model = src.model;
  if (!ensure_dirs(error)) return false;
  std::vector<uint64_t> pending;
  for (uint64_t i = 0; i < dirty_.size(); ++i) {
    bool have = false;
    for (const auto& c : manifest_.chunks) {
      if (c.index == i) {
        have = true;
        break;
      }
    }
    if (dirty_[static_cast<size_t>(i)].dirty || !have) {
      if (dirty_[static_cast<size_t>(i)].data.empty()) chunk_slot(i);
      pending.push_back(i);
    }
  }
  if (!store_chunks(pending, error)) return false;
  ContainerReader reader;
  if (!reader.open(manifest_, error)) return false;
  Sha256 all;
  std::vector<uint8_t> buf(opt_.chunk_size);
  std::sort(manifest_.chunks.begin(), manifest_.chunks.end(),
            [](const ChunkRecord& a, const ChunkRecord& b) { return a.index < b.index; });
  for (const auto& c : manifest_.chunks) {
    double ms = 0;
    if (!reader.read(c.offset, buf.data(), c.raw_size, &ms)) {
      error = "failed to re-read chunk during finalize";
      return false;
    }
    all.update(buf.data(), c.raw_size);
  }
  manifest_.data_sha256 = all.finish_hex();
  if (!verify_manifest_payloads(manifest_, error)) return false;
  return save_manifest(error);
}

bool ContainerReader::open(const ImageManifest& manifest, std::string& error) {
  manifest_ = manifest;
  id_.path = manifest.parts.empty() ? manifest.raw_path : manifest.parts.front().path;
  id_.model = manifest.source_model;
  id_.serial = manifest.source_serial;
  id_.bus = "container";
  id_.size_bytes = manifest.source_size;
  id_.logical_sector = manifest.logical_sector;
  id_.physical_sector = manifest.logical_sector;
  id_.is_file = true;
  cache_.assign(manifest.chunk_size, 0);
  cache_index_ = UINT64_MAX;
  if (manifest.chunks.empty()) {
    error = "manifest has no chunks";
    return false;
  }
  return true;
}

bool ContainerReader::load_chunk(uint64_t index, std::string& error) {
  if (cache_index_ == index) return true;
  const ChunkRecord* rec = nullptr;
  for (const auto& c : manifest_.chunks) {
    if (c.index == index) {
      rec = &c;
      break;
    }
  }
  if (!rec) {
    error = "missing chunk " + std::to_string(index);
    return false;
  }
  cache_.assign(rec->raw_size, 0);
  if (rec->kind == ChunkKind::Zero) {
    cache_index_ = index;
    return true;
  }
  if (manifest_.raw_image) {
    const std::string& path = manifest_.parts.empty() ? manifest_.raw_path : manifest_.parts[0].path;
    if (!read_file_bytes(path, rec->offset, cache_.data(), rec->raw_size)) {
      error = "cannot read raw chunk";
      return false;
    }
    cache_index_ = index;
    return true;
  }
  if (rec->part >= manifest_.parts.size()) {
    error = "chunk part out of range";
    return false;
  }
  std::vector<uint8_t> stored(rec->stored_size);
  if (rec->stored_size &&
      !read_file_bytes(manifest_.parts[rec->part].path, rec->part_offset, stored.data(),
                       rec->stored_size)) {
    error = "cannot read stored chunk";
    return false;
  }
  if (rec->kind == ChunkKind::Raw) {
    if (stored.size() != cache_.size()) {
      error = "raw stored size mismatch";
      return false;
    }
    cache_ = std::move(stored);
  } else if (!lz4_decompress(stored.data(), stored.size(), cache_.data(), cache_.size())) {
    error = "lz4 decompress failed";
    return false;
  }
  cache_index_ = index;
  return true;
}

bool ContainerReader::read(uint64_t offset, void* buf, size_t len, double* elapsed_ms) {
  const double t0 = monotonic_seconds();
  if (offset + len > id_.size_bytes) return false;
  uint8_t* out = static_cast<uint8_t*>(buf);
  uint64_t done = 0;
  std::string err;
  while (done < len) {
    uint64_t abs = offset + done;
    uint64_t index = abs / manifest_.chunk_size;
    uint64_t inner = abs % manifest_.chunk_size;
    if (!load_chunk(index, err)) return false;
    size_t n = static_cast<size_t>(std::min<uint64_t>(len - done, cache_.size() - inner));
    std::memcpy(out + done, cache_.data() + inner, n);
    done += n;
  }
  if (elapsed_ms) *elapsed_ms = (monotonic_seconds() - t0) * 1000.0;
  return true;
}

}  // namespace ss
