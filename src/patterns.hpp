#pragma once

#include "types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace ss {

bool parse_patterns(const std::string& spec, std::vector<PatternKind>& out, std::string& error);
const char* pattern_name(PatternKind p);
void fill_pattern(PatternKind kind, uint64_t byte_offset, uint8_t* buf, size_t len);
bool verify_pattern(PatternKind kind, uint64_t byte_offset, const uint8_t* buf, size_t len,
                    uint64_t* mismatch_offset);

}  // namespace ss
