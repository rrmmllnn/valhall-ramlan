// SPDX-License-Identifier: GPL-3.0-or-later
// Lemon FG frame generation in Valhall Native's present (ramlan.1): Lemon emulator's own frame
// generation (Lemon Project, GPL-3.0-or-later, commit a9e96c2; shaders in lemon_fg/shaders/,
// compiled into lemon_fg_spv.h), ported to this backend's conventions (every image in GENERAL
// layout, vka_barrier between passes, the vk function table). Same hook as LSFG
// (vka_framegen.c vka_fg_frame routes here when DM_FG_ENGINE=lemon): each game frame is blitted
// into a two-image ring, the shared passes run (luma pyramid at quarter resolution, 3DRS block
// motion search coarse to fine, still/HUD mask), and one generated frame (t=0.5, x2) is
// presented before the game frame with NO hold (a half-interval hold slept the render thread in
// an earlier build and read as slow-motion). Chain runs at DM_LEMONFG_SCALE % of the game extent
// (default 33 for Mali-G615 MC2 since ramlan.3: at 50% the chain stole enough GPU in heavy
// areas to drop the real rate to 12-16 fps, which reads as slow-motion because BOTW's game
// speed follows the real rate, and the large inter-frame motion made the warp glitch on the
// character; the present draw upscales). Needs subgroup basic+arithmetic in
// compute (Mali-G615 has it); on any failure it turns itself off cleanly with the reason in the
// log/status and the game runs on. No Lossless.dll, no null descriptors.
#if defined(__ANDROID__)
#include "vka.h"
#include "vk_android.h"
#include "lemon_fg_spv.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WORK_FORMAT VK_FORMAT_R16G16B16A16_SFLOAT
enum { BLOCK = 8 };
enum { SEARCH_REDUCTION = 4 };
enum { LEVELS = 3 };
enum { SEARCH_STEPS = 3 + 2 * (LEVELS - 2) + 1 };
enum { STILL_PASSES = 3 };
enum { STILL_FINAL = (STILL_PASSES - 1) % 2 };
#define ZERO_BIAS 0.2f
#define SMOOTH_BIAS 1.0f
enum : uint32_t { MODE_EXHAUSTIVE = 0, MODE_FROM_COARSER = 1, MODE_REFINE = 2 };

uint32_t div_ceil(uint32_t v, uint32_t d) { return (v + d - 1) / d; }
static VkExtent2D grid_of(VkExtent2D s) { VkExtent2D r = {div_ceil(s.width, BLOCK), div_ceil(s.height, BLOCK)}; return r; }
uint32_t fbits(float v) { uint32_t u; memcpy(&u, &v, 4); return u; }
double mono_s() { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
int env_int(const char *name, int def) { const char *e = getenv(name); return e && *e ? atoi(e) : def; }

typedef struct Img {
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    VkExtent2D extent;
} Img;
typedef struct Pass {
    VkShaderModule module;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipe_layout;
    VkPipeline pipeline;
    uint32_t push_size;
} Pass;
typedef struct SearchStep {
    VkDescriptorSet set;
    uint32_t push[11];
    VkExtent2D grid;
} SearchStep;
enum { NFR = 3 };
struct L {
    int state;  // 0 not tried, 1 ready, -1 unavailable
    char reason[256];
    VkExtent2D ext, src_ext;
    int scale;
    VkDescriptorPool pool;
    VkSampler sampler;
    Pass luma, search, median, project, still, generate;
    Img frames[2], pyramid[2][LEVELS], fields[LEVELS][2], flows[2], offsets, offsets_filtered,
        still_masks[2];
    vka_img *out;
    VkImageView out_view;
    VkDescriptorSet luma_sets[2], down_sets[2][LEVELS - 1], flow_median_sets[2],
                    still_sets[2][STILL_PASSES], project_sets[2], generate_sets[2],
                    offsets_median_set;
    SearchStep steps[2][SEARCH_STEPS];
    VkExtent2D level_size[LEVELS], grid[LEVELS], still_size;
    uint64_t count, last_pyramid, last_flow;
    double interval, last_call;
    uint32_t warm_streak;
    int generating, no_room, too_slow;
    int paused_slow, slow_streak, fast_streak;  // ramlan.4 pause hysteresis
    VkCommandPool cpool;
    struct { VkCommandBuffer cb; VkFence fence; vka_img *held; } fr[NFR];
    unsigned fi;
} F = {.reason = "off", .scale = 33};

void set_reason(const char *s) { snprintf(F.reason, sizeof F.reason, "%s", s); }
void unavailable(const char *why) {
    F.state = -1; set_reason(why);
    VRED("[lemonfg] frame generation unavailable: %s", why);
}
void img_free(Img *im) {
    if (im->view) vk.vkDestroyImageView(V.dev, im->view, NULL);
    if (im->image) vk.vkDestroyImage(V.dev, im->image, NULL);
    if (im->mem) vk.vkFreeMemory(V.dev, im->mem, NULL);
    memset(im, 0, sizeof *im);
}
void pass_free(Pass *p) {
    if (p->pipeline) vk.vkDestroyPipeline(V.dev, p->pipeline, NULL);
    if (p->pipe_layout) vk.vkDestroyPipelineLayout(V.dev, p->pipe_layout, NULL);
    if (p->set_layout) vk.vkDestroyDescriptorSetLayout(V.dev, p->set_layout, NULL);
    if (p->module) vk.vkDestroyShaderModule(V.dev, p->module, NULL);
    memset(p, 0, sizeof *p);
}
void teardown() {
    if (!F.pool && !F.out && !F.frames[0].image) return;
    vka_queue_idle();
    for (int i = 0; i < NFR; i++) if (F.fr[i].held) { vka_tex_drop(F.fr[i].held); F.fr[i].held = NULL; }
    for (int i = 0; i < 2; i++) img_free(&F.frames[i]);
    for (int i = 0; i < 2; i++) for (size_t l = 0; l < LEVELS; l++) img_free(&F.pyramid[i][l]);
    for (size_t l = 0; l < LEVELS; l++) for (int i = 0; i < 2; i++) img_free(&F.fields[l][i]);
    for (int i = 0; i < 2; i++) img_free(&F.flows[i]);
    for (int i = 0; i < 2; i++) img_free(&F.still_masks[i]);
    img_free(&F.offsets); img_free(&F.offsets_filtered);
    if (F.out_view) vk.vkDestroyImageView(V.dev, F.out_view, NULL);
    F.out_view = VK_NULL_HANDLE;
    if (F.out) vka_tex_drop(F.out);
    F.out = NULL;
    pass_free(&F.luma); pass_free(&F.search); pass_free(&F.median);
    pass_free(&F.project); pass_free(&F.still); pass_free(&F.generate);
    if (F.sampler) vk.vkDestroySampler(V.dev, F.sampler, NULL);
    if (F.pool) vk.vkDestroyDescriptorPool(V.dev, F.pool, NULL);
    F.pool = VK_NULL_HANDLE; F.sampler = VK_NULL_HANDLE;
    F.ext = (VkExtent2D){0, 0}; F.src_ext = (VkExtent2D){0, 0};
    F.count = 0; F.last_pyramid = 0; F.last_flow = 0;
    F.warm_streak = 0; F.interval = 0; F.last_call = 0;
    F.paused_slow = 0; F.slow_streak = 0; F.fast_streak = 0;
}
int img_new(Img *im, VkExtent2D e, VkFormat format) {
    VkImageCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = format;
    ci.extent = (VkExtent3D){e.width, e.height, 1};
    ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vk.vkCreateImage(V.dev, &ci, NULL, &im->image)) return 0;
    VkMemoryRequirements mr = {};
    vk.vkGetImageMemoryRequirements(V.dev, im->image, &mr);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (ai.memoryTypeIndex == UINT32_MAX || vk.vkAllocateMemory(V.dev, &ai, NULL, &im->mem) ||
        vk.vkBindImageMemory(V.dev, im->image, im->mem, 0)) {
        VLOG("[lemonfg] image %ux%u fmt %d: out of memory", e.width, e.height, format);
        return 0;
    }
    VkImageViewCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = im->image; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = format;
    vi.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.vkCreateImageView(V.dev, &vi, NULL, &im->view)) return 0;
    im->extent = e;
    return 1;
}
// The generated frame as a vka_img, so the present shows it as it shows the window texture
vka_img *out_new(VkExtent2D e, VkImageView *view) {
    vka_img *im = (vka_img *)calloc(1, sizeof *im);
    if (!im) return NULL;
    im->serial = 0xF7000000ull; im->refs = 1; im->inited = 1; im->gpu_owned = 1;
    im->f = (vka_fmt){VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, 0, 0, 4, 1, 1};
    im->d.target = NVN_TEXTURE_TARGET_2D; im->d.width = e.width; im->d.height = e.height;
    im->usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    im->aspect = VK_IMAGE_ASPECT_COLOR_BIT; im->w = e.width; im->h = e.height;
    im->depth = im->layers = im->levels = im->samples = 1;
    VkImageCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = im->f.vk;
    ci.extent = (VkExtent3D){e.width, e.height, 1};
    ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL; ci.usage = im->usage;
    VkResult r = vk.vkCreateImage(V.dev, &ci, NULL, &im->img);
    VkMemoryRequirements mr = {};
    if (!r) vk.vkGetImageMemoryRequirements(V.dev, im->img, &mr);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = vka_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    if (!r && ai.memoryTypeIndex == UINT32_MAX) r = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    if (!r) r = vk.vkAllocateMemory(V.dev, &ai, NULL, &im->m.dm);
    if (!r) r = vk.vkBindImageMemory(V.dev, im->img, im->m.dm, 0);
    VkImageViewCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = im->img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = im->f.vk;
    vi.subresourceRange = (VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (!r) r = vk.vkCreateImageView(V.dev, &vi, NULL, view);
    if (r) { VRED("[lemonfg] output image %ux%u: %d", e.width, e.height, r); vka_tex_drop(im); return NULL; }
    return im;
}
int pass_new(Pass *p, const uint32_t *code, size_t words, const VkDescriptorType *bindings, size_t nbindings,
              uint32_t push_size) {
    p->push_size = push_size;
    VkShaderModuleCreateInfo mi = {};
    mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    mi.codeSize = words * 4; mi.pCode = code;
    if (vk.vkCreateShaderModule(V.dev, &mi, NULL, &p->module)) return 0;
    VkDescriptorSetLayoutBinding b[8];
    for (size_t i = 0; i < nbindings; i++)
        b[i] = (VkDescriptorSetLayoutBinding){(uint32_t)i, bindings[i], 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {};
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = (uint32_t)nbindings; li.pBindings = b;
    if (vk.vkCreateDescriptorSetLayout(V.dev, &li, NULL, &p->set_layout)) return 0;
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
    VkPipelineLayoutCreateInfo pli = {};
    pli.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pli.setLayoutCount = 1; pli.pSetLayouts = &p->set_layout;
    pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &range;
    if (vk.vkCreatePipelineLayout(V.dev, &pli, NULL, &p->pipe_layout)) return 0;
    VkComputePipelineCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = p->module; ci.stage.pName = "main";
    ci.layout = p->pipe_layout;
    return vk.vkCreateComputePipelines(V.dev, VK_NULL_HANDLE, 1, &ci, NULL, &p->pipeline) == VK_SUCCESS;
}
VkDescriptorSet alloc_set(const Pass *p) {
    VkDescriptorSetAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = F.pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &p->set_layout;
    VkDescriptorSet set;
    vk.vkAllocateDescriptorSets(V.dev, &ai, &set);
    return set;
}
void write_set(VkDescriptorSet set, const VkImageView *sampled, size_t nsampled, VkImageView storage) {
    VkDescriptorImageInfo infos[8];
    VkWriteDescriptorSet writes[8];
    size_t n = 0;
    infos[n] = (VkDescriptorImageInfo){F.sampler, NULL, VK_IMAGE_LAYOUT_GENERAL};
    writes[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER};
    n++;
    for (size_t i = 0; i < nsampled; i++, n++) {
        infos[n] = (VkDescriptorImageInfo){NULL, sampled[i], VK_IMAGE_LAYOUT_GENERAL};
        writes[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
            .dstBinding = (uint32_t)(i + 1), .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE};
    }
    infos[n] = (VkDescriptorImageInfo){NULL, storage, VK_IMAGE_LAYOUT_GENERAL};
    writes[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .dstBinding = (uint32_t)(nsampled + 1), .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    n++;
    for (size_t i = 0; i < n; i++) writes[i].pImageInfo = &infos[i];
    vk.vkUpdateDescriptorSets(V.dev, (uint32_t)n, writes, 0, NULL);
}
int supported() {
    VkPhysicalDeviceSubgroupProperties sg = {};
    sg.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES;
    VkPhysicalDeviceProperties2 p2 = {};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2; p2.pNext = &sg;
    vk.vkGetPhysicalDeviceProperties2(V.pd, &p2);
    int ok = (sg.supportedOperations & VK_SUBGROUP_FEATURE_BASIC_BIT) &&
              (sg.supportedOperations & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT) &&
              (sg.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT);
    if (!ok) VLOG("[lemonfg] subgroup ops 0x%x stages 0x%x: search shader needs basic+arithmetic compute",
                  sg.supportedOperations, sg.supportedStages);
    VkFormatProperties fp;
    vk.vkGetPhysicalDeviceFormatProperties(V.pd, WORK_FORMAT, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
        !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) {
        VLOG("[lemonfg] RGBA16F storage/linear sampling missing"); ok = 0;
    }
    vk.vkGetPhysicalDeviceFormatProperties(V.pd, VK_FORMAT_R8G8B8A8_UNORM, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) {
        VLOG("[lemonfg] RGBA8 storage image missing (generate writes rgba8)"); ok = 0;
    }
    return ok;
}
int rebuild(VkExtent2D game_e) {
    teardown();
    if (!supported()) return 0;
    int scale = env_int("DM_LEMONFG_SCALE", 33);
    if (scale < 25) scale = 25;
    if (scale > 100) scale = 100;
    F.scale = scale;
    VkExtent2D e = {(game_e.width * (uint32_t)scale + 99) / 100,
                    (game_e.height * (uint32_t)scale + 99) / 100};
    if (e.width < 64) e.width = 64;
    if (e.height < 64) e.height = 64;
    F.ext = e;
    F.level_size[0] = (VkExtent2D){div_ceil(e.width, SEARCH_REDUCTION), div_ceil(e.height, SEARCH_REDUCTION)};
    for (size_t l = 1; l < LEVELS; l++)
        F.level_size[l] = (VkExtent2D){div_ceil(F.level_size[l - 1].width, 2), div_ceil(F.level_size[l - 1].height, 2)};
    for (size_t l = 0; l < LEVELS; l++) F.grid[l] = grid_of(F.level_size[l]);
    F.still_size = (VkExtent2D){div_ceil(e.width, 2), div_ceil(e.height, 2)};
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLER, 256},
                                    {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024},
                                    {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256}};
    VkDescriptorPoolCreateInfo pi = {};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = 256; pi.poolSizeCount = 3; pi.pPoolSizes = sizes;
    if (vk.vkCreateDescriptorPool(V.dev, &pi, NULL, &F.pool)) return 0;
    VkSamplerCreateInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = VK_FILTER_LINEAR; si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.compareOp = VK_COMPARE_OP_NEVER;
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (vk.vkCreateSampler(V.dev, &si, NULL, &F.sampler)) return 0;
    static const VkDescriptorType B_LUMA[] = {VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    static const VkDescriptorType B_SEARCH[] = {VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    static const VkDescriptorType B_STILL[] = {VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    static const VkDescriptorType B_GEN[] = {VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
    int ok =
        pass_new(&F.luma, LEMON_FG_LUMA_SPV, sizeof(LEMON_FG_LUMA_SPV) / 4, B_LUMA, 3, 20) &&
        pass_new(&F.search, LEMON_FG_SEARCH_SPV, sizeof(LEMON_FG_SEARCH_SPV) / 4, B_SEARCH, 6, 44) &&
        pass_new(&F.median, LEMON_FG_MEDIAN_SPV, sizeof(LEMON_FG_MEDIAN_SPV) / 4, B_LUMA, 3, 8) &&
        pass_new(&F.project, LEMON_FG_PROJECT_SPV, sizeof(LEMON_FG_PROJECT_SPV) / 4, B_LUMA, 3, 12) &&
        pass_new(&F.still, LEMON_FG_STILL_SPV, sizeof(LEMON_FG_STILL_SPV) / 4, B_STILL, 4, 20) &&
        pass_new(&F.generate, LEMON_FG_GENERATE_SPV, sizeof(LEMON_FG_GENERATE_SPV) / 4, B_GEN, 6, 36);
    if (!ok) { VLOG("[lemonfg] a compute pipeline could not be made"); teardown(); return 0; }
    for (int i = 0; i < 2; i++) ok &= img_new(&F.frames[i], e, VK_FORMAT_R8G8B8A8_UNORM);
    F.out = out_new(e, &F.out_view);
    ok &= F.out != NULL;
    for (int i = 0; i < 2; i++)
        for (size_t l = 0; l < LEVELS; l++) ok &= img_new(&F.pyramid[i][l], F.level_size[l], WORK_FORMAT);
    for (size_t l = 0; l < LEVELS; l++)
        for (int i = 0; i < 2; i++) ok &= img_new(&F.fields[l][i], F.grid[l], WORK_FORMAT);
    for (int i = 0; i < 2; i++) ok &= img_new(&F.flows[i], F.grid[0], WORK_FORMAT);
    ok &= img_new(&F.offsets, F.grid[0], WORK_FORMAT);
    ok &= img_new(&F.offsets_filtered, F.grid[0], WORK_FORMAT);
    for (int i = 0; i < 2; i++) ok &= img_new(&F.still_masks[i], F.still_size, WORK_FORMAT);
    if (!ok) { teardown(); return 0; }
    for (size_t slot = 0; slot < 2; slot++) {
        F.luma_sets[slot] = alloc_set(&F.luma);
        { VkImageView v[] = {F.frames[slot].view}; write_set(F.luma_sets[slot], v, 1, F.pyramid[slot][0].view); }
        for (size_t l = 1; l < LEVELS; l++) {
            F.down_sets[slot][l - 1] = alloc_set(&F.luma);
            VkImageView v[] = {F.pyramid[slot][l - 1].view};
            write_set(F.down_sets[slot][l - 1], v, 1, F.pyramid[slot][l].view);
        }
        size_t next = 0;
        // search steps (coarsest exhaustive + refines, then finer levels), as Lemon's chain
        struct { size_t level; uint32_t mode; const Img *in; VkExtent2D in_grid; const Img *out; } plan[SEARCH_STEPS];
        size_t np = 0;
        Img *coarsest = F.fields[LEVELS - 1];
        plan[np++] = (typeof(plan[0])){LEVELS - 1, MODE_EXHAUSTIVE, &coarsest[1], F.grid[LEVELS - 1], &coarsest[0]};
        plan[np++] = (typeof(plan[0])){LEVELS - 1, MODE_REFINE, &coarsest[0], F.grid[LEVELS - 1], &coarsest[1]};
        plan[np++] = (typeof(plan[0])){LEVELS - 1, MODE_REFINE, &coarsest[1], F.grid[LEVELS - 1], &coarsest[0]};
        const Img *result = &coarsest[0];
        for (size_t level = LEVELS - 1; level-- > 0;) {
            Img *current = F.fields[level];
            plan[np++] = (typeof(plan[0])){level, MODE_FROM_COARSER, result, F.grid[level + 1], &current[0]};
            result = &current[0];
            if (level > 0) {
                plan[np++] = (typeof(plan[0])){level, MODE_REFINE, &current[0], F.grid[level], &current[1]};
                result = &current[1];
            }
        }
        for (size_t i = 0; i < np; i++) {
            SearchStep *step = &F.steps[slot][next++];
            step->set = alloc_set(&F.search);
            step->grid = F.grid[plan[i].level];
            VkImageView v[] = {F.pyramid[1 - slot][plan[i].level].view, F.pyramid[slot][plan[i].level].view,
                               plan[i].in->view, F.flows[1 - slot].view};
            write_set(step->set, v, 4, plan[i].out->view);
            uint32_t push[11] = {F.level_size[plan[i].level].width, F.level_size[plan[i].level].height,
                                 F.grid[plan[i].level].width,       F.grid[plan[i].level].height,
                                 plan[i].in_grid.width,             plan[i].in_grid.height,
                                 plan[i].mode,                      0,
                                 fbits(1.0f / (float)(1u << plan[i].level)), fbits(ZERO_BIAS), fbits(SMOOTH_BIAS)};
            memcpy(step->push, push, sizeof push);
        }
        F.flow_median_sets[slot] = alloc_set(&F.median);
        { VkImageView v[] = {result->view}; write_set(F.flow_median_sets[slot], v, 1, F.flows[slot].view); }
        for (size_t pass = 0; pass < STILL_PASSES; pass++) {
            F.still_sets[slot][pass] = alloc_set(&F.still);
            const Img *in_a = pass == 0 ? &F.frames[1 - slot] : &F.still_masks[pass % 2 == 1 ? 0 : 1];
            const Img *in_c = pass == 0 ? &F.frames[slot] : in_a;
            VkImageView v[] = {in_a->view, in_c->view};
            write_set(F.still_sets[slot][pass], v, 2, F.still_masks[pass % 2 == 0 ? 0 : 1].view);
        }
        F.project_sets[slot] = alloc_set(&F.project);
        { VkImageView v[] = {F.flows[slot].view}; write_set(F.project_sets[slot], v, 1, F.offsets.view); }
        F.generate_sets[slot] = alloc_set(&F.generate);
        { VkImageView v[] = {F.frames[1 - slot].view, F.frames[slot].view, F.offsets_filtered.view,
                             F.still_masks[STILL_FINAL].view};
          write_set(F.generate_sets[slot], v, 4, F.out_view); }
    }
    F.offsets_median_set = alloc_set(&F.median);
    { VkImageView v[] = {F.offsets.view}; write_set(F.offsets_median_set, v, 1, F.offsets_filtered.view); }
    F.src_ext = game_e;
    VLOG("[lemonfg] ready: chain %ux%u from game %ux%u (scale %d%%, motion %ux%u, hold 0.0 ms)",
         e.width, e.height, game_e.width, game_e.height, scale, F.level_size[0].width,
         F.level_size[0].height);
    return 1;
}
void run(VkCommandBuffer cb, const Pass *p, VkDescriptorSet set, const void *push, uint32_t gx, uint32_t gy) {
    vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipeline);
    vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe_layout, 0, 1, &set, 0, NULL);
    vk.vkCmdPushConstants(cb, p->pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, p->push_size, push);
    vk.vkCmdDispatch(cb, gx, gy, 1);
    // ramlan.8: compute-to-compute scoped barrier between chain dispatches instead of a full
    // ALL_COMMANDS drain (~19 per generating frame); DM_VK_BAR_SCOPED=0 restores full barriers.
    // The barriers before the blit and after the chain stay full.
    vka_barrier_stages(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
}
void build_pyramid(VkCommandBuffer cb, size_t slot) {
    uint32_t push[5] = {F.ext.width, F.ext.height, F.level_size[0].width, F.level_size[0].height, 0};
    run(cb, &F.luma, F.luma_sets[slot], push, div_ceil(F.level_size[0].width, 8),
        div_ceil(F.level_size[0].height, 8));
    for (size_t l = 1; l < LEVELS; l++) {
        uint32_t down[5] = {F.level_size[l - 1].width, F.level_size[l - 1].height, F.level_size[l].width,
                            F.level_size[l].height, 1};
        run(cb, &F.luma, F.down_sets[slot][l - 1], down, div_ceil(F.level_size[l].width, 8),
            div_ceil(F.level_size[l].height, 8));
    }
}

int vka_lfg_status(char *buf, int n) {
    if (buf && n > 0) snprintf(buf, (size_t)n, "%s", F.state < 0 ? F.reason :
                               F.generating ? "generating (Lemon FG)" :
                               F.no_room ? "on (Lemon FG), no refresh left for a generated frame" :
                                           "on (Lemon FG), waiting for a steady frame rate");
    return F.state < 0 ? -1 : F.generating ? 1 : 2;
}
void vka_lfg_off(void) {
    if (F.pool) { teardown(); VLOG("[lemonfg] frame generation off"); }
    F.generating = 0; F.paused_slow = 0; F.slow_streak = 0; F.fast_streak = 0; set_reason("off");
}
// Same contract as vka_fg_frame's LSFG path: gen[0] presented before the game frame, hold 0.
int vka_lfg_frame(uint64_t serial, const int *crop, double period, uint64_t fence, int format,
                  vka_img **gen, double *hold, double *out_period) {
    (void)format;
    *hold = 0; *out_period = period > 0 ? period / 2 : 0;
    if (F.state < 0) return 0;
    vka_img *im = vka_tex_acquire(serial);
    if (!im) return 0;
    int cx = 0, cy = 0, cw = (int)im->w, ch = (int)im->h;
    if (crop && crop[2] > 0 && crop[3] > 0) { cx = crop[0]; cy = crop[1]; cw = crop[2]; ch = crop[3]; }
    if (im->rsc && crop && crop[2] > 0 && crop[3] > 0 && !vka_rs_rect(im, &cx, &cy, &cw, &ch)) {
        cx = cy = 0; cw = (int)im->w; ch = (int)im->h;
    }
    VkFormatProperties fp = {};
    vk.vkGetPhysicalDeviceFormatProperties(V.pd, im->f.vk, &fp);
    if (!im->inited || im->aspect != VK_IMAGE_ASPECT_COLOR_BIT || im->f.kind || im->samples != 1 ||
        !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || cw <= 0 || ch <= 0) {
        VRED_ONCE("[lemonfg] window texture serial %llu cannot be copied into the chain: not generating",
                  (unsigned long long)im->serial);
        vka_tex_drop(im); F.warm_streak = 0; F.generating = 0;
        return 0;
    }
    VkExtent2D e = {(uint32_t)cw, (uint32_t)ch};
    if (!F.pool || F.src_ext.width != e.width || F.src_ext.height != e.height) {
        vka_gate_host_stall(1);
        int ok = rebuild(e);
        vka_gate_host_stall(0);
        if (!ok) {
            vka_tex_drop(im);
            unavailable("the Lemon FG chain could not be made (see the [lemonfg] lines)");
            return 0;
        }
        F.state = 1;
    }
    // ramlan.2: measure the real arrival interval. The declared period is the host present tick
    // (BOTW profile: 120 Hz display tick, 8.3 ms) whatever the game's real rate, so gating on it
    // made the refresh cap below always see <1.9 refreshes on a 60 Hz panel and never generate.
    double now = mono_s(), measured = F.last_call > 0 ? now - F.last_call : 0;
    F.last_call = now;
    if (measured > 0.004 && measured < 0.25)
        F.interval = F.interval > 0 ? F.interval * 0.8 + measured * 0.2 : measured;
    else if (F.interval <= 0 && period > 0.004 && period < 0.25)
        F.interval = period;
    if (F.interval > 0) *out_period = F.interval / 2;
    uint64_t count = ++F.count;
    size_t slot = count % 2;
    int steady = F.interval > 0 && count >= 2;
    F.warm_streak = steady ? F.warm_streak + 1 : 0;
    int make = steady && F.warm_streak >= 2;
    F.no_room = 0; F.too_slow = 0;
    uint64_t rns = env_int("DM_LEMONFG_REFRESH_CAP", 1) ? vka_refresh_ns() : 0;
    if (make && rns && F.interval * 1e9 < 1.9 * (double)rns) { make = 0; F.no_room = 1; }
    // ramlan.8: user decision -- Lemon FG stays on at any real rate, even below 20 fps;
    // slow-motion is fought with chain cost (flow wiring, still passes, scoped barriers)
    // and MRT bandwidth, never by pausing generation. The ramlan.7 earlier auto-pause
    // (50/42 ms) was cancelled before delivery. MAX 0, the default now, disables the
    // pause entirely; DM_LEMONFG_MAX_INTERVAL_MS=<ms> in env.txt re-enables the old
    // hysteresis pause (8 frames over, 12 under RESUME) for A/B only.
    int max_ms = env_int("DM_LEMONFG_MAX_INTERVAL_MS", 0);
    int resume_ms = env_int("DM_LEMONFG_RESUME_INTERVAL_MS", 42);
    if (max_ms <= 0) { F.paused_slow = 0; F.slow_streak = 0; F.fast_streak = 0; }
    else if (F.interval > 0) {
        double ms = F.interval * 1e3;
        if (ms > (double)max_ms) { F.slow_streak++; F.fast_streak = 0; }
        else if (ms < (double)resume_ms) { F.fast_streak++; F.slow_streak = 0; }
        else { F.slow_streak = 0; F.fast_streak = 0; }
        if (!F.paused_slow && F.slow_streak >= 8) F.paused_slow = 1;
        if (F.paused_slow && F.fast_streak >= 12) F.paused_slow = 0;
    }
    if (make && F.paused_slow) { make = 0; F.too_slow = 1; }

    unsigned k = F.fi++ % NFR;
    if (!F.fr[k].cb) {
        if (!F.cpool) {
            VkCommandPoolCreateInfo pi = {};
            pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
            pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            pi.queueFamilyIndex = V.qf;
            vk.vkCreateCommandPool(V.dev, &pi, NULL, &F.cpool);
        }
        VkCommandBufferAllocateInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = F.cpool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkFenceCreateInfo fi = {};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vk.vkAllocateCommandBuffers(V.dev, &ai, &F.fr[k].cb);
        vk.vkCreateFence(V.dev, &fi, NULL, &F.fr[k].fence);
    }
    vk.vkWaitForFences(V.dev, 1, &F.fr[k].fence, VK_TRUE, UINT64_MAX);
    if (F.fr[k].held) { vka_tex_drop(F.fr[k].held); F.fr[k].held = NULL; }
    vk.vkResetFences(V.dev, 1, &F.fr[k].fence);
    VkCommandBuffer cb = F.fr[k].cb;
    vk.vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.vkBeginCommandBuffer(cb, &bi);
    vka_barrier(cb);
    VkFilter filt = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
                        ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkImageBlit b = {};
    b.srcSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[0] = (VkOffset3D){cx, cy, 0};
    b.srcOffsets[1] = (VkOffset3D){cx + cw, cy + ch, 1};
    b.dstSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstOffsets[1] = (VkOffset3D){(int32_t)F.ext.width, (int32_t)F.ext.height, 1};
    vk.vkCmdBlitImage(cb, im->img, VK_IMAGE_LAYOUT_GENERAL, F.frames[slot].image,
                      VK_IMAGE_LAYOUT_GENERAL, 1, &b, filt);
    int ng = 0;
    if (make) {
        // ramlan.8: blit write -> compute read, scoped; the pre-blit barrier stays full.
        vka_barrier_stages(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
        if (F.last_pyramid + 1 != count) build_pyramid(cb, 1 - slot);
        build_pyramid(cb, slot);
        F.last_pyramid = count;
        uint32_t use_temporal = F.last_flow + 1 == count ? 1 : 0;
        for (size_t i = 0; i < SEARCH_STEPS; i++) {
            F.steps[slot][i].push[7] = use_temporal;
            run(cb, &F.search, F.steps[slot][i].set, F.steps[slot][i].push,
                F.steps[slot][i].grid.width, F.steps[slot][i].grid.height);
        }
        uint32_t median_push[2] = {F.grid[0].width, F.grid[0].height};
        run(cb, &F.median, F.flow_median_sets[slot], median_push, div_ceil(F.grid[0].width, 8),
            div_ceil(F.grid[0].height, 8));
        F.last_flow = count;
        // ramlan.8: at a large interval (>50 ms, under 20 fps) one still pass instead of
        // three: pass 0 writes still_masks[0], which is STILL_FINAL, so generate reads the
        // same mask image; the extra passes only refine it. Cheaper chain where the real
        // rate needs the GPU most, at some HUD/still-mask quality.
        uint32_t still_n = F.interval > 0.050 ? 1 : STILL_PASSES;
        for (uint32_t pass = 0; pass < still_n; pass++) {
            uint32_t still_push[5] = {F.still_size.width, F.still_size.height, F.ext.width,
                                      F.ext.height, pass};
            run(cb, &F.still, F.still_sets[slot][pass], still_push, div_ceil(F.still_size.width, 8),
                div_ceil(F.still_size.height, 8));
        }
        const float t = 0.5f;
        uint32_t project_push[3] = {F.grid[0].width, F.grid[0].height, fbits(t)};
        run(cb, &F.project, F.project_sets[slot], project_push, div_ceil(F.grid[0].width, 8),
            div_ceil(F.grid[0].height, 8));
        run(cb, &F.median, F.offsets_median_set, median_push, div_ceil(F.grid[0].width, 8),
            div_ceil(F.grid[0].height, 8));
        uint32_t gen_push[9] = {F.ext.width, F.ext.height, F.level_size[0].width,
                                F.level_size[0].height, F.grid[0].width, F.grid[0].height,
                                F.still_size.width, F.still_size.height, fbits(t)};
        run(cb, &F.generate, F.generate_sets[slot], gen_push, div_ceil(F.ext.width, 16),
            div_ceil(F.ext.height, 8));
        ng = 1;
    }
    vka_barrier(cb);
    vk.vkEndCommandBuffer(cb);
    VkPipelineStageFlags st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkTimelineSemaphoreSubmitInfo ti = {};
    ti.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    ti.waitSemaphoreValueCount = 1; ti.pWaitSemaphoreValues = &fence;
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &ti;
    si.waitSemaphoreCount = fence ? 1 : 0;
    si.pWaitSemaphores = &V.tl; si.pWaitDstStageMask = &st;
    si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    pthread_mutex_lock(&V.qmu);
    VkResult r = vk.vkQueueSubmit(V.q, 1, &si, F.fr[k].fence);
    pthread_mutex_unlock(&V.qmu);
    F.fr[k].held = im;
    if (r) { VRED("[lemonfg] submission %d", r); ng = 0; }
    if (ng) gen[0] = F.out;
    if (!!ng != F.generating) {
        static int nlog;
        if (nlog++ < 20)
            VLOG("[lemonfg] %s (game frame interval %.1f ms, chain %ux%u, hold 0.0 ms)",
                 ng ? "generating" : F.too_slow ? "paused, real rate too low" : "not generating",
                 F.interval * 1e3, F.ext.width, F.ext.height);
    }
    F.generating = ng;
    set_reason(ng ? "generating (Lemon FG)"
                  : F.too_slow ? "on (Lemon FG), paused by DM_LEMONFG_MAX_INTERVAL_MS"
                  : F.no_room ? "on (Lemon FG), no refresh left for a generated frame"
                              : "on (Lemon FG), waiting for a steady frame rate");
    return ng;
}
#endif
