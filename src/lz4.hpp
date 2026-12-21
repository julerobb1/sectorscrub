#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ss {

// LZ4 block format. compress returns empty if the output would not shrink.
std::vector<uint8_t> lz4_compress(const uint8_t* src, size_t len);
bool lz4_decompress(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_len);
bool chunk_looks_incompressible(const uint8_t* src, size_t len);
bool chunk_is_zero(const uint8_t* src, size_t len);

}  // namespace ss
