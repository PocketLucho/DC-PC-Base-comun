// VIRTUA NBA - RECOMP: tile accelerator input and display list contexts (phase 2, milestone 6,
// video). Replaces Flycast's hw/pvr/ta.cpp and ta_ctx.cpp when VNBA_OWN_VIDEO is on.
//
// The program sends the TA 32-byte parameters (store queues, DMA channel 2 or the sort DMA):
// global parameters (polygon / sprite / modifier volume headers, user tile clip, object list
// set, end of list) and vertex parameters. Some are 64 bytes, sent as two halves, so the TA
// input has a small state machine to tell a parameter from the second half of the previous
// one. The emulator does not build the hardware object lists: it stores the raw parameters in
// a context (keyed by the object list address the frame's region array will point to) and the
// renderer decodes them when the frame is rendered (vnba_ta.cpp). What the hardware does
// that the program can see is emulated here: the "end of list" interrupts per list type, the
// state reset, and the object list pointers written into each tile's first block.
//
// Contexts: one per TA list address in use (a few: the game double-buffers its lists, and
// renders to texture), recycled after 60 unused frames. STARTRENDER takes the contexts its
// region array names out of the list and queues them for the renderer.
#include "types.h"
#include "hw/pvr/ta.h"
#include "hw/pvr/ta_ctx.h"
#include "hw/pvr/pvr_mem.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/pvr/spg.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/holly/holly_intc.h"
#include "cfg/option.h"
#include "stdclass.h"
#include "serialize.h"
#include <cstring>
#include <mutex>
#include <vector>

extern u32 fskip;

// ---- input state machine ----

namespace {

enum State : u8 {
	Idle,			// expecting a global parameter
	PolyV32,		// in a polygon list, 32-byte vertices
	PolyV64,		// 64-byte vertices
	ModVol,			// in a modifier volume list (64-byte triangles)
	PolyHeader2V32,	// second half of a 64-byte polygon header, then 32-byte vertices
	PolyHeader2V64,	// same, then 64-byte vertices
	PolyV64Half2,	// second half of a 64-byte vertex
	ModVolHalf2,	// second half of a modifier volume triangle
};

enum ParamType : u32 {
	EndOfList = 0, UserTileClip = 1, ObjectListSet = 2,
	PolyOrModVol = 4, Sprite = 5, VertexParam = 7,
};

const HollyInterruptID kListEnd[5] = {
	holly_OPAQUE, holly_OPAQUEMOD, holly_TRANS, holly_TRANSMOD, holly_PUNCHTHRU
};

// the vertex format and header size a polygon's obj_ctrl selects
bool polygonVertex64(u32 objCtrl)
{
	PCW pcw;
	pcw.full = 0;
	pcw.obj_ctrl = objCtrl;
	const u32 uid = TaTypeLut::instance().table[pcw.obj_ctrl];
	const u32 vt = uid & 0x7f;
	return vt == 5 || vt == 6 || vt == 11 || vt == 12 || vt == 13 || vt == 14;
}

bool polygonHeader64(u32 objCtrl)
{
	return TaTypeLut::instance().table[objCtrl & 0xff] >> 31;
}

// next state for a parameter, from a state where it is part of the current list (no list
// change). Returns false where the parameter has to start or end a list (from Idle, or the end
// of a list).
State next(State st, u32 paraType, u32 objCtrl, bool& handle)
{
	handle = false;
	switch (st)
	{
	case PolyHeader2V32: return PolyV32;	// whatever follows is the second half
	case PolyHeader2V64: return PolyV64;
	case PolyV64Half2: return PolyV64;
	case ModVolHalf2: return ModVol;
	default: break;
	}
	switch (paraType)
	{
	case EndOfList:
		handle = true;
		return Idle;
	case UserTileClip:
	case ObjectListSet:
		return st;
	case PolyOrModVol:
		if (st == Idle) {
			handle = true;
			return Idle;
		}
		if (st == ModVol)
			return ModVol;
		{
			// obj_ctrl bits 1-0 (UV size, Gouraud) do not change the sizes
			const u32 oc = objCtrl & ~3u;
			const bool v64 = polygonVertex64(oc);
			if (polygonHeader64(oc))
				return v64 ? PolyHeader2V64 : PolyHeader2V32;
			return v64 ? PolyV64 : PolyV32;
		}
	case Sprite:
		if (st == Idle) {
			handle = true;
			return Idle;
		}
		if (st == ModVol)
			return st;
		return PolyV64;		// sprites are 64-byte quads
	case VertexParam:
		if (st == PolyV32 || st == Idle)
			return st;
		return st == PolyV64 ? PolyV64Half2 : ModVolHalf2;
	default:	// 3, 6: reserved, ignored
		return st;
	}
}

} // namespace

u8 ta_fsm[2049];		// [2048]: the current state (saved in states with this layout)
u32 ta_fsm_cl = 7;		// current list type (7: none)
u32 taRenderPass;		// render pass being built (TA_LIST_CONT)
#define taState (ta_fsm[2048])

TA_context *ta_ctx;		// context receiving TA data
tad_context ta_tad;

namespace {

void receive(const SQBuffer *data)
{
	if (ta_ctx == nullptr)
		return;		// data before TA_LIST_INIT
	if (ta_tad.End() - ta_tad.thd_root >= (ptrdiff_t)TA_DATA_SIZE) {
		asic_RaiseInterrupt(holly_MATR_NOMEM);
		return;
	}
	memcpy(ta_tad.thd_data, data, 32);
	ta_tad.thd_data += 32;

	PCW pcw = *(const PCW *)data;
	bool handle;
	State st = next((State)taState, pcw.ParaType, pcw.obj_ctrl, handle);
	if (handle)
	{
		// a list starts or ends
		if (ta_fsm_cl == 7)
			ta_fsm_cl = pcw.ListType;
		if (pcw.ParaType == EndOfList) {
			if (ta_fsm_cl < 5)
				asic_RaiseInterrupt(kListEnd[ta_fsm_cl]);
			ta_fsm_cl = 7;
			st = Idle;
		}
		else {
			// polygon/modifier volume header or sprite starting a list: decoded as part of it
			const State list = pcw.ParaType == Sprite || !IsModVolList(ta_fsm_cl) ? PolyV32 : ModVol;
			bool unused;
			st = next(list, pcw.ParaType, pcw.obj_ctrl, unused);
		}
	}
	taState = st;
}

// The TA writes each tile's object list pointer in its first object block. Only the first
// list in the region array is marked (enough for programs that check it).
u32 blockSize(int n)
{
	return n == 0 ? 0 : 16 << n;
}

void markObjectListBlocks(int pass)
{
	u32 addr, tileSize;
	getRegionTileAddrAndSize(addr, tileSize);
	addr += tileSize * pass;
	const bool emptyOpaque = (pvr_read32p<u32>(addr + 4) & 0x80000000) != 0;

	addr = TA_OL_BASE;
	const int tiles = (TA_GLOB_TILE_CLIP.tile_y_num + 1) * (TA_GLOB_TILE_CLIP.tile_x_num + 1);
	u32 opb = blockSize(TA_ALLOC_CTRL & 3);
	if (emptyOpaque)
		addr += opb * tiles;
	if (opb == 0 || emptyOpaque)
	{
		addr += blockSize((TA_ALLOC_CTRL >> 4) & 3) * tiles;	// opaque modifier volumes
		opb = blockSize((TA_ALLOC_CTRL >> 8) & 3);				// translucent
		if (opb == 0)
		{
			addr += blockSize((TA_ALLOC_CTRL >> 12) & 3) * tiles;
			opb = blockSize((TA_ALLOC_CTRL >> 16) & 3);			// punch-through
			if (opb == 0)
				return;
		}
	}
	for (u32 y = 0; y <= TA_GLOB_TILE_CLIP.tile_y_num; y++)
		for (u32 x = 0; x <= TA_GLOB_TILE_CLIP.tile_x_num; x++) {
			pvr_write32p(addr, TA_OL_BASE);
			addr += opb;
		}
}

// debugging: VNBA_TA_LOG=<file> records the TA input (block, frame, 32 bytes), frames
// VNBA_TA_LOG_FROM..VNBA_TA_LOG_TO
void logInput(const SQBuffer *data, u32 count, u32 source)
{
	static FILE *log;
	static int logState;
	if (logState == 0)
		logState = (log = getenv("VNBA_TA_LOG") ? fopen(getenv("VNBA_TA_LOG"), "wb") : nullptr) ? 1 : 2;
	if (logState != 1)
		return;
	static long long from = getenv("VNBA_TA_LOG_FROM") ? atoll(getenv("VNBA_TA_LOG_FROM")) : 0;
	static long long to = getenv("VNBA_TA_LOG_TO") ? atoll(getenv("VNBA_TA_LOG_TO")) : 1LL << 40;
	if ((long long)FrameCount < from || (long long)FrameCount > to)
		return;
	for (u32 i = 0; i < count; i++) {
		fwrite(&source, 4, 1, log);
		fwrite(&FrameCount, 4, 1, log);
		fwrite(&data[i], 32, 1, log);
	}
}

} // namespace

void ta_vtx_ListInit(bool continuation)
{
	taRenderPass = continuation ? taRenderPass + 1 : 0;
	SetCurrentTARC(TA_OL_BASE);
	ta_tad.ClearPartial();
	markObjectListBlocks(taRenderPass);
	taState = Idle;
	ta_fsm_cl = 7;
}

void ta_vtx_SoftReset()
{
	taState = Idle;
}

extern u32 aot_cur_block;

void DYNACALL ta_vtx_data32(const SQBuffer *data)
{
	logInput(data, 1, aot_cur_block);
	receive(data);
}

void ta_vtx_data(const SQBuffer *data, u32 count)
{
	logInput(data, count, 0xFFFFFFFF);
	for (u32 i = 0; i < count; i++)
		receive(&data[i]);
}

// ---- polygon type table ----
// For each obj_ctrl byte: the vertex data type (0-14, bits 6-0), the header type (bits 14-8)
// and whether the header is 32 or 64 bytes (bits 31-30: SZ32 / SZ64).

u32 TaTypeLut::poly_data_type_id(PCW pcw)
{
	if (pcw.Texture)
	{
		if (pcw.Volume == 0) {
			if (pcw.Col_Type == 0)
				return pcw.UV_16bit ? 4 : 3;		// packed color
			if (pcw.Col_Type == 1)
				return pcw.UV_16bit ? 6 : 5;		// floating color
			return pcw.UV_16bit ? 8 : 7;			// intensity
		}
		if (pcw.Col_Type == 0)
			return pcw.UV_16bit ? 12 : 11;			// two volumes, packed
		if (pcw.Col_Type == 1)
			return INVALID_TYPE;
		return pcw.UV_16bit ? 14 : 13;				// two volumes, intensity
	}
	if (pcw.Volume == 0)
		return pcw.Col_Type == 0 ? 0 : pcw.Col_Type == 1 ? 1 : 2;
	if (pcw.Col_Type == 0)
		return 9;
	if (pcw.Col_Type == 1)
		return INVALID_TYPE;
	return 10;
}

u32 TaTypeLut::poly_header_type_size(PCW pcw)
{
	if (pcw.Volume == 0)
	{
		if (pcw.Col_Type == 2 && pcw.Texture && pcw.Offset)
			return 2 | 0x80;		// type 2, 64 bytes
		if (pcw.Col_Type == 2)
			return 1;
		return 0;
	}
	if (pcw.Col_Type == 0 || pcw.Col_Type == 3)
		return 3;
	if (pcw.Col_Type == 2)
		return 4 | 0x80;
	return INVALID_TYPE;
}

TaTypeLut::TaTypeLut()
{
	for (int i = 0; i < 256; i++)
	{
		PCW pcw;
		pcw.obj_ctrl = i;
		u32 rv = poly_data_type_id(pcw);
		const u32 type = poly_header_type_size(pcw);
		rv |= ((type & 0x80) ? SZ64 : SZ32) << 30;
		rv |= (type & 0x7F) << 8;
		table[i] = rv;
	}
}

// ---- contexts ----

namespace {

int renderCount;
TA_context *queued;				// the render waiting for (or in) the renderer
cResetEvent frameFinished;
std::mutex poolMutex;
std::vector<TA_context *> pool;	// free contexts
std::vector<TA_context *> contexts;	// contexts holding lists

void recycle(TA_context *ctx)
{
	if (ctx->nextContext != nullptr)
		recycle(ctx->nextContext);
	std::lock_guard<std::mutex> _(poolMutex);
	if (pool.size() > 3)
		delete ctx;
	else {
		ctx->Reset();
		pool.push_back(ctx);
	}
}

TA_context *find(u32 addr, bool create)
{
	TA_context *stale = nullptr;
	for (TA_context *ctx : contexts)
	{
		if (ctx->Address == addr) {
			ctx->lastFrameUsed = FrameCount;
			return ctx;
		}
		if (FrameCount - ctx->lastFrameUsed > 60)
			stale = ctx;
	}
	if (!create)
		return nullptr;
	TA_context *ctx;
	if (stale != nullptr) {
		ctx = stale;
		ctx->Reset();
	}
	else {
		ctx = tactx_Alloc();
		contexts.push_back(ctx);
	}
	ctx->Address = addr;
	ctx->lastFrameUsed = FrameCount;
	return ctx;
}

} // namespace

TA_context *tactx_Alloc()
{
	TA_context *ctx = nullptr;
	{
		std::lock_guard<std::mutex> _(poolMutex);
		if (!pool.empty()) {
			ctx = pool.back();
			pool.pop_back();
		}
	}
	if (ctx == nullptr) {
		ctx = new TA_context();
		ctx->Alloc();
	}
	return ctx;
}

// selects the context TA data goes to (TACTX_NONE: none, saving the current one's position)
void SetCurrentTARC(u32 addr)
{
	if (addr != TACTX_NONE)
	{
		if (ta_ctx != nullptr)
			SetCurrentTARC(TACTX_NONE);
		ta_ctx = find(addr, true);
		ta_tad = ta_ctx->tad;
	}
	else
	{
		verify(ta_ctx != nullptr);
		ta_ctx->tad = ta_tad;
		ta_ctx = nullptr;
		ta_tad.Reset(nullptr);
	}
}

TA_context *tactx_Pop(u32 addr)
{
	for (size_t i = 0; i < contexts.size(); i++)
	{
		if (contexts[i]->Address == addr)
		{
			TA_context *ctx = contexts[i];
			if (ta_ctx == ctx)
				SetCurrentTARC(TACTX_NONE);
			contexts.erase(contexts.begin() + i);
			return ctx;
		}
	}
	return nullptr;
}

void tactx_Term()
{
	if (ta_ctx != nullptr)
		SetCurrentTARC(TACTX_NONE);
	for (TA_context *ctx : contexts)
		delete ctx;
	contexts.clear();
	std::lock_guard<std::mutex> _(poolMutex);
	for (TA_context *ctx : pool)
		delete ctx;
	pool.clear();
}

// hands a render to the renderer; false if the frame is skipped (its context is freed)
bool QueueRender(TA_context *ctx)
{
	verify(ctx != nullptr);
	bool skip = !rend_is_enabled();
	if (!skip)
	{
		renderCount++;
		if (renderCount % (config::SkipFrame + 1) != 0)
			skip = true;
		else if (config::ThreadedRendering && queued != nullptr
				&& (config::AutoSkipFrame == 0 || (config::AutoSkipFrame == 1 && SH4FastEnough)))
			frameFinished.Wait();	// renderer still busy: wait instead of dropping the frame
	}
	if (skip || queued != nullptr)
	{
		recycle(ctx);
		if (rend_is_enabled())
			fskip++;
		return false;
	}
	rend_disable_rollback();
	frameFinished.Reset();
	queued = ctx;
	return true;
}

TA_context *DequeueRender()
{
	if (queued != nullptr)
		FrameCount++;
	return queued;
}

void FinishRender(TA_context *ctx)
{
	if (ctx != nullptr) {
		verify(queued == ctx);
		queued = nullptr;
		recycle(ctx);
	}
	frameFinished.Set();
}

// ---- save states (Flycast's layout) ----

namespace {

constexpr u32 kNoContext = ~0u;

void saveContext(Serializer& ser, const TA_context *ctx)
{
	if (ser.dryrun()) {
		ser.skip(4 + 4 + TA_DATA_SIZE);
		return;
	}
	if (ctx == nullptr) {
		ser << kNoContext;
		return;
	}
	ser << ctx->Address;
	const tad_context& tad = ctx == ta_ctx ? ta_tad : ctx->tad;
	const u32 size = tad.thd_data - tad.thd_root;
	ser << size;
	ser.serialize(tad.thd_root, size);
}

void loadContext(Deserializer& deser)
{
	u32 address;
	deser >> address;
	if (address == kNoContext)
		return;
	u32 size;
	deser >> size;
	if (size > TA_DATA_SIZE)
		throw Deserializer::Exception("Invalid TA context size");
	tad_context& tad = find(address, true)->tad;
	deser.deserialize(tad.thd_root, size);
	tad.thd_data = tad.thd_root + size;
}

} // namespace

void SerializeTAContext(Serializer& ser)
{
	ser << (u32)contexts.size();
	int current = -1;
	for (size_t i = 0; i < contexts.size(); i++)
	{
		if (contexts[i] == ta_ctx)
			current = (int)i;
		saveContext(ser, contexts[i]);
	}
	ser << current;
}

void DeserializeTAContext(Deserializer& deser)
{
	if (ta_ctx != nullptr)
		SetCurrentTARC(TACTX_NONE);
	if (deser.version() < Deserializer::V26)
		throw Deserializer::Exception("VNBA: save state too old");
	u32 count;
	deser >> count;
	for (TA_context *ctx : contexts)
		recycle(ctx);
	contexts.clear();
	for (u32 i = 0; i < count; i++)
		loadContext(deser);
	int current;
	deser >> current;
	if (current >= 0 && current < (int)contexts.size())
		SetCurrentTARC(contexts[current]->Address);
}
