#pragma once
// Vulkan's functions, looked up at run time: the PS5 build links a driver in, Linux opens the loader
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#define VK_GLOBAL_FUNCTIONS(X) X(CreateInstance) X(EnumerateInstanceExtensionProperties)
#define VK_INSTANCE_FUNCTIONS(X)                                                                                      \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceFeatures2)        \
    X(GetPhysicalDeviceQueueFamilyProperties) X(EnumerateDeviceExtensionProperties) X(CreateDevice)                    \
    X(GetDeviceProcAddr)
// null without their extension
#define VK_OPTIONAL_INSTANCE_FUNCTIONS(X)                                                                              \
    X(GetPhysicalDeviceDisplayPropertiesKHR) X(GetDisplayModePropertiesKHR) X(GetPhysicalDeviceDisplayPlanePropertiesKHR) \
    X(GetDisplayPlaneSupportedDisplaysKHR) X(CreateDisplayPlaneSurfaceKHR) X(GetPhysicalDeviceSurfaceSupportKHR)       \
    X(GetPhysicalDeviceSurfaceFormatsKHR) X(GetPhysicalDeviceSurfaceCapabilitiesKHR) X(DestroySurfaceKHR)              \
    X(CreateDebugUtilsMessengerEXT)
#define VK_DEVICE_FUNCTIONS(X)                                                                                         \
    X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueSubmit2) X(CreateSemaphore) X(DestroySemaphore) X(WaitSemaphores)       \
    X(GetSemaphoreCounterValue) X(CreateCommandPool) X(ResetCommandPool) X(AllocateCommandBuffers)                     \
    X(BeginCommandBuffer) X(EndCommandBuffer) X(CreateImageView) X(DestroyImageView) X(CreateSampler)                  \
    X(DestroySampler) X(CreateShaderModule) X(CreateDescriptorSetLayout) X(CreatePipelineLayout)                       \
    X(CreatePipelineCache) X(GetPipelineCacheData) X(CreateGraphicsPipelines) X(CreateQueryPool) X(ResetQueryPool)     \
    X(GetQueryPoolResults) X(CmdPipelineBarrier2) X(CmdBeginRendering) X(CmdEndRendering) X(CmdBindPipeline)           \
    X(CmdBindVertexBuffers2) X(CmdBindIndexBuffer) X(CmdDraw) X(CmdDrawIndexed) X(CmdClearAttachments)                 \
    X(CmdCopyImage) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CmdBeginQuery) X(CmdEndQuery) X(CmdSetViewport)  \
    X(CmdSetScissor) X(CmdSetBlendConstants) X(CmdSetStencilReference) X(CmdSetStencilCompareMask)                     \
    X(CmdSetStencilWriteMask) X(CmdSetStencilOp) X(CmdSetStencilTestEnable) X(CmdSetDepthTestEnable)                   \
    X(CmdSetDepthWriteEnable) X(CmdSetDepthCompareOp) X(CmdSetDepthBias) X(CmdSetCullMode) X(CmdSetFrontFace)          \
    X(CmdSetPrimitiveTopology) X(CmdPushDescriptorSetKHR)
#define VK_OPTIONAL_DEVICE_FUNCTIONS(X)                                                                                \
    X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) X(AcquireNextImageKHR) X(QueuePresentKHR)

#define VK_DECLARE(name) inline PFN_vk##name vk##name = nullptr;
VK_GLOBAL_FUNCTIONS(VK_DECLARE)
VK_INSTANCE_FUNCTIONS(VK_DECLARE)
VK_OPTIONAL_INSTANCE_FUNCTIONS(VK_DECLARE)
VK_DEVICE_FUNCTIONS(VK_DECLARE)
VK_OPTIONAL_DEVICE_FUNCTIONS(VK_DECLARE)
#undef VK_DECLARE
