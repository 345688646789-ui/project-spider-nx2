// Metal renderer options Spider-Man: Shattered Dimensions uses on every host.
#pragma once

#include <cstdlib>
#include <string>

namespace spidermansd {

// Where the app's Background shader compilation switch starts. Off is what the next paragraph
// describes. On builds a shader that is not in the store behind the game: fewer pauses, but until
// it is ready a draw may still wait, be left out or go through a stand-in.
inline constexpr bool kBackgroundByDefault = false;

// Each new shader is compiled before its first draw rather than in the background, so a draw is
// never skipped or sent through the renderer's vertex-only placeholder while its shader builds:
// no black flashes or wrong colours the first time a level, enemy, cutscene or effect appears.
// The cost is a pause the first time an unrecorded shader is drawn.
//
// Everything already in the shader store (shaders and pipelines recorded in earlier sessions, or
// shipped with the app) is rebuilt before the first draw instead, on all the compile threads, so
// recorded menus and levels have no first-use pauses at all; the app shows the progress
// meanwhile.
//
// Call before the app initializes, so the driver sees it; options already in REX_METAL_OPTIONS
// are kept and come after, so they can override these.
inline void ConfigureShaders(bool background = kBackgroundByDefault) {
  std::string options = "--async_shader_compilation=";
  options += background ? "true" : "false";
  options += " --metal_prebuild_stored_pipelines=true";
  if (const char* given = std::getenv("REX_METAL_OPTIONS"); given && *given) {
    options += std::string(" ") + given;
  }
  setenv("REX_METAL_OPTIONS", options.c_str(), 1);
}

}  // namespace spidermansd
