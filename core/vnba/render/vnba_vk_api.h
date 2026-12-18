// VIRTUA NBA - RECOMP: the Vulkan entry points used by the program and the renderer.
//
// No Vulkan library is linked: the program loads the system's loader (through SDL), fills this
// table with vkGetInstanceProcAddr / vkGetDeviceProcAddr and shares it with the renderer
// (vnba_vk.cpp) through VnbaVkHost.
#pragma once
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan.h>

#define VNBA_VK_GLOBAL_FNS(X) \
	X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties) X(vkEnumerateInstanceVersion)

#define VNBA_VK_INSTANCE_FNS(X) \
	X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
	X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) \
	X(vkGetPhysicalDeviceFormatProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties) \
	X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
	X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR)

#define VNBA_VK_DEVICE_FNS(X) \
	X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkQueueSubmit) X(vkQueueWaitIdle) \
	X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) \
	X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkFlushMappedMemoryRanges) \
	X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
	X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
	X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler) X(vkDestroySampler) \
	X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
	X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) \
	X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
	X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) \
	X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkResetCommandPool) X(vkAllocateCommandBuffers) \
	X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
	X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore) X(vkDestroySemaphore) \
	X(vkCmdPipelineBarrier) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) \
	X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdPushConstants) \
	X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdSetDepthTestEnable) \
	X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) \
	X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdSetPrimitiveRestartEnable) \
	X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdClearColorImage) X(vkCmdClearAttachments) X(vkCmdFillBuffer) \
	X(vkCmdBlitImage)

namespace vnba::vk {
struct Fns {
#define VNBA_VK_DECL(f) PFN_##f f = nullptr;
	PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
	VNBA_VK_GLOBAL_FNS(VNBA_VK_DECL)
	VNBA_VK_INSTANCE_FNS(VNBA_VK_DECL)
	VNBA_VK_DEVICE_FNS(VNBA_VK_DECL)
#undef VNBA_VK_DECL
	void loadGlobal(PFN_vkGetInstanceProcAddr gipa)
	{
		vkGetInstanceProcAddr = gipa;
#define VNBA_VK_LOAD(f) f = (PFN_##f)gipa(nullptr, #f);
		VNBA_VK_GLOBAL_FNS(VNBA_VK_LOAD)
#undef VNBA_VK_LOAD
	}
	void loadInstance(VkInstance inst)
	{
#define VNBA_VK_LOAD(f) f = (PFN_##f)vkGetInstanceProcAddr(inst, #f);
		VNBA_VK_INSTANCE_FNS(VNBA_VK_LOAD)
#undef VNBA_VK_LOAD
	}
	void loadDevice(VkDevice dev)
	{
#define VNBA_VK_LOAD(f) f = (PFN_##f)vkGetDeviceProcAddr(dev, #f); if (!f) f = (PFN_##f)vkGetDeviceProcAddr(dev, #f "KHR");
		VNBA_VK_DEVICE_FNS(VNBA_VK_LOAD)
#undef VNBA_VK_LOAD
	}
};
} // namespace vnba::vk

// What the program gives the renderer: its device (Vulkan 1.3 with dynamic rendering, extended
// dynamic state, fragment stores and atomics, depth clamp), one graphics queue, and the entry points.
// The renderer runs on the program's thread (inside retro_run) and submits to the same queue; the
// finished picture is left in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, row 0 at the top.
struct VnbaVkHost {
	VkInstance instance;
	VkPhysicalDevice gpu;
	VkDevice device;
	VkQueue queue;
	uint32_t queueFamily;
	bool provokingVertexLast;	// VK_EXT_provoking_vertex enabled (flat shading from the last vertex)
	bool anisotropy;		// samplerAnisotropy enabled
	const vnba::vk::Fns *fn;
};

extern "C" {
// called by the program before loading the game; null = OpenGL
void vnba_vk_set_host(const VnbaVkHost *host);
// the last picture: view (null if none yet), image size and the picture's size within it
VkImageView vnba_vk_frame(uint32_t *imageW, uint32_t *imageH, uint32_t *w, uint32_t *h);
}
