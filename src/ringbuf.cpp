#include "ringbuf.hpp"

#include "interrupt.hpp"
#include "util.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace ss {

struct ImagePipe::Impl {
  struct Slot {
    std::vector<uint8_t> data;
    uint64_t offset = 0;
    size_t len = 0;
    uint32_t slow_ms = 0;
    uint64_t seq = 0;
    bool read_ok = false;
    bool write_ok = false;
    bool slow = false;
    bool occupied = false;
  };

  struct Job {
    uint64_t offset = 0;
    size_t len = 0;
    uint32_t slow_ms = 0;
    uint64_t seq = 0;
  };

  BlockDevice& src;
  ImageSink& dst;
  size_t slot_bytes = 0;
  uint32_t nslots = 0;
  std::vector<Slot> slots;
  std::vector<int> free_ids;
  std::vector<int> filled_ids;
  std::vector<Job> jobs;
  std::vector<PipeDone> done;
  std::mutex mu;
  std::condition_variable cv_job;
  std::condition_variable cv_free;
  std::condition_variable cv_filled;
  std::condition_variable cv_done;
  std::thread reader;
  std::thread flusher;
  bool started = false;
  bool stop = false;
  bool reader_busy = false;
  uint64_t next_seq = 0;
  uint64_t next_wait = 0;
  uint64_t inflight = 0;
  uint64_t recycled = 0;
  uint64_t live_bytes = 0;
  std::string error;

  Impl(BlockDevice& s, ImageSink& d, size_t slot, uint32_t n)
      : src(s), dst(d), slot_bytes(slot), nslots(n) {
    slots.resize(nslots);
    for (uint32_t i = 0; i < nslots; ++i) {
      slots[i].data.resize(slot_bytes);
      free_ids.push_back(static_cast<int>(i));
    }
  }

  void fail_locked(const std::string& msg) {
    if (error.empty()) error = msg;
    stop = true;
    cv_job.notify_all();
    cv_free.notify_all();
    cv_filled.notify_all();
    cv_done.notify_all();
  }

  void reader_loop() {
    while (true) {
      Job job;
      int slot_id = -1;
      {
        std::unique_lock<std::mutex> lk(mu);
        cv_job.wait(lk, [&] { return stop || !jobs.empty(); });
        if (stop && jobs.empty()) return;
        if (jobs.empty()) continue;
        job = jobs.front();
        jobs.erase(jobs.begin());
        cv_free.wait(lk, [&] { return stop || !free_ids.empty(); });
        if (free_ids.empty()) {
          if (stop) return;
          continue;
        }
        slot_id = free_ids.back();
        free_ids.pop_back();
        reader_busy = true;
      }

      Slot& slot = slots[static_cast<size_t>(slot_id)];
      double ms = 0;
      const bool ok = src.read(job.offset, slot.data.data(), job.len, &ms);
      slot.offset = job.offset;
      slot.len = job.len;
      slot.slow_ms = job.slow_ms;
      slot.seq = job.seq;
      slot.read_ok = ok;
      slot.write_ok = false;
      slot.slow = ms > static_cast<double>(job.slow_ms);
      slot.occupied = true;

      {
        std::lock_guard<std::mutex> lk(mu);
        reader_busy = false;
        live_bytes += job.len;
        filled_ids.push_back(slot_id);
        cv_filled.notify_one();
      }
    }
  }

  void flusher_loop() {
    while (true) {
      int slot_id = -1;
      {
        std::unique_lock<std::mutex> lk(mu);
        cv_filled.wait(lk, [&] { return stop || !filled_ids.empty(); });
        if (filled_ids.empty()) {
          if (stop) return;
          continue;
        }
        slot_id = filled_ids.front();
        filled_ids.erase(filled_ids.begin());
      }

      Slot& slot = slots[static_cast<size_t>(slot_id)];
      bool wrote = false;
      if (slot.read_ok) {
        std::string err;
        wrote = dst.write(slot.offset, slot.data.data(), slot.len, err);
        if (!wrote) {
          std::lock_guard<std::mutex> lk(mu);
          fail_locked(err.empty() ? "destination write failed" : err);
        }
      }
      slot.write_ok = wrote;

      PipeDone d;
      d.offset = slot.offset;
      d.len = slot.len;
      d.read_ok = slot.read_ok;
      d.write_ok = wrote;
      d.slow = slot.slow;

      {
        std::lock_guard<std::mutex> lk(mu);
        if (live_bytes >= slot.len) live_bytes -= slot.len;
        else live_bytes = 0;
        slot.occupied = false;
        free_ids.push_back(slot_id);
        ++recycled;
        done.push_back(d);
        if (inflight > 0) --inflight;
        cv_free.notify_one();
        cv_done.notify_all();
      }
    }
  }
};

ImagePipe::ImagePipe(BlockDevice& src, ImageSink& dst, uint64_t slot_bytes, uint64_t budget_bytes) {
  if (slot_bytes < 4096) slot_bytes = 4096;
  if (budget_bytes < slot_bytes * 2) budget_bytes = slot_bytes * 2;
  uint64_t n = budget_bytes / slot_bytes;
  if (n < 2) n = 2;
  if (n > 4096) n = 4096;
  slot_count_ = static_cast<uint32_t>(n);
  budget_bytes_ = static_cast<uint64_t>(slot_count_) * slot_bytes;
  impl_ = new Impl(src, dst, static_cast<size_t>(slot_bytes), slot_count_);
}

ImagePipe::~ImagePipe() {
  stop();
  delete impl_;
}

bool ImagePipe::start(std::string& error) {
  if (!impl_) {
    error = "image pipe is not initialized";
    return false;
  }
  if (impl_->started) return true;
  impl_->stop = false;
  impl_->reader = std::thread([this] { impl_->reader_loop(); });
  impl_->flusher = std::thread([this] { impl_->flusher_loop(); });
  impl_->started = true;
  return true;
}

bool ImagePipe::submit(uint64_t offset, size_t len, uint32_t slow_ms, std::string& error) {
  if (!impl_ || !impl_->started) {
    error = "image pipe is not running";
    return false;
  }
  if (len == 0) return true;
  if (len > impl_->slot_bytes) {
    error = "read is larger than the RAM slot size";
    return false;
  }
  std::unique_lock<std::mutex> lk(impl_->mu);
  impl_->cv_done.wait(lk, [&] {
    return impl_->stop || impl_->inflight < impl_->nslots;
  });
  if (impl_->stop) {
    error = impl_->error.empty() ? "image pipe stopped" : impl_->error;
    return false;
  }
  Impl::Job job;
  job.offset = offset;
  job.len = len;
  job.slow_ms = slow_ms;
  job.seq = impl_->next_seq++;
  impl_->jobs.push_back(job);
  ++impl_->inflight;
  impl_->cv_job.notify_one();
  return true;
}

bool ImagePipe::wait_one(PipeDone& out, std::string& error) {
  if (!impl_) {
    error = "image pipe is not initialized";
    return false;
  }
  std::unique_lock<std::mutex> lk(impl_->mu);
  impl_->cv_done.wait(lk, [&] { return impl_->stop || !impl_->done.empty(); });
  if (impl_->done.empty()) {
    error = impl_->error.empty() ? "image pipe stopped" : impl_->error;
    return false;
  }
  out = impl_->done.front();
  impl_->done.erase(impl_->done.begin());
  ++impl_->next_wait;
  if (!impl_->error.empty() && !out.write_ok && out.read_ok) {
    error = impl_->error;
    return false;
  }
  return true;
}

bool ImagePipe::drain(std::string& error) {
  if (!impl_ || !impl_->started) return true;
  std::unique_lock<std::mutex> lk(impl_->mu);
  impl_->cv_done.wait(lk, [&] {
    return impl_->stop || (impl_->inflight == 0 && impl_->jobs.empty() && impl_->filled_ids.empty() &&
                           !impl_->reader_busy);
  });
  if (!impl_->error.empty()) {
    error = impl_->error;
    return false;
  }
  return true;
}

void ImagePipe::stop() {
  if (!impl_ || !impl_->started) return;
  {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->stop = true;
    impl_->cv_job.notify_all();
    impl_->cv_free.notify_all();
    impl_->cv_filled.notify_all();
    impl_->cv_done.notify_all();
  }
  if (impl_->reader.joinable()) impl_->reader.join();
  if (impl_->flusher.joinable()) impl_->flusher.join();
  impl_->started = false;
}

uint64_t ImagePipe::buffered_bytes() const {
  if (!impl_) return 0;
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->live_bytes;
}

uint64_t ImagePipe::recycled_slots() const {
  if (!impl_) return 0;
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->recycled;
}

}  // namespace ss
