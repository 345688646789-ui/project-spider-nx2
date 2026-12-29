// Nintendo Switch 2 native entry point for Spider-Man: Shattered Dimensions
// Powered by ReXGlue SDK v0.13.1 + libounce + OunceVK (Vulkan) + kaiHEN

#include <sys/stat.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <exception>
#include <string>
#include <vector>

#include <switch.h>

#include <rex/app/title_app.h>
#include <rex/cli.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/platform/dynlib.h>
#include <rex/ppc/image.h>

#include "generated/default/spidermansd_init.h"

// Leave ~5.8 GiB free in OS physical memory pool for svcMapPhysicalMemory
extern "C" size_t __nx_heap_size = 3ull * 1024 * 1024 * 1024;

extern "C" void BootTrace(const char* fmt, ...);
extern "C" void Switch2InitClocks(void);
extern "C" void Switch2RestoreHeap(void);
extern "C" void Switch2LogHeapRestore(void);
extern "C" void BootTraceMemory(const char* where);

extern "C" {
void spidermansd_gamelogic_RegisterModule(rex::kernel::IFunctionRegistrar* registrar);
const rex::ppc::PPCImage* spidermansd_gamelogic_GetModuleImage();
}

namespace {

void EnsureDirectory(const char* path) {
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
}

void RegisterStaticGameModules() {
  static const rex::platform::StaticSymbol kGameLogicSymbols[] = {
      {"ReXRegisterModule", reinterpret_cast<void*>(&spidermansd_gamelogic_RegisterModule)},
      {"ReXGetModuleImage", reinterpret_cast<void*>(&spidermansd_gamelogic_GetModuleImage)},
  };
  rex::platform::RegisterStaticLibrary("spidermansd_gamelogic", kGameLogicSymbols);
}

std::string DetectGameDataRoot() {
  std::error_code ec;
  // Prefer sdmc:/switch/spidermansd/assets if default.xex or data/ is placed there,
  // otherwise use sdmc:/switch/spidermansd directly.
  if (std::filesystem::exists("sdmc:/switch/spidermansd/assets/default.xex", ec) ||
      std::filesystem::exists("sdmc:/switch/spidermansd/assets/data", ec)) {
    return "sdmc:/switch/spidermansd/assets";
  }
  return "sdmc:/switch/spidermansd";
}

class SpidermansdSwitch2App : public rex::app::TitleApp {
 public:
  SpidermansdSwitch2App() : TitleApp("spidermansd", kPPCImageConfig) {}
};

}  // namespace

int main(int argc, char** argv) {
  BootTrace("[boot] BUILD_V47 main(): entered (argc=%d)", argc);
  BootTrace("[boot] BUILD_V47 EXP: v1.3: Astra Audit (native 2x MSAA w/ safe fallback + 128KiB pread cache + pthread_detach reaper + honest swap_id/7-bucket GPU/queue profiling) + AMD FSR 1.0 + LSFG 3.1; Port made by CATLANTERN with Grok Bot; Defaults: FG 2X PERF 75%, FSR ON HIGH, 30 FPS CAP, HUD OFF; L+R+Down = Menu");
  BootTrace("[boot] BUILD_V42 EXP DOWNSCALE: video mode reported to title = 960x540 (16:9, widescreen=1, hi_def=1), was 1280x720 -> title picks 1120x632");
  Switch2InitClocks();
  // BUILD_V11: disable NAK uniform-GPR promotion before any Vulkan device exists
  // (OunceVK / NVK 0x808 OpKill shader glitches). An explicit NAK_DEBUG still wins.
  setenv("NAK_DEBUG", "nougpr", 0);
  // BUILD_V42: do not read Mesa/NVK disk shader cache wholesale before the first frame (aw-nx2).
  setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
  // BUILD_V42: async Vulkan submit thread in Mesa/OunceVK (UnleashedRecomp-NX2).
  setenv("MESA_VK_ENABLE_SUBMIT_THREAD", "1", 0);
  BootTrace("[boot] BUILD_V42 MESA_VK_ENABLE_SUBMIT_THREAD=%s", getenv("MESA_VK_ENABLE_SUBMIT_THREAD") ? getenv("MESA_VK_ENABLE_SUBMIT_THREAD") : "(unset)");
  BootTrace("[boot] BUILD_V42 NAK_DEBUG=%s", getenv("NAK_DEBUG") ? getenv("NAK_DEBUG") : "(unset)");
  const auto sock_rc = socketInitializeDefault();
  BootTrace("[boot] main(): socketInitializeDefault -> 0x%x", static_cast<unsigned>(sock_rc));

  EnsureDirectory("sdmc:/switch/spidermansd");
  EnsureDirectory("sdmc:/switch/spidermansd/logs");
  EnsureDirectory("sdmc:/switch/spidermansd/saves");
  EnsureDirectory("sdmc:/switch/spidermansd/cache");
  EnsureDirectory("sdmc:/switch/spidermansd/lsfg_cache");
  BootTrace("[boot] main(): directories ensured");

  RegisterStaticGameModules();
  BootTrace("[boot] main(): gamelogic static module registered, game_root=%s", DetectGameDataRoot().c_str());

  const std::string game_root = DetectGameDataRoot();

  std::vector<std::string> raw_args;
  raw_args.push_back("--game_data_root=" + game_root);
  raw_args.push_back("--user_data_root=sdmc:/switch/spidermansd/saves");
  raw_args.push_back("--cache_root=sdmc:/switch/spidermansd/cache");
  raw_args.push_back("--log_file=sdmc:/switch/spidermansd/logs/spidermansd.log");
  raw_args.push_back("--kernel.headless=true");
  // BUILD_V42: force English language & voiceover (XLanguage::kEnglish = 1) regardless of Switch OS language.
  raw_args.push_back("--kernel.user_language=1");
  // BUILD_V42 final: US console country (103) -> XamGetLocale reports United States.
  raw_args.push_back("--kernel.user_country=103");
  // BUILD_V42: async shader compilation re-enabled (default); incomplete frames are still not skipped.
  raw_args.push_back("--gpu.vulkan.async_skip_incomplete_frames=false");
  // BUILD_V42: fix Spider-Sense black screen & Z-clipping corruption (Xenia #666).
  raw_args.push_back("--gpu.xenos.force_depth_clamp=true");
  // BUILD_V42: restore clear_memory_page_state=true (100% clean V18 lighting, UI & text);
  // .usm cutscenes stay 30 FPS via RevalidateRange(..., allow_invalid=true) in SharedMemory!
  raw_args.push_back("--gpu.xenos.clear_memory_page_state=true");
  // BUILD_V42: enable bug-fixed resolve_to_texture (EndRenderPass + tiled/pitch check + on-demand flush + kD24FS8 + k_8 + vkCmdCopyImage).
  raw_args.push_back("--gpu.xenos.resolve_to_texture=true");
  // BUILD_V42: handheld 561 MHz GPU speedups (single submit/frame, no 2x MSAA, 32-bpp sRGB gamma RTs, no host OQ stalls).
  raw_args.push_back("--gpu.vulkan.submit_on_primary_buffer_end=false");
  // BUILD_V42: disable anisotropic texture filtering on Switch 2 handheld 561 MHz GPU (saves texture bandwidth).
  raw_args.push_back("--gpu.anisotropic_override=0");
  // BUILD_V47: enable native 2x MSAA when OunceVK reports full 2x color/depth/stencil/int support (auto-falls back to 4x otherwise).
  raw_args.push_back("--gpu.xenos.native_2x_msaa=true");
  raw_args.push_back("--gpu.xenos.gamma_render_target_as_unorm16=false");
  raw_args.push_back("--gpu.xenos.occlusion_query_enable=false");
  // BUILD_V42: disable guest 60 Hz VBlank quantization (Switch 2 FIFO swapchain still caps at 60 Hz without tearing).
  raw_args.push_back("--gpu.vsync=false");
  for (int i = 1; i < argc; ++i) {
    if (argv[i]) {
      raw_args.emplace_back(argv[i]);
    }
  }
  const rex::CLIArgList args = rex::CLIArgList::Parse(raw_args);

  BootTrace("[boot] main(): constructing TitleApp");
  int rc = 0;
  {
  SpidermansdSwitch2App app;
  BootTrace("[boot] main(): TitleApp constructed, calling Init");
  BootTrace("[boot] main(): args count=%zu argv=%p argv0=%s", args.GetAll().size(),
            static_cast<void*>(argv), (argc > 0 && argv && argv[0]) ? argv[0] : "(null)");
  BootTraceMemory("before Init");
  bool inited = false;
  try {
    inited = static_cast<bool>(app.Init(args));
  } catch (const std::exception& e) {
    BootTrace("[boot] main(): Init threw %s", e.what());
    BootTraceMemory("Init exception");
    inited = false;
  } catch (...) {
    BootTrace("[boot] main(): Init threw unknown exception");
    BootTraceMemory("Init exception");
    inited = false;
  }
  BootTrace("[boot] main(): Init -> %d", inited ? 1 : 0);
  if (inited) {
    BootTrace("[boot] main(): calling LaunchTitle");
    auto launch_result = app.LaunchTitle();
    const bool launched = static_cast<bool>(launch_result);
    if (!launched) {
      BootTrace("[boot] main(): LaunchTitle FAILED: %s", launch_result.error().message.c_str());
    }
    BootTrace("[boot] main(): LaunchTitle -> %d", launched ? 1 : 0);
    if (launched) {
      app.Run();
      BootTrace("[boot] main(): Run returned");
    }
  }
  rc = app.Shutdown();
  BootTrace("[boot] main(): Shutdown -> %d", rc);
  }
  socketExit();
  Switch2RestoreHeap();
  Switch2LogHeapRestore();
  return rc;
}
