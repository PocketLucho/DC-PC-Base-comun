// VIRTUA NBA - RECOMP: own PowerVR2 renderer, Vulkan 1.3 (the graphics option next to OpenGL).
//
// The same renderer as vnba_gl.cpp, step by step, on Vulkan: screen-space rasterisation with
// z = 1/w in a float depth buffer (depth clamp, no near/far clipping), opaque list with the
// hardware's depth modes and culling, modifier volumes as stencil shadows, translucent list
// sorted per pixel in an A-buffer (per-pixel linked lists in a storage buffer, sorted and
// blended back to front by the resolve pass), the same textures, palettes, fog and render to
// texture. Shaders: core/vnba/render/vk (SPIR-V built by vnba/tools/vk_shaders.py).
//
// The program owns the instance, the device and the queue (VnbaVkHost, see vnba_vk_api.h); the
// renderer records its work on the program's thread and submits it to the same queue, leaving
// the picture in an image the program samples (vnba_vk_frame). Images keep the OpenGL
// renderer's memory layout (row 0 = OpenGL's bottom row = the top of the picture), so the same
// transform (vnba_view.cpp) is used unchanged.
#include "types.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/pvr/ta.h"
#include "hw/pvr/ta_ctx.h"
#include "hw/pvr/pvr_regs.h"
#include "rend/texconv.h"
#include "cfg/option.h"
#include "vnba_ta.h"
#include "vnba_tex.h"
#include "vnba_view.h"
#include "vnba_vk_api.h"
#include "vnba_vk_spirv.h"
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_IMPLEMENTATION
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include "../../deps/VulkanMemoryAllocator/include/vk_mem_alloc.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

extern bool vnba_renderer_per_pixel;

namespace {

const VnbaVkHost *host;		// set by the program (vnba_vk_set_host)
#define VK (*host->fn)

constexpr int kFrames = 3;		// submissions in flight
constexpr int kNodesPerPixel = 16;	// A-buffer pool size (average fragments per pixel)
constexpr float kLodBias[16] = { 0.f, -4.f, -2.f, -1.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f };
constexpr VkFormat kDepthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
constexpr VkFormat kColorFormat = VK_FORMAT_R8G8B8A8_UNORM;

// the frame's constants (common.glsl, std140)
struct FrameUBO {
	float ndcMat[16];
	float fogColRam[4], fogColVert[4], fogClampMin[4], fogClampMax[4];
	float invMaxZ, fogDensity, shadeScale;
	u32 maxNodes;
	float fogTable[256];
};
// per polygon (common.glsl) / per rectangle (quad.vert)
struct PolyPC {
	u32 flags;
	s32 palOffset;
	u32 blendMode;
	s32 pad;
	float clipRect[4];
};
struct QuadPC {
	float dst[4], src[4], col[4], texel[2], pad[2];
};

struct Buffer {
	VkBuffer buf = VK_NULL_HANDLE;
	VmaAllocation mem = nullptr;
	u8 *map = nullptr;
	VkDeviceSize size = 0;
};

struct Image {
	VkImage img = VK_NULL_HANDLE;
	VmaAllocation mem = nullptr;
	VkImageView view = VK_NULL_HANDLE;
	VkFormat format = VK_FORMAT_UNDEFINED;
	VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
	u32 w = 0, h = 0, levels = 1;
	VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

class VnbaVkRenderer;
VnbaVkRenderer *active;		// the renderer the program's picture comes from

class VnbaVkRenderer final : public Renderer
{
	VmaAllocator vma = nullptr;
	VkDescriptorSetLayout setLayout0 = VK_NULL_HANDLE, setLayout1 = VK_NULL_HANDLE;
	VkPipelineLayout layout = VK_NULL_HANDLE;
	VkPipeline pOpaque = VK_NULL_HANDLE, pTrans = VK_NULL_HANDLE, pModvol = VK_NULL_HANDLE, pTrModvol = VK_NULL_HANDLE,
			pColor = VK_NULL_HANDLE, pResolve = VK_NULL_HANDLE;
	VkPipeline pTransFast[64] {};	// fast translucency, per blend instruction pair (made when first used)
	VkSampler palSampler = VK_NULL_HANDLE;
	std::map<u32, VkSampler> samplers;
	float maxAnisotropy = 1.f;
	VkDeviceSize uboAlign = 256;
	bool fmt4444 = false, fmt5551 = false;

	// submissions
	struct Slot {
		VkCommandPool pool = VK_NULL_HANDLE;
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		VkFence fence = VK_NULL_HANDLE;
		VkDescriptorPool dpool = VK_NULL_HANDLE;
		Buffer ring;
		VkDeviceSize used = 0;
		bool submitted = false;
		std::vector<std::function<void()>> deletes;
	};
	std::array<Slot, kFrames> slots;
	int cur = 0;
	bool recording = false;
	std::vector<std::function<void()>> pendingDeletes;	// run once every submission is finished
	std::unordered_map<u64, VkDescriptorSet> texSets;	// this submission's texture descriptors

	// images
	std::vector<Image *> texSlots;	// Texture::gpuId - 1
	std::vector<u32> freeTexSlots;
	Image dummy, palImg, heads, output;
	Image rttRead;	// render to texture read back (config::RenderToTextureBuffer)
	Buffer rttBuf;
	u32 outW = 0, outH = 0;
	Buffer nodeBuf, counterBuf;
	int abufW = 0, abufH = 0;
	u32 maxNodes = 0;
	struct Target { Image color, depth; };
	Target main, rtt;

	vnba::TextureCache cache;
	u32 palette[1024] {};
	vnba::View view;
	rend_context *ctx = nullptr;
	float fogTable[256] {};
	bool frameRendered = false;
	bool pendingTranslucent = false;
	Rect baseScissor;
	bool baseScissorOn = false;
	int targetW = 0, targetH = 0;
	VkDescriptorSet frameSet = VK_NULL_HANDLE;
	VkDeviceSize vtxOffset = 0, idxOffset = 0, mvOffset = 0;
	VkBuffer frameBuf = VK_NULL_HANDLE;
	VkImageView curTargetColor = VK_NULL_HANDLE, curTargetDepth = VK_NULL_HANDLE;

	// ------------------------------------------------------------ resources
	bool createBuffer(Buffer& b, VkDeviceSize size, VkBufferUsageFlags usage, bool mapped)
	{
		VkBufferCreateInfo bi { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
		bi.size = size;
		bi.usage = usage;
		VmaAllocationCreateInfo ai {};
		ai.usage = VMA_MEMORY_USAGE_AUTO;
		if (mapped)
			ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info {};
		if (vmaCreateBuffer(vma, &bi, &ai, &b.buf, &b.mem, &info) != VK_SUCCESS)
			return false;
		b.map = (u8 *)info.pMappedData;
		b.size = size;
		return true;
	}
	void destroyBuffer(Buffer& b)
	{
		if (b.buf) vmaDestroyBuffer(vma, b.buf, b.mem);
		b = Buffer();
	}
	bool createImage(Image& im, u32 w, u32 h, u32 levels, VkFormat format, VkImageUsageFlags usage,
			VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
	{
		VkImageCreateInfo ii { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		ii.imageType = VK_IMAGE_TYPE_2D;
		ii.format = format;
		ii.extent = { w, h, 1 };
		ii.mipLevels = levels;
		ii.arrayLayers = 1;
		ii.samples = VK_SAMPLE_COUNT_1_BIT;
		ii.tiling = VK_IMAGE_TILING_OPTIMAL;
		ii.usage = usage;
		ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		VmaAllocationCreateInfo ai {};
		ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
		if (vmaCreateImage(vma, &ii, &ai, &im.img, &im.mem, nullptr) != VK_SUCCESS) {
			ERROR_LOG(RENDERER, "VNBA Vulkan: cannot create a %ux%u image", w, h);
			return false;
		}
		VkImageViewCreateInfo vi { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
		vi.image = im.img;
		vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vi.format = format;
		// a depth/stencil view is never sampled: the depth aspect only
		vi.subresourceRange = { aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) ? aspect : aspect, 0, levels, 0, 1 };
		VK.vkCreateImageView(host->device, &vi, nullptr, &im.view);
		im.format = format;
		im.aspect = aspect;
		im.w = w; im.h = h; im.levels = levels;
		im.layout = VK_IMAGE_LAYOUT_UNDEFINED;
		return true;
	}
	void destroyImageNow(Image& im)
	{
		if (im.view) VK.vkDestroyImageView(host->device, im.view, nullptr);
		if (im.img) vmaDestroyImage(vma, im.img, im.mem);
		im = Image();
	}
	// destroyed once the GPU no longer uses it
	void destroyImageLater(Image& im)
	{
		if (!im.img)
			return;
		Image copy = im;
		im = Image();
		pendingDeletes.push_back([this, copy]() mutable { destroyImageNow(copy); });
	}
	void destroyBufferLater(Buffer& b)
	{
		if (!b.buf)
			return;
		Buffer copy = b;
		b = Buffer();
		pendingDeletes.push_back([this, copy]() mutable { destroyBuffer(copy); });
	}

	// a layout change (conservative: everything before, everything after)
	void transition(Image& im, VkImageLayout to)
	{
		if (im.layout == to && to != VK_IMAGE_LAYOUT_GENERAL)
			return;
		VkImageMemoryBarrier b { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
		b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		b.oldLayout = im.layout;
		b.newLayout = to;
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = im.img;
		b.subresourceRange = { im.aspect, 0, im.levels, 0, 1 };
		VK.vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
		im.layout = to;
	}
	void memoryBarrier()
	{
		VkMemoryBarrier b { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
		b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		VK.vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, nullptr, 0, nullptr);
	}

	// ------------------------------------------------------------ submissions
	VkCommandBuffer cmd() { begin(); return slots[cur].cmd; }

	void begin()
	{
		if (recording)
			return;
		Slot& s = slots[cur];
		if (s.submitted) {
			VK.vkWaitForFences(host->device, 1, &s.fence, VK_TRUE, UINT64_MAX);
			s.submitted = false;
		}
		VK.vkResetFences(host->device, 1, &s.fence);
		for (auto& d : s.deletes)
			d();
		s.deletes.clear();
		VK.vkResetDescriptorPool(host->device, s.dpool, 0);
		VK.vkResetCommandPool(host->device, s.pool, 0);
		s.used = 0;
		texSets.clear();
		VkCommandBufferBeginInfo bi { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
		bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		VK.vkBeginCommandBuffer(s.cmd, &bi);
		recording = true;
	}

	void submit()
	{
		if (!recording)
			return;
		Slot& s = slots[cur];
		VK.vkEndCommandBuffer(s.cmd);
		VkSubmitInfo si { VK_STRUCTURE_TYPE_SUBMIT_INFO };
		si.commandBufferCount = 1;
		si.pCommandBuffers = &s.cmd;
		if (VK.vkQueueSubmit(host->queue, 1, &si, s.fence) != VK_SUCCESS)
			ERROR_LOG(RENDERER, "VNBA Vulkan: submit failed");
		s.submitted = true;
		recording = false;
		// resources released while this submission was recorded: freed when everything is done
		if (!pendingDeletes.empty()) {
			std::vector<VkFence> f;
			for (Slot& o : slots)
				if (o.submitted && &o != &s)
					f.push_back(o.fence);
			auto dels = std::move(pendingDeletes);
			pendingDeletes.clear();
			// they run when this slot is reused, after waiting for the other submissions too
			s.deletes.push_back([this, f, dels]() {
				if (!f.empty())
					VK.vkWaitForFences(host->device, (u32)f.size(), f.data(), VK_TRUE, UINT64_MAX);
				for (auto& d : dels) d();
			});
		}
		cur = (cur + 1) % kFrames;
	}

	// space in this submission's upload buffer (vertices, indices, constants, texture data)
	VkDeviceSize alloc(VkDeviceSize size, u8 **ptr)
	{
		begin();
		Slot& s = slots[cur];
		VkDeviceSize off = (s.used + uboAlign - 1) & ~(uboAlign - 1);
		if (off + size > s.ring.size) {
			// grow: the old buffer may still be referenced by this submission
			VkDeviceSize newSize = std::max<VkDeviceSize>(s.ring.size * 2, (off + size) * 2);
			Buffer old = s.ring;
			s.deletes.push_back([this, old]() mutable { destroyBuffer(old); });
			// commands already recorded use the old buffer: keep it until the slot is reused, and
			// start the new one empty (callers take the buffer handle after allocating)
			createBuffer(s.ring, newSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
					| VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
			off = 0;
		}
		s.used = off + size;
		*ptr = s.ring.map + off;
		return off;
	}
	VkBuffer ringBuffer() { return slots[cur].ring.buf; }

	// ------------------------------------------------------------ pipelines
	VkShaderModule module(const u32 *code, size_t size)
	{
		VkShaderModuleCreateInfo ci { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
		ci.codeSize = size;
		ci.pCode = code;
		VkShaderModule m = VK_NULL_HANDLE;
		VK.vkCreateShaderModule(host->device, &ci, nullptr, &m);
		return m;
	}

	enum class VtxIn { Scene, Modvol, None };
	VkPipeline pipeline(const u32 *vs, size_t vsSize, const u32 *fs, size_t fsSize, VtxIn in, VkPrimitiveTopology topo,
			bool colorWrite, bool blend, bool depth, int pvrBlend = -1)
	{
		VkShaderModule v = module(vs, vsSize), f = module(fs, fsSize);
		VkPipelineShaderStageCreateInfo st[2] {};
		st[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, v, "main", nullptr };
		st[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, f, "main", nullptr };
		VkVertexInputBindingDescription bind {};
		VkVertexInputAttributeDescription attr[4] {};
		VkPipelineVertexInputStateCreateInfo vi { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
		if (in == VtxIn::Scene) {
			bind = { 0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX };
			attr[0] = { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, (u32)offsetof(Vertex, x) };
			attr[1] = { 1, 0, VK_FORMAT_R8G8B8A8_UNORM, (u32)offsetof(Vertex, col) };
			attr[2] = { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, (u32)offsetof(Vertex, spc) };
			attr[3] = { 3, 0, VK_FORMAT_R32G32_SFLOAT, (u32)offsetof(Vertex, u) };
			vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &bind;
			vi.vertexAttributeDescriptionCount = 4; vi.pVertexAttributeDescriptions = attr;
		}
		else if (in == VtxIn::Modvol) {
			bind = { 0, 3 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX };
			attr[0] = { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 };
			vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &bind;
			vi.vertexAttributeDescriptionCount = 1; vi.pVertexAttributeDescriptions = attr;
		}
		VkPipelineInputAssemblyStateCreateInfo ia { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
		ia.topology = topo;
		VkPipelineViewportStateCreateInfo vp { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
		vp.viewportCount = 1; vp.scissorCount = 1;
		VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT };
		pv.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
		VkPipelineRasterizationStateCreateInfo rs { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
		if (host->provokingVertexLast) rs.pNext = &pv;
		rs.depthClampEnable = VK_TRUE;	// no near/far clipping, like the hardware
		rs.polygonMode = VK_POLYGON_MODE_FILL;
		rs.lineWidth = 1.f;
		VkPipelineMultisampleStateCreateInfo ms { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
		ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
		VkPipelineDepthStencilStateCreateInfo ds { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
		VkPipelineColorBlendAttachmentState cb {};
		cb.colorWriteMask = colorWrite ? 0xf : 0;
		if (blend) {
			cb.blendEnable = VK_TRUE;
			cb.srcColorBlendFactor = cb.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
			cb.dstColorBlendFactor = cb.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
			cb.colorBlendOp = cb.alphaBlendOp = VK_BLEND_OP_ADD;
		}
		if (pvrBlend >= 0) {	// a PowerVR blend instruction pair: src | dst << 3 ("other colour" = the other operand)
			static const VkBlendFactor kSrc[8] = { VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
				VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA };
			static const VkBlendFactor kDst[8] = { VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
				VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA };
			cb.blendEnable = VK_TRUE;
			cb.srcColorBlendFactor = cb.srcAlphaBlendFactor = kSrc[pvrBlend & 7];
			cb.dstColorBlendFactor = cb.dstAlphaBlendFactor = kDst[(pvrBlend >> 3) & 7];
			cb.colorBlendOp = cb.alphaBlendOp = VK_BLEND_OP_ADD;
		}
		VkPipelineColorBlendStateCreateInfo cbs { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
		cbs.attachmentCount = 1; cbs.pAttachments = &cb;
		const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
			VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
			VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
			VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
			VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE };
		VkPipelineDynamicStateCreateInfo dy { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
		dy.dynamicStateCount = (u32)std::size(dyn); dy.pDynamicStates = dyn;
		VkPipelineRenderingCreateInfo ri { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
		const VkFormat cf = kColorFormat;
		ri.colorAttachmentCount = 1; ri.pColorAttachmentFormats = &cf;
		if (depth) { ri.depthAttachmentFormat = kDepthFormat; ri.stencilAttachmentFormat = kDepthFormat; }
		VkGraphicsPipelineCreateInfo pi { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
		pi.pNext = &ri;
		pi.stageCount = 2; pi.pStages = st;
		pi.pVertexInputState = &vi; pi.pInputAssemblyState = &ia; pi.pViewportState = &vp; pi.pRasterizationState = &rs;
		pi.pMultisampleState = &ms; pi.pDepthStencilState = &ds; pi.pColorBlendState = &cbs; pi.pDynamicState = &dy;
		pi.layout = layout;
		VkPipeline p = VK_NULL_HANDLE;
		if (VK.vkCreateGraphicsPipelines(host->device, VK_NULL_HANDLE, 1, &pi, nullptr, &p) != VK_SUCCESS)
			ERROR_LOG(RENDERER, "VNBA Vulkan: pipeline creation failed");
		VK.vkDestroyShaderModule(host->device, v, nullptr);
		VK.vkDestroyShaderModule(host->device, f, nullptr);
		return p;
	}
#define SPV(n) vnba::vk::spirv::n, sizeof(vnba::vk::spirv::n)

	VkSampler sampler(bool linear, bool mip, VkSamplerAddressMode u, VkSamplerAddressMode v, int lod, bool aniso)
	{
		const u32 key = linear | mip << 1 | u << 2 | v << 5 | lod << 8 | aniso << 12;
		auto it = samplers.find(key);
		if (it != samplers.end())
			return it->second;
		VkSamplerCreateInfo si { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
		si.magFilter = si.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
		si.mipmapMode = mip ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
		si.addressModeU = u;
		si.addressModeV = v;
		si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		si.mipLodBias = mip ? kLodBias[lod] : 0.f;
		si.maxLod = mip ? VK_LOD_CLAMP_NONE : 0.25f;	// without mipmaps: the base level only, as OpenGL
		if (aniso && host->anisotropy) {
			si.anisotropyEnable = VK_TRUE;
			si.maxAnisotropy = std::min<float>(config::AnisotropicFiltering, maxAnisotropy);
		}
		VkSampler s = VK_NULL_HANDLE;
		VK.vkCreateSampler(host->device, &si, nullptr, &s);
		samplers[key] = s;
		return s;
	}

	// ------------------------------------------------------------ textures
	Image *texImage(u32 gpuId) { return gpuId && gpuId <= texSlots.size() ? texSlots[gpuId - 1] : nullptr; }
	u32 newTexSlot(Image *im)
	{
		if (!freeTexSlots.empty()) {
			u32 s = freeTexSlots.back();
			freeTexSlots.pop_back();
			texSlots[s] = im;
			return s + 1;
		}
		texSlots.push_back(im);
		return (u32)texSlots.size();
	}
	void releaseTex(vnba::Texture& t)
	{
		Image *im = texImage(t.gpuId);
		if (im) {
			destroyImageLater(*im);
			Image *p = im;
			pendingDeletes.push_back([p]() { delete p; });
			texSlots[t.gpuId - 1] = nullptr;
			freeTexSlots.push_back(t.gpuId - 1);
		}
		t.gpuId = 0;
	}

	void uploadTexture(vnba::Texture& tex, const vnba::Decoded& d)
	{
		VkFormat format;
		u32 bpp;
		bool toRgba = false;
		switch (d.type) {
		case TextureType::_565: format = VK_FORMAT_R5G6B5_UNORM_PACK16; bpp = 2; break;
		case TextureType::_5551: format = VK_FORMAT_R5G5B5A1_UNORM_PACK16; bpp = 2; toRgba = !fmt5551; break;
		case TextureType::_4444: format = VK_FORMAT_R4G4B4A4_UNORM_PACK16; bpp = 2; toRgba = !fmt4444; break;
		case TextureType::_8: format = VK_FORMAT_R8_UNORM; bpp = 1; break;
		default: format = VK_FORMAT_R8G8B8A8_UNORM; bpp = 4; break;
		}
		u32 levels = 1;
		if (d.mipmaps)
			for (levels = 0; (d.width >> levels) != 0; levels++);
		releaseTex(tex);	// size or format may change: a new image, as OpenGL
		Image *im = new Image();
		if (!createImage(*im, d.width, d.height, levels, toRgba ? VK_FORMAT_R8G8B8A8_UNORM : format,
				VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
			delete im;
			return;
		}
		tex.gpuId = newTexSlot(im);
		// staging copy (16-bit formats the GPU cannot sample: widened to RGBA8)
		const size_t texels = d.data.size() / bpp;
		const size_t outBpp = toRgba ? 4 : bpp;
		u8 *p;
		const VkDeviceSize off = alloc(texels * outBpp, &p);
		if (!toRgba)
			memcpy(p, d.data.data(), d.data.size());
		else {
			const u16 *s = (const u16 *)d.data.data();
			for (size_t i = 0; i < texels; i++, p += 4) {
				const u16 c = s[i];
				if (d.type == TextureType::_5551) {
					p[0] = ((c >> 11) & 31) * 255 / 31; p[1] = ((c >> 6) & 31) * 255 / 31;
					p[2] = ((c >> 1) & 31) * 255 / 31; p[3] = (c & 1) * 255;
				}
				else {
					p[0] = ((c >> 12) & 15) * 17; p[1] = ((c >> 8) & 15) * 17;
					p[2] = ((c >> 4) & 15) * 17; p[3] = (c & 15) * 17;
				}
			}
		}
		std::vector<VkBufferImageCopy> regions;
		VkDeviceSize o = off;
		if (d.mipmaps) {
			for (u32 i = 0; i < levels; i++) {	// smallest level first in the buffer
				VkBufferImageCopy r {};
				r.bufferOffset = o;
				r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, levels - i - 1, 0, 1 };
				r.imageExtent = { 1u << i, 1u << i, 1 };
				regions.push_back(r);
				o += (VkDeviceSize)(1u << (2 * i)) * outBpp;
			}
		}
		else {
			VkBufferImageCopy r {};
			r.bufferOffset = o;
			r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			r.imageExtent = { d.width, d.height, 1 };
			regions.push_back(r);
		}
		transition(*im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		VK.vkCmdCopyBufferToImage(cmd(), ringBuffer(), im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (u32)regions.size(), regions.data());
		transition(*im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
	}

	VkDescriptorSet textureSet(VkImageView v, VkSampler s)
	{
		const u64 key = (u64)(uintptr_t)v * 31 + (u64)(uintptr_t)s;
		auto it = texSets.find(key);
		if (it != texSets.end())
			return it->second;
		VkDescriptorSetAllocateInfo ai { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		ai.descriptorPool = slots[cur].dpool;
		ai.descriptorSetCount = 1;
		ai.pSetLayouts = &setLayout1;
		VkDescriptorSet set = VK_NULL_HANDLE;
		if (VK.vkAllocateDescriptorSets(host->device, &ai, &set) != VK_SUCCESS)
			return VK_NULL_HANDLE;
		VkDescriptorImageInfo ii { s, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		VkWriteDescriptorSet w { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
		w.dstSet = set;
		w.descriptorCount = 1;
		w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w.pImageInfo = &ii;
		VK.vkUpdateDescriptorSets(host->device, 1, &w, 0, nullptr);
		texSets[key] = set;
		return set;
	}

	// ------------------------------------------------------------ frame state
	// native depth interpolation needs every vertex in front (z = 1/w > 0): the hardware also
	// draws polygons with vertices at or behind the eye, which the GPU would clip away (w = 1/z)
	bool nativeDepthFor(const PolyParam& pp) const
	{
		if (!config::NativeDepthInterpolation)
			return false;
		static const int dbg = getenv("VNBA_ND_LOG") ? 1 : 0;
		for (u32 k = pp.first; k < pp.first + pp.count && k < ctx->idx.size(); k++) {
			const u32 v = ctx->idx[k];
			if (v < ctx->verts.size() && !(ctx->verts[v].z > 1e-6f && ctx->verts[v].z < 1e30f)) {
				if (dbg) fprintf(stderr, "nd off: poly %u z=%g\n", pp.first, ctx->verts[v].z);
				return false;
			}
		}
		return true;
	}

	float maxZ() const
	{
		float z = ctx->fZ_max;
		if (!(z > 0.f) || z > 1024.f * 1024.f)
			z = 10 * 1024;
		return z * 1.001f;
	}

	void ensureTarget(Target& t, int w, int h)
	{
		if (t.color.img && (int)t.color.w == w && (int)t.color.h == h)
			return;
		destroyImageLater(t.color);
		destroyImageLater(t.depth);
		createImage(t.color, w, h, 1, kColorFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
		createImage(t.depth, w, h, 1, kDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
				VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
	}

	void ensureABuffer(int w, int h)
	{
		if (w <= abufW && h <= abufH && nodeBuf.buf)
			return;
		abufW = std::max(w, abufW); abufH = std::max(h, abufH);
		destroyImageLater(heads);
		createImage(heads, abufW, abufH, 1, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
		VkPhysicalDeviceProperties props;
		VK.vkGetPhysicalDeviceProperties(host->gpu, &props);
		maxNodes = (u32)std::min<u64>((u64)abufW * abufH * kNodesPerPixel, (u64)config::PixelBufferSize / 20);
		maxNodes = (u32)std::min<u64>(maxNodes, props.limits.maxStorageBufferRange / 20);
		destroyBufferLater(nodeBuf);
		createBuffer(nodeBuf, (VkDeviceSize)maxNodes * 20, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
		if (!counterBuf.buf)
			createBuffer(counterBuf, 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false);
	}

	void clearHeads()
	{
		transition(heads, VK_IMAGE_LAYOUT_GENERAL);
		VkClearColorValue c {};
		c.uint32[0] = 0xffffffffu;
		const VkImageSubresourceRange r { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		VK.vkCmdClearColorImage(cmd(), heads.img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
		VK.vkCmdFillBuffer(cmd(), counterBuf.buf, 0, 16, 0);
		memoryBarrier();
	}

	void updateTables()
	{
		if (updateFogTable) {
			const u8 *t = (const u8 *)FOG_TABLE;
			for (int i = 0; i < 128; i++) {
				fogTable[i * 2] = t[i * 4 + 1] / 255.f;
				fogTable[i * 2 + 1] = t[i * 4] / 255.f;
			}
			updateFogTable = false;
		}
		if (updatePalette) {
			vnba::decodePalette(palette);
			u8 *p;
			const VkDeviceSize off = alloc(sizeof(palette), &p);
			memcpy(p, palette, sizeof(palette));
			transition(palImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			VkBufferImageCopy r {};
			r.bufferOffset = off;
			r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			r.imageExtent = { 1024, 1, 1 };
			VK.vkCmdCopyBufferToImage(cmd(), ringBuffer(), palImg.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
			transition(palImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
			updatePalette = false;
		}
	}

	// the frame's descriptor set: constants, A-buffer, palette, the target's colour (resolve)
	void frameDescriptors(const Image& color)
	{
		FrameUBO *u;
		const VkDeviceSize off = alloc(sizeof(FrameUBO), (u8 **)&u);
		memcpy(u->ndcMat, &view.ndc()[0][0], sizeof(u->ndcMat));
		FOG_COL_RAM.getRGBColor(u->fogColRam); u->fogColRam[3] = 1.f;
		FOG_COL_VERT.getRGBColor(u->fogColVert); u->fogColVert[3] = 1.f;
		ctx->fog_clamp_min.getRGBAColor(u->fogClampMin);
		ctx->fog_clamp_max.getRGBAColor(u->fogClampMax);
		u->invMaxZ = 1.f / maxZ();
		u->fogDensity = FOG_DENSITY.get();
		u->shadeScale = FPU_SHAD_SCALE.scale_factor / 256.f;
		u->maxNodes = maxNodes;
		memcpy(u->fogTable, fogTable, sizeof(fogTable));

		VkDescriptorSetAllocateInfo ai { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		ai.descriptorPool = slots[cur].dpool;
		ai.descriptorSetCount = 1;
		ai.pSetLayouts = &setLayout0;
		VK.vkAllocateDescriptorSets(host->device, &ai, &frameSet);
		VkDescriptorBufferInfo ubo { ringBuffer(), off, sizeof(FrameUBO) };
		VkDescriptorBufferInfo nodes { nodeBuf.buf, 0, VK_WHOLE_SIZE };
		VkDescriptorBufferInfo counter { counterBuf.buf, 0, VK_WHOLE_SIZE };
		VkDescriptorImageInfo hi { VK_NULL_HANDLE, heads.view, VK_IMAGE_LAYOUT_GENERAL };
		VkDescriptorImageInfo pal { palSampler, palImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		VkDescriptorImageInfo opq { palSampler, color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
		VkWriteDescriptorSet w[6] {};
		for (int i = 0; i < 6; i++) {
			w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w[i].dstSet = frameSet;
			w[i].dstBinding = i;
			w[i].descriptorCount = 1;
		}
		w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; w[0].pBufferInfo = &ubo;
		w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[1].pBufferInfo = &nodes;
		w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[2].pBufferInfo = &counter;
		w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; w[3].pImageInfo = &hi;
		w[4].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[4].pImageInfo = &pal;
		w[5].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; w[5].pImageInfo = &opq;
		VK.vkUpdateDescriptorSets(host->device, 6, w, 0, nullptr);
	}

	// ------------------------------------------------------------ drawing
	void beginRendering(bool clear, bool withDepth = true)
	{
		VkRenderingAttachmentInfo ca { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
		ca.imageView = curTargetColor;
		ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		const float bc[3] = { VO_BORDER_COL.red(), VO_BORDER_COL.green(), VO_BORDER_COL.blue() };
		ca.clearValue.color = { { ctx->isRTT ? 0.f : bc[0], ctx->isRTT ? 0.f : bc[1], ctx->isRTT ? 0.f : bc[2], 1.f } };
		VkRenderingAttachmentInfo da { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
		da.imageView = curTargetDepth;
		da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		da.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		da.clearValue.depthStencil = { 0.f, 0 };
		VkRenderingInfo ri { VK_STRUCTURE_TYPE_RENDERING_INFO };
		ri.renderArea = { { 0, 0 }, { (u32)targetW, (u32)targetH } };
		ri.layerCount = 1;
		ri.colorAttachmentCount = 1;
		ri.pColorAttachments = &ca;
		if (withDepth) { ri.pDepthAttachment = &da; ri.pStencilAttachment = &da; }
		VK.vkCmdBeginRendering(cmd(), &ri);
		VkViewport vp { 0.f, 0.f, (float)targetW, (float)targetH, 0.f, 1.f };
		VK.vkCmdSetViewport(cmd(), 0, 1, &vp);
		VK.vkCmdBindDescriptorSets(cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &frameSet, 0, nullptr);
		boundPipeline = VK_NULL_HANDLE;
	}

	// dynamic state, as OpenGL's
	struct State {
		VkCullModeFlags cull = VK_CULL_MODE_NONE;
		bool depthTest = true, depthWrite = true;
		VkCompareOp depthOp = VK_COMPARE_OP_GREATER;
		bool stencil = false;
		VkStencilOp fail = VK_STENCIL_OP_KEEP, pass = VK_STENCIL_OP_KEEP, depthFail = VK_STENCIL_OP_KEEP;
		VkCompareOp stencilOp = VK_COMPARE_OP_ALWAYS;
		u32 compareMask = 0xff, writeMask = 0xff, reference = 0;
	};
	VkPipeline boundPipeline = VK_NULL_HANDLE;
	void use(VkPipeline p, const State& s)
	{
		VkCommandBuffer c = cmd();
		if (p != boundPipeline) {
			VK.vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
			boundPipeline = p;
		}
		VK.vkCmdSetCullMode(c, s.cull);
		// the screen transform flips Y, as with OpenGL: the hardware's winding is clockwise here
		VK.vkCmdSetFrontFace(c, VK_FRONT_FACE_CLOCKWISE);
		VK.vkCmdSetDepthTestEnable(c, s.depthTest);
		VK.vkCmdSetDepthWriteEnable(c, s.depthWrite);
		VK.vkCmdSetDepthCompareOp(c, s.depthOp);
		VK.vkCmdSetStencilTestEnable(c, s.stencil);
		VK.vkCmdSetStencilOp(c, VK_STENCIL_FACE_FRONT_AND_BACK, s.fail, s.pass, s.depthFail, s.stencilOp);
		VK.vkCmdSetStencilCompareMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, s.compareMask);
		VK.vkCmdSetStencilWriteMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, s.writeMask);
		VK.vkCmdSetStencilReference(c, VK_STENCIL_FACE_FRONT_AND_BACK, s.reference);
		VK.vkCmdSetPrimitiveRestartEnable(c, VK_TRUE);
	}

	void scissor(const Rect *r)
	{
		VkRect2D s { { 0, 0 }, { (u32)targetW, (u32)targetH } };
		if (r != nullptr) {
			const int x0 = std::clamp(r->origin.x, 0, targetW), y0 = std::clamp(r->origin.y, 0, targetH);
			const int x1 = std::clamp(r->origin.x + r->size.x, 0, targetW), y1 = std::clamp(r->origin.y + r->size.y, 0, targetH);
			s = { { x0, y0 }, { (u32)std::max(0, x1 - x0), (u32)std::max(0, y1 - y0) } };
		}
		VK.vkCmdSetScissor(cmd(), 0, 1, &s);
	}
	void baseClipping() { scissor(baseScissorOn ? &baseScissor : nullptr); }

	void quad(const float col[4])
	{
		QuadPC q {};
		q.dst[0] = -1; q.dst[1] = -1; q.dst[2] = 1; q.dst[3] = 1;
		q.src[2] = 1; q.src[3] = 1;
		if (col) memcpy(q.col, col, sizeof(q.col));
		VK.vkCmdPushConstants(cmd(), layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(q), &q);
		VK.vkCmdDraw(cmd(), 4, 1, 0, 0);
	}

	// one polygon's texture, shading flags, clipping and culling
	void polyState(const PolyParam& pp, State& s, PolyPC& pc, VkDescriptorSet& set)
	{
		pc = PolyPC();
		Image *im = nullptr;
		vnba::Texture *t = pp.pcw.Texture && pp.texture != nullptr ? reinterpret_cast<vnba::Texture *>(pp.texture) : nullptr;
		if (t) im = texImage(t->gpuId);
		u32 mode = 0;
		set = textureSet(dummy.view, sampler(false, false, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT, 0, false));
		if (t && im) {
			mode = t->type == TextureType::_8 ? 2 : 1;
			// the game's filter, or the option (2: also the images it draws unfiltered, 1: none)
			const bool filtered = config::TextureFiltering == 2 || (config::TextureFiltering == 0 && pp.tsp.FilterMode != 0);
			const bool linear = filtered && mode == 1;
			const bool mip = t->mipmapped && mode == 1 && linear;
			auto wrap = [](u32 clamp, u32 flip) {
				return clamp ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : flip ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT : VK_SAMPLER_ADDRESS_MODE_REPEAT;
			};
			const bool aniso = linear && config::AnisotropicFiltering > 1;
			set = textureSet(im->view, sampler(linear, mip, wrap(pp.tsp.ClampU, pp.tsp.FlipU), wrap(pp.tsp.ClampV, pp.tsp.FlipV),
					mip ? pp.tsp.MipMapD : 0, aniso));
			if (filtered) pc.flags |= 1 << 2;
			if (pp.tsp.ClampU) pc.flags |= 1 << 3;
			if (pp.tsp.ClampV) pc.flags |= 1 << 4;
			if (mode == 2)
				pc.palOffset = pp.tcw.PixelFmt == PixelPal4 ? (pp.tcw.PalSelect << 4) : ((pp.tcw.PalSelect >> 4) << 8);
		}
		pc.flags |= mode;
		Rect r;
		const vnba::Clip clip = view.tileClip(pp.tileclip, r);
		if (clip == vnba::Clip::Inside) {
			pc.flags |= 1 << 14;
			pc.clipRect[0] = (float)r.origin.x; pc.clipRect[1] = (float)r.origin.y;
			pc.clipRect[2] = (float)r.bottomRight().x; pc.clipRect[3] = (float)r.bottomRight().y;
		}
		if (clip == vnba::Clip::Outside)
			scissor(&r);
		else
			baseClipping();
		pc.flags |= (pp.tsp.ShadInstr & 3) << 5;
		if (pp.tsp.UseAlpha) pc.flags |= 1 << 7;
		if (pp.tsp.IgnoreTexA) pc.flags |= 1 << 8;
		if (pp.pcw.Offset) pc.flags |= 1 << 9;
		if (pp.tsp.ColorClamp) pc.flags |= 1 << 10;
		pc.flags |= (pp.tsp.FogCtrl & 3) << 11;
		if (pp.pcw.Gouraud) pc.flags |= 1 << 13;
		if (nativeDepthFor(pp)) pc.flags |= 1 << 15;
		s.cull = pp.isp.CullMode >= 2 ? (pp.isp.CullMode == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT) : VK_CULL_MODE_NONE;
		static const VkCompareOp kDepth[8] = { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL,
			VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS };
		s.depthOp = kDepth[pp.isp.DepthMode];
	}

	void drawList(const std::vector<PolyParam>& list, u32 first, u32 count, bool translucent)
	{
		for (u32 i = first; i < first + count && i < list.size(); i++) {
			const PolyParam& pp = list[i];
			if (pp.count < 3)
				continue;
			State s;
			PolyPC pc;
			VkDescriptorSet set;
			polyState(pp, s, pc, set);
			if (translucent) {
				pc.blendMode = pp.tsp.SrcInstr | (pp.tsp.DstInstr << 3) | (pp.pcw.Shadow << 6);
				s.depthOp = VK_COMPARE_OP_GREATER_OR_EQUAL;	// auto-sorted: only tested against the opaque scene
				s.depthWrite = false;
				use(pTrans, s);
			}
			else {
				// stencil bit 7: this pixel can be shadowed by modifier volumes
				s.stencil = true;
				s.stencilOp = VK_COMPARE_OP_ALWAYS;
				s.pass = VK_STENCIL_OP_REPLACE;
				s.reference = pp.pcw.Shadow ? 0x80 : 0;
				s.compareMask = 0x80;
				s.writeMask = 0x80;
				s.depthWrite = !pp.isp.ZWriteDis;
				use(pOpaque, s);
			}
			VK.vkCmdBindDescriptorSets(cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &set, 0, nullptr);
			VK.vkCmdPushConstants(cmd(), layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
			VK.vkCmdDrawIndexed(cmd(), pp.count, 1, pp.first, 0, 0);
		}
	}

	static bool ppOr(const ModifierVolumeParam& mv) { return !mv.isp.VolumeLast && mv.isp.DepthMode > 0; }
	static VkCullModeFlags mvCull(const ModifierVolumeParam& mv)
	{
		return mv.isp.CullMode >= 2 ? (mv.isp.CullMode == 2 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT) : VK_CULL_MODE_NONE;
	}

	void bindModvolGeometry()
	{
		const VkBuffer b = frameBuf;
		VK.vkCmdBindVertexBuffers(cmd(), 0, 1, &b, &mvOffset);
	}
	void bindSceneGeometry()
	{
		const VkBuffer b = frameBuf;
		VK.vkCmdBindVertexBuffers(cmd(), 0, 1, &b, &vtxOffset);
		VK.vkCmdBindIndexBuffer(cmd(), b, idxOffset, VK_INDEX_TYPE_UINT32);
	}

	void drawModifierVolumes(u32 first, u32 count)
	{
		if (count == 0 || ctx->modtrig.empty())
			return;
		baseClipping();
		bindModvolGeometry();
		{
			PolyPC pc {};
			if (config::NativeDepthInterpolation) pc.flags = 1u << 15;
			VK.vkCmdPushConstants(cmd(), layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
		}
		int groupStart = -1;
		for (u32 i = first; i < first + count && i < ctx->global_param_mvo.size(); i++) {
			const ModifierVolumeParam& mv = ctx->global_param_mvo[i];
			if (mv.count == 0)
				continue;
			if (groupStart < 0)
				groupStart = mv.first;
			const u32 mode = mv.isp.DepthMode;	// 0 normal, 1 inclusion (last), 2 exclusion (last)
			State s;
			s.depthTest = true;
			s.depthWrite = false;
			s.depthOp = VK_COMPARE_OP_GREATER;	// volume surface nearer than the scene
			s.stencil = true;
			s.writeMask = 2;
			s.compareMask = 2;
			s.stencilOp = VK_COMPARE_OP_ALWAYS;
			if (ppOr(mv)) { s.reference = 2; s.pass = VK_STENCIL_OP_REPLACE; }
			else { s.reference = 0; s.pass = VK_STENCIL_OP_INVERT; }	// parity: inside a closed volume
			s.cull = mvCull(mv);
			use(pModvol, s);
			VK.vkCmdDraw(cmd(), mv.count * 3, 1, mv.first * 3, 0);
			if (mode == 1 || mode == 2) {
				// fold the volume's result (bit 1) into the summary (bit 0)
				State f;
				f.depthTest = false;
				f.depthWrite = false;
				f.stencil = true;
				f.writeMask = 3;
				f.compareMask = 3;
				f.reference = 1;
				f.fail = f.depthFail = VK_STENCIL_OP_ZERO;
				if (mode == 1) { f.stencilOp = VK_COMPARE_OP_LESS_OR_EQUAL; f.pass = VK_STENCIL_OP_REPLACE; }
				else { f.stencilOp = VK_COMPARE_OP_EQUAL; f.pass = VK_STENCIL_OP_KEEP; }
				use(pModvol, f);
				VK.vkCmdDraw(cmd(), (mv.first + mv.count - groupStart) * 3, 1, groupStart * 3, 0);
				groupStart = -1;
			}
		}
		// darken the shadowable pixels inside a volume
		State d;
		d.depthTest = false;
		d.depthWrite = false;
		d.stencil = true;
		d.stencilOp = VK_COMPARE_OP_EQUAL;
		d.reference = 0x81;
		d.compareMask = 0x81;
		d.writeMask = 3;
		d.fail = d.depthFail = d.pass = VK_STENCIL_OP_ZERO;
		use(pColor, d);
		const float col[4] = { 0, 0, 0, 1.f - FPU_SHAD_SCALE.scale_factor / 256.f };
		quad(col);
		bindSceneGeometry();
	}

	// fast translucency (weak GPUs): polygons sorted far to near by their average depth (unless the
	// game presorted them) and blended straight into the colour; translucent modifier volumes left out
	std::vector<u32> trOrder;
	std::vector<float> trDepth;
	void drawTranslucentFast(u32 first, u32 count, bool autosort)
	{
		const auto& list = ctx->global_param_tr;
		trOrder.clear();
		for (u32 i = first; i < first + count && i < list.size(); i++)
			if (list[i].count >= 3)
				trOrder.push_back(i);
		if (autosort) {
			trDepth.resize(list.size());
			for (u32 i : trOrder) {
				const PolyParam& pp = list[i];
				float sum = 0; u32 n = 0;
				for (u32 k = pp.first; k < pp.first + pp.count && k < ctx->idx.size(); k++) {
					const u32 v = ctx->idx[k];
					if (v < ctx->verts.size()) { sum += ctx->verts[v].z; n++; }
				}
				trDepth[i] = n ? sum / n : 0.f;
			}
			std::stable_sort(trOrder.begin(), trOrder.end(), [&](u32 a, u32 b) { return trDepth[a] < trDepth[b]; });
		}
		bindSceneGeometry();
		for (u32 i : trOrder) {
			const PolyParam& pp = list[i];
			State s;
			PolyPC pc;
			VkDescriptorSet set;
			polyState(pp, s, pc, set);
			if (autosort)
				s.depthOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
			s.depthWrite = false;
			const int key = (pp.tsp.SrcInstr & 7) | ((pp.tsp.DstInstr & 7) << 3);
			if (!pTransFast[key])
				pTransFast[key] = pipeline(SPV(scene_vert), SPV(transfast_frag), VtxIn::Scene, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, false, true, key);
			if (!pTransFast[key])
				continue;
			use(pTransFast[key], s);
			VK.vkCmdBindDescriptorSets(cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &set, 0, nullptr);
			VK.vkCmdPushConstants(cmd(), layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
			VK.vkCmdDrawIndexed(cmd(), pp.count, 1, pp.first, 0, 0);
		}
	}

	void drawTranslucent(u32 first, u32 count, const std::vector<ModifierVolumeParam>& mvList, u32 mvFirst, u32 mvCount)
	{
		VK.vkCmdEndRendering(cmd());
		clearHeads();
		beginRendering(false);
		bindSceneGeometry();
		drawList(ctx->global_param_tr, first, count, true);
		if (mvCount > 0 && !ctx->modtrig.empty()) {
			VK.vkCmdEndRendering(cmd());
			memoryBarrier();
			beginRendering(false);
			drawTranslucentModifierVolumes(mvList, mvFirst, mvCount);
		}
		pendingTranslucent = true;
	}

	void drawTranslucentModifierVolumes(const std::vector<ModifierVolumeParam>& list, u32 first, u32 count)
	{
		baseClipping();
		bindModvolGeometry();
		int groupStart = -1;
		auto draw = [&](u32 vfirst, u32 vcount, int mode, VkCullModeFlags cull) {
			State s;
			s.depthTest = false;
			s.depthWrite = false;
			s.cull = cull;
			use(pTrModvol, s);
			PolyPC pc {};
			pc.blendMode = (u32)mode;
			if (config::NativeDepthInterpolation) pc.flags = 1u << 15;
			VK.vkCmdPushConstants(cmd(), layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
			VK.vkCmdDraw(cmd(), vcount * 3, 1, vfirst * 3, 0);
			// each draw sees the previous one's results
			VK.vkCmdEndRendering(cmd());
			memoryBarrier();
			beginRendering(false);
			baseClipping();
			bindModvolGeometry();
		};
		for (u32 i = first; i < first + count && i < list.size(); i++) {
			const ModifierVolumeParam& mv = list[i];
			if (mv.count == 0 || mv.first + mv.count > ctx->modtrig.size())
				continue;
			if (groupStart < 0)
				groupStart = mv.first;
			const u32 mode = mv.isp.DepthMode;
			draw(mv.first, mv.count, ppOr(mv) ? 1 : 0, mvCull(mv));
			if (mode == 1 || mode == 2) {
				draw(groupStart, mv.first + mv.count - groupStart, mode == 1 ? 2 : 3, VK_CULL_MODE_NONE);
				groupStart = -1;
			}
		}
		bindSceneGeometry();
	}

	// the frame's lists into the current target
	void drawScene(Target& t)
	{
		targetW = t.color.w; targetH = t.color.h;
		curTargetColor = t.color.view;
		curTargetDepth = t.depth.view;
		transition(t.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
		t.depth.layout = VK_IMAGE_LAYOUT_UNDEFINED;	// cleared
		transition(t.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
		baseScissor = view.baseScissor();
		baseScissorOn = ctx->isRTT || baseScissor.origin.x != 0 || baseScissor.origin.y != 0
				|| baseScissor.size.x < targetW || baseScissor.size.y < targetH;
		beginRendering(true);
		bindSceneGeometry();

		u32 op = 0, mvo = 0, tr = 0, mvoTr = 0;
		for (const RenderPass& pass : ctx->render_passes) {
			drawList(ctx->global_param_op, op, pass.op_count - op, false);
			drawList(ctx->global_param_pt, 0, ctx->global_param_pt.size(), false);
			drawModifierVolumes(mvo, pass.mvo_count - mvo);
			if (pass.tr_count > tr && config::PerStripSorting)
				drawTranslucentFast(tr, pass.tr_count - tr, pass.autosort);
			else if (pass.tr_count > tr) {
				const bool shared = pass.mv_op_tr_shared;
				drawTranslucent(tr, pass.tr_count - tr,
						shared ? ctx->global_param_mvo : ctx->global_param_mvo_tr,
						shared ? mvo : mvoTr, shared ? pass.mvo_count - mvo : pass.mvo_tr_count - mvoTr);
			}
			op = pass.op_count; mvo = pass.mvo_count; tr = pass.tr_count; mvoTr = pass.mvo_tr_count;
			if (pass.z_clear) {
				VkClearAttachment ca {};
				ca.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
				ca.clearValue.depthStencil = { 0.f, 0 };
				VkClearRect cr { { { 0, 0 }, { (u32)targetW, (u32)targetH } }, 0, 1 };
				VK.vkCmdClearAttachments(cmd(), 1, &ca, 1, &cr);
			}
		}
		VK.vkCmdEndRendering(cmd());
	}

	// target colour + translucent layers -> dst
	void resolve(Target& t, Image& dst, int w, int h)
	{
		transition(t.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		if (!pendingTranslucent)
			clearHeads();
		memoryBarrier();
		transition(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
		targetW = w; targetH = h;
		VkRenderingAttachmentInfo ca { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
		ca.imageView = dst.view;
		ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		VkRenderingInfo ri { VK_STRUCTURE_TYPE_RENDERING_INFO };
		ri.renderArea = { { 0, 0 }, { (u32)w, (u32)h } };
		ri.layerCount = 1;
		ri.colorAttachmentCount = 1;
		ri.pColorAttachments = &ca;
		VK.vkCmdBeginRendering(cmd(), &ri);
		VkViewport vp { 0.f, 0.f, (float)w, (float)h, 0.f, 1.f };
		VK.vkCmdSetViewport(cmd(), 0, 1, &vp);
		boundPipeline = VK_NULL_HANDLE;
		VK.vkCmdBindDescriptorSets(cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &frameSet, 0, nullptr);
		State s;
		s.depthTest = false;
		s.depthWrite = false;
		use(pResolve, s);
		scissor(nullptr);
		quad(nullptr);
		VK.vkCmdEndRendering(cmd());
		transition(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		pendingTranslucent = false;
	}

	void ensureOutput(u32 w, u32 h)
	{
		// exactly the picture's size: the program's filtering clamps at its edges
		if (output.img && output.w == w && output.h == h)
			return;
		destroyImageLater(output);
		createImage(output, w, h, 1, kColorFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
				| VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
	}

public:
	VkImageView frame(u32 *iw, u32 *ih, u32 *w, u32 *h)
	{
		*iw = output.w; *ih = output.h; *w = outW; *h = outH;
		return outW ? output.view : VK_NULL_HANDLE;
	}

	bool Init() override
	{
		if (host == nullptr)
			return false;
		VmaVulkanFunctions vf {};
		vf.vkGetInstanceProcAddr = host->fn->vkGetInstanceProcAddr;
		vf.vkGetDeviceProcAddr = host->fn->vkGetDeviceProcAddr;
		VmaAllocatorCreateInfo ac {};
		ac.vulkanApiVersion = VK_API_VERSION_1_3;
		ac.physicalDevice = host->gpu;
		ac.device = host->device;
		ac.instance = host->instance;
		ac.pVulkanFunctions = &vf;
		if (vmaCreateAllocator(&ac, &vma) != VK_SUCCESS)
			return false;
		VkPhysicalDeviceProperties props;
		VK.vkGetPhysicalDeviceProperties(host->gpu, &props);
		maxAnisotropy = props.limits.maxSamplerAnisotropy;
		uboAlign = std::max<VkDeviceSize>(256, props.limits.minUniformBufferOffsetAlignment);
		auto sampleable = [&](VkFormat f) {
			VkFormatProperties fp;
			VK.vkGetPhysicalDeviceFormatProperties(host->gpu, f, &fp);
			return (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
		};
		fmt4444 = sampleable(VK_FORMAT_R4G4B4A4_UNORM_PACK16);
		fmt5551 = sampleable(VK_FORMAT_R5G5B5A1_UNORM_PACK16);

		// descriptor layouts: 0 = frame, 1 = texture
		VkDescriptorSetLayoutBinding b0[6] {};
		const VkDescriptorType t0[6] = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER };
		for (int i = 0; i < 6; i++)
			b0[i] = { (u32)i, t0[i], 1, (VkShaderStageFlags)(i == 0 ? VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_FRAGMENT_BIT), nullptr };
		VkDescriptorSetLayoutCreateInfo li { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		li.bindingCount = 6; li.pBindings = b0;
		VK.vkCreateDescriptorSetLayout(host->device, &li, nullptr, &setLayout0);
		VkDescriptorSetLayoutBinding b1 { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
		li.bindingCount = 1; li.pBindings = &b1;
		VK.vkCreateDescriptorSetLayout(host->device, &li, nullptr, &setLayout1);
		const VkDescriptorSetLayout sl[2] = { setLayout0, setLayout1 };
		VkPushConstantRange pr { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64 };
		VkPipelineLayoutCreateInfo pl { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
		pl.setLayoutCount = 2; pl.pSetLayouts = sl;
		pl.pushConstantRangeCount = 1; pl.pPushConstantRanges = &pr;
		VK.vkCreatePipelineLayout(host->device, &pl, nullptr, &layout);

		pOpaque = pipeline(SPV(scene_vert), SPV(opaque_frag), VtxIn::Scene, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, false, true);
		pTrans = pipeline(SPV(scene_vert), SPV(translucent_frag), VtxIn::Scene, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false, false, true);
		pModvol = pipeline(SPV(modvol_vert), SPV(modvol_frag), VtxIn::Modvol, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, false, true);
		pTrModvol = pipeline(SPV(modvol_vert), SPV(trmodvol_frag), VtxIn::Modvol, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, false, true);
		pColor = pipeline(SPV(quad_vert), SPV(color_frag), VtxIn::None, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, true, true);
		pResolve = pipeline(SPV(quad_vert), SPV(resolve_frag), VtxIn::None, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, true, false, false);
		if (!pOpaque || !pTrans || !pModvol || !pTrModvol || !pColor || !pResolve)
			return false;

		for (Slot& s : slots) {
			VkCommandPoolCreateInfo ci { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
			ci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
			ci.queueFamilyIndex = host->queueFamily;
			VK.vkCreateCommandPool(host->device, &ci, nullptr, &s.pool);
			VkCommandBufferAllocateInfo ai { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
			ai.commandPool = s.pool;
			ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
			ai.commandBufferCount = 1;
			VK.vkAllocateCommandBuffers(host->device, &ai, &s.cmd);
			VkFenceCreateInfo fi { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
			VK.vkCreateFence(host->device, &fi, nullptr, &s.fence);
			const VkDescriptorPoolSize ps[] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 64 }, { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 128 },
				{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64 }, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192 } };
			VkDescriptorPoolCreateInfo dp { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
			dp.maxSets = 8192;
			dp.poolSizeCount = (u32)std::size(ps);
			dp.pPoolSizes = ps;
			VK.vkCreateDescriptorPool(host->device, &dp, nullptr, &s.dpool);
			createBuffer(s.ring, 16 << 20, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
					| VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true);
		}
		VkSamplerCreateInfo si { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
		si.magFilter = si.minFilter = VK_FILTER_NEAREST;
		si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		VK.vkCreateSampler(host->device, &si, nullptr, &palSampler);

		createImage(palImg, 1024, 1, 1, kColorFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
		createImage(dummy, 1, 1, 1, kColorFormat, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
		transition(dummy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		VkClearColorValue white { { 1.f, 1.f, 1.f, 1.f } };
		const VkImageSubresourceRange r { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
		VK.vkCmdClearColorImage(cmd(), dummy.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &r);
		transition(dummy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		ensureABuffer(640, 480);
		submit();

		cache.upload = [this](vnba::Texture& t, const vnba::Decoded& d) { uploadTexture(t, d); };
		cache.release = [this](vnba::Texture& t) { releaseTex(t); };
		updatePalette = true;
		updateFogTable = true;
		vnba_renderer_per_pixel = true;
		NOTICE_LOG(RENDERER, "VNBA renderer (Vulkan, %s)", props.deviceName);
		return true;
	}

	void Term() override
	{
		vnba_renderer_per_pixel = false;
		if (active == this)
			active = nullptr;
		if (!vma)
			return;
		VK.vkDeviceWaitIdle(host->device);
		cache.clear();
		for (auto& d : pendingDeletes) d();
		pendingDeletes.clear();
		for (Slot& s : slots) {	// first everything waiting (it may wait on any slot's fence)
			for (auto& d : s.deletes) d();
			s.deletes.clear();
		}
		for (Slot& s : slots) {
			destroyBuffer(s.ring);
			VK.vkDestroyDescriptorPool(host->device, s.dpool, nullptr);
			VK.vkDestroyFence(host->device, s.fence, nullptr);
			VK.vkDestroyCommandPool(host->device, s.pool, nullptr);
		}
		for (auto& d : pendingDeletes) d();	// those queued by the slots' own deletes
		pendingDeletes.clear();
		for (Image *im : texSlots)
			if (im) { destroyImageNow(*im); delete im; }
		texSlots.clear();
		Image *imgs[] = { &dummy, &palImg, &heads, &output, &main.color, &main.depth, &rtt.color, &rtt.depth, &rttRead };
		destroyBuffer(rttBuf);
		for (Image *im : imgs) destroyImageNow(*im);
		destroyBuffer(nodeBuf);
		destroyBuffer(counterBuf);
		for (auto& [k, s] : samplers) VK.vkDestroySampler(host->device, s, nullptr);
		samplers.clear();
		VK.vkDestroySampler(host->device, palSampler, nullptr);
		for (VkPipeline& p : pTransFast)
			if (p) { VK.vkDestroyPipeline(host->device, p, nullptr); p = VK_NULL_HANDLE; }
		VkPipeline ps[] = { pOpaque, pTrans, pModvol, pTrModvol, pColor, pResolve };
		for (VkPipeline p : ps) if (p) VK.vkDestroyPipeline(host->device, p, nullptr);
		VK.vkDestroyPipelineLayout(host->device, layout, nullptr);
		VK.vkDestroyDescriptorSetLayout(host->device, setLayout0, nullptr);
		VK.vkDestroyDescriptorSetLayout(host->device, setLayout1, nullptr);
		vmaDestroyAllocator(vma);
		vma = nullptr;
	}

	void Process(TA_context *taCtx) override
	{
		if (resetTextureCache) {
			cache.clear();
			resetTextureCache = false;
		}
		cache.newFrame();
		ctx = &taCtx->rend;
		const vnba::TextureGetter getTex = [this](TSP tsp, TCW tcw, int area) { return GetTexture(tsp, tcw, area); };
		vnba::taParse(taCtx, getTex);
	}

	BaseTextureCacheData *GetTexture(TSP tsp, TCW tcw, int area) override
	{
		return reinterpret_cast<BaseTextureCacheData *>(cache.get(tsp, tcw, area));
	}

	bool Render() override
	{
		if (!ctx)
			return false;
		updateTables();
		const bool isRtt = ctx->isRTT;
		const int w = ctx->framebufferWidth, h = ctx->framebufferHeight;
		if (w <= 0 || h <= 0)
			return false;
		view.calc(ctx, w, h);
		Target& t = isRtt ? rtt : main;
		ensureTarget(t, w, h);
		ensureABuffer(w, h);

		// geometry for this render
		u8 *p;
		const size_t vb = ctx->verts.size() * sizeof(Vertex), ib = ctx->idx.size() * sizeof(u32), mb = ctx->modtrig.size() * sizeof(ModTriangle);
		const VkDeviceSize off = alloc(std::max<size_t>(vb + ib + mb, 16) + 512, &p);
		vtxOffset = off;
		memcpy(p, ctx->verts.data(), vb);
		idxOffset = (off + vb + 255) & ~(VkDeviceSize)255;
		memcpy(p + (idxOffset - off), ctx->idx.data(), ib);
		mvOffset = (idxOffset + ib + 255) & ~(VkDeviceSize)255;
		if (mb) memcpy(p + (mvOffset - off), ctx->modtrig.data(), mb);
		frameBuf = ringBuffer();
		frameDescriptors(t.color);
		if (frameBuf != ringBuffer()) {	// the upload buffer grew for the constants: copy the geometry again
			const VkDeviceSize off2 = alloc(std::max<size_t>(vb + ib + mb, 16) + 512, &p);
			vtxOffset = off2;
			memcpy(p, ctx->verts.data(), vb);
			idxOffset = (off2 + vb + 255) & ~(VkDeviceSize)255;
			memcpy(p + (idxOffset - off2), ctx->idx.data(), ib);
			mvOffset = (idxOffset + ib + 255) & ~(VkDeviceSize)255;
			if (mb) memcpy(p + (mvOffset - off2), ctx->modtrig.data(), mb);
			frameBuf = ringBuffer();
			frameDescriptors(t.color);
		}
		drawScene(t);

		if (isRtt && config::RenderToTextureBuffer) {
			// the game reads its render to texture back: the picture goes into VRAM (waits for the GPU)
			if (!rttRead.img || rttRead.w != (u32)w || rttRead.h != (u32)h) {
				destroyImageLater(rttRead);
				createImage(rttRead, w, h, 1, kColorFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
			}
			const VkDeviceSize bytes = (VkDeviceSize)w * h * 4;
			if (rttBuf.size < bytes) {
				destroyBufferLater(rttBuf);
				VkBufferCreateInfo bi { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
				bi.size = bytes;
				bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
				VmaAllocationCreateInfo ai {};
				ai.usage = VMA_MEMORY_USAGE_AUTO;
				ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
				VmaAllocationInfo info {};
				if (vmaCreateBuffer(vma, &bi, &ai, &rttBuf.buf, &rttBuf.mem, &info) == VK_SUCCESS) {
					rttBuf.map = (u8 *)info.pMappedData;
					rttBuf.size = bytes;
				}
			}
			resolve(t, rttRead, w, h);
			if (rttBuf.map) {
				transition(rttRead, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
				VkBufferImageCopy r {};
				r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
				r.imageExtent = { (u32)w, (u32)h, 1 };
				VK.vkCmdCopyImageToBuffer(cmd(), rttRead.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rttBuf.buf, 1, &r);
				VkMemoryBarrier mb { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
				mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
				VK.vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
				const int done = cur;
				submit();
				VK.vkWaitForFences(host->device, 1, &slots[done].fence, VK_TRUE, UINT64_MAX);
				vmaInvalidateAllocation(vma, rttBuf.mem, 0, VK_WHOLE_SIZE);
				vnba::writeRenderToVram(*ctx, (const u32 *)rttBuf.map, w, h);
			}
		}
		else if (isRtt) {
			// the picture stays on the GPU as the texture at the destination address
			int pw, ph;
			vnba::pvrFramebufferSize(*ctx, pw, ph);
			const u32 addr = ctx->fb_W_SOF1 & VRAM_MASK;
			vnba::Texture *tex = cache.getRTT(addr, ctx->fb_W_CTRL.fb_packmode, pw, ph);
			releaseTex(*tex);
			Image *im = new Image();
			createImage(*im, w, h, 1, kColorFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
			resolve(t, *im, w, h);
			tex->gpuId = newTexSlot(im);
			tex->width = w;
			tex->height = h;
		}
		else {
			ensureOutput(w, h);
			resolve(t, output, w, h);
			outW = w; outH = h;
			frameRendered = true;
		}
		submit();
		cache.cleanup();
		return !isRtt;
	}

	void RenderFramebuffer(const FramebufferInfo& info) override
	{
		// the game drew the picture directly into the frame buffer (boot screens): show it
		std::vector<u32> pixels;
		int w, h;
		vnba::readFramebuffer(info, pixels, w, h);
		if (w <= 0 || h <= 0)
			return;
		ensureOutput(w, h);
		transition(output, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		if (info.fb_r_ctrl.fb_enable == 0 || info.vo_control.blank_video == 1) {
			VkClearColorValue c { { info.vo_border_col.red(), info.vo_border_col.green(), info.vo_border_col.blue(), 1.f } };
			const VkImageSubresourceRange r { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			VK.vkCmdClearColorImage(cmd(), output.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &r);
		}
		else {
			u8 *p;
			const VkDeviceSize off = alloc(pixels.size() * 4, &p);
			memcpy(p, pixels.data(), pixels.size() * 4);
			VkBufferImageCopy r {};
			r.bufferOffset = off;
			r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			r.imageExtent = { (u32)w, (u32)h, 1 };
			VK.vkCmdCopyBufferToImage(cmd(), ringBuffer(), output.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
		}
		transition(output, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
		outW = w; outH = h;
		submit();
		frameRendered = true;
	}

	bool Present() override
	{
		const bool r = frameRendered;
		frameRendered = false;
		return r;
	}
};

} // namespace

bool vnba_use_vulkan() { return host != nullptr; }

Renderer *rend_VnbaVK()
{
	active = new VnbaVkRenderer();
	return active;
}

extern "C" void vnba_vk_set_host(const VnbaVkHost *h) { host = h; }

extern "C" VkImageView vnba_vk_frame(uint32_t *imageW, uint32_t *imageH, uint32_t *w, uint32_t *h)
{
	*imageW = *imageH = *w = *h = 0;
	return active ? active->frame(imageW, imageH, w, h) : VK_NULL_HANDLE;
}
