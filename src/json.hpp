#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ss {

std::string json_escape(const std::string& s);
bool json_get_string(const std::string& json, const std::string& key, std::string& out);
bool json_get_u64(const std::string& json, const std::string& key, uint64_t& out);
bool json_get_i64(const std::string& json, const std::string& key, int64_t& out);
std::vector<std::string> json_get_object_array(const std::string& json, const std::string& key);

}  // namespace ss
