#include "platform/vulkan/VulkanCommandList.h"

#include "platform/vulkan/VulkanDevice.h"
#include "platform/vulkan/VulkanResources.h"
#include "platform/vulkan/VulkanSwapchain.h"

#include <vector>

namespace hearth {

    void VulkanCommandList::Begin(VkCommandBuffer cmd, u32 swapchainImageIndex, bool offscreenOnly) {
        m_Cmd = cmd;
        m_ImageIndex = swapchainImageIndex;
        m_BoundPipeline = nullptr;
        m_CurrentTarget = nullptr;
        m_InPass = false;
        m_TouchedSwapchain = false;
        m_OffscreenOnly = offscreenOnly;
    }

    void VulkanCommandList::End() {
        HEARTH_ASSERT(!m_InPass, "the command list ended with a render pass still open");
        m_Cmd = VK_NULL_HANDLE;
    }

    void VulkanCommandList::Barrier(VkImage image, VkImageLayout from, VkImageLayout to,
                                    VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                    VkPipelineStageFlags dstStage, VkAccessFlags dstAccess,
                                    VkImageAspectFlags aspect) {
        ImageBarrier(m_Cmd, image, from, to, srcStage, srcAccess, dstStage, dstAccess,
                     VkImageSubresourceRange{ aspect, 0, 1, 0, 1 });
    }

    void VulkanCommandList::BeginRenderPass(const RenderPassDesc& desc) {
        HEARTH_ASSERT(!m_InPass, "BeginRenderPass while a pass is already open");
        HEARTH_ASSERT(!(m_OffscreenOnly && !desc.target),
                      "a render pass recorded through SubmitImmediate must name a target: there "
                      "is no acquired swapchain image outside the frame loop");
        m_InPass = true;
        m_CurrentTarget = static_cast<VulkanRenderTarget*>(desc.target);
        // The swapchain a target-less pass draws into: the main one, or an extra window's.
        if (desc.present) {
            auto* extra = static_cast<VulkanDevice::ExtraSurface*>(desc.present);
            HEARTH_ASSERT(extra->acquired, "a render pass into an extra window that has no image this frame (check Ready())");
            m_PassSwapchain = extra->chain.get();
            m_PassImage = extra->imageIndex;
            m_PassTouched = &extra->touched;
        } else {
            m_PassSwapchain = m_Device.SwapchainImpl();
            m_PassImage = m_ImageIndex;
            m_PassTouched = &m_TouchedSwapchain;
        }

        std::vector<VkRenderingAttachmentInfo> colorAttachments;
        VkImageView depthView = VK_NULL_HANDLE;
        u32 width = 0, height = 0;

        const VkClearColorValue clear{ { desc.clearColor.r, desc.clearColor.g,
                                         desc.clearColor.b, desc.clearColor.a } };
        const VkAttachmentLoadOp loadOp =
            desc.loadOp == LoadOp::Clear ? VK_ATTACHMENT_LOAD_OP_CLEAR
          : desc.loadOp == LoadOp::Load  ? VK_ATTACHMENT_LOAD_OP_LOAD
                                         : VK_ATTACHMENT_LOAD_OP_DONT_CARE;

        if (m_CurrentTarget) {
            const u32 count = m_CurrentTarget->ColorAttachmentCount();
            colorAttachments.reserve(count);

            for (u32 i = 0; i < count; ++i) {
                auto* color = static_cast<VulkanTexture*>(
                    m_CurrentTarget->ColorTexture(i).get());
                Barrier(color->Image(), color->Layout(),
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                color->SetLayout(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

                // The multisampled image needs the same transition, and it is a separate
                // image from the one above. From UNDEFINED every pass on purpose: nothing
                // ever reads it back, so there are no contents worth preserving and
                // discarding them is what lets a tiler keep it on-chip.
                // A pass that loads keeps the samples the last pass stored; any other pass
                // starts from UNDEFINED, which lets a tiler skip reading them in.
                if (VkImage msaa = m_CurrentTarget->ColorImage(i); msaa != color->Image()) {
                    const bool keep = desc.loadOp == LoadOp::Load && m_CurrentTarget->MsaaWritten(i);
                    Barrier(msaa, keep ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                       : VK_IMAGE_LAYOUT_UNDEFINED,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                                | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                    m_CurrentTarget->SetMsaaWritten(i);
                }

                VkRenderingAttachmentInfo attachment{
                    VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
                attachment.imageView   = m_CurrentTarget->ColorView(i);
                attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                attachment.loadOp      = loadOp;
                attachment.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;
                attachment.clearValue.color = clear;

                // Multisampled: the pass writes the multisampled image and the hardware
                // resolves into the sampleable one as the pass ends, so nothing downstream
                // has to know this target was multisampled at all.
                if (VkImageView resolve = m_CurrentTarget->ResolveView(i)) {
                    attachment.resolveMode        = VK_RESOLVE_MODE_AVERAGE_BIT;
                    attachment.resolveImageView   = resolve;
                    attachment.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                }
                colorAttachments.push_back(attachment);
            }

            depthView = m_CurrentTarget->DepthView();
            // Depth is cleared by every pass, so its old contents never matter: from UNDEFINED,
            // waiting on the previous pass's depth writes.
            if (depthView) {
                Barrier(m_CurrentTarget->DepthImage(), VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                            | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                            | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_IMAGE_ASPECT_DEPTH_BIT);
            }
            width     = m_CurrentTarget->Width();
            height    = m_CurrentTarget->Height();
        } else {
            auto* swapchain = m_PassSwapchain;
            HEARTH_ASSERT(swapchain && swapchain->Valid(),
                          "no swapchain to render into: this device was created headless, so "
                          "every render pass must name a target");

            // The first pass of a frame takes the images from UNDEFINED; later passes in the
            // same frame keep what the earlier ones stored, the multisampled image included.
            const bool first = !*m_PassTouched;
            Barrier(swapchain->Image(m_PassImage),
                    first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    first ? 0 : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            if (VkImage msaa = swapchain->MsaaImage()) {
                Barrier(msaa,
                        first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                        first ? 0 : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            }
            *m_PassTouched = true;

            VkRenderingAttachmentInfo attachment{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
            attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.loadOp      = loadOp;
            attachment.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.clearValue.color = clear;
            if (swapchain->MsaaView()) {
                attachment.imageView          = swapchain->MsaaView();
                attachment.resolveMode        = VK_RESOLVE_MODE_AVERAGE_BIT;
                attachment.resolveImageView   = swapchain->View(m_PassImage);
                attachment.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            } else {
                attachment.imageView = swapchain->View(m_PassImage);
            }
            colorAttachments.push_back(attachment);

            depthView = swapchain->DepthView();
            if (depthView) {
                Barrier(swapchain->DepthImage(), VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT
                            | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                            | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        VK_IMAGE_ASPECT_DEPTH_BIT);
            }

            width  = swapchain->Width();
            height = swapchain->Height();
        }

        VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        depth.imageView   = depthView;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.loadOp      = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp     = VK_ATTACHMENT_STORE_OP_STORE;
        depth.clearValue.depthStencil = { desc.clearDepth, 0 };

        if (m_Device.Caps().dynamicRendering) {
            VkRenderingInfo info{ VK_STRUCTURE_TYPE_RENDERING_INFO };
            info.renderArea = { {0, 0}, { width, height } };
            info.layerCount = 1;
            info.colorAttachmentCount = static_cast<u32>(colorAttachments.size());
            info.pColorAttachments = colorAttachments.data();
            info.pDepthAttachment = depthView ? &depth : nullptr;
            m_Device.Rendering().begin(m_Cmd, &info);
        } else {
            // The same attachments as a classic render pass: colours, their resolve targets
            // when multisampled, then depth -- the order RenderPassFor lays them out in.
            std::vector<VkFormat> formats;
            VkFormat depthFormat = VK_FORMAT_UNDEFINED;
            u32 samples = 1;
            VkFramebuffer framebuffer = VK_NULL_HANDLE;
            if (m_CurrentTarget) {
                for (Format f : m_CurrentTarget->Desc().colorFormats) formats.push_back(ToVk(f));
                depthFormat = ToVk(m_CurrentTarget->Desc().depthFormat);
                samples = m_CurrentTarget->Desc().samples;
                framebuffer = m_CurrentTarget->Framebuffer();
            } else {
                auto* swapchain = m_PassSwapchain;
                formats = { swapchain->VkColorFormat() };
                depthFormat = ToVk(swapchain->DepthFormat());
                samples = swapchain->Samples();
                framebuffer = swapchain->Framebuffer(m_PassImage);
            }

            std::vector<VkClearValue> clears(formats.size() * (samples > 1 ? 2 : 1)
                                             + (depthFormat != VK_FORMAT_UNDEFINED ? 1 : 0));
            for (size_t i = 0; i < formats.size(); ++i) clears[i].color = clear;
            if (depthFormat != VK_FORMAT_UNDEFINED)
                clears.back().depthStencil = { desc.clearDepth, 0 };

            VkRenderPassBeginInfo info{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
            info.renderPass = m_Device.RenderPassFor(formats, depthFormat, samples, desc.loadOp);
            info.framebuffer = framebuffer;
            info.renderArea = { {0, 0}, { width, height } };
            info.clearValueCount = static_cast<u32>(clears.size());
            info.pClearValues = clears.data();
            vkCmdBeginRenderPass(m_Cmd, &info, VK_SUBPASS_CONTENTS_INLINE);
        }

        // NOT a negative-height viewport. Vulkan's clip space already has +y pointing down; the
        // y-flip that ports of OpenGL renderers carry would invert everything drawn here. A
        // renderer that wants y-up bakes it into its projection matrix, where it is visible.
        VkViewport vp{ 0.0f, 0.0f, static_cast<f32>(width), static_cast<f32>(height), 0.0f, 1.0f };
        vkCmdSetViewport(m_Cmd, 0, 1, &vp);
        VkRect2D scissor{ {0, 0}, { width, height } };
        vkCmdSetScissor(m_Cmd, 0, 1, &scissor);
    }

    void VulkanCommandList::EndRenderPass() {
        HEARTH_ASSERT(m_InPass, "EndRenderPass without an open pass");
        if (m_Device.Caps().dynamicRendering) m_Device.Rendering().end(m_Cmd);
        else                                   vkCmdEndRenderPass(m_Cmd);
        m_InPass = false;

        if (m_CurrentTarget) {
            // Leave every attachment sampleable: the next thing that touches one is almost
            // always a shader reading it back, or a readback copy.
            for (u32 i = 0; i < m_CurrentTarget->ColorAttachmentCount(); ++i) {
                auto* color = static_cast<VulkanTexture*>(
                    m_CurrentTarget->ColorTexture(i).get());
                Barrier(color->Image(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
                color->SetLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
        m_CurrentTarget = nullptr;
        m_BoundPipeline = nullptr;
    }

    void VulkanCommandList::BindPipeline(const Ref<Pipeline>& pipeline) {
        HEARTH_ASSERT(pipeline, "BindPipeline with a null pipeline");
        m_BoundPipeline = static_cast<VulkanPipeline*>(pipeline.get());
        HEARTH_ASSERT(!(m_BoundPipeline->IsCompute() && m_InPass),
                      "compute pipeline '{}' bound inside a render pass",
                      m_BoundPipeline->DebugName());
        vkCmdBindPipeline(m_Cmd, m_BoundPipeline->BindPoint(), m_BoundPipeline->Raw());
    }

    void VulkanCommandList::BindBindGroup(const Ref<BindGroup>& group) {
        HEARTH_ASSERT(group, "BindBindGroup with a null group");
        HEARTH_ASSERT(m_BoundPipeline, "BindBindGroup before a pipeline is bound: the bind "
                                       "point comes from the pipeline");
        auto* g = static_cast<VulkanBindGroup*>(group.get());
        g->Refresh();
        VkDescriptorSet set = g->Raw();
        vkCmdBindDescriptorSets(m_Cmd, m_BoundPipeline->BindPoint(), g->Layout(),
                                0, 1, &set, 0, nullptr);
    }

    void VulkanCommandList::BindVertexBuffer(u32 slot, const Ref<Buffer>& buffer, u64 offset) {
        HEARTH_ASSERT(buffer, "BindVertexBuffer with a null buffer");
        VkBuffer raw = static_cast<VulkanBuffer*>(buffer.get())->Raw();
        vkCmdBindVertexBuffers(m_Cmd, slot, 1, &raw, &offset);
    }

    void VulkanCommandList::BindIndexBuffer(const Ref<Buffer>& buffer, IndexType type, u64 offset) {
        HEARTH_ASSERT(buffer, "BindIndexBuffer with a null buffer");
        vkCmdBindIndexBuffer(m_Cmd, static_cast<VulkanBuffer*>(buffer.get())->Raw(),
                             offset, ToVk(type));
    }

    void VulkanCommandList::SetViewport(const Viewport& vp) {
        VkViewport v{ vp.x, vp.y, vp.width, vp.height, vp.minDepth, vp.maxDepth };
        vkCmdSetViewport(m_Cmd, 0, 1, &v);
    }

    void VulkanCommandList::SetScissor(const ScissorRect& rect) {
        VkRect2D r{ { rect.x, rect.y }, { rect.width, rect.height } };
        vkCmdSetScissor(m_Cmd, 0, 1, &r);
    }

    void VulkanCommandList::SetPushConstants(const void* data, u32 size) {
        HEARTH_ASSERT(m_BoundPipeline, "push constants before a pipeline is bound");
        HEARTH_ASSERT(size <= m_BoundPipeline->PushConstantSize(),
                      "{} bytes of push constants into pipeline '{}', which reserved {}",
                      size, m_BoundPipeline->DebugName(),
                      m_BoundPipeline->PushConstantSize());
        vkCmdPushConstants(m_Cmd, m_BoundPipeline->Layout(),
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
                               | VK_SHADER_STAGE_COMPUTE_BIT,
                           0, size, data);
    }

    void VulkanCommandList::Draw(u32 vertexCount, u32 instanceCount,
                                 u32 firstVertex, u32 firstInstance) {
        HEARTH_ASSERT(m_BoundPipeline, "Draw before a pipeline is bound");
        vkCmdDraw(m_Cmd, vertexCount, instanceCount, firstVertex, firstInstance);
    }

    void VulkanCommandList::DrawIndexed(u32 indexCount, u32 instanceCount, u32 firstIndex,
                                        i32 vertexOffset, u32 firstInstance) {
        HEARTH_ASSERT(m_BoundPipeline, "DrawIndexed before a pipeline is bound");
        vkCmdDrawIndexed(m_Cmd, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
    }

    void VulkanCommandList::Dispatch(u32 groupsX, u32 groupsY, u32 groupsZ) {
        HEARTH_ASSERT(m_BoundPipeline, "Dispatch before a pipeline is bound");
        HEARTH_ASSERT(m_BoundPipeline->IsCompute(),
                      "Dispatch with the graphics pipeline '{}' bound",
                      m_BoundPipeline->DebugName());
        HEARTH_ASSERT(!m_InPass, "Dispatch inside a render pass");
        HEARTH_ASSERT(groupsX > 0 && groupsY > 0 && groupsZ > 0,
                      "Dispatch({}, {}, {}) does nothing -- a zero group count is almost "
                      "always a division that rounded down", groupsX, groupsY, groupsZ);
        vkCmdDispatch(m_Cmd, groupsX, groupsY, groupsZ);
    }

    // ALL_COMMANDS both sides, every access bit. A caller reaching for this is pairing a
    // compute dispatch with the draw that reads its output, and the cost of one over-wide
    // barrier is a pipeline bubble -- the cost of a too-narrow one is a result that is right
    // on the machine it was written on. hearth/vulkan/Native.h is there for anyone who has
    // measured this and wants the precise masks.
    void VulkanCommandList::FullBarrier() {
        VkMemoryBarrier barrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(m_Cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr,
                             0, nullptr);
    }

}
