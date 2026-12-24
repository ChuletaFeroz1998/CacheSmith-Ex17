// The Vulkan compile process: creates every pipeline of the game the way the game does, so that they are in NVIDIA's
// cache for Vulkan (%LOCALAPPDATA%\NVIDIA\GLCache) when the game asks for them. Checked against a recording of the game.
#pragma once
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <vulkan/vulkan_core.h>  // compile with -Isrc/vulkan/include
#include "keen.h"
#ifdef _WIN32
#include "worker.h"
#endif
#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace workervk {
#define SW_VK_INSTANCE(F) F(CreateDevice) F(EnumeratePhysicalDevices) F(GetPhysicalDeviceProperties) F(GetPhysicalDeviceFeatures2) F(GetPhysicalDeviceQueueFamilyProperties) \
    F(EnumerateDeviceExtensionProperties) F(GetDeviceProcAddr) F(DestroyInstance)
#define SW_VK_DEVICE(F) F(CreateSampler) F(CreateDescriptorSetLayout) F(CreatePipelineLayout) F(CreatePipelineCache) F(CreateShaderModule) F(DestroyShaderModule) \
    F(CreateComputePipelines) F(CreateGraphicsPipelines) F(DestroyPipeline) F(DestroyPipelineCache) F(DestroyDevice)

struct Block { int type; std::vector<uint32_t> words; };
// What Enshrouded turns on, in its order. What the GPU does not have is left out.
inline std::vector<Block> gameFeatures() {
    return {
        {1000059000, {1, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0, 1, 0, 1, 1, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {49, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}},
        {51, {0, 1, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0}},
        {1000276000, {1, 0}}, {1000044003, {1, 0}}, {1000275000, {1, 0}}, {1000479002, {1, 0}}, {1000480001, {1, 0}}, {1000238000, {1, 0}}, {1000412000, {1, 0}}, {1000335000, {1, 0}},
        {1000286000, {0, 0, 1, 0}}, {1000328000, {0, 1, 0, 0, 0, 0}}, {1000150013, {1, 0, 0, 0, 0, 0}}, {1000348013, {1, 0}}};
}
static const struct { const char* name; int feature; } EXTENSIONS[] = {
    {"VK_KHR_swapchain", 0}, {"VK_KHR_swapchain_maintenance1", 1000275000}, {"VK_KHR_present_id2", 1000479002}, {"VK_KHR_present_wait2", 1000480001},
    {"VK_EXT_shader_demote_to_helper_invocation", 1000276000}, {"VK_KHR_shader_non_semantic_info", 0}, {"VK_KHR_dynamic_rendering", 1000044003}, {"VK_EXT_memory_priority", 1000238000},
    {"VK_EXT_pageable_device_local_memory", 1000412000}, {"VK_EXT_memory_budget", 0}, {"VK_KHR_external_semaphore_win32", 0}, {"VK_KHR_external_memory_win32", 0},
    {"VK_EXT_image_robustness", 1000335000}, {"VK_KHR_robustness2", 1000286000}, {"VK_EXT_mesh_shader", 1000328000}, {"VK_KHR_acceleration_structure", 1000150013},
    {"VK_KHR_deferred_host_operations", 0}, {"VK_KHR_ray_query", 1000348013}, {"VK_NV_low_latency2", 0}, {"VK_NVX_binary_import", 0}, {"VK_NVX_image_view_handle", 0},
    {"VK_KHR_buffer_device_address", 0}, {"VK_KHR_push_descriptor", 0}};

struct Gpu {
    PFN_vkGetInstanceProcAddr get = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice card = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties about = {};
    bool mesh = false, rays = false;
    std::string missing;
#define F(n) PFN_vk##n n = nullptr;
    SW_VK_INSTANCE(F) SW_VK_DEVICE(F)
#undef F

    // 0, or: 2 no Vulkan, 3 no instance, 4 no NVIDIA card, 5 no device
    int open(bool any) {
#ifdef _WIN32
        SetEnvironmentVariableW(L"VK_LOADER_LAYERS_DISABLE", L"~implicit~");  // overlays have nothing to do here
        if (HMODULE lib = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) get = (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(lib, "vkGetInstanceProcAddr");
#else
        if (void* lib = dlopen("libvulkan.so.1", RTLD_NOW)) get = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
#endif
        if (!get) return 2;
        auto create = (PFN_vkCreateInstance)get(nullptr, "vkCreateInstance");
        auto list = (PFN_vkEnumerateInstanceExtensionProperties)get(nullptr, "vkEnumerateInstanceExtensionProperties");
        if (!create || !list) return 2;
        auto has = [](const std::vector<VkExtensionProperties>& v, const char* n) { for (auto& e : v) if (!strcmp(e.extensionName, n)) return true; return false; };
        uint32_t n = 0;
        list(nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> have(n);
        list(nullptr, &n, have.data());
        have.resize(n);
        std::vector<const char*> on;
        for (const char* e : {"VK_KHR_get_physical_device_properties2", "VK_KHR_win32_surface", "VK_KHR_surface", "VK_KHR_surface_maintenance1", "VK_KHR_get_surface_capabilities2", "VK_EXT_swapchain_colorspace"})
            if (has(have, e)) on.push_back(e);
        VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "Enshrouded", 0, "holistic", 42, VK_API_VERSION_1_2};
        VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, (uint32_t)on.size(), on.data()};
        if (create(&info, nullptr, &instance) != VK_SUCCESS) return 3;
#define F(x) x = (PFN_vk##x)get(instance, "vk" #x); if (!x) return 3;
        SW_VK_INSTANCE(F)
#undef F
        n = 0;
        EnumeratePhysicalDevices(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> cards(n);
        EnumeratePhysicalDevices(instance, &n, cards.data());
        for (VkPhysicalDevice c : cards) {
            GetPhysicalDeviceProperties(c, &about);
            if (about.vendorID == 0x10DE || any) { card = c; break; }
        }
        if (!card) return 4;
        n = 0;
        EnumerateDeviceExtensionProperties(card, nullptr, &n, nullptr);
        have.assign(n, {});
        EnumerateDeviceExtensionProperties(card, nullptr, &n, have.data());
        have.resize(n);
        on.clear();
        std::set<int> dropped;
        for (auto& e : EXTENSIONS) {
            if (has(have, e.name)) { on.push_back(e.name); continue; }
            missing += std::string(" ") + e.name;
            if (e.feature) dropped.insert(e.feature);
        }
        // The same features as the game, without those this card lacks.
        std::vector<Block> wanted = gameFeatures();
        std::vector<std::vector<uint64_t>> asked, told;
        for (auto& b : wanted) {
            if (dropped.count(b.type)) continue;
            std::vector<uint64_t> v(2 + (b.words.size() + 1) / 2);
            uint32_t type = (uint32_t)b.type;
            memcpy(v.data(), &type, 4);
            told.push_back(v);
            memcpy(&v[2], b.words.data(), b.words.size() * 4);
            asked.push_back(std::move(v));
        }
        for (auto* v : {&asked, &told}) for (size_t i = 0; i + 1 < v->size(); i++) (*v)[i][1] = (uint64_t)(uintptr_t)(*v)[i + 1].data();
        GetPhysicalDeviceFeatures2(card, (VkPhysicalDeviceFeatures2*)told[0].data());
        for (size_t i = 0; i < asked.size(); i++) {
            for (size_t k = 2; k < asked[i].size(); k++) {
                if (asked[i][k] & ~told[i][k]) missing += " feature " + std::to_string((uint32_t)asked[i][0]) + "/" + std::to_string(k * 2 - 4);
                asked[i][k] &= told[i][k];
            }
            if ((uint32_t)asked[i][0] == 1000328000) mesh = asked[i][2] >> 32;
            if ((uint32_t)asked[i][0] == 1000150013) rays = asked[i][2] & 1;
        }
        n = 0;
        GetPhysicalDeviceQueueFamilyProperties(card, &n, nullptr);
        const float one = 1;
        std::vector<VkDeviceQueueCreateInfo> queues;
        for (uint32_t i = 0; i < std::min(n, 3u); i++) queues.push_back({VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, i, 1, &one});
        VkDeviceCreateInfo d = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, asked[0].data(), 0, (uint32_t)queues.size(), queues.data(), 0, nullptr, (uint32_t)on.size(), on.data(), nullptr};
        if (CreateDevice(card, &d, nullptr, &device) != VK_SUCCESS) return 5;
#define F(x) x = (PFN_vk##x)GetDeviceProcAddr(device, "vk" #x); if (!x) return 5;
        SW_VK_DEVICE(F)
#undef F
        return 0;
    }
};

inline VkShaderStageFlags stages(unsigned m) {
    static const VkShaderStageFlags to[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                                            VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, 0, VK_SHADER_STAGE_MESH_BIT_EXT};
    VkShaderStageFlags f = 0;
    for (unsigned i = 0; i < 7; i++) if (m >> i & 1) f |= to[i];
    return f;
}

struct Maker {
    const keen::Game& game;
    Gpu& gpu;
    std::vector<VkPipelineLayout> layouts;
    VkDescriptorSetLayout empty = VK_NULL_HANDLE, textures = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;
    std::string error;
    Maker(const keen::Game& g, Gpu& u) : game(g), gpu(u) {}

    VkDescriptorSetLayout set(const keen::Set& s) {
        std::vector<VkDescriptorSetLayoutBinding> b;
        std::vector<VkDescriptorBindingFlags> flags;
        std::vector<VkSampler> samplers(s.samplers.size());
        for (auto& x : s.bindings) {
            VkDescriptorSetLayoutBinding v = {(uint32_t)b.size(), VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stages(x.stages), nullptr};
            switch (x.type) {
            case 1: v.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; break;
            case 2: v.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; v.descriptorCount = x.count; break;
            case 3: v.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; break;
            case 4: v.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; v.descriptorCount = x.count; break;
            case 5: v.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; break;
            case 6: v.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; v.descriptorCount = x.count; break;
            case 7: v.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; v.stageFlags = 0x3FB7; break;
            case 8: case 9: case 10: case 11: break;
            case 12: v.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR; if (!gpu.rays) return VK_NULL_HANDLE; break;
            default: return VK_NULL_HANDLE;
            }
            b.push_back(v);
            flags.push_back(x.partial ? VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT : 0);
        }
        VkShaderStageFlags all = 0;  // the fixed samplers are for every stage that uses the set
        for (auto& x : b) all |= x.stageFlags;
        for (size_t i = 0; i < s.samplers.size(); i++) {
            const uint8_t* v = s.samplers[i].v;
            VkSamplerReductionModeCreateInfo mode = {VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO, nullptr, (VkSamplerReductionMode)v[7]};
            VkSamplerCreateInfo c = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, v[7] ? &mode : nullptr};
            c.minFilter = (VkFilter)v[0]; c.magFilter = (VkFilter)v[1]; c.mipmapMode = (VkSamplerMipmapMode)v[2];
            c.addressModeU = (VkSamplerAddressMode)v[3]; c.addressModeV = (VkSamplerAddressMode)v[4]; c.addressModeW = (VkSamplerAddressMode)v[5];
            c.maxAnisotropy = 1; c.compareEnable = v[6] != 0; c.compareOp = (VkCompareOp)v[6];
            const uint32_t most = 0x7F7FFFFF;
            memcpy(&c.maxLod, &most, 4);
            if (gpu.CreateSampler(gpu.device, &c, nullptr, &samplers[i]) != VK_SUCCESS) return VK_NULL_HANDLE;
            b.push_back({(uint32_t)b.size(), VK_DESCRIPTOR_TYPE_SAMPLER, 1, all, &samplers[i]});
            flags.push_back(0);
        }
        return make(b, flags);
    }
    VkDescriptorSetLayout make(const std::vector<VkDescriptorSetLayoutBinding>& b, const std::vector<VkDescriptorBindingFlags>& flags) {
        VkDescriptorSetLayoutBindingFlagsCreateInfo f = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, nullptr, (uint32_t)flags.size(), flags.data()};
        VkDescriptorSetLayoutCreateInfo c = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, b.empty() ? nullptr : &f, 0, (uint32_t)b.size(), b.data()};
        VkDescriptorSetLayout out = VK_NULL_HANDLE;
        gpu.CreateDescriptorSetLayout(gpu.device, &c, nullptr, &out);
        return out;
    }
    bool open() {
        empty = make({}, {});
        textures = make({{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 32768, 0xB7, nullptr}, {1, VK_DESCRIPTOR_TYPE_SAMPLER, 256, 0xB7, nullptr}},
                        {VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT});
        std::vector<VkDescriptorSetLayout> sets;
        for (auto& s : game.plan.sets) sets.push_back(set(s));
        for (auto& l : game.plan.layouts) {
            std::vector<VkDescriptorSetLayout> v;
            bool ok = true;
            for (unsigned k : l.sets) { v.push_back(sets[k]); ok &= sets[k] != VK_NULL_HANDLE; }
            if (l.bindless) { while (v.size() < 4) v.push_back(empty); v.push_back(textures); }
            VkPushConstantRange push = {stages(l.pushStages), 0, l.pushSize};
            VkPipelineLayoutCreateInfo c = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, (uint32_t)v.size(), v.data(), l.pushSize ? 1u : 0u, &push};
            VkPipelineLayout out = VK_NULL_HANDLE;
            if (ok) gpu.CreatePipelineLayout(gpu.device, &c, nullptr, &out);
            layouts.push_back(out);
        }
        VkPipelineCacheCreateInfo c = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        gpu.CreatePipelineCache(gpu.device, &c, nullptr, &cache);
        return empty && textures;
    }

    // Creates it and lets it go: what matters stays in the driver's cache. Empty text if it went well.
    std::string create(const keen::Pipe& q) {
        const VkPipelineLayout layout = layouts[q.layout];
        if (!layout) return "needs something this card does not have";
        std::vector<VkPipelineShaderStageCreateInfo> st;
        std::vector<VkShaderModule> modules;
        std::string wrong;
        static const VkShaderStageFlagBits bit[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_COMPUTE_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                                                    VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_MESH_BIT_EXT};
        bool mesh = false, tessellation = false;
        for (auto& s : q.stages) {
            std::vector<uint32_t> code;
            mesh |= s.bit == 6;
            tessellation |= s.bit == 3;
            if (!game.read(s.code, code)) { wrong = "a shader could not be read"; break; }
            VkShaderModuleCreateInfo m = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, code.size() * 4, code.data()};
            VkShaderModule h = VK_NULL_HANDLE;
            if (gpu.CreateShaderModule(gpu.device, &m, nullptr, &h) != VK_SUCCESS) { wrong = "a shader was rejected"; break; }
            modules.push_back(h);
            st.push_back({VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, bit[s.bit], h, s.entry.c_str(), nullptr});
        }
        if (wrong.empty() && mesh && !gpu.mesh) wrong = "needs mesh shaders";
        if (wrong.empty()) {
            VkPipeline out = VK_NULL_HANDLE;
            VkResult r;
            if (q.compute) {
                VkComputePipelineCreateInfo c = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0, st[0], layout, VK_NULL_HANDLE, 0};
                r = gpu.CreateComputePipelines(gpu.device, q.effect ? cache : VK_NULL_HANDLE, 1, &c, nullptr, &out);
            } else r = graphics(q, st, layout, mesh, tessellation, out);
            if (r != VK_SUCCESS) wrong = "Vulkan answered " + std::to_string((int)r);
            if (out) gpu.DestroyPipeline(gpu.device, out, nullptr);
        }
        for (VkShaderModule m : modules) gpu.DestroyShaderModule(gpu.device, m, nullptr);
        return wrong;
    }

    VkResult graphics(const keen::Pipe& q, const std::vector<VkPipelineShaderStageCreateInfo>& st, VkPipelineLayout layout, bool mesh, bool tessellation, VkPipeline& out) {
        std::vector<VkVertexInputAttributeDescription> at;
        VkVertexInputBindingDescription in = {0, 0, VK_VERTEX_INPUT_RATE_VERTEX};
        for (auto& v : q.vertex) {
            static const struct { uint8_t id; VkFormat format; unsigned size; } to[] = {{0, VK_FORMAT_R32_SFLOAT, 4}, {1, VK_FORMAT_R32G32_SFLOAT, 8},
                {2, VK_FORMAT_R32G32B32_SFLOAT, 12}, {3, VK_FORMAT_R32G32B32A32_SFLOAT, 16}, {9, VK_FORMAT_R8G8B8A8_UNORM, 4}};  // 3 is a guess; the others, seen
            unsigned k = 0;
            while (k < 5 && to[k].id != v.second) k++;
            if (k == 5) return VK_ERROR_FORMAT_NOT_SUPPORTED;
            at.push_back({v.first, 0, to[k].format, in.stride});
            in.stride += to[k].size;
        }
        VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, at.empty() ? 0u : 1u, &in, (uint32_t)at.size(), at.data()};
        VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
            q.primitive == 3 ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : q.primitive == 2 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : q.primitive == 1 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
        VkPipelineTessellationStateCreateInfo ts = {VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, nullptr, 0, q.patch};
        VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
        VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = (VkPolygonMode)q.fill;
        rs.cullMode = q.cull;
        rs.frontFace = (VkFrontFace)q.winding;
        rs.depthBiasEnable = q.bias != 0 || q.slope != 0;
        rs.depthBiasConstantFactor = q.bias;
        rs.depthBiasSlopeFactor = q.slope;
        rs.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0, (VkSampleCountFlagBits)std::max<unsigned>(q.samples, 1), q.perSample, 0, nullptr, q.alphaToCoverage, VK_FALSE};
        VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.depthTestEnable = q.compare != VK_COMPARE_OP_ALWAYS || q.depthWrite;
        ds.depthWriteEnable = q.depthWrite;
        ds.depthCompareOp = (VkCompareOp)q.compare;
        ds.front.compareOp = ds.back.compareOp = VK_COMPARE_OP_ALWAYS;
        ds.front.compareMask = ds.back.compareMask = 0xFF;
        std::vector<VkPipelineColorBlendAttachmentState> blend;
        std::vector<VkFormat> formats;
        for (auto& t : q.targets) {
            static const VkBlendFactor factor[] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
                VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR};
            auto f = [](uint8_t v) { return factor[v < 10 ? v : 0]; };
            VkPipelineColorBlendAttachmentState b = {};
            if (t.v[0]) {
                b.blendEnable = VK_TRUE;
                b.colorBlendOp = (VkBlendOp)(t.v[0] - 1); b.srcColorBlendFactor = f(t.v[1]); b.dstColorBlendFactor = f(t.v[2]);
                b.alphaBlendOp = (VkBlendOp)(t.v[3] ? t.v[3] - 1 : 0); b.srcAlphaBlendFactor = f(t.v[4]); b.dstAlphaBlendFactor = f(t.v[5]);
            }
            b.colorWriteMask = t.mask == 3 ? 0 : t.mask == 2 ? 8 : t.mask == 1 ? 7 : 15;
            blend.push_back(b);
            formats.push_back((VkFormat)t.format);
        }
        VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0, VK_FALSE, VK_LOGIC_OP_CLEAR, (uint32_t)blend.size(), blend.data(), {}};
        static const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK};
        VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 5, dynamic};
        VkPipelineRenderingCreateInfo re = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, (uint32_t)formats.size(), formats.data(), (VkFormat)q.depth, VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo c = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &re, 0, (uint32_t)st.size(), st.data(), mesh ? nullptr : &vi, mesh ? nullptr : &ia,
                                          tessellation ? &ts : nullptr, &vp, &rs, &ms, &ds, &cb, &dy, layout, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, 0};
        return gpu.CreateGraphicsPipelines(gpu.device, VK_NULL_HANDLE, 1, &c, nullptr, &out);
    }
};

// The order: biggest first, so that the long ones do not end up alone at the end.
inline std::vector<uint32_t> order(const keen::Plan& p) {
    std::vector<uint32_t> v(p.pipes.size());
    for (size_t i = 0; i < v.size(); i++) v[i] = (uint32_t)i;
    std::stable_sort(v.begin(), v.end(), [&](uint32_t a, uint32_t b) { return p.pipes[a].weight() > p.pipes[b].weight(); });
    return v;
}

#ifdef _WIN32
static const int THREADS = 64;
struct Flight { volatile LONG item[THREADS]; };  // what each thread is compiling, plus 1: read by the app if this process stops

// Compiles from place `first` on, in the order above. `only`: just reads the game. Says "SHADERS n 0", "AT done bad", "DONE done bad".
// Leaves plan.txt, result.txt and skipped.txt in `work`. crashed.txt: what not to try again.
inline int run(const wchar_t* where, const wchar_t* out, unsigned first, bool only) {
    const std::wstring folder = std::wstring(out) + L"\\";
    keen::Game game;
    std::string error;
    try { game.open(where); } catch (std::exception& x) { error = x.what(); }
    FILE* f = _wfopen((folder + L"plan.txt").c_str(), L"wb");
    if (f) {
        if (!error.empty()) fprintf(f, "ERROR: %s\n", error.c_str());
        else {
            uint64_t size = 0;
            std::map<unsigned, unsigned> files;
            for (auto& q : game.plan.pipes) { size += q.weight(); for (auto& s : q.stages) files[s.code.file]++; }
            fprintf(f, "Vulkan. %u pipelines of the engine and %u effects; %zu layouts; %.1f MB of shaders\n\n", game.plan.general, game.plan.effects, game.plan.layouts.size(), size / 1048576.0);
            for (auto& x : files) fprintf(f, "enshrouded_%03u.dat: %u shaders\n", x.first, x.second);
            fputc('\n', f);
            for (size_t i = 0; i < game.plan.general; i++) fprintf(f, "%s\n", game.plan.pipes[i].name.c_str());
        }
        fclose(f);
    }
    if (!error.empty()) return 9;
    std::set<std::pair<unsigned, uint64_t>> shaders;
    for (auto& q : game.plan.pipes) for (auto& s : q.stages) shaders.insert({s.code.file, s.code.at});
    const unsigned total = (unsigned)game.plan.pipes.size();
    worker::say("SHADERS %u %u\n", (unsigned)shaders.size(), total);
    if (only) return 0;

    const std::vector<uint32_t> list = order(game.plan);
    std::set<unsigned> crashed;
    if (FILE* c = _wfopen((folder + L"crashed.txt").c_str(), L"rb")) { unsigned v; while (fscanf(c, "%u", &v) == 1) crashed.insert(v); fclose(c); }
    Gpu gpu;
    if (int e = gpu.open(GetEnvironmentVariableW(L"SHADERWARM_ANY_GPU", nullptr, 0) > 0)) return e;
    Maker maker(game, gpu);
    if (!maker.open()) return 6;
    HANDLE file = CreateFileW((folder + L"flight.bin").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    HANDLE map = file == INVALID_HANDLE_VALUE ? nullptr : CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, sizeof(Flight), nullptr);
    Flight* flight = map ? (Flight*)MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, sizeof(Flight)) : nullptr;
    if (!flight) return 7;
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

    const int threads = std::max(1, std::min((int)std::thread::hardware_concurrency(), THREADS));
    std::atomic<unsigned> next{first}, done{first}, bad{0};
    std::atomic<int> working{threads};
    std::mutex m;
    std::map<std::string, unsigned> reasons;
    std::vector<std::pair<unsigned, std::string>> slow;
    std::vector<std::thread> t;
    for (int k = 0; k < threads; k++) t.emplace_back([&, k] {
        for (unsigned i; (i = next++) < total;) {
            const keen::Pipe& q = game.plan.pipes[list[i]];
            flight->item[k] = (LONG)i + 1;
            ULONGLONG began = GetTickCount64();
            std::string wrong = crashed.count(i) ? "stopped the compile process before" : maker.create(q);
            unsigned took = (unsigned)(GetTickCount64() - began);
            flight->item[k] = 0;
            if (!wrong.empty() || took > 2000) {
                std::lock_guard<std::mutex> hold(m);
                if (took > 2000) slow.push_back({took, q.name});
                if (!wrong.empty()) {
                    bad++;
                    reasons[wrong]++;
                    if (FILE* s = _wfopen((folder + L"skipped.txt").c_str(), L"ab")) { fprintf(s, "%s: %s\n", q.name.c_str(), wrong.c_str()); fclose(s); }
                }
            }
            done++;
        }
        working--;
    });
    while (working) { worker::say("AT %u %u\n", done, bad); Sleep(150); }
    for (auto& x : t) x.join();
    if ((f = _wfopen((folder + L"result.txt").c_str(), L"wb"))) {
        fprintf(f, "%s, driver %x, Vulkan %u.%u\nPipelines %u to %u: %u not created\n", gpu.about.deviceName, gpu.about.driverVersion, VK_API_VERSION_MAJOR(gpu.about.apiVersion), VK_API_VERSION_MINOR(gpu.about.apiVersion), first, total, (unsigned)bad);
        for (auto& r : reasons) fprintf(f, "  %u: %s\n", r.second, r.first.c_str());
        if (!gpu.missing.empty()) fprintf(f, "Not in this card or driver:%s\n", gpu.missing.c_str());
        std::sort(slow.rbegin(), slow.rend());
        for (auto& x : slow) fprintf(f, "%u ms: %s\n", x.first, x.second.c_str());
        fclose(f);
    }
    gpu.DestroyPipelineCache(gpu.device, maker.cache, nullptr);
    gpu.DestroyDevice(gpu.device, nullptr);  // the driver writes its cache here
    gpu.DestroyInstance(gpu.instance, nullptr);
    worker::say("DONE %u %u\n", total, bad);
    return 0;
}
#endif
}  // namespace workervk
