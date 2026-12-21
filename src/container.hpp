#pragma once

#include "device.hpp"
#include "mapfile.hpp"
#include "types.hpp"

#include <cstdint>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace ss {

enum class CompressMode {
  Auto,
  Fast,
  None,
};

enum class ChunkKind : uint32_t {
  Zero = 0,
  Raw = 1,
  Lz4 = 2,
};

struct ChunkRecord {
  uint64_t index = 0;
  uint64_t offset = 0;
  uint32_t raw_size = 0;
  uint32_t stored_size = 0;
  ChunkKind kind = ChunkKind::Raw;
  std::string sha256;
  uint32_t part = 0;
  uint64_t part_offset = 0;
};

struct PartRecord {
  uint32_t index = 0;
  std::string path;
  uint64_t size = 0;
};

struct ImageManifest {
  std::string format = "sectorscrub-container";
  int version = 1;
  uint64_t source_size = 0;
  std::string source_serial;
  std::string source_model;
  uint32_t logical_sector = 512;
  uint32_t chunk_size = 1024 * 1024;
  std::string compress = "auto";
  std::string data_sha256;
  std::vector<ChunkRecord> chunks;
  std::vector<PartRecord> parts;
  bool raw_image = false;
  std::string raw_path;
};

class ImageSink {
 public:
  virtual ~ImageSink() = default;
  virtual uint64_t size_bytes() const = 0;
  virtual bool write(uint64_t offset, const void* buf, size_t len, std::string& error) = 0;
  virtual bool flush(std::string& error) = 0;
  virtual bool finalize(const MapFile& map, const DeviceIdentity& src, std::string& error) = 0;
  virtual uint64_t resident_bytes() const { return 0; }
};

class RawDeviceSink : public ImageSink {
 public:
  explicit RawDeviceSink(BlockDevice& dev) : dev_(dev) {}
  uint64_t size_bytes() const override { return dev_.size_bytes(); }
  bool write(uint64_t offset, const void* buf, size_t len, std::string& error) override;
  bool flush(std::string& error) override;
  bool finalize(const MapFile& map, const DeviceIdentity& src, std::string& error) override;

  void set_manifest_path(std::string path) { manifest_path_ = std::move(path); }
  void set_image_path(std::string path) { image_path_ = std::move(path); }
  void set_chunk_size(uint32_t n) { chunk_size_ = n; }

 private:
  BlockDevice& dev_;
  std::string manifest_path_;
  std::string image_path_;
  uint32_t chunk_size_ = 1024 * 1024;
};

struct ContainerOptions {
  std::vector<std::string> dest_dirs;
  std::string prefix;
  std::string manifest_path;
  uint32_t chunk_size = 1024 * 1024;
  CompressMode compress = CompressMode::Auto;
  uint64_t split_bytes = 0;
  uint64_t reserve_bytes = 5ULL * 1024 * 1024 * 1024;
  int compress_threads = 1;
};

class ContainerSink : public ImageSink {
 public:
  ContainerSink(uint64_t source_size, uint32_t sector, ContainerOptions opt);
  ~ContainerSink() override;

  uint64_t size_bytes() const override { return source_size_; }
  bool write(uint64_t offset, const void* buf, size_t len, std::string& error) override;
  bool flush(std::string& error) override;
  bool finalize(const MapFile& map, const DeviceIdentity& src, std::string& error) override;
  bool open_existing(std::string& error);
  const ImageManifest& manifest() const { return manifest_; }
  uint64_t resident_bytes() const override;
  uint64_t stored_chunks() const { return manifest_.chunks.size(); }
  uint64_t released_chunks() const { return released_chunks_; }

 private:
  struct AssembleChunk {
    std::vector<uint8_t> data;
    std::vector<uint8_t> written;
    uint32_t filled = 0;
  };
  struct EncodedChunk {
    ChunkRecord rec;
    std::vector<uint8_t> payload;
  };

  bool ensure_dirs(std::string& error);
  EncodedChunk encode_chunk(uint64_t index, const uint8_t* data, uint32_t n);
  bool store_assembled(uint64_t index, std::string& error);
  bool store_payload(const EncodedChunk& encoded, std::string& error);
  bool choose_part(uint64_t need, std::string& error);
  bool append_record(const ChunkRecord& rec, const uint8_t* payload, std::string& error);
  bool save_manifest(std::string& error);
  bool close_part();
  bool ensure_part_open(std::string& error);
  AssembleChunk& assemble_slot(uint64_t index, std::string& error, bool* ok);
  bool load_existing_chunk(uint64_t index, AssembleChunk& slot, std::string& error);
  void release_slot(uint64_t index);
  void rebuild_index();
  const ChunkRecord* find_chunk(uint64_t index) const;
  uint32_t chunk_bytes(uint64_t index) const;
  bool chunk_complete(const AssembleChunk& slot) const;

  uint64_t source_size_ = 0;
  uint32_t sector_ = 512;
  ContainerOptions opt_;
  ImageManifest manifest_;
  std::unordered_map<uint64_t, AssembleChunk> assembling_;
  std::unordered_map<uint64_t, size_t> chunk_pos_;
  uint32_t current_part_ = 0;
  size_t current_dest_ = 0;
  uint64_t current_part_size_ = 0;
  std::vector<uint64_t> dest_written_;
  std::ofstream part_stream_;
  std::string part_path_;
  uint64_t released_chunks_ = 0;
  uint64_t writes_since_flush_ = 0;
};

class ContainerReader : public BlockDevice {
 public:
  bool open(const ImageManifest& manifest, std::string& error);
  const DeviceIdentity& identity() const override { return id_; }
  uint64_t size_bytes() const override { return id_.size_bytes; }
  uint32_t logical_sector() const override { return id_.logical_sector; }
  bool read(uint64_t offset, void* buf, size_t len, double* elapsed_ms) override;
  bool write(uint64_t, const void*, size_t, double*) override { return false; }
  bool flush() override { return true; }
  bool drop_cache() override { return true; }
  bool lock_volumes(std::string&) override { return true; }
  void unlock_volumes() override {}
  bool writable() const override { return false; }

 private:
  bool load_chunk(uint64_t index, std::string& error);

  ImageManifest manifest_;
  DeviceIdentity id_;
  std::vector<uint8_t> cache_;
  uint64_t cache_index_ = UINT64_MAX;
  std::unordered_map<uint64_t, size_t> chunk_pos_;
};

bool parse_compress_mode(const std::string& s, CompressMode& out);
const char* compress_mode_name(CompressMode m);
bool load_manifest(const std::string& path, ImageManifest& out, std::string& error);
bool save_manifest(const std::string& path, const ImageManifest& m, std::string& error);
bool write_raw_manifest(const std::string& image_path, const std::string& manifest_path,
                        const DeviceIdentity& src, uint32_t chunk_size, std::string& error);
bool verify_manifest_payloads(const ImageManifest& m, std::string& error);
std::string default_manifest_path(const std::string& image_or_prefix);
bool looks_like_container(const std::string& path);
std::vector<std::string> split_csv(const std::string& s);

}  // namespace ss
