// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's key guide icons as Switch 2 buttons. The game's PlayStation icons
// (KG_* in menu/common.tpf.dcx, and the HUD atlas MENU_Common_00091) are known by their bytes,
// hashed from the file the game actually loads (a mod's copy when one replaces it), and sampled
// from the embedded Switch icons instead (bb_switch_prompt_icons.inc, made by make_prompt_icons.py
// from Zacksly's "Switch Button Icons and Controls", CC BY 3.0, modified). The d-pad icons stay
// the game's own. BB_BUTTON_PROMPTS=0 (config.ini button_prompts = playstation): all the game's.
#include "bbport_button_prompts.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <miniz.h>
#include <xxhash.h>

extern "C" {
// runner/file/bb_switch_file.c: a game path through the file layer in use (mods included).
int bb_switch_file_translate_guest(const char* guest, char* out, std::size_t out_size);
}

namespace {
#include "bb_switch_prompt_icons.inc"
}

namespace BbPrompts {
namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// The game's icons in IconOf's order.
constexpr const char* IconNames[] = {
    "KG_OK",   "KG_Cancel", "KG_R_U",  "KG_R_L",  "KG_L1",   "KG_L2",   "KG_R1",    "KG_R2",
    "KG_L3",   "KG_R3",     "KG_Start", "KG_TP_L", "KG_TP_R", "KG_L_U",  "KG_L_D",   "KG_L_L",
    "KG_L_R",  "KG_L_UD",   "KG_L_LR", "KG_L_UDLR", "KG_LS",  "KG_RS",
};
constexpr std::size_t IconCount = std::size(IconNames);
constexpr std::size_t GameIconBytes = 1024; // 32x32 BC7, one level

struct AtlasDef {
    const char* name;
    u32 width, height, bytes; ///< BC7, one level
    std::array<std::pair<u32, u32>, 3> cells;
    std::array<const char*, 3> icons;
};
constexpr AtlasDef Atlases[] = {
    {"MENU_Common_00091", 1024, 512, 1024 * 512, {{{658, 120}, {691, 120}, {723, 120}}},
     {"KG_OK", "KG_Cancel", "KG_L3"}},
};
constexpr std::size_t AtlasCount = std::size(Atlases);

std::array<u64, IconCount> icon_hashes{};
std::array<u64, AtlasCount> atlas_hashes{};
std::array<std::vector<AtlasCell>, AtlasCount> atlas_cells{};
std::array<std::array<u8, GameIconBytes>, IconCount> icon_bytes{};
std::once_flag loader_started;
std::thread loader;
std::once_flag loader_joined;
std::atomic<bool> table_ready{false};

u32 Be32(const u8* p) {
    return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3];
}
u32 Le32(const u8* p) {
    return u32(p[0]) | u32(p[1]) << 8 | u32(p[2]) << 16 | u32(p[3]) << 24;
}

bool On() {
    static const bool on = [] {
        const char* env = std::getenv("BB_BUTTON_PROMPTS");
        return !(env && env[0] == '0');
    }();
    return on;
}

/// config.ini swap_ab_xy (main.c sets BB_SWAP_BUTTONS=1). The game's cross is then
/// pressed with A and its triangle with Y, so each game icon takes the other icon of its pair.
const char* SwitchIconFor(const char* game_icon) {
    static const bool swapped = [] {
        const char* env = std::getenv("BB_SWAP_BUTTONS");
        return env && env[0] == '1';
    }();
    if (!swapped) {
        return game_icon;
    }
    static constexpr std::pair<std::string_view, const char*> Pairs[] = {
        {"KG_OK", "KG_Cancel"}, {"KG_Cancel", "KG_OK"}, {"KG_R_U", "KG_R_L"}, {"KG_R_L", "KG_R_U"},
    };
    for (const auto& [from, to] : Pairs) {
        if (from == game_icon) {
            return to;
        }
    }
    return game_icon;
}

/// The icons' hashes from menu/common.tpf.dcx (DCX: zlib "DFLT"; TPF of the PS4).
void LoadTable() {
    constexpr const char* Guest = "/app0/dvdroot_ps4/menu/common.tpf.dcx";
    char path[1024];
    if (bb_switch_file_translate_guest(Guest, path, sizeof(path)) != 0) {
        std::printf("Button prompts: %s not found: the game's icons stay\n", Guest);
        return;
    }
    std::vector<u8> file;
    if (FILE* f = std::fopen(path, "rb")) {
        std::fseek(f, 0, SEEK_END);
        file.resize(std::size_t(std::max(0L, std::ftell(f))));
        std::fseek(f, 0, SEEK_SET);
        if (std::fread(file.data(), 1, file.size(), f) != file.size()) {
            file.clear();
        }
        std::fclose(f);
    }
    if (file.size() < 0x50 || std::memcmp(file.data(), "DCX\0", 4) != 0 ||
        std::memcmp(file.data() + 0x18, "DCS\0", 4) != 0 ||
        std::memcmp(file.data() + 0x28, "DFLT", 4) != 0 ||
        std::memcmp(file.data() + 0x44, "DCA\0", 4) != 0) {
        std::printf("Button prompts: %s is not a DCX (DFLT) file: the game's icons stay\n", path);
        return;
    }
    const u32 unpacked = Be32(file.data() + 0x1c);
    const std::size_t stream = 0x44 + Be32(file.data() + 0x48);
    if (unpacked == 0 || unpacked > (256u << 20) || stream >= file.size()) {
        return;
    }
    std::vector<u8> tpf(unpacked);
    mz_ulong length = unpacked;
    if (mz_uncompress(tpf.data(), &length, file.data() + stream, mz_ulong(file.size() - stream)) !=
            MZ_OK ||
        length != unpacked) {
        std::printf("Button prompts: %s does not unpack: the game's icons stay\n", path);
        return;
    }
    file = {};
    if (tpf.size() < 0x10 || std::memcmp(tpf.data(), "TPF\0", 4) != 0) {
        return;
    }
    const u32 count = Le32(tpf.data() + 8);
    const bool utf16 = tpf[0xe] == 1 || tpf[0xe] == 2;
    constexpr std::size_t Stride = 36;
    u32 found = 0;
    for (u32 i = 0; i < count && 0x10 + (i + 1) * Stride <= tpf.size(); ++i) {
        const u8* e = tpf.data() + 0x10 + i * Stride;
        const u32 offset = Le32(e), size = Le32(e + 4), name_offset = Le32(e + 24);
        if (name_offset >= tpf.size()) {
            continue;
        }
        std::string name;
        for (std::size_t p = name_offset; p + (utf16 ? 1 : 0) < tpf.size(); p += utf16 ? 2 : 1) {
            const u32 c = utf16 ? u32(tpf[p]) | u32(tpf[p + 1]) << 8 : tpf[p];
            if (c == 0 || name.size() > 64) {
                break;
            }
            name.push_back(c < 0x80 ? char(c) : '?');
        }
        for (std::size_t k = 0; k < AtlasCount; ++k) {
            if (name == Atlases[k].name && size == Atlases[k].bytes &&
                u64(offset) + size <= tpf.size()) {
                atlas_hashes[k] = XXH3_64bits(tpf.data() + offset, size);
            }
        }
        for (std::size_t k = 0; k < IconCount; ++k) {
            if (name == IconNames[k] && size == GameIconBytes && u64(offset) + size <= tpf.size()) {
                icon_hashes[k] = XXH3_64bits(tpf.data() + offset, size);
                std::memcpy(icon_bytes[k].data(), tpf.data() + offset, GameIconBytes);
                ++found;
            }
        }
    }
    u32 atlases = 0;
    for (std::size_t k = 0; k < AtlasCount; ++k) {
        for (std::size_t c = 0; atlas_hashes[k] && c < Atlases[k].cells.size(); ++c) {
            for (std::size_t i = 0; i < IconCount; ++i) {
                if (icon_hashes[i] && std::string_view{IconNames[i]} == Atlases[k].icons[c]) {
                    atlas_cells[k].push_back(
                        {Atlases[k].cells[c].first, Atlases[k].cells[c].second, u32(i + 1)});
                }
            }
        }
        atlases += !atlas_cells[k].empty();
    }
    std::printf("Button prompts: %u of the game's %zu key guide icons and %u of %zu HUD atlases found "
                "in %s (%s)\n",
                found, IconCount, atlases, AtlasCount, path,
                found ? "Switch 2 buttons; config.ini button_prompts = playstation: off" : "off");
}

void WaitTable() {
    std::call_once(loader_joined, [] {
        Start();
        if (loader.joinable()) {
            loader.join();
        }
        table_ready = true;
    });
}

} // namespace

void Start() {
    std::call_once(loader_started, [] {
        if (On()) {
            loader = std::thread{LoadTable};
        }
    });
}

bool Enabled() {
    if (!On()) {
        return false;
    }
    WaitTable();
    return std::any_of(icon_hashes.begin(), icon_hashes.end(), [](u64 h) { return h != 0; });
}

const std::uint8_t* IconBytes(std::uint32_t icon) {
    return icon >= 1 && icon <= IconCount && icon_hashes[icon - 1] ? icon_bytes[icon - 1].data()
                                                                    : nullptr;
}

u32 IconOf(const void* data, std::size_t size) {
    if (!On() || size < GameIconBytes) {
        return 0;
    }
    WaitTable();
    const u64 hash = XXH3_64bits(data, GameIconBytes);
    for (std::size_t i = 0; i < IconCount; ++i) {
        if (icon_hashes[i] != 0 && icon_hashes[i] == hash) {
            return u32(i + 1);
        }
    }
    return 0;
}

u32 AtlasOf(const void* data, std::size_t size, u32 width, u32 height) {
    if (!On()) {
        return 0;
    }
    for (std::size_t k = 0; k < AtlasCount; ++k) {
        if (Atlases[k].width != width || Atlases[k].height != height || size < Atlases[k].bytes) {
            continue;
        }
        WaitTable();
        if (atlas_hashes[k] && !atlas_cells[k].empty() &&
            XXH3_64bits(data, Atlases[k].bytes) == atlas_hashes[k]) {
            return u32(k + 1);
        }
    }
    return 0;
}

std::span<const AtlasCell> AtlasCells(u32 atlas) {
    if (atlas == 0 || atlas > AtlasCount || !table_ready) {
        return {};
    }
    return atlas_cells[atlas - 1];
}

/// The Switch icons, once: one pad, so they never change after the first call.
bool Update(u32 generation, Set& out) {
    constexpr u32 Generation = 1;
    if (!On() || generation == Generation) {
        return false;
    }
    constexpr std::size_t Pixels = std::size_t(IconSize) * IconSize;
    static_assert(kSwitchIconBytes == kSwitchIconCount * Pixels * 4);
    std::vector<u32> blob(kSwitchIconCount * Pixels);
    mz_ulong length = kSwitchIconBytes;
    if (mz_uncompress(reinterpret_cast<unsigned char*>(blob.data()), &length, kSwitchIconBlob,
                      sizeof(kSwitchIconBlob)) != MZ_OK ||
        length != kSwitchIconBytes) {
        std::printf("Button prompts: the Switch icons do not unpack: the game's icons stay\n");
        out.generation = Generation;
        out.count = u32(IconCount);
        out.drawn.assign(IconCount, false);
        return true;
    }
    out.generation = Generation;
    out.count = u32(IconCount);
    out.drawn.assign(IconCount, false);
    out.pixels.assign(IconCount * Pixels, 0);
    u32 drawn = 0;
    for (std::size_t s = 0; s < kSwitchIconCount; ++s) {
        for (std::size_t i = 0; i < IconCount; ++i) {
            if (icon_hashes[i] != 0 &&
                std::string_view{SwitchIconFor(IconNames[i])} == kSwitchIconNames[s]) {
                std::memcpy(out.pixels.data() + i * Pixels, blob.data() + s * Pixels,
                            Pixels * sizeof(u32));
                out.drawn[i] = true;
                ++drawn;
            }
        }
    }
    std::printf("Button prompts: %u Switch 2 icons in place of the game's (d-pad icons stay)\n", drawn);
    return true;
}

} // namespace BbPrompts

// main.c starts reading the game's icons as soon as the file layer is up.
extern "C" void bb_switch_prompts_start(void) {
    BbPrompts::Start();
}
