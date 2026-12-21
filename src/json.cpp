#include "json.hpp"

#include "util.hpp"

#include <cctype>
#include <cstdio>

namespace ss {
namespace {

size_t skip_ws(const std::string& s, size_t i) {
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
  return i;
}

bool find_key(const std::string& json, const std::string& key, size_t& value_pos) {
  const std::string needle = "\"" + key + "\"";
  size_t pos = 0;
  while (true) {
    size_t p = json.find(needle, pos);
    if (p == std::string::npos) return false;
    size_t colon = skip_ws(json, p + needle.size());
    if (colon < json.size() && json[colon] == ':') {
      value_pos = skip_ws(json, colon + 1);
      return true;
    }
    pos = p + needle.size();
  }
}

}  // namespace

std::string json_escape(const std::string& s) {
  std::string o;
  o.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '\\': o += "\\\\"; break;
      case '"': o += "\\\""; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 32) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          o += buf;
        } else {
          o.push_back(static_cast<char>(c));
        }
    }
  }
  return o;
}

bool json_get_string(const std::string& json, const std::string& key, std::string& out) {
  size_t p = 0;
  if (!find_key(json, key, p) || p >= json.size() || json[p] != '"') return false;
  ++p;
  out.clear();
  while (p < json.size()) {
    char c = json[p++];
    if (c == '"') return true;
    if (c == '\\' && p < json.size()) {
      char e = json[p++];
      if (e == 'n') out.push_back('\n');
      else if (e == 'r') out.push_back('\r');
      else if (e == 't') out.push_back('\t');
      else out.push_back(e);
    } else {
      out.push_back(c);
    }
  }
  return false;
}

bool json_get_u64(const std::string& json, const std::string& key, uint64_t& out) {
  size_t p = 0;
  if (!find_key(json, key, p)) return false;
  if (p < json.size() && json[p] == '"') {
    std::string s;
    if (!json_get_string(json, key, s)) return false;
    return parse_u64(s, out);
  }
  size_t end = p;
  while (end < json.size() && (std::isdigit(static_cast<unsigned char>(json[end])) || json[end] == 'x' ||
                               json[end] == 'X' || (json[end] >= 'a' && json[end] <= 'f') ||
                               (json[end] >= 'A' && json[end] <= 'F'))) {
    ++end;
  }
  return parse_u64(json.substr(p, end - p), out);
}

bool json_get_i64(const std::string& json, const std::string& key, int64_t& out) {
  uint64_t v = 0;
  if (!json_get_u64(json, key, v)) return false;
  out = static_cast<int64_t>(v);
  return true;
}

std::vector<std::string> json_get_object_array(const std::string& json, const std::string& key) {
  std::vector<std::string> out;
  size_t p = 0;
  if (!find_key(json, key, p) || p >= json.size() || json[p] != '[') return out;
  ++p;
  while (p < json.size()) {
    p = skip_ws(json, p);
    if (p < json.size() && json[p] == ']') break;
    if (p >= json.size() || json[p] != '{') break;
    int depth = 0;
    size_t start = p;
    bool in_str = false;
    for (; p < json.size(); ++p) {
      char c = json[p];
      if (in_str) {
        if (c == '\\') {
          ++p;
          continue;
        }
        if (c == '"') in_str = false;
        continue;
      }
      if (c == '"') in_str = true;
      else if (c == '{') ++depth;
      else if (c == '}') {
        --depth;
        if (depth == 0) {
          out.push_back(json.substr(start, p - start + 1));
          ++p;
          break;
        }
      }
    }
    p = skip_ws(json, p);
    if (p < json.size() && json[p] == ',') ++p;
  }
  return out;
}

}  // namespace ss
