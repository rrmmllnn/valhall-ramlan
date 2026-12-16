// ramlan.23: ZeroFG 1.3 (ZeroFGLabs/ZeroFG, Apache-2.0, vendored in zerofg/) behind a C
// shim for vka_framegen.c. ReallyZero mode (DM_ZEROFG_MODE=0, fastest for Mali in the
// official 2.1.0), direct RGBA8 output (DM_ZEROFG_RGBA8_OUT), backend DM_ZEROFG_BACKEND
// (0 auto, 1 compat, 2 modern). ZeroFG records into our command buffer on our queue;
// it never submits or presents.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct vka_zfg vka_zfg;
// NULL on failure (status written to *why when given). Retries kCompat when kAuto fails.
vka_zfg *vka_zfg_new(VkInstance inst, VkPhysicalDevice pd, VkDevice dev,
                     PFN_vkGetInstanceProcAddr gipa, int backend, int *why);
int vka_zfg_resize(vka_zfg *z, uint32_t w, uint32_t h);   // RGBA8 in, RGBA8 out
// previous/current: sampled RGBA8 in GENERAL layout, sequences strictly increasing.
// output: storage+transfer-dst RGBA8; ends in GENERAL layout.
int vka_zfg_interp(vka_zfg *z, VkCommandBuffer cb, uint32_t ctx,
                   VkImage prev, VkImageView prev_view, uint64_t prev_seq,
                   VkImage cur, VkImageView cur_view, uint64_t cur_seq,
                   float phase, VkImage out, VkImageView out_view,
                   uint32_t w, uint32_t h);
void vka_zfg_free(vka_zfg *z);
#ifdef __cplusplus
}
#endif
