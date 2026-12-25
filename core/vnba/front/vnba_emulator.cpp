// VIRTUA NBA - RECOMP: emulator lifecycle and save states (phase 2, milestone 6). Replaces
// Flycast's core/emulator.cpp, nullDC.cpp and serialize.cpp in the project's runtime.
//
// Lifecycle: init (the board's parts, in the same order as before: the scheduler events they
// register are numbered in that order, which decides which of two simultaneous events runs
// first), load (NAOMI memory map, reset, ROM and BIOS, backup RAM, the MIE and its EEPROM), then
// start / run / stop. Without threaded rendering the CPU runs in the frontend's thread until a
// frame is presented (vblank stops it); with it, in its own thread, the renderer in the
// frontend's.
//
// Save states keep Flycast's layout (V59), so states, the boot snapshot and the previous
// versions' saves stay compatible: the sections of Dreamcast parts that are not here any more
// (GD-ROM drive, modem, disc image, HLE BIOS, achievements) are written with the bytes those
// parts always wrote on a NAOMI, and skipped when loading.
#include "types.h"
#include "emulator.h"
#include "serialize.h"
#include "cfg/option.h"
#include "hw/aica/aica_if.h"
#include "hw/flashrom/nvmem.h"
#include "hw/holly/sb.h"
#include "hw/maple/maple_cfg.h"
#include "hw/maple/maple_devs.h"
#include "hw/mem/addrspace.h"
#include "hw/naomi/naomi.h"
#include "hw/naomi/naomi_cart.h"
#include "hw/pvr/pvr.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/sh4/modules/mmu.h"
#include "hw/sh4/dyna/blockmanager.h"
#include "audio/audiostream.h"
#include "vnba_front.h"
#include "vnba_loader.h"
#include "vnba/dc/vnba_dc.h"
#include "vnba/game/vnba_game.h"
#include <algorithm>
#include <cstring>

settings_t settings;
Emulator emu;

bool aot_executor_enabled();
Sh4Executor *Get_Sh4AotExecutor();
#if FEAT_SHREC != DYNAREC_NONE
Sh4Executor *Get_Sh4Recompiler();
#endif

namespace {

void setPlatform(int platform)
{
	if (platform == DC_PLATFORM_NAOMI) {
		settings.platform.ram_size = 32_MB;
		settings.platform.vram_size = 16_MB;
		settings.platform.aram_size = 8_MB;
		settings.platform.bios_size = 2_MB;
		settings.platform.flash_size = 32_KB;	// battery-backed RAM
	}
	else if (platform == DC_PLATFORM_ATOMISWAVE) {
		settings.platform.ram_size = 16_MB;
		settings.platform.vram_size = 8_MB;
		settings.platform.aram_size = 2_MB;
		settings.platform.bios_size = 128_KB;	// flash: boot code + board settings
		settings.platform.flash_size = 128_KB;	// SRAM
	}
	else {
		// before a game is loaded (as Flycast starts: a Dreamcast)
		settings.platform.ram_size = 16_MB;
		settings.platform.vram_size = 8_MB;
		settings.platform.aram_size = 2_MB;
		settings.platform.bios_size = 2_MB;
		settings.platform.flash_size = 128_KB;
	}
	settings.platform.system = platform;
	settings.platform.ram_mask = settings.platform.ram_size - 1;
	settings.platform.vram_mask = settings.platform.vram_size - 1;
	settings.platform.aram_mask = settings.platform.aram_size - 1;
	addrspace::initMappings();
}

std::string fileNameOf(const std::string& path)
{
	const size_t slash = path.find_last_of("/\\");
	return slash == std::string::npos ? path : path.substr(slash + 1);
}

} // namespace

void Emulator::init()
{
	if (state != Uninitialized)
		return;
	setPlatform(DC_PLATFORM_DREAMCAST);
	pvr::init();
	aica::init();
	mem_Init();
#if FEAT_SHREC != DYNAREC_NONE
	recompiler = Get_Sh4Recompiler();
	recompiler->Init();
#endif
	interpreter = aot_executor_enabled() ? Get_Sh4AotExecutor() : Get_Sh4Interpreter();
	interpreter->Init();
	state = Init;
}

Sh4Executor *Emulator::getSh4Executor()
{
#if FEAT_SHREC != DYNAREC_NONE
	// the builder without a boot snapshot runs the BIOS on Flycast's dynarec
	if (config::DynarecEnabled && !aot_executor_enabled())
		return recompiler;
#endif
	return interpreter;
}

void Emulator::dc_reset(bool hard)
{
	sh4_sched_reset(hard);
	pvr::reset(hard);
	aica::reset(hard);
	getSh4Executor()->Reset(true);
	mem_Reset(hard);
}

void Emulator::loadGame(const char *path, LoadProgress *)
{
	init();
	try {
		settings.content.path = path != nullptr ? path : "";
		settings.content.fileName = fileNameOf(settings.content.path);
		const vnba::game::Board board = vnba::game::profile().board;
		setPlatform(board == vnba::game::Board::Atomiswave ? DC_PLATFORM_ATOMISWAVE
				: board == vnba::game::Board::Dreamcast ? DC_PLATFORM_DREAMCAST : DC_PLATFORM_NAOMI);
		mem_map_default();
		dc_reset(true);
		mcfg_DestroyDevices();
		if (board == vnba::game::Board::Dreamcast)
			vnba::dc::load(settings.content.path);	// the disc, the BIOS calls, the controller and its card
		else {
			vnba::loader::load(settings.content.path, vnba::front::dataDir());
			nvmem::loadFiles();
			mcfg_CreateDevices();
			vnba::loader::configureEeprom(EEPROM);
		}
		settings.input.fastForwardMode = false;
		EventManager::event(Event::Start);
		state = Loaded;
	} catch (...) {
		state = Error;
		throw;
	}
}

void Emulator::runInternal()
{
	runner.init();
	try {
		do {
			resetRequested = false;
			getSh4Executor()->Run();
			if (resetRequested) {
				nvmem::saveFiles();
				dc_reset(false);
				if (!restartCpu())
					resetRequested = false;
			}
		} while (resetRequested);
	} catch (...) {
		runner.term();
		throw;
	}
}

void Emulator::unloadGame()
{
	try {
		stop();
	} catch (...) { }
	if (state == Loaded || state == Error)
	{
		try {
			dc_reset(true);
		} catch (const FlycastException& e) {
			ERROR_LOG(COMMON, "%s", e.what());
		}
		mcfg_DestroyDevices(true);
		vnba::dc::unload();
		vnba::loader::unload();
		settings.content.reset();
		settings.platform.system = DC_PLATFORM_DREAMCAST;
		state = Init;
		EventManager::event(Event::Terminate);
	}
}

void Emulator::term()
{
	unloadGame();
	if (state == Init)
	{
		if (interpreter != nullptr) {
			interpreter->Term();
			delete interpreter;
			interpreter = nullptr;
		}
		if (recompiler != nullptr) {
			recompiler->Term();
			delete recompiler;
			recompiler = nullptr;
		}
		aica::term();
		pvr::term();
		mem_Term();
		state = Terminated;
	}
	addrspace::release();
}

void Emulator::stop()
{
	if (state != Running)
		return;
	{
		const std::lock_guard<std::mutex> _(mutex);
		state = Loaded;
		getSh4Executor()->Stop();
	}
	if (config::ThreadedRendering)
	{
		rend_cancel_emu_wait();
		checkStatus(true);
	}
	else
		TermAudio();
	nvmem::saveFiles();
	EventManager::event(Event::Pause);
}

void Emulator::requestReset()
{
	resetRequested = true;
	getSh4Executor()->Stop();
}

void Emulator::loadstate(Deserializer& deser)
{
	mmu_flush_table();
#if FEAT_SHREC != DYNAREC_NONE
	bm_Reset();
#endif
	dc_deserialize(deser);
	mmu_set_state();
	getSh4Executor()->ResetCache();
	EventManager::event(Event::LoadState);
}

void Emulator::setNetworkState(bool) {}	// no network play

void Emulator::run()
{
	verify(state == Running);
	startTime = sh4_sched_now64();
	getSh4Executor()->Start();
	try {
		runInternal();
	} catch (const std::exception& e) {
		ERROR_LOG(COMMON, "Exception: %s", e.what());
		state = Error;
		getSh4Executor()->Stop();
		EventManager::event(Event::Pause);
		throw;
	}
}

void Emulator::start()
{
	if (state == Running)
		return;
	if (state != Loaded) {
		WARN_LOG(COMMON, "Unexpected emu state %d", state);
		return;
	}
	state = Running;
	SetMemoryHandlers();
	if (config::ThreadedRendering)
	{
		const std::lock_guard<std::mutex> lock(mutex);
		getSh4Executor()->Start();
		threadResult = std::async(std::launch::async, [this] {
			ThreadName _("VNBA-emu");
			InitAudio();
			try {
				while (state == Running) {
					startTime = sh4_sched_now64();
					runInternal();
				}
				TermAudio();
			} catch (...) {
				getSh4Executor()->Stop();
				TermAudio();
				throw;
			}
		});
	}
	else
	{
		stopRequested = false;
		InitAudio();
	}
	EventManager::event(Event::Resume);
}

bool Emulator::checkStatus(bool wait)
{
	try {
		std::unique_lock<std::mutex> lock(mutex);
		if (threadResult.valid())
		{
			auto result = threadResult;
			lock.unlock();
			if (wait)
				result.wait();
			else if (result.wait_for(std::chrono::seconds(0)) == std::future_status::timeout)
				return true;
			result.get();
		}
		return false;
	} catch (...) {
		EventManager::event(Event::Pause);
		state = Error;
		throw;
	}
}

bool Emulator::render()
{
	if (!config::ThreadedRendering)
	{
		if (stopRequested) {
			stopRequested = false;
			TermAudio();
			nvmem::saveFiles();
			EventManager::event(Event::Pause);
			return false;
		}
		if (state != Running)
			return false;
		run();
		return true;
	}
	if (!checkStatus())
		return false;
	if (state != Running)
		return false;
	return rend_single_frame(true);
}

void Emulator::vblank()
{
	EventManager::event(Event::VBlank);
	runner.execTasks();
	// without threaded rendering, a frame ends at vblank (unless it is late: then at the next)
	if (!config::VblankPacing && sh4_sched_now64() - startTime <= 50_sh4ms)
		return;
	if (!config::ThreadedRendering)
		getSh4Executor()->Stop();
}

bool Emulator::restartCpu()
{
	const std::lock_guard<std::mutex> _(mutex);
	if (state != Running)
		return false;
	getSh4Executor()->Start();
	return true;
}

// ---- events ----

void EventManager::registerEvent(Event event, Callback callback, void *param)
{
	unregisterEvent(event, callback, param);
	callbacks[static_cast<size_t>(event)].push_back(std::make_pair(callback, param));
}

void EventManager::unregisterEvent(Event event, Callback callback, void *param)
{
	auto& v = callbacks[static_cast<size_t>(event)];
	auto it = std::find(v.begin(), v.end(), std::make_pair(callback, param));
	if (it != v.end())
		v.erase(it);
}

void EventManager::broadcastEvent(Event event)
{
	for (auto& [callback, param] : callbacks[static_cast<size_t>(event)])
		callback(event, param);
}

// ---- save states ----

namespace {

// a section of a Dreamcast part that is always the same on a NAOMI
struct FixedSection
{
	u32 size;
	std::vector<std::pair<u32, u8>> bytes;	// the non-zero bytes (offset, value)

	std::vector<u8> data() const {
		std::vector<u8> d(size, 0);
		for (const auto& [offset, value] : bytes)
			d[offset] = value;
		return d;
	}
	void write(Serializer& ser) const {
		const std::vector<u8> d = data();
		ser.serialize(d.data(), d.size());
	}
	void skip(Deserializer& deser) const {
		deser.skip(size);
	}
};

std::vector<std::pair<u32, u8>> run(u32 from, u32 to, u8 value)
{
	std::vector<std::pair<u32, u8>> v;
	for (u32 i = from; i <= to; i++)
		v.emplace_back(i, value);
	return v;
}

// GD-ROM drive interface (its scheduler slot, registers: the "drive ready" flag at 145)
const FixedSection kGdrom { 155, { { 145, 1 } } };
// "emulate BBA" off, then the modem (its socket handle: -1)
const FixedSection kBbaModem { 4158, run(5, 12, 0xff) };
// disc image: none (its handle: -1)
const FixedSection kDisc { 112, run(104, 111, 0xff) };
// HLE BIOS (no disc: -1, state 2) and achievements (no session: -1)
const FixedSection kReiosAchievements { 101, [] {
	auto v = run(0, 3, 0xff);
	v.emplace_back(4, 2);
	auto w = run(89, 96, 0xff);
	v.insert(v.end(), w.begin(), w.end());
	return v;
}() };

} // namespace

namespace vnba::naomi {
void serializeCart(Serializer& ser);
void deserializeCart(Deserializer& deser);
}

void dc_serialize(Serializer& ser)
{
	aica::serialize(ser);
	sb_serialize(ser);
	nvmem::serialize(ser);
	kGdrom.write(ser);
	mcfg_SerializeDevices(ser);
	pvr::serialize(ser);
	sh4::serialize(ser);
	kBbaModem.write(ser);
	sh4::serialize2(ser);
	kDisc.write(ser);
	naomi_Serialize(ser);
	ser << config::Broadcast.get();
	ser << config::Cable.get();
	ser << config::Region.get();
	if (vnba::loader::rom() != nullptr)
		vnba::naomi::serializeCart(ser);	// M2 ROM board (touchscreen, printer, hopper: none)
	if (settings.platform.isConsole())
		vnba::dc::serialize(ser);
	kReiosAchievements.write(ser);
}

void dc_deserialize(Deserializer& deser)
{
	if (deser.version() != Deserializer::Current)
		throw Deserializer::Exception("VNBA: save state from another version");
	aica::deserialize(deser);
	sb_deserialize(deser);
	nvmem::deserialize(deser);
	kGdrom.skip(deser);
	mcfg_DeserializeDevices(deser);
	pvr::deserialize(deser);
	sh4::deserialize(deser);
	kBbaModem.skip(deser);
	sh4::deserialize2(deser);
	kDisc.skip(deser);
	naomi_Deserialize(deser);
	int broadcast, cable, region;
	deser >> broadcast;
	deser >> cable;
	deser >> region;
	if (broadcast < 0 || broadcast > 4 || cable < 0 || cable > 3 || region < 0 || region > 3)
		throw Deserializer::Exception("Invalid broadcast, cable or region");
	config::Broadcast.get() = broadcast;
	config::Cable.get() = cable;
	config::Region.get() = region;
	if (vnba::loader::rom() != nullptr)
		vnba::naomi::deserializeCart(deser);
	if (settings.platform.isConsole())
		vnba::dc::deserialize(deser);
	kReiosAchievements.skip(deser);
	sh4_sched_ffts();
}

// a state starts with the format version (RetroArch may wrap it: its "MEM " section)
Deserializer::Deserializer(const void *data, size_t limit, bool rollback)
	: SerializeBase(limit, rollback), data((const u8 *)data)
{
	if (limit >= 8 && !memcmp(data, "RASTATE\001", 8))
	{
		const u8 *p = this->data + 8;
		limit -= 8;
		bool found = false;
		while (limit > 8)
		{
			const u8 *section = p;
			u32 sectionSize;
			memcpy(&sectionSize, &p[4], 4);
			p += 8;
			limit -= 8;
			if (!memcmp(section, "MEM ", 4)) {
				this->data = p;
				this->limit = sectionSize;
				found = true;
				break;
			}
			sectionSize = (sectionSize + 7) & ~7;
			if (limit < sectionSize)
				break;
			p += sectionSize;
			limit -= sectionSize;
		}
		if (!found)
			throw Exception("Can't find MEM section in RetroArch savestate");
	}
	deserialize(_version);
	if (_version < V16)
		throw Exception("Unsupported version");
	if (_version > Current)
		throw Exception("Version too recent");
}

Serializer::Serializer(void *data, size_t limit, bool rollback)
	: SerializeBase(limit, rollback), data((u8 *)data)
{
	Version v = Current;
	serialize(v);
}
