#include "device.hpp"

#include "util.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ss {
namespace fs = std::filesystem;

namespace {

#ifdef _WIN32

std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  std::wstring w(static_cast<size_t>(n ? n - 1 : 0), L'\0');
  if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
  return w;
}

std::string bus_type_name(STORAGE_BUS_TYPE t) {
  switch (t) {
    case BusTypeScsi: return "SCSI";
    case BusTypeAtapi: return "ATAPI";
    case BusTypeAta: return "ATA";
    case BusType1394: return "1394";
    case BusTypeSsa: return "SSA";
    case BusTypeFibre: return "Fibre";
    case BusTypeUsb: return "USB";
    case BusTypeRAID: return "RAID";
    case BusTypeiScsi: return "iSCSI";
    case BusTypeSas: return "SAS";
    case BusTypeSata: return "SATA";
    case BusTypeSd: return "SD";
    case BusTypeMmc: return "MMC";
    case BusTypeVirtual: return "Virtual";
    case BusTypeFileBackedVirtual: return "FileBackedVirtual";
    case BusTypeNvme: return "NVMe";
    default: return "Unknown";
  }
}

bool query_storage_descriptor(HANDLE h, DeviceIdentity& id) {
  STORAGE_PROPERTY_QUERY q{};
  q.PropertyId = StorageDeviceProperty;
  q.QueryType = PropertyStandardQuery;
  uint8_t buf[1024] = {};
  DWORD ret = 0;
  if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), buf, sizeof(buf), &ret,
                       nullptr)) {
    return false;
  }
  auto* desc = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(buf);
  auto read_off = [&](DWORD off) -> std::string {
    if (off == 0 || off >= ret) return "";
    return trim_copy(reinterpret_cast<char*>(buf + off));
  };
  std::string vendor = read_off(desc->VendorIdOffset);
  std::string product = read_off(desc->ProductIdOffset);
  id.model = trim_copy(vendor + " " + product);
  id.serial = read_off(desc->SerialNumberOffset);
  id.bus = bus_type_name(desc->BusType);
  return true;
}

void query_sector_sizes(HANDLE h, DeviceIdentity& id) {
  DISK_GEOMETRY_EX geo{};
  DWORD ret = 0;
  if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0, &geo, sizeof(geo), &ret,
                      nullptr)) {
    if (geo.Geometry.BytesPerSector) id.logical_sector = geo.Geometry.BytesPerSector;
    id.size_bytes = static_cast<uint64_t>(geo.DiskSize.QuadPart);
  }
  GET_LENGTH_INFORMATION len{};
  if (DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0, &len, sizeof(len), &ret, nullptr)) {
    id.size_bytes = static_cast<uint64_t>(len.Length.QuadPart);
  }
  STORAGE_PROPERTY_QUERY q{};
  q.PropertyId = StorageAccessAlignmentProperty;
  q.QueryType = PropertyStandardQuery;
  STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR align{};
  if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &align, sizeof(align), &ret,
                      nullptr)) {
    if (align.BytesPerLogicalSector) id.logical_sector = align.BytesPerLogicalSector;
    if (align.BytesPerPhysicalSector) id.physical_sector = align.BytesPerPhysicalSector;
  }
  if (id.physical_sector < id.logical_sector) id.physical_sector = id.logical_sector;
}

int physical_drive_index(const std::string& path) {
  std::string p = to_lower_ascii(path);
  const std::string key = "physicaldrive";
  auto pos = p.find(key);
  if (pos == std::string::npos) return -1;
  try {
    return std::stoi(p.substr(pos + key.size()));
  } catch (...) {
    return -1;
  }
}

struct TimedOpen {
  char path[64];
  DWORD access;
  HANDLE result;
};

DWORD WINAPI timed_open_proc(LPVOID param) {
  auto* job = static_cast<TimedOpen*>(param);
  job->result = CreateFileA(job->path, job->access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr);
  return 0;
}

HANDLE open_handle_timeout(const char* path, DWORD access, DWORD timeout_ms) {
  auto* job = new TimedOpen{};
  std::snprintf(job->path, sizeof(job->path), "%s", path);
  job->access = access;
  job->result = INVALID_HANDLE_VALUE;
  HANDLE th = CreateThread(nullptr, 0, timed_open_proc, job, 0, nullptr);
  if (!th) {
    HANDLE h = CreateFileA(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                           nullptr);
    delete job;
    return h;
  }
  DWORD wait = WaitForSingleObject(th, timeout_ms);
  if (wait == WAIT_TIMEOUT) {
    CancelSynchronousIo(th);
    wait = WaitForSingleObject(th, 250);
  }
  HANDLE result = INVALID_HANDLE_VALUE;
  if (wait == WAIT_OBJECT_0) {
    result = job->result;
    delete job;
  }
  CloseHandle(th);
  return result;
}

bool dos_device_exists(const char* name) {
  char target[512];
  DWORD n = QueryDosDeviceA(name, target, sizeof(target));
  return n != 0;
}

struct TimedDriveType {
  char root[4];
  UINT type;
};

DWORD WINAPI timed_drive_type_proc(LPVOID param) {
  auto* job = static_cast<TimedDriveType*>(param);
  job->type = GetDriveTypeA(job->root);
  return 0;
}

bool letter_is_local_disk(char letter) {
  if (letter == 'A' || letter == 'B') return false;
  auto* job = new TimedDriveType{};
  job->root[0] = letter;
  job->root[1] = ':';
  job->root[2] = '\\';
  job->root[3] = 0;
  job->type = DRIVE_UNKNOWN;
  HANDLE th = CreateThread(nullptr, 0, timed_drive_type_proc, job, 0, nullptr);
  UINT type = DRIVE_UNKNOWN;
  if (!th) {
    type = GetDriveTypeA(job->root);
    delete job;
  } else {
    DWORD wait = WaitForSingleObject(th, 400);
    if (wait == WAIT_TIMEOUT) {
      CancelSynchronousIo(th);
      wait = WaitForSingleObject(th, 150);
    }
    if (wait == WAIT_OBJECT_0) {
      type = job->type;
      delete job;
    }
    CloseHandle(th);
  }
  return type == DRIVE_FIXED || type == DRIVE_REMOVABLE;
}

int disk_number_for_letter(char letter) {
  if (!letter_is_local_disk(letter)) return -1;
  char vol[16];
  std::snprintf(vol, sizeof(vol), "\\\\.\\%c:", letter);
  char dos[8];
  std::snprintf(dos, sizeof(dos), "%c:", letter);
  if (!dos_device_exists(dos)) return -1;
  HANDLE h = open_handle_timeout(vol, 0, 750);
  if (h == INVALID_HANDLE_VALUE) return -1;
  uint8_t buf[256] = {};
  DWORD ret = 0;
  BOOL ok = DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, buf, sizeof(buf),
                            &ret, nullptr);
  CloseHandle(h);
  if (!ok) return -1;
  auto* ext = reinterpret_cast<VOLUME_DISK_EXTENTS*>(buf);
  if (ext->NumberOfDiskExtents < 1) return -1;
  return static_cast<int>(ext->Extents[0].DiskNumber);
}

int system_disk_number() {
  wchar_t win[MAX_PATH] = {};
  if (!GetSystemWindowsDirectoryW(win, MAX_PATH) || win[0] == 0) return -1;
  char letter = static_cast<char>(win[0]);
  return disk_number_for_letter(letter);
}

std::vector<std::string> letters_for_disk(int disk) {
  std::vector<std::string> out;
  DWORD mask = GetLogicalDrives();
  for (int i = 0; i < 26; ++i) {
    if ((mask & (1u << i)) == 0) continue;
    char letter = static_cast<char>('A' + i);
    if (disk_number_for_letter(letter) == disk) {
      out.push_back(std::string(1, letter) + ":");
    }
  }
  return out;
}

bool fill_windows_identity(HANDLE h, const std::string& path, DeviceIdentity& id) {
  id.path = path;
  id.index = physical_drive_index(path);
  query_storage_descriptor(h, id);
  query_sector_sizes(h, id);
  if (id.serial.empty()) id.serial = "UNKNOWN";
  if (id.model.empty()) id.model = "Unknown";
  if (id.bus.empty()) id.bus = "Unknown";
  if (id.index >= 0) {
    id.mounts = letters_for_disk(id.index);
    id.is_boot = (id.index == system_disk_number());
  }
  return id.size_bytes > 0;
}

class WindowsDevice : public BlockDevice {
 public:
  WindowsDevice(HANDLE h, DeviceIdentity id, bool writable, bool unbuffered)
      : h_(h), id_(std::move(id)), writable_(writable), unbuffered_(unbuffered) {}

  ~WindowsDevice() override {
    unlock_volumes();
    if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
  }

  const DeviceIdentity& identity() const override { return id_; }
  uint64_t size_bytes() const override { return id_.size_bytes; }
  uint32_t logical_sector() const override { return id_.logical_sector; }
  bool writable() const override { return writable_; }

  bool read(uint64_t offset, void* buf, size_t len, double* elapsed_ms) override {
    return xfer(false, offset, buf, len, elapsed_ms);
  }
  bool write(uint64_t offset, const void* buf, size_t len, double* elapsed_ms) override {
    if (!writable_) return false;
    return xfer(true, offset, const_cast<void*>(buf), len, elapsed_ms);
  }
  bool flush() override { return FlushFileBuffers(h_) != 0; }
  bool drop_cache() override { return flush(); }

  bool lock_volumes(std::string& error) override {
    if (id_.is_file || id_.index < 0) return true;
    unlock_volumes();
    for (const auto& letter : id_.mounts) {
      std::string vol = "\\\\.\\" + letter;
      HANDLE vh = CreateFileA(vol.c_str(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                              nullptr);
      if (vh == INVALID_HANDLE_VALUE) {
        error = "cannot open volume " + letter + " for lock";
        unlock_volumes();
        return false;
      }
      DWORD ret = 0;
      if (!DeviceIoControl(vh, FSCTL_LOCK_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr)) {
        error = "FSCTL_LOCK_VOLUME failed for " + letter;
        CloseHandle(vh);
        unlock_volumes();
        return false;
      }
      if (!DeviceIoControl(vh, FSCTL_DISMOUNT_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr)) {
        error = "FSCTL_DISMOUNT_VOLUME failed for " + letter;
        CloseHandle(vh);
        unlock_volumes();
        return false;
      }
      volume_handles_.push_back(vh);
    }
    return true;
  }

  void unlock_volumes() override {
    for (HANDLE vh : volume_handles_) {
      DWORD ret = 0;
      DeviceIoControl(vh, FSCTL_UNLOCK_VOLUME, nullptr, 0, nullptr, 0, &ret, nullptr);
      CloseHandle(vh);
    }
    volume_handles_.clear();
  }

 private:
  bool xfer(bool writing, uint64_t offset, void* buf, size_t len, double* elapsed_ms) {
    const double t0 = monotonic_seconds();
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFu);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD done = 0;
    BOOL ok = writing ? WriteFile(h_, buf, static_cast<DWORD>(len), &done, &ov)
                      : ReadFile(h_, buf, static_cast<DWORD>(len), &done, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
      ok = GetOverlappedResult(h_, &ov, &done, TRUE);
    }
    if (elapsed_ms) *elapsed_ms = (monotonic_seconds() - t0) * 1000.0;
    return ok && done == len;
  }

  HANDLE h_ = INVALID_HANDLE_VALUE;
  DeviceIdentity id_;
  bool writable_ = false;
  bool unbuffered_ = true;
  std::vector<HANDLE> volume_handles_;
};

std::unique_ptr<BlockDevice> open_windows(const OpenRequest& req, std::string& error) {
  const bool physical = looks_like_physical_disk(req.path);
  DWORD access = (req.mode == OpenMode::ReadWrite) ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
  DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
  DWORD flags = FILE_ATTRIBUTE_NORMAL;
  if (req.unbuffered) flags |= FILE_FLAG_NO_BUFFERING;
  if (req.mode == OpenMode::ReadWrite) flags |= FILE_FLAG_WRITE_THROUGH;

  std::wstring wpath = utf8_to_wide(req.path);
  DWORD disp = OPEN_EXISTING;
  if (!physical && req.allow_create) disp = OPEN_ALWAYS;

  HANDLE h = CreateFileW(wpath.c_str(), access, share, nullptr, disp, flags, nullptr);
  if (h == INVALID_HANDLE_VALUE && req.unbuffered) {
    flags &= ~FILE_FLAG_NO_BUFFERING;
    h = CreateFileW(wpath.c_str(), access, share, nullptr, disp, flags, nullptr);
  }
  if (h == INVALID_HANDLE_VALUE) {
    error = "cannot open " + req.path;
    return nullptr;
  }

  DeviceIdentity id;
  id.path = req.path;
  if (physical) {
    DWORD ret = 0;
    DeviceIoControl(h, FSCTL_ALLOW_EXTENDED_DASD_IO, nullptr, 0, nullptr, 0, &ret, nullptr);
    if (!fill_windows_identity(h, req.path, id)) {
      error = "cannot query drive geometry for " + req.path;
      CloseHandle(h);
      return nullptr;
    }
    id.is_file = false;
  } else {
    LARGE_INTEGER sz{};
    if (req.allow_create && req.create_size > 0) {
      LARGE_INTEGER want;
      want.QuadPart = static_cast<LONGLONG>(req.create_size);
      SetFilePointerEx(h, want, nullptr, FILE_BEGIN);
      SetEndOfFile(h);
    }
    if (!GetFileSizeEx(h, &sz)) {
      error = "cannot stat " + req.path;
      CloseHandle(h);
      return nullptr;
    }
    id.is_file = true;
    id.size_bytes = static_cast<uint64_t>(sz.QuadPart);
    id.logical_sector = req.file_sector ? req.file_sector : 512;
    id.physical_sector = id.logical_sector;
    id.model = "file";
    id.bus = "file";
    id.serial = "FILE:" + absolute_path(req.path);
    id.is_boot = false;
  }
  return std::make_unique<WindowsDevice>(h, id, req.mode == OpenMode::ReadWrite, req.unbuffered);
}

std::vector<DeviceIdentity> list_windows(std::string& error) {
  std::vector<DeviceIdentity> out;
  int misses = 0;
  for (int i = 0; i < 64; ++i) {
    char dos[32];
    std::snprintf(dos, sizeof(dos), "PhysicalDrive%d", i);
    if (!dos_device_exists(dos)) {
      ++misses;
      if (!out.empty() && misses >= 8) break;
      continue;
    }
    misses = 0;
    std::string path = std::string("\\\\.\\") + dos;
    HANDLE h = open_handle_timeout(path.c_str(), 0, 1500);
    if (h == INVALID_HANDLE_VALUE) {
      h = open_handle_timeout(path.c_str(), GENERIC_READ, 1500);
    }
    if (h == INVALID_HANDLE_VALUE) continue;
    DeviceIdentity id;
    if (fill_windows_identity(h, path, id)) out.push_back(id);
    CloseHandle(h);
  }
  if (out.empty()) error = "no physical drives found (run as Administrator)";
  return out;
}

#else  // Linux

std::string sysfs_read(const std::string& path) {
  std::string s;
  if (!read_text_file(path, s)) return "";
  return trim_copy(s);
}

std::string linux_bus_type(const std::string& name) {
  std::string dev = "/sys/block/" + name + "/device";
  std::error_code ec;
  auto canon = fs::canonical(dev, ec);
  std::string p = ec ? sysfs_read(dev) : canon.string();
  std::string low = to_lower_ascii(p);
  if (low.find("nvme") != std::string::npos) return "NVMe";
  if (low.find("usb") != std::string::npos) return "USB";
  if (low.find("ata") != std::string::npos || low.find("sata") != std::string::npos) return "SATA";
  if (name.rfind("nvme", 0) == 0) return "NVMe";
  if (name.rfind("vd", 0) == 0) return "Virtio";
  if (name.rfind("mmc", 0) == 0) return "MMC";
  if (name.rfind("sd", 0) == 0) return "SCSI";
  if (name.rfind("hd", 0) == 0) return "ATA";
  if (name.rfind("loop", 0) == 0) return "Loop";
  return "Unknown";
}

std::string parent_disk_name(std::string dev) {
  if (dev.rfind("/dev/", 0) == 0) dev = dev.substr(5);
  if (dev.rfind("nvme", 0) == 0) {
    auto p = dev.find('p');
    if (p != std::string::npos && p > 0 && std::isdigit(static_cast<unsigned char>(dev.back()))) {
      // nvme0n1p2 -> nvme0n1
      auto n = dev.rfind('p');
      if (n != std::string::npos) return dev.substr(0, n);
    }
    return dev;
  }
  if (dev.rfind("mmcblk", 0) == 0) {
    auto p = dev.find('p');
    if (p != std::string::npos) return dev.substr(0, p);
    return dev;
  }
  while (!dev.empty() && std::isdigit(static_cast<unsigned char>(dev.back()))) dev.pop_back();
  return dev;
}

std::string boot_disk_name() {
  std::ifstream in("/proc/mounts");
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string src, mnt;
    ls >> src >> mnt;
    if (mnt == "/") return parent_disk_name(src);
  }
  return "";
}

std::vector<std::string> mounts_for_disk(const std::string& disk) {
  std::vector<std::string> out;
  std::ifstream in("/proc/mounts");
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    std::string src, mnt;
    ls >> src >> mnt;
    if (src.rfind("/dev/", 0) != 0) continue;
    if (parent_disk_name(src) == disk) out.push_back(mnt + " (" + src + ")");
  }
  return out;
}

bool fill_linux_identity(const std::string& path, DeviceIdentity& id) {
  id.path = path;
  struct stat st {};
  if (stat(path.c_str(), &st) != 0) return false;
  if (S_ISREG(st.st_mode)) {
    id.is_file = true;
    id.size_bytes = static_cast<uint64_t>(st.st_size);
    id.logical_sector = 512;
    id.physical_sector = 512;
    id.model = "file";
    id.bus = "file";
    id.serial = "FILE:" + absolute_path(path);
    return true;
  }
  if (!S_ISBLK(st.st_mode)) return false;
  id.is_file = false;
  std::string name = path;
  auto slash = name.find_last_of('/');
  if (slash != std::string::npos) name = name.substr(slash + 1);
  id.model = sysfs_read("/sys/block/" + parent_disk_name(name) + "/device/model");
  id.serial = sysfs_read("/sys/block/" + parent_disk_name(name) + "/device/serial");
  if (id.serial.empty()) id.serial = sysfs_read("/sys/block/" + name + "/device/serial");
  if (id.model.empty()) id.model = name;
  if (id.serial.empty()) id.serial = "UNKNOWN:" + name;
  id.bus = linux_bus_type(parent_disk_name(name));
  std::string sz = sysfs_read("/sys/block/" + name + "/size");
  if (sz.empty()) sz = sysfs_read("/sys/class/block/" + name + "/size");
  uint64_t sectors512 = 0;
  parse_u64(sz, sectors512);
  id.size_bytes = sectors512 * 512ULL;
  std::string lbs = sysfs_read("/sys/block/" + name + "/queue/logical_block_size");
  if (lbs.empty()) lbs = sysfs_read("/sys/class/block/" + name + "/queue/logical_block_size");
  std::string pbs = sysfs_read("/sys/block/" + name + "/queue/physical_block_size");
  if (pbs.empty()) pbs = sysfs_read("/sys/class/block/" + name + "/queue/physical_block_size");
  uint64_t v = 0;
  if (parse_u64(lbs, v) && v) id.logical_sector = static_cast<uint32_t>(v);
  if (parse_u64(pbs, v) && v) id.physical_sector = static_cast<uint32_t>(v);
  const std::string disk = parent_disk_name(name);
  id.mounts = mounts_for_disk(disk);
  id.is_boot = (disk == boot_disk_name());
  int idx = 0;
  for (char c : disk) {
    if (std::isdigit(static_cast<unsigned char>(c))) {
      idx = idx * 10 + (c - '0');
    }
  }
  id.index = idx;
  return id.size_bytes > 0;
}

class LinuxDevice : public BlockDevice {
 public:
  LinuxDevice(int fd, DeviceIdentity id, bool writable)
      : fd_(fd), id_(std::move(id)), writable_(writable) {}
  ~LinuxDevice() override {
    if (fd_ >= 0) ::close(fd_);
  }

  const DeviceIdentity& identity() const override { return id_; }
  uint64_t size_bytes() const override { return id_.size_bytes; }
  uint32_t logical_sector() const override { return id_.logical_sector; }
  bool writable() const override { return writable_; }

  bool read(uint64_t offset, void* buf, size_t len, double* elapsed_ms) override {
    const double t0 = monotonic_seconds();
    ssize_t n = ::pread(fd_, buf, len, static_cast<off_t>(offset));
    if (elapsed_ms) *elapsed_ms = (monotonic_seconds() - t0) * 1000.0;
    return n == static_cast<ssize_t>(len);
  }

  bool write(uint64_t offset, const void* buf, size_t len, double* elapsed_ms) override {
    if (!writable_) return false;
    const double t0 = monotonic_seconds();
    ssize_t n = ::pwrite(fd_, buf, len, static_cast<off_t>(offset));
    if (elapsed_ms) *elapsed_ms = (monotonic_seconds() - t0) * 1000.0;
    return n == static_cast<ssize_t>(len);
  }

  bool flush() override { return ::fsync(fd_) == 0; }

  bool drop_cache() override {
    flush();
    if (!id_.is_file) {
      ioctl(fd_, BLKFLSBUF, 0);
    } else {
      posix_fadvise(fd_, 0, 0, POSIX_FADV_DONTNEED);
    }
    return true;
  }

  bool lock_volumes(std::string&) override { return true; }
  void unlock_volumes() override {}

 private:
  int fd_ = -1;
  DeviceIdentity id_;
  bool writable_ = false;
};

std::unique_ptr<BlockDevice> open_linux(const OpenRequest& req, std::string& error) {
  int flags = (req.mode == OpenMode::ReadWrite) ? O_RDWR : O_RDONLY;
  if (req.mode == OpenMode::ReadWrite) flags |= O_SYNC;
  if (req.allow_create) flags |= O_CREAT;
  bool used_direct = false;
  int fd = -1;
  if (req.unbuffered) {
    fd = ::open(req.path.c_str(), flags | O_DIRECT, 0644);
    if (fd >= 0) used_direct = true;
  }
  if (fd < 0) {
    fd = ::open(req.path.c_str(), flags, 0644);
  }
  if (fd < 0) {
    error = "cannot open " + req.path;
    return nullptr;
  }
  if (req.allow_create && req.create_size > 0) {
    if (ftruncate(fd, static_cast<off_t>(req.create_size)) != 0) {
      error = "cannot size " + req.path;
      ::close(fd);
      return nullptr;
    }
  }
  DeviceIdentity id;
  if (!fill_linux_identity(req.path, id)) {
    // Newly created file may not have been visible to the first stat path; retry size from fd.
    struct stat st {};
    if (fstat(fd, &st) != 0) {
      error = "cannot identify " + req.path;
      ::close(fd);
      return nullptr;
    }
    id.path = req.path;
    id.is_file = S_ISREG(st.st_mode);
    id.size_bytes = static_cast<uint64_t>(st.st_size);
    if (!id.is_file) {
      uint64_t bytes = 0;
      if (ioctl(fd, BLKGETSIZE64, &bytes) == 0) id.size_bytes = bytes;
    }
    id.logical_sector = req.file_sector ? req.file_sector : 512;
    id.physical_sector = id.logical_sector;
    id.model = id.is_file ? "file" : req.path;
    id.bus = id.is_file ? "file" : "Unknown";
    id.serial = id.is_file ? ("FILE:" + absolute_path(req.path)) : ("UNKNOWN:" + req.path);
  }
  if (id.is_file && req.file_sector) {
    id.logical_sector = req.file_sector;
    id.physical_sector = req.file_sector;
  }
  (void)used_direct;
  return std::make_unique<LinuxDevice>(fd, id, req.mode == OpenMode::ReadWrite);
}

std::vector<DeviceIdentity> list_linux(std::string& error) {
  std::vector<DeviceIdentity> out;
  DIR* dir = opendir("/sys/block");
  if (!dir) {
    error = "cannot open /sys/block";
    return out;
  }
  while (dirent* ent = readdir(dir)) {
    std::string name = ent->d_name;
    if (name == "." || name == "..") continue;
    if (name.rfind("ram", 0) == 0) continue;
    std::string path = "/dev/" + name;
    DeviceIdentity id;
    if (fill_linux_identity(path, id)) out.push_back(id);
  }
  closedir(dir);
  std::sort(out.begin(), out.end(),
            [](const DeviceIdentity& a, const DeviceIdentity& b) { return a.path < b.path; });
  return out;
}

#endif

}  // namespace

bool looks_like_physical_disk(const std::string& path) {
  std::string p = to_lower_ascii(path);
#ifdef _WIN32
  return p.find("physicaldrive") != std::string::npos;
#else
  return p.rfind("/dev/", 0) == 0;
#endif
}

bool host_is_boot_target(const DeviceIdentity& id) {
  if (id.is_boot) return true;
#ifdef _WIN32
  if (id.is_file) return false;
  int sys = -1;
  {
    wchar_t win[MAX_PATH] = {};
    if (GetSystemWindowsDirectoryW(win, MAX_PATH) && win[0]) {
      sys = disk_number_for_letter(static_cast<char>(win[0]));
    }
  }
  return id.index >= 0 && id.index == sys;
#else
  if (id.is_file) {
    // Refuse writing a file that lives on the root filesystem only if it is a block node.
    return false;
  }
  std::string name = id.path;
  auto slash = name.find_last_of('/');
  if (slash != std::string::npos) name = name.substr(slash + 1);
  return parent_disk_name(name) == boot_disk_name();
#endif
}

std::unique_ptr<BlockDevice> open_block_device(const OpenRequest& req, std::string& error) {
#ifdef _WIN32
  return open_windows(req, error);
#else
  return open_linux(req, error);
#endif
}

std::vector<DeviceIdentity> list_devices(std::string& error) {
#ifdef _WIN32
  return list_windows(error);
#else
  return list_linux(error);
#endif
}

}  // namespace ss
