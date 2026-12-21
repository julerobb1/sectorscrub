#include "patterns.hpp"

#include "util.hpp"

#include <cstring>
#include <sstream>

namespace ss {
namespace {

uint64_t splitmix64(uint64_t& x) {
  uint64_t z = (x += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

}  // namespace

const char* pattern_name(PatternKind p) {
  switch (p) {
    case PatternKind::Zero: return "zero";
    case PatternKind::Ones: return "ones";
    case PatternKind::Alt: return "alt";
    case PatternKind::Prng: return "prng";
  }
  return "unknown";
}

bool parse_patterns(const std::string& spec, std::vector<PatternKind>& out, std::string& error) {
  out.clear();
  std::string s = spec.empty() ? "zero" : spec;
  std::stringstream ss(s);
  std::string tok;
  while (std::getline(ss, tok, ',')) {
    tok = to_lower_ascii(trim_copy(tok));
    if (tok.empty()) continue;
    if (tok == "zero" || tok == "zeros") out.push_back(PatternKind::Zero);
    else if (tok == "ones") out.push_back(PatternKind::Ones);
    else if (tok == "alt") out.push_back(PatternKind::Alt);
    else if (tok == "prng") out.push_back(PatternKind::Prng);
    else {
      error = "unknown pattern: " + tok;
      return false;
    }
  }
  if (out.empty()) {
    error = "no patterns specified";
    return false;
  }
  return true;
}

void fill_pattern(PatternKind kind, uint64_t byte_offset, uint8_t* buf, size_t len) {
  switch (kind) {
    case PatternKind::Zero:
      std::memset(buf, 0x00, len);
      return;
    case PatternKind::Ones:
      std::memset(buf, 0xFF, len);
      return;
    case PatternKind::Alt:
      for (size_t i = 0; i < len; ++i) {
        buf[i] = ((byte_offset + i) & 1ULL) ? 0x55 : 0xAA;
      }
      return;
    case PatternKind::Prng: {
      size_t i = 0;
      while (i < len) {
        uint64_t block = (byte_offset + i) / 8;
        uint64_t seed = block ^ 0xD1B54A32D192ED03ULL;
        uint64_t v = splitmix64(seed);
        size_t inner = static_cast<size_t>((byte_offset + i) % 8);
        while (inner < 8 && i < len) {
          buf[i++] = static_cast<uint8_t>((v >> (inner * 8)) & 0xFF);
          ++inner;
        }
      }
      return;
    }
  }
}

bool verify_pattern(PatternKind kind, uint64_t byte_offset, const uint8_t* buf, size_t len,
                    uint64_t* mismatch_offset) {
  uint8_t expect[4096];
  size_t done = 0;
  while (done < len) {
    size_t n = len - done;
    if (n > sizeof(expect)) n = sizeof(expect);
    fill_pattern(kind, byte_offset + done, expect, n);
    if (std::memcmp(expect, buf + done, n) != 0) {
      if (mismatch_offset) {
        for (size_t i = 0; i < n; ++i) {
          if (expect[i] != buf[done + i]) {
            *mismatch_offset = byte_offset + done + i;
            break;
          }
        }
      }
      return false;
    }
    done += n;
  }
  return true;
}

}  // namespace ss
