#include "lz4.hpp"

#include <algorithm>
#include <cstring>

namespace ss {
namespace {

constexpr int kHashBits = 12;
constexpr int kHashSize = 1 << kHashBits;
constexpr int kMinMatch = 4;
constexpr int kMaxDistance = 65535;

inline uint32_t hash4(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return (v * 2654435761u) >> (32 - kHashBits);
}

void write_len(std::vector<uint8_t>& out, size_t len) {
  while (len >= 255) {
    out.push_back(255);
    len -= 255;
  }
  out.push_back(static_cast<uint8_t>(len));
}

}  // namespace

bool chunk_is_zero(const uint8_t* src, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    if (src[i] != 0) return false;
  }
  return true;
}

bool chunk_looks_incompressible(const uint8_t* src, size_t len) {
  if (len < 64) return false;
  uint32_t seen[8] = {};
  const size_t step = len / 64;
  int unique = 0;
  for (size_t i = 0; i < 64; ++i) {
    uint8_t b = src[i * step];
    uint32_t bit = 1u << (b & 31);
    uint32_t& word = seen[b >> 5];
    if ((word & bit) == 0) {
      word |= bit;
      ++unique;
    }
  }
  return unique > 48;
}

std::vector<uint8_t> lz4_compress(const uint8_t* src, size_t len) {
  std::vector<uint8_t> out;
  if (len == 0) return out;
  out.reserve(len);
  int table[kHashSize];
  std::fill(std::begin(table), std::end(table), -1);

  size_t anchor = 0;
  size_t ip = 0;
  const size_t match_limit = len >= 5 ? len - 5 : 0;

  auto emit_last = [&](size_t lit_start, size_t end) {
    size_t lit_len = end - lit_start;
    uint8_t token = static_cast<uint8_t>(std::min<size_t>(lit_len, 15) << 4);
    out.push_back(token);
    if (lit_len >= 15) write_len(out, lit_len - 15);
    out.insert(out.end(), src + lit_start, src + end);
  };

  while (ip < match_limit) {
    uint32_t h = hash4(src + ip);
    int ref = table[h];
    table[h] = static_cast<int>(ip);
    if (ref < 0 || ip - static_cast<size_t>(ref) > kMaxDistance ||
        std::memcmp(src + ref, src + ip, 4) != 0) {
      ++ip;
      continue;
    }
    size_t match_len = 4;
    while (ip + match_len < len && src[ref + match_len] == src[ip + match_len]) ++match_len;
    size_t lit_len = ip - anchor;
    uint8_t token = static_cast<uint8_t>((std::min<size_t>(lit_len, 15) << 4) |
                                        std::min<size_t>(match_len - kMinMatch, 15));
    out.push_back(token);
    if (lit_len >= 15) write_len(out, lit_len - 15);
    out.insert(out.end(), src + anchor, src + ip);
    uint16_t dist = static_cast<uint16_t>(ip - static_cast<size_t>(ref));
    out.push_back(static_cast<uint8_t>(dist & 0xFF));
    out.push_back(static_cast<uint8_t>(dist >> 8));
    if (match_len - kMinMatch >= 15) write_len(out, match_len - kMinMatch - 15);
    ip += match_len;
    anchor = ip;
    if (out.size() >= len) return {};
  }
  emit_last(anchor, len);
  if (out.size() >= len) return {};
  return out;
}

bool lz4_decompress(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len) {
  size_t ip = 0;
  size_t op = 0;
  while (ip < src_len) {
    uint8_t token = src[ip++];
    size_t lit_len = token >> 4;
    if (lit_len == 15) {
      while (true) {
        if (ip >= src_len) return false;
        uint8_t b = src[ip++];
        lit_len += b;
        if (b != 255) break;
      }
    }
    if (ip + lit_len > src_len || op + lit_len > dst_len) return false;
    std::memcpy(dst + op, src + ip, lit_len);
    ip += lit_len;
    op += lit_len;
    if (ip == src_len) break;
    if (ip + 2 > src_len) return false;
    uint16_t dist = static_cast<uint16_t>(src[ip] | (src[ip + 1] << 8));
    ip += 2;
    if (dist == 0 || dist > op) return false;
    size_t match_len = (token & 0x0F) + kMinMatch;
    if ((token & 0x0F) == 15) {
      while (true) {
        if (ip >= src_len) return false;
        uint8_t b = src[ip++];
        match_len += b;
        if (b != 255) break;
      }
    }
    if (op + match_len > dst_len) return false;
    for (size_t i = 0; i < match_len; ++i) dst[op + i] = dst[op - dist + i];
    op += match_len;
  }
  return op == dst_len;
}

}  // namespace ss
