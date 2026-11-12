// Importing Android hardware buffers as sampled textures (Device::ImportHardwareBuffer).
//
// The image is bound to the buffer's own memory (VK_ANDROID_external_memory_android_hardware_buffer,
// a dedicated allocation). A buffer in a format Vulkan names samples like any RGBA texture; one in
// an implementation-defined ("external") format -- a video decoder's or camera's YUV -- samples
// through a VkSamplerYcbcrConversion built from what the driver suggests for it, with a sampler
// that must be immutable in the descriptor set layout (BindingSlot::immutableSampler). Ownership
// moves from the producer (the foreign queue family) to the graphics queue as the image is
// imported, as Skia and ANGLE do.

#include "platform/vulkan/VulkanDevice.h"
#include "platform/vulkan/VulkanResources.h"

#include <VkBootstrap.h>

#if defined(__ANDROID__)
#include <android/hardware_buffer.h>
#include <vulkan/vulkan_android.h>
#endif

#include <bit>

namespace hearth {

#if defined(__ANDROID__)

    void VulkanDevice::EnableHardwareBufferImport(void* chosenPtr) {
        auto& chosen = *static_cast<vkb::PhysicalDevice*>(chosenPtr);
        // Sampler Y'CbCr conversion and external memory are core from 1.1, hearth's floor; the
        // conversion is an optional feature of it.
        VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcr{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES };
        ycbcr.samplerYcbcrConversion = VK_TRUE;
        if (!chosen.enable_extension_if_present(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME)) return;
        if (!chosen.enable_extension_features_if_present(ycbcr)) return;
        // Ownership from the producer: the foreign queue family where the extension is there,
        // else the external one (what 1.1 offers).
        m_QueueFamilyForeign = chosen.enable_extension_if_present(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
        m_Caps.hardwareBufferImport = true;
    }

    void VulkanDevice::DestroyConversions() {
        for (auto& [key, c] : m_Conversions) {
            if (c.sampler) vkDestroySampler(m_Device, c.sampler, nullptr);
            if (c.conversion) vkDestroySamplerYcbcrConversion(m_Device, reinterpret_cast<VkSamplerYcbcrConversion>(c.conversion), nullptr);
        }
        m_Conversions.clear();
    }

    void VulkanDevice::ReleaseHardwareBuffer(void* hardwareBuffer) {
        if (hardwareBuffer) AHardwareBuffer_release(static_cast<AHardwareBuffer*>(hardwareBuffer));
    }

    Ref<Texture> VulkanDevice::ImportHardwareBuffer(void* hardwareBuffer) {
        if (!m_Caps.hardwareBufferImport || !hardwareBuffer) return nullptr;
        auto* buffer = static_cast<AHardwareBuffer*>(hardwareBuffer);
        if (!m_GetHardwareBufferProperties)
            m_GetHardwareBufferProperties = reinterpret_cast<void*>(vkGetDeviceProcAddr(m_Device, "vkGetAndroidHardwareBufferPropertiesANDROID"));
        const auto getProperties = reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(m_GetHardwareBufferProperties);
        if (!getProperties) return nullptr;

        VkAndroidHardwareBufferFormatPropertiesANDROID format{ VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID };
        VkAndroidHardwareBufferPropertiesANDROID props{ VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID };
        props.pNext = &format;
        if (getProperties(m_Device, buffer, &props) != VK_SUCCESS || props.memoryTypeBits == 0) {
            HEARTH_WARN("hardware buffer: the driver reports no properties for it");
            return nullptr;
        }
        AHardwareBuffer_Desc desc{};
        AHardwareBuffer_describe(buffer, &desc);

        const bool external = format.format == VK_FORMAT_UNDEFINED;
        VkExternalFormatANDROID externalFormat{ VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID };
        externalFormat.externalFormat = external ? format.externalFormat : 0;
        VkExternalMemoryImageCreateInfo externalMemory{ VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO };
        externalMemory.pNext = &externalFormat;
        externalMemory.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;

        VkImageCreateInfo info{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        info.pNext = &externalMemory;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format.format;
        info.extent = { desc.width, desc.height, 1 };
        info.mipLevels = 1;
        info.arrayLayers = 1;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(m_Device, &info, nullptr, &image) != VK_SUCCESS) {
            HEARTH_WARN("hardware buffer: image creation failed");
            return nullptr;
        }

        VkImportAndroidHardwareBufferInfoANDROID import{ VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID };
        import.buffer = buffer;
        VkMemoryDedicatedAllocateInfo dedicated{ VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
        dedicated.pNext = &import;
        dedicated.image = image;
        VkMemoryAllocateInfo alloc{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        alloc.pNext = &dedicated;
        alloc.allocationSize = props.allocationSize;
        alloc.memoryTypeIndex = u32(std::countr_zero(props.memoryTypeBits));
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (vkAllocateMemory(m_Device, &alloc, nullptr, &memory) != VK_SUCCESS || vkBindImageMemory(m_Device, image, memory, 0) != VK_SUCCESS) {
            HEARTH_WARN("hardware buffer: importing its memory failed");
            if (memory) vkFreeMemory(m_Device, memory, nullptr);
            vkDestroyImage(m_Device, image, nullptr);
            return nullptr;
        }

        // External formats (and Y'CbCr ones Vulkan names) sample through a conversion; the
        // driver's suggestions describe the buffer's colour model and siting.
        const bool ycbcr = external || (format.format >= VK_FORMAT_G8B8G8R8_422_UNORM && format.format <= VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM);
        VkSampler sampler = VK_NULL_HANDLE;
        VkSamplerYcbcrConversion conversion = VK_NULL_HANDLE;
        u64 conversionKey = 0;
        if (ycbcr) {
            const bool linear = (format.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT) != 0;
            // One conversion per distinct description (the key hashes all of it, and is never 0).
            u64 key = 1469598103934665603ull;
            auto mix = [&key](u64 v) { key = (key ^ v) * 1099511628211ull; };
            mix(external ? format.externalFormat : u64(format.format));
            mix(external);
            mix(format.suggestedYcbcrModel);
            mix(format.suggestedYcbcrRange);
            mix(format.samplerYcbcrConversionComponents.r | (format.samplerYcbcrConversionComponents.g << 8) |
                (format.samplerYcbcrConversionComponents.b << 16) | (u64(format.samplerYcbcrConversionComponents.a) << 24));
            mix(format.suggestedXChromaOffset | (format.suggestedYChromaOffset << 8));
            mix(linear);
            if (key == 0) key = 1;
            auto it = m_Conversions.find(key);
            if (it == m_Conversions.end()) {
                VkSamplerYcbcrConversionCreateInfo c{ VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO };
                c.pNext = external ? &externalFormat : nullptr;
                c.format = format.format;
                c.ycbcrModel = format.suggestedYcbcrModel;
                c.ycbcrRange = format.suggestedYcbcrRange;
                c.components = format.samplerYcbcrConversionComponents;
                c.xChromaOffset = format.suggestedXChromaOffset;
                c.yChromaOffset = format.suggestedYChromaOffset;
                c.chromaFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                c.forceExplicitReconstruction = VK_FALSE;
                Conversion entry;
                VkSamplerYcbcrConversion made = VK_NULL_HANDLE;
                if (vkCreateSamplerYcbcrConversion(m_Device, &c, nullptr, &made) != VK_SUCCESS) {
                    HEARTH_WARN("hardware buffer: no Y'CbCr conversion for its format");
                    vkFreeMemory(m_Device, memory, nullptr);
                    vkDestroyImage(m_Device, image, nullptr);
                    return nullptr;
                }
                entry.conversion = reinterpret_cast<u64>(made);
                VkSamplerYcbcrConversionInfo convInfo{ VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO };
                convInfo.conversion = made;
                // Min and mag filters follow the chroma filter (no separate reconstruction).
                VkSamplerCreateInfo s{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
                s.pNext = &convInfo;
                s.magFilter = s.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                s.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                s.addressModeU = s.addressModeV = s.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                s.maxLod = 0;
                vkCreateSampler(m_Device, &s, nullptr, &entry.sampler);
                it = m_Conversions.emplace(key, entry).first;
                HEARTH_INFO("hardware buffer: Y'CbCr conversion for {} format {:#x} (model {}, range {}, chroma filter {})",
                            external ? "external" : "Vulkan", external ? format.externalFormat : u64(format.format), int(format.suggestedYcbcrModel),
                            int(format.suggestedYcbcrRange), linear ? "linear" : "nearest");
            }
            conversion = reinterpret_cast<VkSamplerYcbcrConversion>(it->second.conversion);
            sampler = it->second.sampler;
            conversionKey = key;
        } else {
            sampler = SamplerFor(Filter::Linear, Filter::Linear, AddressMode::ClampToEdge, 1, 1.0f);
        }

        VkSamplerYcbcrConversionInfo viewConversion{ VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO };
        viewConversion.conversion = conversion;
        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.pNext = conversion ? &viewConversion : nullptr;
        view.image = image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format.format;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView imageView = VK_NULL_HANDLE;
        if (vkCreateImageView(m_Device, &view, nullptr, &imageView) != VK_SUCCESS) {
            HEARTH_WARN("hardware buffer: view creation failed");
            vkFreeMemory(m_Device, memory, nullptr);
            vkDestroyImage(m_Device, image, nullptr);
            return nullptr;
        }

        // Acquire from the producer, ready to sample. The content is kept: a queue family
        // ownership acquire from the foreign or external family preserves it.
        ImmediateSubmitRaw([&](VkCommandBuffer cmd) {
            VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            b.srcQueueFamilyIndex = m_QueueFamilyForeign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
            b.dstQueueFamilyIndex = m_GraphicsFamily;
            b.image = image;
            b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        });

        AHardwareBuffer_acquire(buffer);
        TextureDesc td;
        td.width = desc.width;
        td.height = desc.height;
        td.format = Format::RGBA8_UNORM;   // nominal: what it samples as
        td.debugName = "hardware buffer";
        return CreateRef<VulkanTexture>(*this, td, image, memory, imageView, sampler, conversionKey, buffer);
    }

#else

    void VulkanDevice::EnableHardwareBufferImport(void*) {}
    void VulkanDevice::DestroyConversions() {}
    void VulkanDevice::ReleaseHardwareBuffer(void*) {}
    Ref<Texture> VulkanDevice::ImportHardwareBuffer(void*) { return nullptr; }

#endif

}
