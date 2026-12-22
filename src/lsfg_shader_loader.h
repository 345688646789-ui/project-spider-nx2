#pragma once

#include <cstddef>
#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

// Returns:
//   1 = Lossless.dll found and all 48 LSFG 3.1 shaders (255..302) verified
//   0 = Lossless.dll not found at configured path
//  -1 = Lossless.dll found but invalid / missing shaders
int Switch2LsfgCheckDll(void);

// Loads SPIR-V words for shader resource ID (255..302).
// Checks SD cache (<cache_dir>/<id>_<fp16>.spv) first; on miss, translates DXBC
// from Lossless.dll via dxbc-spirv and writes cache file.
// Caller frees *out_words via Switch2LsfgFreeShaderSpirv().
// Returns 1 on success, 0 on failure.
int Switch2LsfgLoadShaderSpirv(uint32_t res_id, int use_fp16,
                               uint32_t** out_words, size_t* out_word_count);

void Switch2LsfgFreeShaderSpirv(uint32_t* words);

// Optional override for host unit tests (defaults to sdmc:/switch/spidermansd/...).
void Switch2LsfgSetPaths(const char* dll_path, const char* cache_dir);

#ifdef __cplusplus
}
#endif
