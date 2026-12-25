#include "Harness.h"

#include <algorithm>

namespace hearth::tests {

void RunDeviceTests() {
    Section("device");

    Device& gpu = Gpu();
    const DeviceCaps& caps = gpu.Caps();

    CHECK(!caps.deviceName.empty());

    // hearth's floor. A device below it should never have been selected.
    CHECK_MSG(caps.AtLeast(1, 1), "negotiated {}.{}, below hearth's 1.1 floor",
              VK_API_VERSION_MAJOR(caps.apiVersion), VK_API_VERSION_MINOR(caps.apiVersion));

    // AtLeast must be monotonic, and must not claim a version above the one negotiated.
    CHECK(caps.AtLeast(1, 0));
    CHECK(caps.AtLeast(1, 1));
    CHECK(!caps.updateAfterBind || caps.descriptorIndexing);
    if (!caps.AtLeast(1, 4)) CHECK(!caps.hostImageCopy && !caps.pushDescriptor);

    // Descriptor-array sizing comes from the device, so a renderer asking for
    // maxTexturesPerBindGroup slots must actually get a pipeline.
    CHECK(caps.maxTexturesPerBindGroup > 0);
    CHECK(caps.maxTextureSize >= 4096);
    CHECK(caps.framesInFlight >= 1);

    // Headless means no swapchain, and SwapchainFormat has to say so rather than hand back
    // a format nothing can render into.
    CHECK(gpu.GetSwapchain() == nullptr);
    CHECK(gpu.SwapchainFormat() == Format::Undefined);
    {
        // Made ahead of its window: pipelines are built for the format it was told to expect.
        DeviceDesc early;
        early.expectedSwapchainFormat = Format::RGBA8_UNORM;
        auto device = CreateDevice(early);
        CHECK(device && !device->GetSwapchain() && device->SwapchainFormat() == Format::RGBA8_UNORM);
    }

    CHECK(!gpu.DeviceLost());

    Section("device errors");

    {
        // A floor no loader meets: refused before any device is touched, with a code a
        // caller can branch on and the same line that was logged.
        ExpectErrors expect;
        DeviceDesc desc;
        desc.minimumApiVersion = VK_MAKE_API_VERSION(0, 9, 9, 0);
        desc.enableValidation = false;
        DeviceError error;
        CHECK(CreateDevice(desc, &error) == nullptr);
        CHECK_MSG(error.code == DeviceErrorCode::LoaderTooOld, "code was {}",
                  DeviceErrorName(error.code));
        CHECK(!error.message.empty());
        CHECK(expect.seen == 1);
    }

    {
        // Requiring descriptor indexing either gets it or names it as the missing piece.
        ExpectErrors expect;
        DeviceDesc desc;
        desc.requireDescriptorIndexing = true;
        desc.enableValidation = false;
        DeviceError error;
        auto device = CreateDevice(desc, &error);
        if (caps.descriptorIndexing) {
            CHECK(device != nullptr);
            CHECK(error.code == DeviceErrorCode::None);
            CHECK(device && device->Caps().descriptorIndexing);
        } else {
            CHECK(device == nullptr);
            CHECK(error.code == DeviceErrorCode::NoSuitableDevice);
            CHECK(std::find(error.missing.begin(), error.missing.end(), "descriptor indexing")
                  != error.missing.end());
        }
    }

    {
        // Optional device extensions: one every device has is enabled and reported, a made-up
        // one is skipped without failing the device.
        DeviceDesc desc;
        desc.enableValidation = false;
        desc.optionalDeviceExtensions = {VK_KHR_MAINTENANCE1_EXTENSION_NAME, "VK_HEARTH_no_such_extension"};
        auto device = CreateDevice(desc);
        CHECK(device != nullptr);
        if (device) {
            CHECK(device->Caps().HasExtension(VK_KHR_MAINTENANCE1_EXTENSION_NAME) || caps.AtLeast(1, 1));
            CHECK(!device->Caps().HasExtension("VK_HEARTH_no_such_extension"));
        }
    }

    // Format tables have to agree with themselves in both directions.
    CHECK(FormatSize(Format::RGBA8_UNORM) == 4);
    CHECK(FormatSize(Format::R8_UNORM) == 1);
    CHECK(FormatSize(Format::RGBA32_SFLOAT) == 16);
    CHECK(FormatSize(Format::Undefined) == 0);
    CHECK(IsDepthFormat(Format::D32_SFLOAT));
    CHECK(!IsDepthFormat(Format::RGBA8_UNORM));
}

}
