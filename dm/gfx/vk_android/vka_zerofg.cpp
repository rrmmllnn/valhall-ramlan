// ramlan.23: see vka_zerofg.h. Capabilities are queried from the physical device the
// same way vka_dev.c enables them (Vulkan 1.3 device, synchronization2 and
// shaderStorageImageExtendedFormats are required by the replay; shaderFloat16 when
// present). If kAuto creation/resize fails, one retry with kCompat (INTEGRATION.md).
#include "vka_zerofg.h"
#include "zerofg/zerofg.h"
#include <memory>

struct vka_zfg { std::unique_ptr<zerofg::Interpolator> it; };

static zerofg::Capabilities caps(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd) {
    zerofg::Capabilities c;
    c.effective_api_version = VK_API_VERSION_1_3;
    auto get_features = (PFN_vkGetPhysicalDeviceFeatures2)gipa(inst, "vkGetPhysicalDeviceFeatures2");
    if (get_features) {
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &f12; f12.pNext = &f13;
        get_features(pd, &f2);
        c.synchronization2_enabled = f13.synchronization2 != VK_FALSE;
        c.shader_storage_image_extended_formats_enabled =
            f2.features.shaderStorageImageExtendedFormats != VK_FALSE;
        c.shader_float16_supported = c.shader_float16_enabled = f12.shaderFloat16 != VK_FALSE;
    }
    auto get_props = (PFN_vkGetPhysicalDeviceProperties2)gipa(inst, "vkGetPhysicalDeviceProperties2");
    if (get_props) {
        VkPhysicalDeviceSubgroupProperties sg{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &sg;
        get_props(pd, &p2);
        c.subgroup_size = c.subgroup_min_size = c.subgroup_max_size = sg.subgroupSize;
        c.subgroup_supported_stages = sg.supportedStages;
        c.subgroup_supported_operations = sg.supportedOperations;
    }
    return c;
}

static std::unique_ptr<zerofg::Interpolator> make(VkInstance inst, VkPhysicalDevice pd, VkDevice dev,
                                                  PFN_vkGetInstanceProcAddr gipa, zerofg::Backend be,
                                                  zerofg::Status *st) {
    zerofg::CreateInfo info;
    info.vulkan.instance = inst;
    info.vulkan.physical_device = pd;
    info.vulkan.device = dev;
    info.vulkan.get_instance_proc_addr = gipa;
    info.mode = zerofg::Mode::kReallyZero;   // DM_ZEROFG_MODE=0
    info.backend = be;
    info.frame_context_count = 8;
    info.capabilities = caps(gipa, inst, pd);
    return zerofg::Interpolator::Create(info, st);
}

extern "C" vka_zfg *vka_zfg_new(VkInstance inst, VkPhysicalDevice pd, VkDevice dev,
                                PFN_vkGetInstanceProcAddr gipa, int backend, int *why) {
    zerofg::Status st = zerofg::Status::kSuccess;
    zerofg::Backend be = backend == 1 ? zerofg::Backend::kCompat
                       : backend == 2 ? zerofg::Backend::kModern : zerofg::Backend::kAuto;
    auto it = make(inst, pd, dev, gipa, be, &st);
    if (!it && be == zerofg::Backend::kAuto) it = make(inst, pd, dev, gipa, zerofg::Backend::kCompat, &st);
    if (why) *why = (int)st;
    if (!it) return nullptr;
    return new vka_zfg{std::move(it)};
}

extern "C" int vka_zfg_resize(vka_zfg *z, uint32_t w, uint32_t h) {
    if (!z) return -1;
    return (int)z->it->Resize(w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM);
}

static zerofg::Image wrap(VkImage img, VkImageView view, uint32_t w, uint32_t h,
                          VkImageUsageFlags usage, uint64_t seq) {
    zerofg::Image im;
    im.image = img; im.view = view; im.layout = VK_IMAGE_LAYOUT_GENERAL;
    im.format = VK_FORMAT_R8G8B8A8_UNORM; im.width = w; im.height = h;
    im.usage = usage; im.sequence = seq;
    return im;
}

extern "C" int vka_zfg_interp(vka_zfg *z, VkCommandBuffer cb, uint32_t ctx,
                              VkImage prev, VkImageView prev_view, uint64_t prev_seq,
                              VkImage cur, VkImageView cur_view, uint64_t cur_seq,
                              float phase, VkImage out, VkImageView out_view,
                              uint32_t w, uint32_t h) {
    if (!z) return -1;
    const VkImageUsageFlags in_usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkImageUsageFlags out_usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return (int)z->it->Interpolate(cb, ctx % 8,
                                   wrap(prev, prev_view, w, h, in_usage, prev_seq),
                                   wrap(cur, cur_view, w, h, in_usage, cur_seq),
                                   phase, wrap(out, out_view, w, h, out_usage, 0));
}

extern "C" void vka_zfg_free(vka_zfg *z) { delete z; }
