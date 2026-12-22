#include "lsfg_shader_loader.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include <sys/stat.h>

#include "dxbc/dxbc_container.h"
#include "dxbc/dxbc_converter.h"
#include "ir/ir.h"
#include "ir/ir_builder.h"
#include "ir/ir_legalize.h"
#include "ir/passes/ir_pass_lower_io.h"
#include "spirv/spirv_builder.h"
#include "spirv/spirv_mapping.h"
#include "util/util_byte_stream.h"
#include "util/util_log.h"

#ifndef LSFG_HOST_UNIT_TEST
extern "C" void BootTrace(const char* fmt, ...);
#else
#include <cstdarg>
static void BootTrace(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(stderr, fmt, ap);
  std::fputc('\n', stderr);
  va_end(ap);
}
#endif

namespace {

std::string g_dll_path = "sdmc:/switch/spidermansd/Lossless.dll";
std::string g_cache_dir = "sdmc:/switch/spidermansd/lsfg_cache";

bool g_dll_loaded = false;
int g_dll_status = 0;  // 0=not checked/missing, 1=ok, -1=invalid
std::unordered_map<uint32_t, std::vector<uint8_t>> g_dxbc_resources;

// Quiet logger for dxbc-spirv (only log errors to BootTrace)
class QuietDxbcLogger final : public dxbc_spv::util::Logger {
 public:
  dxbc_spv::util::LogLevel getMinimumSeverity() override { return dxbc_spv::util::LogLevel::eError; }
  void message(dxbc_spv::util::LogLevel, const char* msg) override {
    BootTrace("[LSFG] dxbc-spirv error: %s", msg ? msg : "(null)");
  }
};

// Bounds-checked LE readers for PE32+ parsing (zero external deps, no exceptions)
inline bool ReadU16(const std::vector<uint8_t>& buf, size_t off, uint16_t& out) {
  if (off + 2 > buf.size() || off + 2 < off) return false;
  out = static_cast<uint16_t>(buf[off]) | (static_cast<uint16_t>(buf[off + 1]) << 8);
  return true;
}

inline bool ReadU32(const std::vector<uint8_t>& buf, size_t off, uint32_t& out) {
  if (off + 4 > buf.size() || off + 4 < off) return false;
  out = static_cast<uint32_t>(buf[off]) |
        (static_cast<uint32_t>(buf[off + 1]) << 8) |
        (static_cast<uint32_t>(buf[off + 2]) << 16) |
        (static_cast<uint32_t>(buf[off + 3]) << 24);
  return true;
}

bool ParsePeRsrcRcdata(const std::vector<uint8_t>& data,
                       std::unordered_map<uint32_t, std::vector<uint8_t>>& out_res,
                       const char** out_err) {
  out_res.clear();
  uint16_t dos_magic = 0;
  uint32_t pe_off = 0;
  if (!ReadU16(data, 0, dos_magic) || dos_magic != 0x5A4Du) {
    *out_err = "bad DOS magic";
    return false;
  }
  if (!ReadU32(data, 0x3C, pe_off)) {
    *out_err = "bad e_lfanew";
    return false;
  }
  uint32_t pe_sig = 0;
  if (!ReadU32(data, pe_off, pe_sig) || pe_sig != 0x00004550u) {
    *out_err = "bad PE signature";
    return false;
  }
  uint16_t num_sections = 0;
  uint16_t opt_hdr_size = 0;
  if (!ReadU16(data, pe_off + 6, num_sections) ||
      !ReadU16(data, pe_off + 20, opt_hdr_size)) {
    *out_err = "truncated COFF header";
    return false;
  }
  const size_t opt_off = static_cast<size_t>(pe_off) + 24u;
  uint16_t opt_magic = 0;
  if (!ReadU16(data, opt_off, opt_magic)) {
    *out_err = "truncated optional header";
    return false;
  }
  // Resource DataDirectory is index 2:
  // PE32 (0x10B): DataDirectory starts at opt_off + 96 -> index 2 at +112
  // PE32+ (0x20B): DataDirectory starts at opt_off + 112 -> index 2 at +128
  size_t rsrc_dd_off = 0;
  if (opt_magic == 0x20Bu) {
    rsrc_dd_off = opt_off + 128u;
  } else if (opt_magic == 0x10Bu) {
    rsrc_dd_off = opt_off + 112u;
  } else {
    *out_err = "unsupported PE optional magic";
    return false;
  }
  uint32_t rsrc_rva = 0, rsrc_size = 0;
  if (!ReadU32(data, rsrc_dd_off, rsrc_rva) || !ReadU32(data, rsrc_dd_off + 4, rsrc_size) ||
      rsrc_rva == 0 || rsrc_size == 0) {
    *out_err = "no resource directory";
    return false;
  }

  // Locate section containing rsrc_rva
  const size_t sect_off = opt_off + opt_hdr_size;
  bool found_sect = false;
  size_t rsrc_file_base = 0;
  for (uint16_t i = 0; i < num_sections; ++i) {
    const size_t sh = sect_off + static_cast<size_t>(i) * 40u;
    uint32_t vsize = 0, vaddr = 0, fsize = 0, foff = 0;
    if (!ReadU32(data, sh + 8, vsize) || !ReadU32(data, sh + 12, vaddr) ||
        !ReadU32(data, sh + 16, fsize) || !ReadU32(data, sh + 20, foff)) {
      *out_err = "truncated section header";
      return false;
    }
    const uint32_t span = (vsize > fsize) ? vsize : fsize;
    if (rsrc_rva >= vaddr && rsrc_rva < vaddr + span) {
      rsrc_file_base = static_cast<size_t>(rsrc_rva - vaddr) + foff;
      found_sect = true;
      break;
    }
  }
  if (!found_sect || rsrc_file_base >= data.size()) {
    *out_err = "rsrc section not found";
    return false;
  }

  // Level 1: Type directory -> find RT_RCDATA (id == 10)
  uint16_t l1_named = 0, l1_id = 0;
  if (!ReadU16(data, rsrc_file_base + 12, l1_named) ||
      !ReadU16(data, rsrc_file_base + 14, l1_id)) {
    *out_err = "truncated L1 rsrc dir";
    return false;
  }
  const uint32_t l1_total = static_cast<uint32_t>(l1_named) + l1_id;
  bool found_rcdata = false;
  size_t l2_off = 0;
  for (uint32_t i = 0; i < l1_total; ++i) {
    uint32_t id = 0, off = 0;
    const size_t e = rsrc_file_base + 16u + static_cast<size_t>(i) * 8u;
    if (!ReadU32(data, e, id) || !ReadU32(data, e + 4, off)) {
      *out_err = "truncated L1 entry";
      return false;
    }
    if (id == 10u && (off & 0x80000000u)) {
      l2_off = rsrc_file_base + (off & 0x7FFFFFFFu);
      found_rcdata = true;
      break;
    }
  }
  if (!found_rcdata) {
    *out_err = "RT_RCDATA not found";
    return false;
  }

  // Level 2: Name/ID directory -> collect numeric IDs 255..302
  uint16_t l2_named = 0, l2_id = 0;
  if (!ReadU16(data, l2_off + 12, l2_named) || !ReadU16(data, l2_off + 14, l2_id)) {
    *out_err = "truncated L2 rsrc dir";
    return false;
  }
  const uint32_t l2_total = static_cast<uint32_t>(l2_named) + l2_id;
  for (uint32_t i = 0; i < l2_total; ++i) {
    uint32_t res_id = 0, off = 0;
    const size_t e = l2_off + 16u + static_cast<size_t>(i) * 8u;
    if (!ReadU32(data, e, res_id) || !ReadU32(data, e + 4, off)) {
      *out_err = "truncated L2 entry";
      return false;
    }
    if (res_id < 255u || res_id > 302u || (off & 0x80000000u) == 0) {
      continue;
    }
    // Level 3: Language directory -> take first data entry
    const size_t l3_off = rsrc_file_base + (off & 0x7FFFFFFFu);
    uint16_t l3_named = 0, l3_id = 0;
    if (!ReadU16(data, l3_off + 12, l3_named) || !ReadU16(data, l3_off + 14, l3_id) ||
        (l3_named + l3_id) == 0) {
      continue;
    }
    uint32_t lang_id = 0, data_entry_rel = 0;
    if (!ReadU32(data, l3_off + 16, lang_id) || !ReadU32(data, l3_off + 20, data_entry_rel) ||
        (data_entry_rel & 0x80000000u) != 0) {
      continue;
    }
    const size_t de_off = rsrc_file_base + data_entry_rel;
    uint32_t data_rva = 0, data_size = 0;
    if (!ReadU32(data, de_off, data_rva) || !ReadU32(data, de_off + 4, data_size)) {
      continue;
    }
    if (data_rva < rsrc_rva || data_size == 0) {
      continue;
    }
    const size_t file_pos = rsrc_file_base + static_cast<size_t>(data_rva - rsrc_rva);
    if (file_pos + data_size > data.size() || file_pos + data_size < file_pos) {
      continue;
    }
    out_res[res_id].assign(data.begin() + file_pos, data.begin() + file_pos + data_size);
  }

  for (uint32_t id = 255u; id <= 302u; ++id) {
    if (out_res.find(id) == out_res.end()) {
      *out_err = "missing one or more shader resources 255..302";
      return false;
    }
  }
  return true;
}

int EnsureDllLoaded() {
  if (g_dll_loaded) {
    return g_dll_status;
  }
  g_dll_loaded = true;
  std::FILE* fp = std::fopen(g_dll_path.c_str(), "rb");
  if (!fp) {
    BootTrace("[LSFG] Lossless.dll not found at %s", g_dll_path.c_str());
    g_dll_status = 0;
    return 0;
  }
  std::fseek(fp, 0, SEEK_END);
  const long sz = std::ftell(fp);
  std::fseek(fp, 0, SEEK_SET);
  if (sz <= 0 || sz > 64 * 1024 * 1024) {
    std::fclose(fp);
    BootTrace("[LSFG] Lossless.dll invalid size=%ld at %s", sz, g_dll_path.c_str());
    g_dll_status = -1;
    return -1;
  }
  std::vector<uint8_t> raw(static_cast<size_t>(sz));
  const size_t rd = std::fread(raw.data(), 1, raw.size(), fp);
  std::fclose(fp);
  if (rd != raw.size()) {
    BootTrace("[LSFG] Lossless.dll short read (%zu/%zu)", rd, raw.size());
    g_dll_status = -1;
    return -1;
  }

  const char* err = "unknown";
  if (!ParsePeRsrcRcdata(raw, g_dxbc_resources, &err)) {
    BootTrace("[LSFG] Lossless.dll PE parse failed: %s (found %zu shaders)",
              err, g_dxbc_resources.size());
    g_dxbc_resources.clear();
    g_dll_status = -1;
    return -1;
  }

  BootTrace("[LSFG] Lossless.dll parsed OK: %zu DXBC shaders (255..302) from %s",
            g_dxbc_resources.size(), g_dll_path.c_str());
  g_dll_status = 1;
  return 1;
}

bool TranslateDxbcToSpirv(const std::vector<uint8_t>& dxbc_bytes, bool use_fp16,
                          std::vector<uint32_t>& out_spv) {
  static QuietDxbcLogger s_logger;
  (void)s_logger;

  dxbc_spv::util::ByteReader reader(dxbc_bytes.data(), dxbc_bytes.size());
  dxbc_spv::dxbc::Container container(reader);
  if (!container) {
    return false;
  }

  dxbc_spv::dxbc::Converter::Options dxbc_opts{};
  dxbc_opts.includeDebugNames = false;
  dxbc_opts.name = "lsfg_cs";

  dxbc_spv::ir::Builder builder;
  dxbc_spv::dxbc::Converter converter(std::move(container), dxbc_opts);
  if (!converter.convertShader(builder)) {
    return false;
  }

  dxbc_spv::ir::CompileOptions compile_opts{};
  compile_opts.min16Options.enableFloat16 = use_fp16;
  compile_opts.min16Options.enableInt16 = true;
  compile_opts.bufferOptions.useTypedForSparseFeedback = true;
  compile_opts.bufferIndexing.allowDynamicIndexing = true;
  compile_opts.cseOptions.relocateDescriptorLoad = true;
  compile_opts.cseOptions.resolveOverlappingLoads = true;
  compile_opts.descriptorIndexing.optimizeDescriptorIndexing = true;

  dxbc_spv::ir::legalizeIr(builder, compile_opts);

  {
    dxbc_spv::ir::LowerIoPass pass(builder);
    pass.lowerSampleCountToSpecConstant(0u);
  }

  dxbc_spv::spirv::BasicResourceMapping mapping{};
  dxbc_spv::spirv::SpirvBuilder::Options spv_opts{};
  spv_opts.includeDebugNames = false;
  spv_opts.floatControls2 = false;
  spv_opts.supportedRoundModesF16 =
      spv_opts.supportedRoundModesF32 =
      spv_opts.supportedRoundModesF64 =
          dxbc_spv::ir::RoundMode::eNearestEven | dxbc_spv::ir::RoundMode::eZero;
  spv_opts.supportedDenormModesF16 =
      spv_opts.supportedDenormModesF32 =
      spv_opts.supportedDenormModesF64 =
          dxbc_spv::ir::DenormMode::eFlush | dxbc_spv::ir::DenormMode::ePreserve;

  dxbc_spv::spirv::SpirvBuilder spv_builder(builder, mapping, spv_opts);
  spv_builder.buildSpirvBinary();

  size_t byte_size = 0;
  spv_builder.getSpirvBinary(byte_size, nullptr);
  if (byte_size < 20 || (byte_size % 4) != 0) {
    return false;
  }
  out_spv.resize(byte_size / 4);
  spv_builder.getSpirvBinary(byte_size, out_spv.data());
  return out_spv[0] == 0x07230203u;
}

}  // namespace

extern "C" void Switch2LsfgSetPaths(const char* dll_path, const char* cache_dir) {
  if (dll_path && *dll_path) g_dll_path = dll_path;
  if (cache_dir && *cache_dir) g_cache_dir = cache_dir;
  g_dll_loaded = false;
  g_dll_status = 0;
  g_dxbc_resources.clear();
}

extern "C" int Switch2LsfgCheckDll(void) {
  return EnsureDllLoaded();
}

extern "C" int Switch2LsfgLoadShaderSpirv(uint32_t res_id, int use_fp16,
                                          uint32_t** out_words, size_t* out_word_count) {
  if (!out_words || !out_word_count) return 0;
  *out_words = nullptr;
  *out_word_count = 0;

  char cache_path[512];
  std::snprintf(cache_path, sizeof(cache_path), "%s/%u_%d.spv",
                g_cache_dir.c_str(), res_id, use_fp16 ? 1 : 0);

  // 1. Try SD cache first
  if (std::FILE* fp = std::fopen(cache_path, "rb")) {
    std::fseek(fp, 0, SEEK_END);
    const long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz >= 20 && (sz % 4) == 0 && sz <= 4 * 1024 * 1024) {
      auto* buf = static_cast<uint32_t*>(std::malloc(static_cast<size_t>(sz)));
      if (buf) {
        if (std::fread(buf, 1, static_cast<size_t>(sz), fp) == static_cast<size_t>(sz) &&
            buf[0] == 0x07230203u) {
          std::fclose(fp);
          *out_words = buf;
          *out_word_count = static_cast<size_t>(sz) / 4;
          return 1;
        }
        std::free(buf);
      }
    }
    std::fclose(fp);
  }

  // 2. Load DXBC from Lossless.dll and translate via dxbc-spirv
  if (EnsureDllLoaded() != 1) {
    return 0;
  }
  auto it = g_dxbc_resources.find(res_id);
  if (it == g_dxbc_resources.end()) {
    BootTrace("[LSFG] shader res_id=%u not found in Lossless.dll", res_id);
    return 0;
  }

  std::vector<uint32_t> spv;
  if (!TranslateDxbcToSpirv(it->second, use_fp16 != 0, spv)) {
    BootTrace("[LSFG] dxbc-spirv failed for res_id=%u fp16=%d", res_id, use_fp16 ? 1 : 0);
    return 0;
  }

  // 3. Best-effort write to SD cache
  mkdir(g_cache_dir.c_str(), 0755);
  if (std::FILE* fp = std::fopen(cache_path, "wb")) {
    std::fwrite(spv.data(), sizeof(uint32_t), spv.size(), fp);
    std::fclose(fp);
  }

  auto* buf = static_cast<uint32_t*>(std::malloc(spv.size() * sizeof(uint32_t)));
  if (!buf) return 0;
  std::memcpy(buf, spv.data(), spv.size() * sizeof(uint32_t));
  *out_words = buf;
  *out_word_count = spv.size();
  return 1;
}

extern "C" void Switch2LsfgFreeShaderSpirv(uint32_t* words) {
  std::free(words);
}
