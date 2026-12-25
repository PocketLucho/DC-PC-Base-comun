// VIRTUA NBA - RECOMP: the program's Vulkan presentation (see vk_present.h).
#include "vk_present.h"
#include "vnba/game/vnba_game.h"
#include "vnba/render/vnba_vk_api.h"
#include "vnba/render/vnba_vk_spirv.h"
#include "vnba/game/vnba_game.h"
#include "vnba/game/vnba_machine.h"
#include <SDL_vulkan.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace vkp {
namespace {

vnba::vk::Fns fn;
VnbaVkHost hostInfo {};
// the renderer that uses the device: the runtime's, or the one of the game's own board
void setHost(const VnbaVkHost *h)
{
	if (const vnba::game::Machine *m = vnba::game::profile().machine) m->vk_set_host(h);
	else vnba_vk_set_host(h);
}
SDL_Window *win;
VkInstance instance;
VkSurfaceKHR surface;
VkPhysicalDevice gpu;
VkDevice device;
VkQueue queue;
uint32_t queueFamily;
std::string gpuName;
bool vsyncOn = true;

VkSwapchainKHR swapchain;
VkFormat swapFormat;
VkExtent2D swapExtent;
bool swapCopyable;	// TRANSFER_SRC (screenshots)
std::vector<VkImage> swapImages;
std::vector<VkImageView> swapViews;
std::vector<VkSemaphore> renderDone;	// per swapchain image
bool needRecreate;

VkDescriptorSetLayout setLayout;
VkPipelineLayout layout;
VkPipeline pCopy, pFxaa, pColor, pMenu;
VkFormat pipelineFormat = VK_FORMAT_UNDEFINED;
VkSampler linearSampler;

struct Mem { VkBuffer buf = VK_NULL_HANDLE; VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; void *map = nullptr; VkDeviceSize size = 0; };
struct Slot {
	VkCommandPool pool;
	VkCommandBuffer cmd;
	VkFence fence;
	VkSemaphore acquired;
	VkDescriptorPool dpool;
	Mem staging[2];		// menu, label
	bool submitted = false;
};
constexpr int kSlots = 2;
Slot slots[kSlots];
int cur;

// pictures drawn by the CPU: the menu canvas and the corner label
struct Canvas {
	Mem img;
	VkImageView view = VK_NULL_HANDLE;
	int w = 0, h = 0;
	VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};
Canvas menuC, osdC;
Mem shotBuf;

struct QuadPC { float dst[4], src[4], col[4], texel[2], pad[2]; };

uint32_t memType(uint32_t bits, VkMemoryPropertyFlags props)
{
	VkPhysicalDeviceMemoryProperties mp;
	fn.vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
		if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props)
			return i;
	return 0;
}

bool hostBuffer(Mem& m, VkDeviceSize size, VkBufferUsageFlags usage)
{
	VkBufferCreateInfo bi { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	bi.size = size;
	bi.usage = usage;
	if (fn.vkCreateBuffer(device, &bi, nullptr, &m.buf) != VK_SUCCESS)
		return false;
	VkMemoryRequirements req;
	fn.vkGetBufferMemoryRequirements(device, m.buf, &req);
	VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	ai.allocationSize = req.size;
	ai.memoryTypeIndex = memType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
	if (fn.vkAllocateMemory(device, &ai, nullptr, &m.mem) != VK_SUCCESS)
		return false;
	fn.vkBindBufferMemory(device, m.buf, m.mem, 0);
	fn.vkMapMemory(device, m.mem, 0, VK_WHOLE_SIZE, 0, &m.map);
	m.size = size;
	return true;
}
void freeMem(Mem& m)
{
	if (m.buf) fn.vkDestroyBuffer(device, m.buf, nullptr);
	if (m.img) fn.vkDestroyImage(device, m.img, nullptr);
	if (m.mem) fn.vkFreeMemory(device, m.mem, nullptr);
	m = Mem();
}

void barrier(VkCommandBuffer c, VkImage img, VkImageLayout from, VkImageLayout to)
{
	VkImageMemoryBarrier b { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	b.oldLayout = from;
	b.newLayout = to;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = img;
	b.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	fn.vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}

VkPipeline makePipeline(const uint32_t *fs, size_t fsSize, bool blend)
{
	auto module = [](const uint32_t *code, size_t size) {
		VkShaderModuleCreateInfo ci { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
		ci.codeSize = size; ci.pCode = code;
		VkShaderModule m = VK_NULL_HANDLE;
		fn.vkCreateShaderModule(device, &ci, nullptr, &m);
		return m;
	};
	VkShaderModule v = module(vnba::vk::spirv::quad_vert, sizeof(vnba::vk::spirv::quad_vert)), f = module(fs, fsSize);
	VkPipelineShaderStageCreateInfo st[2] {};
	st[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, v, "main", nullptr };
	st[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, f, "main", nullptr };
	VkPipelineVertexInputStateCreateInfo vi { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	VkPipelineInputAssemblyStateCreateInfo ia { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	VkPipelineViewportStateCreateInfo vp { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	vp.viewportCount = 1; vp.scissorCount = 1;
	VkPipelineRasterizationStateCreateInfo rs { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.f;
	VkPipelineMultisampleStateCreateInfo ms { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	VkPipelineColorBlendAttachmentState cb {};
	cb.colorWriteMask = 0xf;
	if (blend) {
		cb.blendEnable = VK_TRUE;
		cb.srcColorBlendFactor = cb.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
		cb.dstColorBlendFactor = cb.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	}
	VkPipelineColorBlendStateCreateInfo cbs { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	cbs.attachmentCount = 1; cbs.pAttachments = &cb;
	const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dy { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	dy.dynamicStateCount = 2; dy.pDynamicStates = dyn;
	VkPipelineRenderingCreateInfo ri { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
	ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &swapFormat;
	VkGraphicsPipelineCreateInfo pi { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	pi.pNext = &ri;
	pi.stageCount = 2; pi.pStages = st;
	pi.pVertexInputState = &vi; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp; pi.pRasterizationState = &rs;
	pi.pMultisampleState = &ms; pi.pColorBlendState = &cbs; pi.pDynamicState = &dy;
	pi.layout = layout;
	VkPipeline p = VK_NULL_HANDLE;
	fn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pi, nullptr, &p);
	fn.vkDestroyShaderModule(device, v, nullptr);
	fn.vkDestroyShaderModule(device, f, nullptr);
	return p;
}

void destroySwapchain()
{
	for (VkImageView v : swapViews) fn.vkDestroyImageView(device, v, nullptr);
	for (VkSemaphore s : renderDone) fn.vkDestroySemaphore(device, s, nullptr);
	swapViews.clear(); renderDone.clear(); swapImages.clear();
	if (swapchain) fn.vkDestroySwapchainKHR(device, swapchain, nullptr);
	swapchain = VK_NULL_HANDLE;
}

bool createSwapchain()
{
	fn.vkDeviceWaitIdle(device);
	VkSwapchainKHR old = swapchain;
	for (VkImageView v : swapViews) fn.vkDestroyImageView(device, v, nullptr);
	for (VkSemaphore s : renderDone) fn.vkDestroySemaphore(device, s, nullptr);
	swapViews.clear(); renderDone.clear(); swapImages.clear();

	VkSurfaceCapabilitiesKHR caps;
	fn.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps);
	int w, h;
	SDL_Vulkan_GetDrawableSize(win, &w, &h);
	swapExtent = caps.currentExtent;
	if (swapExtent.width == 0xFFFFFFFF)
		swapExtent = { (uint32_t)w, (uint32_t)h };
	swapExtent.width = std::clamp(swapExtent.width, caps.minImageExtent.width, caps.maxImageExtent.width);
	swapExtent.height = std::clamp(swapExtent.height, caps.minImageExtent.height, caps.maxImageExtent.height);
	if (swapExtent.width == 0 || swapExtent.height == 0)
		return false;	// minimised
	uint32_t n = 0;
	fn.vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, nullptr);
	std::vector<VkSurfaceFormatKHR> formats(n);
	fn.vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &n, formats.data());
	VkSurfaceFormatKHR fmt = formats.empty() ? VkSurfaceFormatKHR { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } : formats[0];
	for (const VkSurfaceFormatKHR& f : formats)	// UNORM, as the OpenGL window (no sRGB conversion)
		if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
			fmt = f;
			break;
		}
	fn.vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, surface, &n, nullptr);
	std::vector<VkPresentModeKHR> modes(n);
	fn.vkGetPhysicalDeviceSurfacePresentModesKHR(gpu, surface, &n, modes.data());
	VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
	if (!vsyncOn) {
		for (VkPresentModeKHR m : modes) if (m == VK_PRESENT_MODE_MAILBOX_KHR) mode = m;
		for (VkPresentModeKHR m : modes) if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = m;
	}
	VkSwapchainCreateInfoKHR ci { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
	ci.surface = surface;
	ci.minImageCount = std::max(caps.minImageCount, 2u);
	if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount + 1, caps.maxImageCount);
	ci.imageFormat = fmt.format;
	ci.imageColorSpace = fmt.colorSpace;
	ci.imageExtent = swapExtent;
	ci.imageArrayLayers = 1;
	swapCopyable = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
	ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (swapCopyable ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
	ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ci.preTransform = caps.currentTransform;
	ci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
			: (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
	ci.presentMode = mode;
	ci.clipped = VK_TRUE;
	ci.oldSwapchain = old;
	if (fn.vkCreateSwapchainKHR(device, &ci, nullptr, &swapchain) != VK_SUCCESS) {
		swapchain = VK_NULL_HANDLE;
		if (old) fn.vkDestroySwapchainKHR(device, old, nullptr);
		return false;
	}
	if (old) fn.vkDestroySwapchainKHR(device, old, nullptr);
	fn.vkGetSwapchainImagesKHR(device, swapchain, &n, nullptr);
	swapImages.resize(n);
	fn.vkGetSwapchainImagesKHR(device, swapchain, &n, swapImages.data());
	for (VkImage img : swapImages) {
		VkImageViewCreateInfo vi { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		vi.image = img;
		vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vi.format = fmt.format;
		vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		VkImageView v;
		fn.vkCreateImageView(device, &vi, nullptr, &v);
		swapViews.push_back(v);
		VkSemaphoreCreateInfo si { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
		VkSemaphore s;
		fn.vkCreateSemaphore(device, &si, nullptr, &s);
		renderDone.push_back(s);
	}
	swapFormat = fmt.format;
	if (swapFormat != pipelineFormat) {
		for (VkPipeline p : { pCopy, pFxaa, pColor, pMenu }) if (p) fn.vkDestroyPipeline(device, p, nullptr);
		pCopy = makePipeline(vnba::vk::spirv::copy_frag, sizeof(vnba::vk::spirv::copy_frag), false);
		pFxaa = makePipeline(vnba::vk::spirv::fxaa_frag, sizeof(vnba::vk::spirv::fxaa_frag), false);
		pColor = makePipeline(vnba::vk::spirv::color_frag, sizeof(vnba::vk::spirv::color_frag), true);
		pMenu = makePipeline(vnba::vk::spirv::copy_frag, sizeof(vnba::vk::spirv::copy_frag), true);
		pipelineFormat = swapFormat;
	}
	needRecreate = false;
	return true;
}

void freeCanvas(Canvas& c)
{
	if (c.view) fn.vkDestroyImageView(device, c.view, nullptr);
	freeMem(c.img);
	c = Canvas();
}

bool ensureCanvas(Canvas& cv, int w, int h)
{
	if (cv.img.img && cv.w == w && cv.h == h)
		return true;
	fn.vkDeviceWaitIdle(device);
	freeCanvas(cv);
	VkImageCreateInfo ii { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	ii.imageType = VK_IMAGE_TYPE_2D;
	ii.format = VK_FORMAT_R8G8B8A8_UNORM;
	ii.extent = { (uint32_t)w, (uint32_t)h, 1 };
	ii.mipLevels = 1; ii.arrayLayers = 1;
	ii.samples = VK_SAMPLE_COUNT_1_BIT;
	ii.tiling = VK_IMAGE_TILING_OPTIMAL;
	ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	if (fn.vkCreateImage(device, &ii, nullptr, &cv.img.img) != VK_SUCCESS)
		return false;
	VkMemoryRequirements req;
	fn.vkGetImageMemoryRequirements(device, cv.img.img, &req);
	VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	ai.allocationSize = req.size;
	ai.memoryTypeIndex = memType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	fn.vkAllocateMemory(device, &ai, nullptr, &cv.img.mem);
	fn.vkBindImageMemory(device, cv.img.img, cv.img.mem, 0);
	VkImageViewCreateInfo vi { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	vi.image = cv.img.img;
	vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vi.format = VK_FORMAT_R8G8B8A8_UNORM;
	vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	fn.vkCreateImageView(device, &vi, nullptr, &cv.view);
	cv.w = w; cv.h = h;
	cv.layout = VK_IMAGE_LAYOUT_UNDEFINED;
	return true;
}

void uploadCanvas(VkCommandBuffer c, Mem& staging, Canvas& cv, const uint32_t *px, int w, int h)
{
	if (!px || w <= 0 || h <= 0 || !ensureCanvas(cv, w, h))
		return;
	const VkDeviceSize size = (VkDeviceSize)w * h * 4;
	if (staging.size < size) { freeMem(staging); hostBuffer(staging, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT); }
	memcpy(staging.map, px, size);
	barrier(c, cv.img.img, cv.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	VkBufferImageCopy rg {};
	rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	rg.imageExtent = { (uint32_t)w, (uint32_t)h, 1 };
	fn.vkCmdCopyBufferToImage(c, staging.buf, cv.img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
	barrier(c, cv.img.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	cv.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

VkDescriptorSet imageSet(Slot& s, VkImageView view)
{
	VkDescriptorSetAllocateInfo ai { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	ai.descriptorPool = s.dpool;
	ai.descriptorSetCount = 1;
	ai.pSetLayouts = &setLayout;
	VkDescriptorSet set = VK_NULL_HANDLE;
	fn.vkAllocateDescriptorSets(device, &ai, &set);
	VkDescriptorImageInfo ii { linearSampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkWriteDescriptorSet w { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	w.dstSet = set;
	w.descriptorCount = 1;
	w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	w.pImageInfo = &ii;
	fn.vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
	return set;
}

// a rectangle in OpenGL NDC (y up), as the OpenGL presentation: Vulkan's y goes down
void quad(VkCommandBuffer c, const float r[4], float u0, float v0, float u1, float v1, const float col[4], float tx = 0, float ty = 0)
{
	QuadPC q {};
	q.dst[0] = r[0]; q.dst[1] = -r[1]; q.dst[2] = r[2]; q.dst[3] = -r[3];
	q.src[0] = u0; q.src[1] = v0; q.src[2] = u1; q.src[3] = v1;
	if (col) memcpy(q.col, col, sizeof(q.col));
	q.texel[0] = tx; q.texel[1] = ty;
	fn.vkCmdPushConstants(c, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(q), &q);
	fn.vkCmdDraw(c, 4, 1, 0, 0);
}

} // namespace

bool init(SDL_Window *window, bool vsync, std::string& error)
{
	win = window;
	vsyncOn = vsync;
	auto gipa = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
	if (!gipa) { error = "no Vulkan loader"; return false; }
	fn.loadGlobal(gipa);
	uint32_t apiVersion = VK_API_VERSION_1_0;
	if (fn.vkEnumerateInstanceVersion) fn.vkEnumerateInstanceVersion(&apiVersion);
	if (apiVersion < VK_API_VERSION_1_3) { error = "Vulkan 1.3 not available"; return false; }
	unsigned n = 0;
	SDL_Vulkan_GetInstanceExtensions(window, &n, nullptr);
	std::vector<const char *> exts(n);
	SDL_Vulkan_GetInstanceExtensions(window, &n, exts.data());
	VkApplicationInfo app { VK_STRUCTURE_TYPE_APPLICATION_INFO };
	app.pApplicationName = vnba::game::profile().libraryName;
	app.apiVersion = VK_API_VERSION_1_3;
	VkInstanceCreateInfo ici { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
	ici.pApplicationInfo = &app;
	ici.enabledExtensionCount = (uint32_t)exts.size();
	ici.ppEnabledExtensionNames = exts.data();
	std::vector<const char *> layers;
	if (getenv("VNBA_VK_VALIDATION")) layers.push_back("VK_LAYER_KHRONOS_validation");
	ici.enabledLayerCount = (uint32_t)layers.size();
	ici.ppEnabledLayerNames = layers.data();
	if (fn.vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) { error = "vkCreateInstance failed"; return false; }
	fn.loadInstance(instance);
	if (!SDL_Vulkan_CreateSurface(window, instance, &surface)) { error = std::string("surface: ") + SDL_GetError(); return false; }

	// the GPU: Vulkan 1.3 with the features the renderer needs, a discrete one if there is one
	uint32_t count = 0;
	fn.vkEnumeratePhysicalDevices(instance, &count, nullptr);
	std::vector<VkPhysicalDevice> gpus(count);
	fn.vkEnumeratePhysicalDevices(instance, &count, gpus.data());
	int best = -1;
	for (VkPhysicalDevice g : gpus) {
		VkPhysicalDeviceProperties p;
		fn.vkGetPhysicalDeviceProperties(g, &p);
		if (p.apiVersion < VK_API_VERSION_1_3) continue;
		VkPhysicalDeviceVulkan13Features f13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
		VkPhysicalDeviceFeatures2 f2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
		f2.pNext = &f13;
		fn.vkGetPhysicalDeviceFeatures2(g, &f2);
		if (!f13.dynamicRendering || !f2.features.depthClamp || !f2.features.fragmentStoresAndAtomics) continue;
		uint32_t qn = 0;
		fn.vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, nullptr);
		std::vector<VkQueueFamilyProperties> qf(qn);
		fn.vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, qf.data());
		int fam = -1;
		for (uint32_t i = 0; i < qn && fam < 0; i++) {
			VkBool32 present = VK_FALSE;
			fn.vkGetPhysicalDeviceSurfaceSupportKHR(g, i, surface, &present);
			if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) fam = (int)i;
		}
		if (fam < 0) continue;
		const int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
		if (score > best) {
			best = score;
			gpu = g;
			queueFamily = (uint32_t)fam;
			gpuName = p.deviceName;
		}
	}
	if (best < 0) { error = "no GPU with Vulkan 1.3 (dynamic rendering, depth clamp, fragment stores)"; return false; }

	uint32_t en = 0;
	fn.vkEnumerateDeviceExtensionProperties(gpu, nullptr, &en, nullptr);
	std::vector<VkExtensionProperties> dexts(en);
	fn.vkEnumerateDeviceExtensionProperties(gpu, nullptr, &en, dexts.data());
	auto hasExt = [&](const char *name) {
		for (auto& e : dexts) if (!strcmp(e.extensionName, name)) return true;
		return false;
	};
	std::vector<const char *> devExts = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
	VkPhysicalDeviceProvokingVertexFeaturesEXT pvf { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT };
	VkPhysicalDeviceVulkan13Features f13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
	VkPhysicalDeviceFeatures2 avail { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
	if (hasExt(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME)) {
		avail.pNext = &pvf;
		fn.vkGetPhysicalDeviceFeatures2(gpu, &avail);
	}
	const bool provoking = hasExt(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME) && pvf.provokingVertexLast;
	VkPhysicalDeviceFeatures2 base { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
	fn.vkGetPhysicalDeviceFeatures2(gpu, &base);

	VkPhysicalDeviceFeatures2 want { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
	want.features.depthClamp = VK_TRUE;
	want.features.fragmentStoresAndAtomics = VK_TRUE;
	want.features.samplerAnisotropy = base.features.samplerAnisotropy;
	f13.dynamicRendering = VK_TRUE;
	want.pNext = &f13;
	VkPhysicalDeviceProvokingVertexFeaturesEXT pvWant { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT };
	if (provoking) {
		devExts.push_back(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
		pvWant.provokingVertexLast = VK_TRUE;
		f13.pNext = &pvWant;
	}
	const float prio = 1.f;
	VkDeviceQueueCreateInfo qci { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
	qci.queueFamilyIndex = queueFamily;
	qci.queueCount = 1;
	qci.pQueuePriorities = &prio;
	VkDeviceCreateInfo dci { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
	dci.pNext = &want;
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	dci.enabledExtensionCount = (uint32_t)devExts.size();
	dci.ppEnabledExtensionNames = devExts.data();
	if (fn.vkCreateDevice(gpu, &dci, nullptr, &device) != VK_SUCCESS) { error = "vkCreateDevice failed"; return false; }
	fn.loadDevice(device);
	fn.vkGetDeviceQueue(device, queueFamily, 0, &queue);

	// presentation resources
	VkDescriptorSetLayoutBinding b { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
	VkDescriptorSetLayoutCreateInfo li { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	li.bindingCount = 1; li.pBindings = &b;
	fn.vkCreateDescriptorSetLayout(device, &li, nullptr, &setLayout);
	VkPushConstantRange pr { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(QuadPC) };
	VkPipelineLayoutCreateInfo pl { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	pl.setLayoutCount = 1; pl.pSetLayouts = &setLayout;
	pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pr;
	fn.vkCreatePipelineLayout(device, &pl, nullptr, &layout);
	VkSamplerCreateInfo si { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	si.magFilter = si.minFilter = VK_FILTER_LINEAR;
	si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	fn.vkCreateSampler(device, &si, nullptr, &linearSampler);
	for (Slot& s : slots) {
		VkCommandPoolCreateInfo ci { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
		ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		ci.queueFamilyIndex = queueFamily;
		fn.vkCreateCommandPool(device, &ci, nullptr, &s.pool);
		VkCommandBufferAllocateInfo ai { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
		ai.commandPool = s.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = 1;
		fn.vkAllocateCommandBuffers(device, &ai, &s.cmd);
		VkFenceCreateInfo fi { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
		fn.vkCreateFence(device, &fi, nullptr, &s.fence);
		VkSemaphoreCreateInfo sci { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
		fn.vkCreateSemaphore(device, &sci, nullptr, &s.acquired);
		const VkDescriptorPoolSize ps { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 };
		VkDescriptorPoolCreateInfo dp { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
		dp.maxSets = 8; dp.poolSizeCount = 1; dp.pPoolSizes = &ps;
		fn.vkCreateDescriptorPool(device, &dp, nullptr, &s.dpool);
	}
	if (!createSwapchain()) { error = "swapchain creation failed"; return false; }

	hostInfo.instance = instance;
	hostInfo.gpu = gpu;
	hostInfo.device = device;
	hostInfo.queue = queue;
	hostInfo.queueFamily = queueFamily;
	hostInfo.provokingVertexLast = provoking;
	hostInfo.anisotropy = base.features.samplerAnisotropy;
	hostInfo.fn = &fn;
	setHost(&hostInfo);
	return true;
}

void setVsync(bool on)
{
	if (vsyncOn == on || !device) return;
	vsyncOn = on;
	needRecreate = true;
}

std::string deviceName() { return gpuName; }

void present(const Frame& f)
{
	if (!device) return;
	if (needRecreate || !swapchain) {
		if (!createSwapchain()) return;
	}
	Slot& s = slots[cur];
	if (s.submitted) {
		fn.vkWaitForFences(device, 1, &s.fence, VK_TRUE, UINT64_MAX);
		s.submitted = false;
	}
	uint32_t index = 0;
	VkResult r = fn.vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, s.acquired, VK_NULL_HANDLE, &index);
	if (r == VK_ERROR_OUT_OF_DATE_KHR) { needRecreate = true; return; }
	if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return;
	if (r == VK_SUBOPTIMAL_KHR) needRecreate = true;
	fn.vkResetFences(device, 1, &s.fence);
	fn.vkResetCommandPool(device, s.pool, 0);
	fn.vkResetDescriptorPool(device, s.dpool, 0);
	VkCommandBuffer c = s.cmd;
	VkCommandBufferBeginInfo bi { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	fn.vkBeginCommandBuffer(c, &bi);

	// the menu canvas and the label, when they changed
	if (f.menu) uploadCanvas(c, s.staging[0], menuC, f.menuPixels, f.menuW, f.menuH);
	if (f.osd) uploadCanvas(c, s.staging[1], osdC, f.osdPixels, f.osdW, f.osdH);

	VkImage img = swapImages[index];
	barrier(c, img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	VkRenderingAttachmentInfo ca { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
	ca.imageView = swapViews[index];
	ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	ca.clearValue.color = { { 0.f, 0.f, 0.f, 1.f } };
	VkRenderingInfo ri { VK_STRUCTURE_TYPE_RENDERING_INFO };
	ri.renderArea = { { 0, 0 }, swapExtent };
	ri.layerCount = 1;
	ri.colorAttachmentCount = 1;
	ri.pColorAttachments = &ca;
	fn.vkCmdBeginRendering(c, &ri);
	VkViewport vp { 0.f, 0.f, (float)swapExtent.width, (float)swapExtent.height, 0.f, 1.f };
	fn.vkCmdSetViewport(c, 0, 1, &vp);
	VkRect2D sc { { 0, 0 }, swapExtent };
	fn.vkCmdSetScissor(c, 0, 1, &sc);

	if (f.game) {
		uint32_t iw, ih, w, h;
		const vnba::game::Machine *m = vnba::game::profile().machine;
		VkImageView v = m ? (VkImageView)m->vk_frame(&iw, &ih, &w, &h) : vnba_vk_frame(&iw, &ih, &w, &h);
		if (v && iw && ih) {
			fn.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, f.fxaa ? pFxaa : pCopy);
			VkDescriptorSet set = imageSet(s, v);
			fn.vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
			// the picture's row 0 is its top: the top of the rectangle (OpenGL y1)
			quad(c, f.gameRect, 0.f, (float)h / ih, (float)w / iw, 0.f, nullptr, 1.f / iw, 1.f / ih);
		}
	}
	if (f.menu) {
		static const float full[4] = { -1, -1, 1, 1 };
		if (f.darken) {
			const float col[4] = { 0.01f, 0.02f, 0.05f, 0.7f };
			fn.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pColor);
			quad(c, full, 0, 0, 1, 1, col);
		}
		if (menuC.view && menuC.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
			fn.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pMenu);
			VkDescriptorSet set = imageSet(s, menuC.view);
			fn.vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
			quad(c, full, 0, 1, 1, 0, nullptr);	// canvas rows go top to bottom
			const float col[4] = { f.pulseCol[0], f.pulseCol[1], f.pulseCol[2], f.pulseAlpha };
			fn.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pColor);
			quad(c, f.pulseRect, 0, 0, 1, 1, col);
		}
	}
	if (f.osd && osdC.view && osdC.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
		fn.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pMenu);
		VkDescriptorSet set = imageSet(s, osdC.view);
		fn.vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
		quad(c, f.osdRect, 0, 1, 1, 0, nullptr);	// rows top to bottom
	}
	if (f.quads > 0) {
		fn.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pColor);
		for (int i = 0; i < f.quads && i < 24; i++)
			quad(c, f.quadRect[i], 0, 0, 1, 1, f.quadCol[i]);
	}
	fn.vkCmdEndRendering(c);

	const bool shot = !f.screenshot.empty() && swapCopyable;
	if (shot) {
		const VkDeviceSize size = (VkDeviceSize)swapExtent.width * swapExtent.height * 4;
		if (shotBuf.size < size) { freeMem(shotBuf); hostBuffer(shotBuf, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT); }
		barrier(c, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		VkBufferImageCopy rg {};
		rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		rg.imageExtent = { swapExtent.width, swapExtent.height, 1 };
		fn.vkCmdCopyImageToBuffer(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shotBuf.buf, 1, &rg);
		barrier(c, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	}
	else
		barrier(c, img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
	fn.vkEndCommandBuffer(c);

	const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkSubmitInfo si { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	si.waitSemaphoreCount = 1; si.pWaitSemaphores = &s.acquired; si.pWaitDstStageMask = &waitStage;
	si.commandBufferCount = 1; si.pCommandBuffers = &c;
	si.signalSemaphoreCount = 1; si.pSignalSemaphores = &renderDone[index];
	fn.vkQueueSubmit(queue, 1, &si, s.fence);
	s.submitted = true;
	VkPresentInfoKHR pi { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
	pi.waitSemaphoreCount = 1; pi.pWaitSemaphores = &renderDone[index];
	pi.swapchainCount = 1; pi.pSwapchains = &swapchain; pi.pImageIndices = &index;
	r = fn.vkQueuePresentKHR(queue, &pi);
	if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) needRecreate = true;

	if (shot) {
		fn.vkWaitForFences(device, 1, &s.fence, VK_TRUE, UINT64_MAX);
		FILE *fp = fopen(f.screenshot.c_str(), "wb");
		if (fp) {
			const bool bgr = swapFormat == VK_FORMAT_B8G8R8A8_UNORM || swapFormat == VK_FORMAT_B8G8R8A8_SRGB;
			fprintf(fp, "P6\n%u %u\n255\n", swapExtent.width, swapExtent.height);
			const uint8_t *px = (const uint8_t *)shotBuf.map;
			std::vector<uint8_t> row(swapExtent.width * 3);
			for (uint32_t y = 0; y < swapExtent.height; y++) {
				for (uint32_t x = 0; x < swapExtent.width; x++) {
					const uint8_t *p = px + ((size_t)y * swapExtent.width + x) * 4;
					row[x * 3] = bgr ? p[2] : p[0]; row[x * 3 + 1] = p[1]; row[x * 3 + 2] = bgr ? p[0] : p[2];
				}
				fwrite(row.data(), 1, row.size(), fp);
			}
			fclose(fp);
		}
	}
	cur = (cur + 1) % kSlots;
}

void shutdown()
{
	if (!device) return;
	fn.vkDeviceWaitIdle(device);
	setHost(nullptr);
	freeCanvas(menuC);
	freeCanvas(osdC);
	freeMem(shotBuf);
	for (Slot& s : slots) {
		freeMem(s.staging[0]);
		freeMem(s.staging[1]);
		fn.vkDestroyDescriptorPool(device, s.dpool, nullptr);
		fn.vkDestroySemaphore(device, s.acquired, nullptr);
		fn.vkDestroyFence(device, s.fence, nullptr);
		fn.vkDestroyCommandPool(device, s.pool, nullptr);
	}
	destroySwapchain();
	for (VkPipeline p : { pCopy, pFxaa, pColor, pMenu }) if (p) fn.vkDestroyPipeline(device, p, nullptr);
	fn.vkDestroySampler(device, linearSampler, nullptr);
	fn.vkDestroyPipelineLayout(device, layout, nullptr);
	fn.vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
	fn.vkDestroyDevice(device, nullptr);
	fn.vkDestroySurfaceKHR(instance, surface, nullptr);
	fn.vkDestroyInstance(instance, nullptr);
	device = VK_NULL_HANDLE;
}

} // namespace vkp
