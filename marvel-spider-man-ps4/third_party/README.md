# Third-Party Dependencies

To keep this repository lightweight, 100% source-only, and free of large vendored headers or prebuilt
static libraries, the `third_party/` directory is not committed here.

Populate `marvel-spider-man-ps4/third_party/` from upstream `bloodborne-ounce`'s `third_party/`
tree (matching the build expectations of `build.sh`, `renderer/build-renderer.py`, and
`runner/bootrun/CMakeLists.txt`):

- `LibAtrac9` — ATRAC9 audio decoder
- `SDL3` — Switch 2 SDL3 headers & `lib/libSDL3.a`
- `boost` — Boost headers used by shadPS4 video core
- `fmt` — `{fmt}` formatting library
- `half` — IEEE 754 half-precision float headers
- `httplib` — C++ HTTP library (online module)
- `magic_enum` — enum reflection headers
- `miniz` — zlib-compatible compression
- `nlohmann-json` — JSON headers
- `robin-map` — Tessil `tsl::robin_map`
- `sirit` — SPIR-V emitter
- `stb` — `stb_image` / `stb_truetype` headers
- `vma` — Vulkan Memory Allocator
- `vulkan-headers` — Khronos Vulkan C/C++ headers
- `xxhash` — fast hashing
- `zydis` (including `dependencies/zycore`) — x86-64 decoder used by `bbcpu` and `bbrecomp`

You also need the Switch 2 homebrew toolchain installed in `$DEVKITPRO`:
- **devkitA64** (`aarch64-none-elf-gcc`) & **switch-tools**
- **libounce** (`$DEVKITPRO/libounce/cmake/Switch2.cmake`)
- **ouncevk** / Mesa NVK (`$DEVKITPRO/portlibs/switch2/lib/libouncevk.a`)
- Switch portlibs: `libpng16`, `libz`, `libmbedtls`
