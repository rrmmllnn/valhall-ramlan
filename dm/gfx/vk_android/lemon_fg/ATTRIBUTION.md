# Lemon FG

Frame generation from the Lemon emulator (Lemon Project), commit
a9e96c26d28068424e07e76743700218553f0d9e, GPL-3.0-or-later (see LICENSE).

- `shaders/lemon_fg_*.comp`: the six compute shaders, unmodified from
  `src/video_core/host_shaders/` in Lemon, compiled with
  `glslc -fshader-stage=compute --target-env=vulkan1.1 -O` into
  `runtime/nvn/vulkan/lemon_fg_spv.h`.
- The chain logic (Lemon `src/video_core/renderer_vulkan/present/lemon_fg.cpp`)
  is ported to raw Vulkan in `runtime/nvn/vulkan/lemonfg_present.cpp`.
