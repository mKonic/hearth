#include "platform/vulkan/VulkanResources.h"

#include "platform/vulkan/VulkanDevice.h"

#include <algorithm>
#include <cstring>

namespace hearth {

    namespace {

        VkBufferUsageFlags UsageFlags(BufferUsage u) {
            switch (u) {
                case BufferUsage::Vertex:  return VK_BUFFER_USAGE_VERTEX_BUFFER_BIT  | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                case BufferUsage::Index:   return VK_BUFFER_USAGE_INDEX_BUFFER_BIT   | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                case BufferUsage::Uniform: return VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                case BufferUsage::Storage: return VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                case BufferUsage::Staging: return VK_BUFFER_USAGE_TRANSFER_SRC_BIT   | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            }
            return VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        }

    }

    // ---------------------------------------------------------------------------- Buffer

    VulkanBuffer::VulkanBuffer(VulkanDevice& device, const BufferDesc& desc)
        : m_Device(device), m_Desc(desc) {
        HEARTH_ASSERT(desc.size > 0, "zero-sized buffer '{}'", desc.debugName);

        VkBufferCreateInfo info{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        info.size  = desc.size;
        info.usage = UsageFlags(desc.usage);

        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO;
        if (desc.memory == MemoryKind::HostVisible) {
            // Persistently mapped and sequentially written: this is the per-frame batch buffer
            // path, and re-mapping it every frame would be pure overhead.
            alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT
                        | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        }

        VmaAllocationInfo allocInfo{};
        HEARTH_VK_CHECK(vmaCreateBuffer(m_Device.Allocator(), &info, &alloc,
                                        &m_Buffer, &m_Allocation, &allocInfo));
        m_Mapped = allocInfo.pMappedData;
        SetObjectName(m_Device.Raw(), m_Buffer, desc.debugName);
    }

    VulkanBuffer::~VulkanBuffer() {
        if (m_Buffer) vmaDestroyBuffer(m_Device.Allocator(), m_Buffer, m_Allocation);
    }

    void VulkanBuffer::Upload(const void* data, u64 size, u64 offset) {
        HEARTH_ASSERT(offset + size <= m_Desc.size,
                      "upload of {} bytes at offset {} overruns the {}-byte buffer '{}'",
                      size, offset, m_Desc.size, m_Desc.debugName);

        if (m_Mapped) {
            std::memcpy(static_cast<u8*>(m_Mapped) + offset, data, size);
            return;
        }

        // Device-local: stage and copy.
        VulkanBuffer staging(m_Device, BufferDesc{ size, BufferUsage::Staging,
                                                   MemoryKind::HostVisible, "staging" });
        std::memcpy(staging.Map(), data, size);

        m_Device.ImmediateSubmitRaw([&](VkCommandBuffer cmd) {
            VkBufferCopy copy{ 0, offset, size };
            vkCmdCopyBuffer(cmd, staging.Raw(), m_Buffer, 1, &copy);
        });
    }

    // ---------------------------------------------------------------------------- Texture

    namespace {

        u32 FullMipChain(u32 width, u32 height) {
            u32 levels = 1;
            while (width > 1 || height > 1) {
                width  = width  > 1 ? width  / 2 : 1;
                height = height > 1 ? height / 2 : 1;
                ++levels;
            }
            return levels;
        }

        u32 LayerCount(const TextureDesc& desc) {
            if (desc.kind == TextureKind::Cube) return 6;
            return desc.layers > 0 ? desc.layers : 1;
        }

    }

    VulkanTexture::VulkanTexture(VulkanDevice& device, const TextureDesc& desc)
        : m_Device(device), m_Desc(desc) {
        Create();
    }

    // A render target's attachment is rebuilt in place on resize, so the Texture a caller holds
    // (and the bind groups made from it) keep working. Contents are not preserved.
    void VulkanTexture::Rebuild(u32 width, u32 height) {
        HEARTH_ASSERT(m_Owned, "Rebuild on a texture that wraps an image it does not own");
        // The new image is made before the old one is freed, so the two never share a handle
        // value and a descriptor still naming the old one cannot alias the new one by accident.
        const VkImageView oldView = m_View;
        const VkImage oldImage = m_Image;
        const VmaAllocation oldAllocation = m_Allocation;
        m_Layout = VK_IMAGE_LAYOUT_UNDEFINED;
        m_Desc.width = width;
        m_Desc.height = height;
        Create();
        if (oldView)  vkDestroyImageView(m_Device.Raw(), oldView, nullptr);
        if (oldImage) vmaDestroyImage(m_Device.Allocator(), oldImage, oldAllocation);
        ++m_Generation;
        m_Device.BumpResourceEpoch();
    }

    void VulkanTexture::Create() {
        const TextureDesc& desc = m_Desc;
        const bool depth  = IsDepthFormat(desc.format);
        const bool target = desc.usage != TextureUsage::Sampled;
        const u32  layers = LayerCount(desc);

        HEARTH_ASSERT(desc.kind != TextureKind::Cube || desc.layers == 6 || desc.layers == 1,
                      "cube texture '{}' declares {} layers; a cube has exactly 6",
                      desc.debugName, desc.layers);

        // A mip chain is built by blitting each level from the one above, so an image that
        // cannot be a transfer source cannot have one. Say so rather than quietly handing
        // back a single-level texture the caller believes is mipped.
        const bool mippable = !depth && desc.usage != TextureUsage::Storage;
        if (desc.generateMipmaps && !mippable)
            HEARTH_WARN("texture '{}' asked for mipmaps, which a {} texture cannot have",
                        desc.debugName, depth ? "depth" : "storage");
        m_MipLevels = (desc.generateMipmaps && mippable)
                    ? FullMipChain(desc.width, desc.height)
                    : 1;

        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType   = VK_IMAGE_TYPE_2D;
        info.format      = ToVk(desc.format);
        info.extent      = { desc.width, desc.height, 1 };
        info.mipLevels   = m_MipLevels;
        info.arrayLayers = layers;
        info.samples     = VK_SAMPLE_COUNT_1_BIT;
        info.tiling      = VK_IMAGE_TILING_OPTIMAL;
        info.usage       = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (m_MipLevels > 1 || desc.copySource) info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (desc.kind == TextureKind::Cube) info.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
        if (desc.usage == TextureUsage::Storage) info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        if (target && desc.usage != TextureUsage::Storage) {
            info.usage |= depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            // So RenderTarget::ReadPixels can copy the result out. Without it the image is
            // renderable and unreadable, which is a confusing place to discover at capture time.
            if (!depth) info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        }
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (desc.ownMemory) alloc.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        HEARTH_VK_CHECK(vmaCreateImage(m_Device.Allocator(), &info, &alloc,
                                       &m_Image, &m_Allocation, nullptr));

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image    = m_Image;
        view.viewType = desc.kind == TextureKind::Cube        ? VK_IMAGE_VIEW_TYPE_CUBE
                      : desc.kind == TextureKind::Texture2DArray ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                                 : VK_IMAGE_VIEW_TYPE_2D;
        view.format   = info.format;
        if (desc.alphaOnly)
            view.components = { VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R };
        view.subresourceRange = { static_cast<VkImageAspectFlags>(
                                      depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT),
                                  0, m_MipLevels, 0, layers };
        HEARTH_VK_CHECK(vkCreateImageView(m_Device.Raw(), &view, nullptr, &m_View));

        if (!depth)
            m_Sampler = m_Device.SamplerFor(desc.minFilter, desc.magFilter, desc.addressMode,
                                            m_MipLevels, desc.maxAnisotropy);

        if (desc.usage == TextureUsage::Storage) {
            // Moved to GENERAL once, here, and left there. A storage image has to be in
            // GENERAL to be written, and an image that is written by compute and sampled by
            // graphics cannot be in two layouts at once -- so hearth picks the one that
            // permits both rather than transitioning around every use.
            m_Device.ImmediateSubmitRaw([&](VkCommandBuffer cmd) {
                TransitionImageRaw(cmd, m_Image, VK_IMAGE_LAYOUT_UNDEFINED,
                                   VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT);
            });
            m_Layout = VK_IMAGE_LAYOUT_GENERAL;
        }

        if (desc.cleared) {
            HEARTH_ASSERT(!depth, "a depth texture is cleared by its render pass");
            const VkImageLayout settled = desc.usage == TextureUsage::Storage ? VK_IMAGE_LAYOUT_GENERAL
                                                                              : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            m_Device.ImmediateSubmitRaw([&](VkCommandBuffer cmd) {
                TransitionImageRaw(cmd, m_Image, m_Layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
                const VkClearColorValue zero{};
                const VkImageSubresourceRange all{ VK_IMAGE_ASPECT_COLOR_BIT, 0, m_MipLevels, 0, layers };
                vkCmdClearColorImage(cmd, m_Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &all);
                TransitionImageRaw(cmd, m_Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, settled, VK_IMAGE_ASPECT_COLOR_BIT);
            });
            m_Layout = settled;
        }

        SetObjectName(m_Device.Raw(), m_Image, desc.debugName);
        SetObjectName(m_Device.Raw(), m_View, desc.debugName + ".view");
    }

    VulkanTexture::VulkanTexture(VulkanDevice& device, const TextureDesc& desc,
                                 VkImage image, VkImageView view)
        : m_Device(device), m_Desc(desc), m_Image(image), m_View(view), m_Owned(false) {
        if (!IsDepthFormat(desc.format))
            m_Sampler = m_Device.SamplerFor(desc.minFilter, desc.magFilter, desc.addressMode,
                                            1, desc.maxAnisotropy);
    }

    VulkanTexture::VulkanTexture(VulkanDevice& device, const TextureDesc& desc, VkImage image, VkDeviceMemory memory, VkImageView view,
                                 VkSampler sampler, u64 conversionKey, void* hardwareBuffer)
        : m_Device(device), m_Desc(desc), m_Image(image), m_View(view), m_Sampler(sampler), m_Memory(memory),
          m_HardwareBuffer(hardwareBuffer), m_ConversionKey(conversionKey) {
        m_Layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    VulkanTexture::~VulkanTexture() {
        // m_Sampler belongs to the device's cache and outlives this texture on purpose.
        if (m_Memory) {
            if (m_View)  vkDestroyImageView(m_Device.Raw(), m_View, nullptr);
            if (m_Image) vkDestroyImage(m_Device.Raw(), m_Image, nullptr);
            vkFreeMemory(m_Device.Raw(), m_Memory, nullptr);
            m_Device.ReleaseHardwareBuffer(m_HardwareBuffer);
            return;
        }
        if (!m_Owned) return;
        if (m_View)  vkDestroyImageView(m_Device.Raw(), m_View, nullptr);
        if (m_Image) vmaDestroyImage(m_Device.Allocator(), m_Image, m_Allocation);
    }

    void VulkanTexture::Upload(const void* pixels, u64 size) {
        const u64 expected = u64(m_Desc.width) * m_Desc.height * FormatSize(m_Desc.format);
        HEARTH_ASSERT(size >= expected,
                      "upload of {} bytes is short of the {} bytes {}x{} {} needs",
                      size, expected, m_Desc.width, m_Desc.height, FormatName(m_Desc.format));
        const TextureRegion all{ 0, 0, m_Desc.width, m_Desc.height };
        UploadInto(pixels, { &all, 1 }, 0);
    }

    void VulkanTexture::UploadLayer(const void* pixels, u64 size, u32 layer) {
        const u32 layers = LayerCount(m_Desc);
        HEARTH_ASSERT(layer < layers, "layer {} of '{}', which has {}", layer,
                      m_Desc.debugName, layers);
        const u64 expected = u64(m_Desc.width) * m_Desc.height * FormatSize(m_Desc.format);
        HEARTH_ASSERT(size >= expected,
                      "layer upload of {} bytes is short of the {} bytes a layer needs",
                      size, expected);
        const TextureRegion all{ 0, 0, m_Desc.width, m_Desc.height };
        UploadInto(pixels, { &all, 1 }, layer);
    }

    void VulkanTexture::UploadRegion(const void* pixels, u32 x, u32 y, u32 w, u32 h) {
        const TextureRegion one{ x, y, w, h };
        UploadInto(pixels, { &one, 1 }, 0);
    }

    void VulkanTexture::UploadRegions(const void* pixels, std::span<const TextureRegion> regions) {
        if (!regions.empty()) UploadInto(pixels, regions, 0);
    }

    void VulkanTexture::UploadInto(const void* pixels, std::span<const TextureRegion> regions, u32 layer) {
        std::vector<VkBufferImageCopy> copies;
        copies.reserve(regions.size());
        u64 bytes = 0;
        for (const TextureRegion& r : regions) {
            HEARTH_ASSERT(r.x + r.w <= m_Desc.width && r.y + r.h <= m_Desc.height,
                          "region {}x{} at ({},{}) falls outside the {}x{} texture '{}'",
                          r.w, r.h, r.x, r.y, m_Desc.width, m_Desc.height, m_Desc.debugName);
            VkBufferImageCopy copy{};
            copy.bufferOffset = bytes;
            copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1 };
            copy.imageOffset = { static_cast<i32>(r.x), static_cast<i32>(r.y), 0 };
            copy.imageExtent = { r.w, r.h, 1 };
            copies.push_back(copy);
            bytes += u64(r.w) * r.h * FormatSize(m_Desc.format);
        }
        VulkanBuffer staging(m_Device, BufferDesc{ bytes, BufferUsage::Staging,
                                                   MemoryKind::HostVisible, "texture-staging" });
        std::memcpy(staging.Map(), pixels, bytes);

        const VkImageLayout from = m_Layout;
        // Where the image goes back to afterwards: a storage image lives in GENERAL, anything
        // else is left ready to sample.
        const VkImageLayout settled = m_Desc.usage == TextureUsage::Storage
                                    ? VK_IMAGE_LAYOUT_GENERAL
                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        m_Device.ImmediateSubmitRaw([&](VkCommandBuffer cmd) {
            TransitionImageRaw(cmd, m_Image, from, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               VK_IMAGE_ASPECT_COLOR_BIT);

            vkCmdCopyBufferToImage(cmd, staging.Raw(), m_Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   static_cast<u32>(copies.size()), copies.data());

            if (m_MipLevels > 1) {
                GenerateMips(cmd, layer);   // leaves every level in TRANSFER_SRC
                TransitionImageRaw(cmd, m_Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, settled,
                                   VK_IMAGE_ASPECT_COLOR_BIT);
            } else {
                TransitionImageRaw(cmd, m_Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, settled,
                                   VK_IMAGE_ASPECT_COLOR_BIT);
            }
        });

        m_Layout = settled;
    }

    // Successive halving: each level is a linear blit of the one above it. Done on the GPU
    // rather than on the CPU because the pixels are already there, and done per layer because
    // an array's layers are uploaded independently.
    //
    // The barriers are per level rather than one for the whole image: level N is the source
    // for level N+1, so it must have finished being written before the next blit reads it.
    void VulkanTexture::GenerateMips(VkCommandBuffer cmd, u32 layer) {
        auto barrier = [&](u32 level, VkImageLayout from, VkImageLayout to) {
            ImageBarrier(cmd, m_Image, from, to,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                         VkImageSubresourceRange{ VK_IMAGE_ASPECT_COLOR_BIT, level, 1, layer, 1 });
        };

        i32 width  = static_cast<i32>(m_Desc.width);
        i32 height = static_cast<i32>(m_Desc.height);

        for (u32 level = 1; level < m_MipLevels; ++level) {
            // The level we are about to read from becomes a transfer source.
            barrier(level - 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

            const i32 nextWidth  = width  > 1 ? width  / 2 : 1;
            const i32 nextHeight = height > 1 ? height / 2 : 1;

            VkImageBlit blit{};
            blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level - 1, layer, 1 };
            blit.srcOffsets[1]  = { width, height, 1 };
            blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1 };
            blit.dstOffsets[1]  = { nextWidth, nextHeight, 1 };
            vkCmdBlitImage(cmd, m_Image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           m_Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                           VK_FILTER_LINEAR);

            width  = nextWidth;
            height = nextHeight;
        }

        // The last level was only ever written, so it is still TRANSFER_DST while every
        // other level is already TRANSFER_SRC. Level them up so one barrier can move the
        // whole image to its settled layout.
        barrier(m_MipLevels - 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    }

    // ---------------------------------------------------------------------------- Shader

    VulkanShader::VulkanShader(VulkanDevice& device, const ShaderDesc& desc)
        : m_Device(device), m_Stage(desc.stage), m_EntryPoint(desc.entryPoint) {
        HEARTH_ASSERT(!desc.spirv.empty(), "shader '{}' has no SPIR-V", desc.debugName);

        VkShaderModuleCreateInfo info{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        info.codeSize = desc.spirv.size() * sizeof(u32);
        info.pCode    = desc.spirv.data();
        HEARTH_VK_CHECK(vkCreateShaderModule(m_Device.Raw(), &info, nullptr, &m_Module));
        SetObjectName(m_Device.Raw(), m_Module, desc.debugName);
    }

    VulkanShader::~VulkanShader() {
        if (m_Module) vkDestroyShaderModule(m_Device.Raw(), m_Module, nullptr);
    }

    // ---------------------------------------------------------------------------- Pipeline

    void VulkanPipeline::BuildLayout(const std::vector<BindingSlot>& bindings,
                                     u32 pushConstantSize) {
        if (!bindings.empty()) {
            std::vector<VkDescriptorSetLayoutBinding> vkBindings;
            std::vector<VkDescriptorBindingFlags> flags;
            // Immutable samplers (a Y'CbCr conversion's): stable storage for the pointers.
            std::vector<VkSampler> immutable(bindings.size(), VK_NULL_HANDLE);
            vkBindings.reserve(bindings.size());
            flags.reserve(bindings.size());

            for (std::size_t i = 0; i < bindings.size(); ++i) {
                const auto& b = bindings[i];
                const VkSampler* fixed = nullptr;
                if (b.immutableSampler) {
                    HEARTH_ASSERT(b.type == BindingType::SampledTexture && b.count == 1,
                                  "an immutable sampler fixes one sampled-texture slot");
                    immutable[i] = static_cast<const VulkanTexture&>(*b.immutableSampler).Sampler();
                    fixed = &immutable[i];
                }
                vkBindings.push_back({ b.binding, ToVk(b.type), b.count,
                                       ToVkStageFlags(b.stages), fixed });
                // An array binding may be left half-written, so PARTIALLY_BOUND always.
                // UPDATE_AFTER_BIND -- which is what lets a renderer that discovers a texture
                // mid-scene rewrite the array without waiting for every frame using it to
                // retire -- is added only for texture arrays: it is gated on a per-descriptor-
                // type device feature, and the uniform-buffer variant is missing on enough
                // hardware that requiring it would narrow which GPUs hearth runs on.
                // Both are descriptor-indexing features, so a device without them gets plain
                // arrays: hearth pads every slot, so nothing is ever left unwritten anyway.
                VkDescriptorBindingFlags bindingFlags = 0;
                if (b.count > 1 && m_Device.Caps().descriptorIndexing) {
                    bindingFlags |= VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
                    if (b.type == BindingType::SampledTexture && m_Device.Caps().updateAfterBind)
                        bindingFlags |= VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
                }
                flags.push_back(bindingFlags);
            }

            const bool updateAfterBind =
                std::any_of(flags.begin(), flags.end(), [](VkDescriptorBindingFlags f) {
                    return (f & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT) != 0;
                });

            VkDescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
            flagsInfo.bindingCount  = static_cast<u32>(flags.size());
            flagsInfo.pBindingFlags = flags.data();

            VkDescriptorSetLayoutCreateInfo info{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
            // The flags struct itself is a 1.2 / VK_EXT_descriptor_indexing addition.
            info.pNext        = m_Device.Caps().descriptorIndexing ? &flagsInfo : nullptr;
            info.flags        = updateAfterBind
                              ? VkDescriptorSetLayoutCreateFlags{
                                    VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT }
                              : VkDescriptorSetLayoutCreateFlags{ 0 };
            info.bindingCount = static_cast<u32>(vkBindings.size());
            info.pBindings    = vkBindings.data();
            HEARTH_VK_CHECK(vkCreateDescriptorSetLayout(m_Device.Raw(), &info, nullptr, &m_SetLayout));
        }

        VkPushConstantRange push{};
        // Every stage, so one range serves both pipeline kinds and a caller never has to say
        // which stages will read it.
        push.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
                        | VK_SHADER_STAGE_COMPUTE_BIT;
        push.size       = pushConstantSize;

        VkPipelineLayoutCreateInfo layout{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        layout.setLayoutCount = m_SetLayout ? 1u : 0u;
        layout.pSetLayouts    = m_SetLayout ? &m_SetLayout : nullptr;
        layout.pushConstantRangeCount = pushConstantSize ? 1u : 0u;
        layout.pPushConstantRanges    = pushConstantSize ? &push : nullptr;
        HEARTH_VK_CHECK(vkCreatePipelineLayout(m_Device.Raw(), &layout, nullptr, &m_Layout));

        SetObjectName(m_Device.Raw(), m_Layout, m_DebugName + ".layout");
    }

    VulkanPipeline::VulkanPipeline(VulkanDevice& device, const ComputePipelineDesc& desc)
        : m_Device(device), m_Compute(true), m_Bindings(desc.bindings),
          m_DebugName(desc.debugName), m_PushConstantSize(desc.pushConstantSize) {
        auto* shader = static_cast<VulkanShader*>(desc.compute.get());
        HEARTH_ASSERT(shader, "compute pipeline '{}' has no shader", desc.debugName);
        HEARTH_ASSERT(shader->Stage() == ShaderStage::Compute,
                      "compute pipeline '{}' was given a {} shader", desc.debugName,
                      shader->Stage() == ShaderStage::Vertex ? "vertex" : "fragment");

        BuildLayout(desc.bindings, desc.pushConstantSize);

        VkPipelineShaderStageCreateInfo stage{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
        stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
        stage.module = shader->Module();
        stage.pName  = shader->EntryPoint().c_str();

        VkComputePipelineCreateInfo info{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        info.stage  = stage;
        info.layout = m_Layout;
        HEARTH_VK_CHECK(vkCreateComputePipelines(m_Device.Raw(), m_Device.PipelineCache(), 1,
                                                 &info, nullptr, &m_Pipeline));
        SetObjectName(m_Device.Raw(), m_Pipeline, desc.debugName);
    }

    VulkanPipeline::VulkanPipeline(VulkanDevice& device, const PipelineDesc& desc)
        : m_Device(device), m_Bindings(desc.bindings), m_DebugName(desc.debugName),
          m_PushConstantSize(desc.pushConstantSize), m_Desc(desc) {

        BuildLayout(desc.bindings, desc.pushConstantSize);

        auto* vs = static_cast<VulkanShader*>(desc.vertex.get());
        auto* fs = static_cast<VulkanShader*>(desc.fragment.get());
        HEARTH_ASSERT(vs && fs, "pipeline '{}' needs both a vertex and a fragment shader",
                      desc.debugName);

        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
        stages[0].stage  = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs->Module();
        stages[0].pName  = vs->EntryPoint().c_str();
        stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
        stages[1].stage  = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fs->Module();
        stages[1].pName  = fs->EntryPoint().c_str();

        std::vector<VkVertexInputBindingDescription> vertexBindings;
        std::vector<VkVertexInputAttributeDescription> vertexAttrs;
        for (u32 i = 0; i < desc.vertexBuffers.size(); ++i) {
            const auto& vb = desc.vertexBuffers[i];
            vertexBindings.push_back({ i, vb.stride,
                                       vb.stepMode == VertexStepMode::Instance
                                           ? VK_VERTEX_INPUT_RATE_INSTANCE
                                           : VK_VERTEX_INPUT_RATE_VERTEX });
            for (const auto& a : vb.attributes)
                vertexAttrs.push_back({ a.location, i, ToVk(a.format), a.offset });
        }

        VkPipelineVertexInputStateCreateInfo vertexInput{
            VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        vertexInput.vertexBindingDescriptionCount   = static_cast<u32>(vertexBindings.size());
        vertexInput.pVertexBindingDescriptions      = vertexBindings.data();
        vertexInput.vertexAttributeDescriptionCount = static_cast<u32>(vertexAttrs.size());
        vertexInput.pVertexAttributeDescriptions    = vertexAttrs.data();

        VkPipelineInputAssemblyStateCreateInfo assembly{
            VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
        assembly.topology = ToVk(desc.topology);

        VkPipelineViewportStateCreateInfo viewport{
            VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
        viewport.viewportCount = 1;
        viewport.scissorCount  = 1;

        VkPipelineRasterizationStateCreateInfo raster{
            VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode    = ToVk(desc.cull);
        raster.frontFace   = ToVk(desc.frontFace);
        raster.lineWidth   = 1.0f;
        if (desc.depthBias.Enabled()) {
            raster.depthBiasEnable         = VK_TRUE;
            raster.depthBiasConstantFactor = desc.depthBias.constant;
            raster.depthBiasSlopeFactor    = desc.depthBias.slope;
            // Without the feature the clamp must be exactly zero, so it is dropped rather than
            // failing pipeline creation over a refinement.
            raster.depthBiasClamp = m_Device.Caps().depthBiasClamp ? desc.depthBias.clamp : 0.0f;
        }

        VkPipelineMultisampleStateCreateInfo multisample{
            VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
        multisample.rasterizationSamples =
            static_cast<VkSampleCountFlagBits>(desc.samples ? desc.samples : 1);
        HEARTH_ASSERT(!desc.alphaToCoverage || desc.samples > 1,
                      "pipeline '{}' asks for alpha to coverage with one sample: there is no "
                      "coverage to vary", desc.debugName);
        multisample.alphaToCoverageEnable = desc.alphaToCoverage ? VK_TRUE : VK_FALSE;

        VkPipelineDepthStencilStateCreateInfo depth{
            VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
        depth.depthTestEnable  = desc.depthTest  ? VK_TRUE : VK_FALSE;
        depth.depthWriteEnable = desc.depthWrite ? VK_TRUE : VK_FALSE;
        depth.depthCompareOp   = ToVk(desc.depthCompare);

        // One blend state, replicated across every attachment: a pipeline writing several
        // targets blends them the same way, and per-attachment blending is a knob nothing
        // here has needed.
        const std::vector<VkPipelineColorBlendAttachmentState> blends(
            std::max<size_t>(desc.colorFormats.size(), 1), BlendState(desc.blend, desc.blendFactors));
        VkPipelineColorBlendStateCreateInfo blendState{
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
        blendState.attachmentCount = static_cast<u32>(blends.size());
        blendState.pAttachments    = blends.data();

        const VkDynamicState dynamics[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dynamic{
            VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
        dynamic.dynamicStateCount = 2;
        dynamic.pDynamicStates    = dynamics;

        // Dynamic rendering: no VkRenderPass, no VkFramebuffer. The attachment formats declared
        // here must match the target this is used against, or validation fires at draw time
        // rather than here, where the mismatch would be obvious.
        std::vector<VkFormat> colorFormats;
        colorFormats.reserve(std::max<size_t>(desc.colorFormats.size(), 1));
        for (Format format : desc.colorFormats) colorFormats.push_back(ToVk(format));
        if (colorFormats.empty()) colorFormats.push_back(VK_FORMAT_B8G8R8A8_UNORM);

        VkPipelineRenderingCreateInfo rendering{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
        rendering.colorAttachmentCount    = static_cast<u32>(colorFormats.size());
        rendering.pColorAttachmentFormats = colorFormats.data();
        rendering.depthAttachmentFormat   = ToVk(desc.depthFormat);

        VkGraphicsPipelineCreateInfo info{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
        if (m_Device.Caps().dynamicRendering) {
            info.pNext = &rendering;
        } else {
            // Any render pass with these formats and this sample count is compatible with the
            // one the pipeline is used in, whatever its load ops.
            info.renderPass = m_Device.RenderPassFor(colorFormats, ToVk(desc.depthFormat),
                                                     desc.samples ? desc.samples : 1, LoadOp::Clear);
            info.subpass = 0;
        }
        info.stageCount = 2;
        info.pStages = stages;
        info.pVertexInputState = &vertexInput;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &multisample;
        info.pDepthStencilState = &depth;
        info.pColorBlendState = &blendState;
        info.pDynamicState = &dynamic;
        info.layout = m_Layout;
        HEARTH_VK_CHECK(vkCreateGraphicsPipelines(m_Device.Raw(), m_Device.PipelineCache(), 1,
                                                  &info, nullptr, &m_Pipeline));
        SetObjectName(m_Device.Raw(), m_Pipeline, desc.debugName);
    }

    VulkanPipeline::~VulkanPipeline() {
        if (m_Pipeline)  vkDestroyPipeline(m_Device.Raw(), m_Pipeline, nullptr);
        if (m_Layout)    vkDestroyPipelineLayout(m_Device.Raw(), m_Layout, nullptr);
        if (m_SetLayout) vkDestroyDescriptorSetLayout(m_Device.Raw(), m_SetLayout, nullptr);
    }

    // ---------------------------------------------------------------------------- BindGroup

    VulkanBindGroup::VulkanBindGroup(VulkanDevice& device, const Ref<Pipeline>& pipeline,
                                     const std::vector<BindGroupEntry>& entries)
        : m_Device(device), m_Pipeline(pipeline) {
        auto* vkPipeline = static_cast<VulkanPipeline*>(pipeline.get());
        HEARTH_ASSERT(vkPipeline->HasBindings(), "pipeline '{}' declares no bindings to bind to",
                      vkPipeline->DebugName());
        m_PipelineLayout = vkPipeline->Layout();

        m_Allocation = m_Device.AllocateDescriptorSet(vkPipeline->SetLayout());
        m_Set = m_Allocation.set;
        SetObjectName(m_Device.Raw(), m_Set, vkPipeline->DebugName() + ".bindgroup");

        Update(entries);
    }

    VulkanBindGroup::~VulkanBindGroup() {
        // Back to the pool it came from, which is not necessarily the one being filled now.
        m_Device.FreeDescriptorSet(m_Allocation);
    }

    namespace {
        void CollectGenerations(const std::vector<BindGroupEntry>& entries, std::vector<u32>& out) {
            out.clear();
            for (const auto& entry : entries)
                for (const auto& texture : entry.textures)
                    out.push_back(static_cast<VulkanTexture*>(texture.get())->Generation());
        }
    }

    void VulkanBindGroup::Refresh() {
        // Cheap in the common case: nothing anywhere was rebuilt since this group was written.
        if (m_Epoch == m_Device.ResourceEpoch()) return;
        std::vector<u32> now;
        CollectGenerations(m_Entries, now);
        if (now != m_Generations) {
            const std::vector<BindGroupEntry> entries = m_Entries;
            Update(entries);
        }
        m_Epoch = m_Device.ResourceEpoch();
    }

    void VulkanBindGroup::Update(const std::vector<BindGroupEntry>& entries) {
        m_Entries = entries;
        CollectGenerations(m_Entries, m_Generations);
        m_Epoch = m_Device.ResourceEpoch();
        const auto& slots = m_Pipeline->Bindings();

        // Both info arrays are sized up front and never grown afterwards. The descriptor writes
        // hold raw pointers into them, so a reallocation partway through would leave earlier
        // writes pointing at freed memory -- and vkUpdateDescriptorSets reads them all at the end.
        std::vector<VkWriteDescriptorSet> writes;
        std::vector<VkDescriptorBufferInfo> bufferInfos;
        std::vector<std::vector<VkDescriptorImageInfo>> imageInfos;
        writes.reserve(entries.size());
        bufferInfos.reserve(entries.size());
        imageInfos.reserve(entries.size());

        for (const auto& entry : entries) {
            VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            write.dstSet         = m_Set;
            write.dstBinding     = entry.binding;
            write.descriptorType = ToVk(entry.type);

            if (entry.type == BindingType::StorageTexture) {
                HEARTH_ASSERT(entry.textures.size() == 1,
                              "binding {} is a storage texture and takes exactly one image",
                              entry.binding);
                auto* vt = static_cast<VulkanTexture*>(entry.textures.front().get());
                HEARTH_ASSERT(vt->Desc().usage == TextureUsage::Storage,
                              "binding {} needs a texture created with TextureUsage::Storage",
                              entry.binding);
                auto& infos = imageInfos.emplace_back();
                // A storage image is accessed in GENERAL, and hearth keeps it there for its
                // whole life rather than transitioning per use -- one that is both written by
                // compute and sampled cannot be in two layouts at once.
                infos.push_back({ VK_NULL_HANDLE, vt->View(), VK_IMAGE_LAYOUT_GENERAL });
                write.descriptorCount = 1;
                write.pImageInfo      = infos.data();
            } else if (entry.type == BindingType::SampledTexture) {
                HEARTH_ASSERT(!entry.textures.empty(),
                              "binding {} is a sampled texture with nothing bound to it",
                              entry.binding);

                auto& infos = imageInfos.emplace_back();

                u32 declared = 1;
                for (const auto& slot : slots)
                    if (slot.binding == entry.binding) { declared = slot.count; break; }
                HEARTH_ASSERT(entry.textures.size() <= declared,
                              "binding {} was given {} textures but the pipeline declares room "
                              "for {}", entry.binding, entry.textures.size(), declared);

                infos.reserve(declared);
                for (const auto& texture : entry.textures) {
                    auto* vt = static_cast<VulkanTexture*>(texture.get());
                    // A storage image stays in GENERAL for its whole life, so sampling one
                    // has to advertise that layout rather than the usual read-only optimal.
                    infos.push_back({ vt->Sampler(), vt->View(),
                                      vt->Desc().usage == TextureUsage::Storage
                                          ? VK_IMAGE_LAYOUT_GENERAL
                                          : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
                }
                // Pad the rest with the first entry. Sampling a descriptor that was never written
                // is undefined behaviour even in a branch the shader does not take, and a batcher
                // that has registered six of its thirty-two slots hits exactly that -- as a
                // device loss on one vendor and a black quad on another.
                while (infos.size() < declared) infos.push_back(infos.front());

                write.descriptorCount = static_cast<u32>(infos.size());
                write.pImageInfo      = infos.data();
            } else {
                HEARTH_ASSERT(entry.buffer, "binding {} is a buffer binding with no buffer",
                              entry.binding);
                auto* vb = static_cast<VulkanBuffer*>(entry.buffer.get());
                bufferInfos.push_back({ vb->Raw(), entry.bufferOffset,
                                        entry.bufferRange ? entry.bufferRange : VK_WHOLE_SIZE });
                write.descriptorCount = 1;
                write.pBufferInfo     = &bufferInfos.back();
            }
            writes.push_back(write);
        }

        vkUpdateDescriptorSets(m_Device.Raw(), static_cast<u32>(writes.size()),
                               writes.data(), 0, nullptr);
    }

    // ---------------------------------------------------------------------------- RenderTarget

    VulkanRenderTarget::VulkanRenderTarget(VulkanDevice& device, const RenderTargetDesc& desc)
        : m_Device(device), m_Desc(desc) {
        if (m_Desc.colorFormats.empty()) m_Desc.colorFormats = { Format::RGBA8_UNORM };

        HEARTH_ASSERT(m_Desc.colorFormats.size() <= device.Caps().maxColorAttachments,
                      "render target '{}' asks for {} colour attachments; this device allows {}",
                      m_Desc.debugName, m_Desc.colorFormats.size(),
                      device.Caps().maxColorAttachments);

        // Clamped rather than refused: a target asking for 8x on hardware that does 4x should
        // render at 4x, not fail to exist. Rounded down through the device's own mask, not to
        // a power of two -- the supported counts are not contiguous (lavapipe offers 1, 4 and
        // 8 and no 2), so the nearest power of two can be one the device rejects outright.
        const u32 requested = m_Desc.samples ? m_Desc.samples : 1;
        m_Desc.samples = device.Caps().SupportedSamples(requested);
        if (m_Desc.samples != requested)
            HEARTH_WARN("render target '{}' asked for {}x MSAA; using {}x",
                        m_Desc.debugName, requested, m_Desc.samples);
        m_Samples = static_cast<VkSampleCountFlagBits>(m_Desc.samples);

        Build();
    }

    VulkanRenderTarget::~VulkanRenderTarget() { Destroy(); }

    void VulkanRenderTarget::Build() {
        m_Color.resize(m_Desc.colorFormats.size());

        for (size_t i = 0; i < m_Color.size(); ++i) {
            Attachment& attachment = m_Color[i];

            TextureDesc color{};
            color.width     = m_Desc.width;
            color.height    = m_Desc.height;
            color.format    = m_Desc.colorFormats[i];
            color.usage     = TextureUsage::RenderTarget;
            color.debugName = m_Desc.debugName + "[" + std::to_string(i) + "]";
            // On a resize the texture object survives and only its image is replaced.
            if (attachment.resolve) attachment.resolve->Rebuild(m_Desc.width, m_Desc.height);
            else                    attachment.resolve = CreateRef<VulkanTexture>(m_Device, color);

            if (m_Samples == VK_SAMPLE_COUNT_1_BIT) continue;

            // The multisampled image is never sampled and never read back -- it exists only
            // to be resolved into the one above. Not TRANSIENT: a pass with LoadOp::Load picks
            // up the samples the previous pass stored.
            VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
            info.imageType   = VK_IMAGE_TYPE_2D;
            info.format      = ToVk(m_Desc.colorFormats[i]);
            info.extent      = { m_Desc.width, m_Desc.height, 1 };
            info.mipLevels   = 1;
            info.arrayLayers = 1;
            info.samples     = m_Samples;
            info.tiling      = VK_IMAGE_TILING_OPTIMAL;
            info.usage       = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

            VmaAllocationCreateInfo alloc{};
            alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            HEARTH_VK_CHECK(vmaCreateImage(m_Device.Allocator(), &info, &alloc,
                                           &attachment.msaaImage, &attachment.msaaAllocation,
                                           nullptr));

            VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            view.image    = attachment.msaaImage;
            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view.format   = info.format;
            view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            HEARTH_VK_CHECK(vkCreateImageView(m_Device.Raw(), &view, nullptr,
                                              &attachment.msaaView));
            SetObjectName(m_Device.Raw(), attachment.msaaImage, color.debugName + ".msaa");
        }

        if (m_Desc.depthFormat == Format::Undefined) return;

        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.imageType   = VK_IMAGE_TYPE_2D;
        info.format      = ToVk(m_Desc.depthFormat);
        info.extent      = { m_Desc.width, m_Desc.height, 1 };
        info.mipLevels   = 1;
        info.arrayLayers = 1;
        info.samples     = m_Samples;      // depth must match the colour sample count
        info.tiling      = VK_IMAGE_TILING_OPTIMAL;
        info.usage       = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;

        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        HEARTH_VK_CHECK(vmaCreateImage(m_Device.Allocator(), &info, &alloc,
                                       &m_DepthImage, &m_DepthAllocation, nullptr));

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image    = m_DepthImage;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format   = info.format;
        view.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        HEARTH_VK_CHECK(vkCreateImageView(m_Device.Raw(), &view, nullptr, &m_DepthView));
    }

    // Everything but the sampleable colour textures, which Resize keeps and Build rebuilds.
    void VulkanRenderTarget::DestroyImages() {
        if (m_Framebuffer) vkDestroyFramebuffer(m_Device.Raw(), m_Framebuffer, nullptr);
        m_Framebuffer = VK_NULL_HANDLE;
        for (Attachment& attachment : m_Color) {
            if (attachment.msaaView)
                vkDestroyImageView(m_Device.Raw(), attachment.msaaView, nullptr);
            if (attachment.msaaImage)
                vmaDestroyImage(m_Device.Allocator(), attachment.msaaImage,
                                attachment.msaaAllocation);
            attachment.msaaView = VK_NULL_HANDLE;
            attachment.msaaImage = VK_NULL_HANDLE;
            attachment.msaaAllocation = nullptr;
            attachment.msaaWritten = false;
        }

        if (m_DepthView)  vkDestroyImageView(m_Device.Raw(), m_DepthView, nullptr);
        if (m_DepthImage) vmaDestroyImage(m_Device.Allocator(), m_DepthImage, m_DepthAllocation);
        m_DepthView  = VK_NULL_HANDLE;
        m_DepthImage = VK_NULL_HANDLE;
    }

    void VulkanRenderTarget::Destroy() {
        DestroyImages();
        m_Color.clear();
    }

    void VulkanRenderTarget::Resize(u32 width, u32 height) {
        if (width == m_Desc.width && height == m_Desc.height) return;
        if (width == 0 || height == 0) return;
        m_Device.WaitIdle();
        DestroyImages();
        m_Desc.width  = width;
        m_Desc.height = height;
        Build();
    }

    Ref<Texture> VulkanRenderTarget::ColorTexture(u32 index) const {
        HEARTH_ASSERT(index < m_Color.size(), "attachment {} of '{}', which has {}", index,
                      m_Desc.debugName, m_Color.size());
        return m_Color[index].resolve;
    }

    VkFramebuffer VulkanRenderTarget::Framebuffer() {
        if (m_Framebuffer) return m_Framebuffer;
        std::vector<VkFormat> formats;
        for (Format f : m_Desc.colorFormats) formats.push_back(ToVk(f));
        std::vector<VkImageView> views;
        for (u32 i = 0; i < m_Color.size(); ++i) views.push_back(ColorView(i));
        if (m_Samples != VK_SAMPLE_COUNT_1_BIT)
            for (u32 i = 0; i < m_Color.size(); ++i) views.push_back(ResolveView(i));
        if (m_DepthView) views.push_back(m_DepthView);

        VkFramebufferCreateInfo info{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        info.renderPass = m_Device.RenderPassFor(formats, ToVk(m_Desc.depthFormat),
                                                 m_Desc.samples, LoadOp::Clear);
        info.attachmentCount = static_cast<u32>(views.size());
        info.pAttachments = views.data();
        info.width = m_Desc.width;
        info.height = m_Desc.height;
        info.layers = 1;
        HEARTH_VK_CHECK(vkCreateFramebuffer(m_Device.Raw(), &info, nullptr, &m_Framebuffer));
        return m_Framebuffer;
    }

    VkImageView VulkanRenderTarget::ColorView(u32 index) const {
        const Attachment& attachment = m_Color[index];
        return attachment.msaaView ? attachment.msaaView : attachment.resolve->View();
    }

    VkImageView VulkanRenderTarget::ResolveView(u32 index) const {
        const Attachment& attachment = m_Color[index];
        return attachment.msaaView ? attachment.resolve->View() : VK_NULL_HANDLE;
    }

    VkImage VulkanRenderTarget::ColorImage(u32 index) const {
        const Attachment& attachment = m_Color[index];
        return attachment.msaaImage ? attachment.msaaImage : attachment.resolve->Image();
    }

    void VulkanRenderTarget::ReadPixels(void* outPixels, u64 size, u32 index) {
        HEARTH_ASSERT(index < m_Color.size(), "attachment {} of '{}', which has {}", index,
                      m_Desc.debugName, m_Color.size());
        // Always the resolve image: the multisampled one cannot be copied from, and its
        // per-sample contents are not what a caller asking for pixels means.
        VulkanTexture* colour = m_Color[index].resolve.get();

        const Format format = m_Desc.colorFormats[index];
        const u64 expected = u64(m_Desc.width) * m_Desc.height * FormatSize(format);
        HEARTH_ASSERT(size >= expected,
                      "readback buffer of {} bytes is short of the {} bytes {}x{} {} needs",
                      size, expected, m_Desc.width, m_Desc.height, FormatName(format));

        VulkanBuffer readback(m_Device, BufferDesc{ expected, BufferUsage::Staging,
                                                    MemoryKind::HostVisible, "readback" });

        const VkImageLayout from = colour->Layout();
        m_Device.ImmediateSubmitRaw([&](VkCommandBuffer cmd) {
            TransitionImageRaw(cmd, colour->Image(), from,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

            VkBufferImageCopy copy{};
            copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.imageExtent = { m_Desc.width, m_Desc.height, 1 };
            vkCmdCopyImageToBuffer(cmd, colour->Image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   readback.Raw(), 1, &copy);

            TransitionImageRaw(cmd, colour->Image(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_IMAGE_ASPECT_COLOR_BIT);
        });
        colour->SetLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        std::memcpy(outPixels, readback.Map(), expected);
    }

}
