// NAOMI recompilation base: the Dreamcast's BIOS calls and GD-ROM drive, for games whose profile
// has Board::Dreamcast. The console is the NAOMI's sister (same SH-4, PowerVR2, AICA and Holly with
// half the memory), so the rest of the board is the base's.
//
// No BIOS image is needed: a game only uses the BIOS through a few entry points whose addresses are
// stored at 0x8C0000B0-E0 (system information, font, flash, GD-ROM, misc). Each points to a trap
// instruction (REIOS_OPCODE) that ends in reios_trap() below. At reset the disc's boot sectors
// (IP.BIN) and its program (1ST_READ.BIN) are put in RAM, as the BIOS leaves them, and IP.BIN's
// second bootstrap is entered, which jumps to the program at 0x8C010000.
//
//  - GD-ROM: the game asks the BIOS for sectors and polls the request; the data arrives over time
//    (~1.8 MB/s) through a scheduler event. CD audio goes to the AICA's external inputs.
//  - Flash (128 KB, <data>/dc_nvmem.bin, the file Flycast uses): the console's language and region,
//    from the game's options (Profile::dreamcast), and what the game stores.
//
// The syscalls' behaviour (state machine of the requests, results, register values left by the
// BIOS, flash layout) follows Flycast's core/reios and hw/flashrom (GPL v2, flyinghead and
// contributors, with parts from redream), and Lars Olsson's boot ROM documentation.
#include "vnba_dc.h"
#include "vnba_disc.h"
#include "cfg/option.h"
#include "hw/aica/aica.h"
#include "hw/aica/aica_if.h"
#include "hw/flashrom/flashrom.h"
#include "hw/flashrom/nvmem.h"
#include "hw/gdrom/gdrom_if.h"
#include "hw/holly/holly_intc.h"
#include "hw/holly/sb.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_mmr.h"
#include "hw/sh4/sh4_sched.h"
#include "reios/reios.h"
#include "serialize.h"
#include "stdclass.h"
#include "vnba/front/vnba_front.h"
#include "vnba/game/vnba_game.h"
#include <nowide/cstdio.hpp>
#include <algorithm>
#include <cstring>

namespace vnba::dc {
namespace {

std::unique_ptr<vnba::disc::Disc> disc;
u8 ip[2048];			// the disc's first sector: identification, name of the program file
std::string productId;
u32 bootFad, bootSize;	// the program file

const bool gdLog = getenv("VNBA_GD_LOG") != nullptr;	// tests

// ---------------------------------------------------------------------------------------------
// Flash: 128 KB. Factory settings at 0x1A000 (copy at 0x1A0A0); user settings at 0x1C000, a list of
// 64-byte blocks (header, blocks, allocation bitmap at the end), each with its number and a CRC
// ---------------------------------------------------------------------------------------------
constexpr u32 kFactory = 0x1a000, kUser = 0x1c000, kUserSize = 0x4000, kBlock = 64;
constexpr u32 kSysCfg = 5;		// the block with time, language, sound mode

struct Partition { u32 offset, size; };
const Partition kPartitions[5] = { { 0x1a000, 0x2000 }, { 0x18000, 0x2000 }, { 0x1c000, 0x4000 }, { 0x10000, 0x8000 }, { 0, 0x10000 } };

u8 *flash() { return nvmem::getFlashData(); }
std::string flashPath() { return vnba::front::dataDir() + "dc_nvmem.bin"; }

u16 blockCrc(const u8 *b)
{
	u32 n = 0xffff;
	for (int i = 0; i < 62; i++) {
		n ^= b[i] << 8;
		for (int c = 0; c < 8; c++)
			n = (n & 0x8000) ? (n << 1) ^ 0x1021 : n << 1;
	}
	return (u16)~n;
}

// the newest copy of a user block, or null
u8 *userBlock(u32 id)
{
	u8 *part = flash() + kUser, *found = nullptr;
	const u8 *bitmap = part + kUserSize - kBlock;	// a 0 bit: used
	for (u32 i = 1; i < kUserSize / kBlock - 1; i++) {
		if (bitmap[(i - 1) / 8] & (0x80 >> ((i - 1) % 8)))
			break;
		u8 *b = part + i * kBlock;
		if ((u32)(b[0] | (b[1] << 8)) == id && (u32)(b[62] | (b[63] << 8)) == blockCrc(b))
			found = b;
	}
	return found;
}

u8 *newUserBlock(u32 id)
{
	u8 *part = flash() + kUser, *bitmap = part + kUserSize - kBlock;
	for (u32 i = 1; i < kUserSize / kBlock - 1; i++)
		if (bitmap[(i - 1) / 8] & (0x80 >> ((i - 1) % 8))) {
			bitmap[(i - 1) / 8] &= ~(0x80 >> ((i - 1) % 8));
			u8 *b = part + i * kBlock;
			memset(b, 0xff, kBlock);
			b[0] = (u8)id; b[1] = (u8)(id >> 8);
			return b;
		}
	return nullptr;
}

void setFlashDefaults()
{
	u8 *f = flash();
	if (memcmp(f + kFactory + 5, "Dreamcast  ", 11) != 0 || memcmp(f + kFactory + 0xa0 + 5, "Dreamcast  ", 11) != 0) {
		memset(f + kFactory, 0xff, 0x2000);
		memcpy(f + kFactory, "00000Dreamcast  ", 16);
		memcpy(f + kFactory + 0xa0, "00000Dreamcast  ", 16);
	}
	memset(f + 0x18000, 0xff, 0x2000);
	for (const auto& [offset, size, id] : { std::tuple<u32, u32, u8>{ kUser, kUserSize, 2 }, { 0x10000, 0x8000, 3 } })
		if (memcmp(f + offset, "KATANA_FLASH____", 16) != 0 || f[offset + 16] != id) {
			memset(f + offset, 0xff, size);
			memcpy(f + offset, "KATANA_FLASH____", 16);
			f[offset + 16] = id;
			f[offset + 17] = 0;
		}
	// the console's settings: region, language, TV standard (the game's profile and options)
	vnba::game::DreamcastSettings s;
	if (vnba::game::profile().dreamcast != nullptr)
		vnba::game::profile().dreamcast(s);
	config::Cable.override(s.vga ? 0 : 3);
	for (u32 copy : { kFactory, kFactory + 0xa0 }) {
		f[copy + 2] = '0' + s.region;
		f[copy + 3] = '0' + s.language;
		f[copy + 4] = '0' + s.broadcast;
	}
	u8 *b = userBlock(kSysCfg);
	if (b == nullptr && (b = newUserBlock(kSysCfg)) != nullptr) {
		b[6] = 0;		// time zone
		b[8] = 0;		// stereo
		b[9] = 1;		// autostart
	}
	if (b != nullptr) {
		const u32 now = aica::GetRTC_now();
		b[2] = (u8)now; b[3] = (u8)(now >> 8); b[4] = (u8)(now >> 16); b[5] = (u8)(now >> 24);
		b[7] = (u8)s.language;
		const u16 crc = blockCrc(b);
		b[62] = (u8)crc; b[63] = (u8)(crc >> 8);
	}
	// the console's ID and its checksum
	u8 *id = f + 0x1a058;
	if (!memcmp(id, "\xff\xff\xff\xff\xff\xff", 6))
		memcpy(id, "\x01\x02\x03\x04\x05\x06", 6);
	u8 sum = 0;
	for (int i = 0; i < 6; i++)
		sum += id[i];
	id[-1] = sum;
	id[-2] = (u8)~sum;
	id[7] = 0xfe;	// hardware revision VA1
	memcpy(id + 0xa0 - 2, id - 2, 10);
}

// ---------------------------------------------------------------------------------------------
// The drive
// ---------------------------------------------------------------------------------------------
enum Request {
	kPioRead = 16, kDmaRead, kGetToc, kGetToc2, kPlayTracks, kPlaySectors, kPause, kRelease, kInit, kReadAbort,
	kOpen, kSeek, kDmaReadReq, kGetQInfo, kReqMode, kSetMode, kScan, kStop, kGetSubcode, kReqSession, kReqStat,
	kPioReadReq, kMultiDmaRead, kMultiPioRead, kGetVersion, kPioTransfer = 0x10c
};
enum Result : s32 { kError = -1, kIdle, kBusy, kComplete, kContinue };
enum DriveState { kDrivePause = 1, kDriveStandby, kDrivePlay };
enum AudioState : u32 { kAudioNone, kAudioPlaying, kAudioPaused, kAudioEnded };

struct Drive
{
	u32 lastId = ~0u, nextId = 2;
	s32 status = kIdle;
	u32 command = 0;
	u32 params[4] {}, result[4] {};
	u32 sector = 0;			// the last one read
	// a transfer in progress: sectors (kDmaRead) or bytes (the "multi" requests)
	u32 readSector = 0, readOffset = 0, readLeft = 0, readTotal = 0;
	u32 callback = 0, callbackArg = 0;
	bool dmaEnded = false;
	u32 driveState = kDriveStandby;
	u32 mode[4] = { 0, 0xb4, 0, 8 };	// speed, standby time, read flags, retries
	// CD audio
	u32 audio = kAudioNone;
	u32 audioStart = 0, audioEnd = 0, audioAt = 0, audioRepeats = 0;
};
Drive drive;
int schedId = -1;
bool started;	// the game's program was reached in this boot

u32 reg(int i) { return Sh4cntx.r[i]; }

void writeRam(u32 addr, const u8 *data, u32 size) { WriteMemBlock_nommu_ptr(addr, (const u32 *)data, size); }

void readSectors(u32 addr, u32 fad, u32 count)
{
	alignas(8) static u8 buf[2048 * 16];
	while (count > 0) {
		const u32 n = std::min(count, 16u);
		if (disc != nullptr)
			disc->read(fad, n, buf);
		else
			memset(buf, 0, n * 2048);
		writeRam(addr, buf, n * 2048);
		addr += n * 2048;
		fad += n;
		count -= n;
	}
}

// 10 KB every 5 ms, the drive's speed; a few sectors come from its buffer
int transferTicks()
{
	const u32 bytes = drive.readLeft * 2048;
	return bytes == 0 ? 0 : bytes > 10240 ? SH4_MAIN_CLOCK / 200 : (int)bytes * 2;
}

int transferStep(int, int, int, void *)
{
	const u32 n = std::min(drive.readLeft, 5u);
	readSectors(drive.readOffset, drive.readSector, n);
	drive.readLeft -= n;
	drive.readSector += n;
	drive.readOffset += n * 2048;
	drive.sector = drive.readSector;
	if (drive.readLeft == 0) {
		drive.result[3] = 0;
		drive.driveState = kDriveStandby;
		drive.status = kComplete;
	}
	drive.result[2] = (drive.readTotal - drive.readLeft) * 2048;
	return transferTicks();
}

// part of a "multi" request: 'size' bytes of its stream
void multiTransfer(u32 dest, u32 size, bool dma)
{
	size = std::min(size, drive.readLeft);
	while (size > 0) {
		alignas(8) u8 buf[2048];
		disc->read(drive.readSector, 1, buf);
		const u32 n = std::min(size, 2048 - drive.readOffset);
		std::vector<u32> part((n + 3) / 4);	// (aligned)
		memcpy(part.data(), buf + drive.readOffset, n);
		if (GetMemPtr(dest, n) != nullptr)
			writeRam(dest, (const u8 *)part.data(), n);
		else
			for (u32 i = 0; i < n; i++)
				WriteMem8_nommu(dest + i, buf[drive.readOffset + i]);
		dest += n;
		size -= n;
		drive.readLeft -= n;
		drive.readOffset += n;
		if (drive.readOffset == 2048) {
			drive.readOffset = 0;
			drive.readSector++;
		}
	}
	if (dma) {
		drive.result[2] = 2048;
		drive.result[3] = drive.readLeft > 0 ? 1 : 0;
		drive.dmaEnded = true;
		if (drive.readLeft == 0)
			drive.status = kComplete;
		asic_RaiseInterrupt(holly_GDROM_DMA);
	}
	else {
		drive.result[2] = drive.readTotal - drive.readLeft;
		drive.result[3] = 0;
		if (drive.callback != 0) {
			Sh4cntx.r[4] = drive.callbackArg;
			Sh4cntx.pc = drive.callback;
		}
	}
}

bool audioActive() { return drive.audio == kAudioPlaying || drive.audio == kAudioPaused; }
u32 headFad() { return audioActive() ? drive.audioAt : drive.sector; }

void playAudio(u32 from, u32 to, u32 repeats)
{
	drive.audioStart = drive.audioAt = from;
	drive.audioEnd = to;
	drive.audioRepeats = repeats & 15;
	drive.audio = kAudioPlaying;
	drive.driveState = kDrivePlay;
}

// the Q subcode at the head's position
void subcode(u32 format, u32 size, u32 dest)
{
	u8 b[100] {};
	static const u8 audioStatus[4] = { 0x15, 0x11, 0x12, 0x13 };
	b[1] = audioStatus[drive.audio & 3];
	const u32 fad = headFad();
	u32 elapsed;
	const u32 track = disc->trackAt(fad, elapsed);
	const bool data = track == 0xAA || track == 0 || disc->tracks()[track - 1].data;
	if (format == 0) {		// raw: the Q bits of 96 bytes
		b[3] = 100;
		auto bcd = [](u32 v) { return (u8)((v / 10) << 4 | v % 10); };
		u8 q[12] = { (u8)(data ? 0x41 : 0x01), bcd(track), 1, bcd(elapsed / 4500), bcd(elapsed / 75 % 60), bcd(elapsed % 75), 0,
				bcd(fad / 4500), bcd(fad / 75 % 60), bcd(fad % 75) };
		u32 crc = 0;
		for (int i = 0; i < 10; i++) {
			crc ^= q[i] << 8;
			for (int c = 0; c < 8; c++)
				crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
		}
		q[10] = (u8)(~crc >> 8); q[11] = (u8)~crc;
		for (int i = 0; i < 96; i++)
			b[4 + i] = (q[i / 8] >> (7 - i % 8) & 1) << 6;
	}
	else if (format == 2) {	// catalogue number: none
		b[3] = 24;
		b[4] = 2;
		memset(b + 9, '0', 13);
	}
	else {
		b[3] = 14;
		b[4] = data ? 0x41 : 0x01;
		b[5] = (u8)track;
		b[6] = 1;
		b[7] = (u8)(elapsed >> 16); b[8] = (u8)(elapsed >> 8); b[9] = (u8)elapsed;
		b[11] = (u8)(fad >> 16); b[12] = (u8)(fad >> 8); b[13] = (u8)fad;
	}
	for (u32 i = 0; i < std::min(size, 100u); i++)
		WriteMem8(dest + i, b[i]);
	drive.result[2] = size;
}

void execute(u32 command)
{
	const u32 *p = drive.params;
	if (gdLog && !(command == kDmaRead && drive.readLeft != 0))
		fprintf(stderr, "GD cmd %u: %08x %08x %08x %08x\n", command, p[0], p[1], p[2], p[3]);
	switch (command)
	{
	case kPioRead:
		readSectors(p[2], p[0] & 0xffffff, p[1]);
		drive.sector = (p[0] & 0xffffff) + p[1] - 1;
		drive.result[2] = p[1] * 2048;
		drive.driveState = kDrivePause;
		drive.audio = kAudioNone;
		break;
	case kDmaRead:			// ends in transferStep
		drive.audio = kAudioNone;
		if (drive.readLeft == 0) {
			drive.sector = drive.readSector = p[0] & 0xffffff;
			drive.readOffset = p[2];
			drive.readLeft = drive.readTotal = p[1];
			drive.result[2] = drive.result[3] = 0;
			if (p[1] == 0)
				drive.status = kComplete;
			else
				sh4_sched_request(schedId, transferTicks());
		}
		return;
	case kGetToc2: {
		u32 toc[102];
		disc->toc(toc, p[0] == 1 ? 1 : 0);
		for (int i = 0; i < 102; i++)
			WriteMem32(p[1] + i * 4, __builtin_bswap32(toc[i]));
		break;
	}
	case kInit:
		drive.callback = 0;
		drive.readLeft = 0;
		drive.audio = kAudioNone;
		break;
	case kPlayTracks: {
		const auto& t = disc->tracks();
		if (p[0] >= 1 && p[0] <= t.size() && p[1] >= 1 && p[1] <= t.size())
			playAudio(t[p[0] - 1].start, t[p[1] - 1].end, p[2]);
		else
			drive.status = kError;
		break;
	}
	case kPlaySectors: playAudio(p[0] & 0xffffff, p[1] & 0xffffff, p[2]); break;
	case kPause:
		if (drive.audio == kAudioPlaying)
			drive.audio = kAudioPaused;
		drive.driveState = kDrivePause;
		break;
	case kRelease:
		if (drive.audio == kAudioPaused)
			drive.audio = kAudioPlaying;
		drive.driveState = kDrivePlay;
		break;
	case kStop:
		drive.audio = kAudioNone;
		drive.driveState = kDriveStandby;
		break;
	case kSeek:
		drive.audioAt = drive.audioStart = p[0] & 0xffffff;
		drive.audio = kAudioPaused;
		drive.driveState = kDrivePause;
		break;
	case kDmaReadReq: case kMultiDmaRead: case kMultiPioRead:	// a stream the game takes in parts
		drive.status = kContinue;
		drive.readSector = p[0] & 0xffffff;
		drive.readLeft = drive.readTotal = p[1] * 2048;
		drive.readOffset = 0;
		drive.result[2] = command == kDmaReadReq ? 2048 : 0;
		drive.result[3] = command == kDmaReadReq && p[1] > 0 ? 1 : 0;
		break;
	case kGetSubcode: subcode(p[0], p[1], p[2]); break;
	case kReqMode:
		for (int i = 0; i < 4; i++)
			WriteMem32(p[0] + i * 4, drive.mode[i]);
		drive.result[2] = 10;
		break;
	case kSetMode:
		memcpy(drive.mode, p, sizeof(drive.mode));
		drive.result[2] = 10;
		break;
	case kGetVersion: {
		const char version[] = "GDC Version 1.10 1999-03-31\x02";
		for (u32 i = 0; i < sizeof(version) - 1; i++)
			WriteMem8(p[0] + i, version[i]);
		break;
	}
	case kReqStat: {		// four pointers: repeat and state, track, position, index
		u32 elapsed;
		const u32 fad = headFad(), track = disc->trackAt(fad, elapsed);
		const bool data = track == 0xAA || track == 0 || disc->tracks()[track - 1].data;
		WriteMem32(p[0], (drive.audioRepeats << 8) | (drive.driveState == kDriveStandby ? (u32)kDrivePause : drive.driveState));
		WriteMem32(p[1], track);
		WriteMem32(p[2], ((data ? 0x14u : 0x10u) << 24) | (fad & 0xffffff));
		WriteMem32(p[3], 1);
		drive.result[2] = 10;
		break;
	}
	case kPioTransfer: multiTransfer(p[0], p[1], false); break;
	case kReqSession: break;
	default:
		WARN_LOG(REIOS, "VNBA: unknown GD-ROM request %u", command);
		break;
	}
	if (drive.status == kBusy)
		drive.status = kComplete;
	drive.command = 0;
}

// GD-ROM syscall: r7 = function
void sysGdrom()
{
	u32 *r = Sh4cntx.r;
	if (r[6] != 0) {		// "misc" functions: vector set-up
		r[0] = 0;
		return;
	}
	switch (r[7])
	{
	case 0:		// a new request: r4 command, r5 parameters. Returns its number, 0 if busy
		if (drive.status != kIdle) {
			r[0] = 0;
			break;
		}
		for (int i = 0; i < 4; i++)
			drive.params[i] = r[5] == 0 ? 0 : ReadMem32(r[5] + i * 4);
		memset(drive.result, 0, sizeof(drive.result));
		if (drive.nextId == 0 || drive.nextId == ~0u)
			drive.nextId = 1;
		drive.command = r[4];
		drive.lastId = r[0] = drive.nextId++;
		drive.status = kBusy;
		drive.readLeft = 0;
		break;
	case 1:		// the state of a request: r4 number, r5 where to leave 4 result words
		for (int i = 0; i < 4; i++)
			WriteMem32(r[5] + i * 4, drive.result[i]);
		if (drive.status == kIdle || drive.status == kBusy)
			r[0] = drive.status;
		else if (r[4] != drive.lastId)
			r[0] = kIdle;
		else {
			r[0] = drive.status == kContinue && drive.command == kPioTransfer ? (u32)kBusy : (u32)drive.status;
			if (drive.status == kContinue) {
				if (drive.readLeft == 0) {
					drive.status = kComplete;
					drive.result[3] = 0;
				}
			}
			else {			// reported once
				drive.status = kIdle;
				drive.lastId = ~0u;
			}
		}
		break;
	case 2:		// the game calls this regularly: requests make progress here
		if (drive.status == kBusy || (drive.status == kContinue && drive.command == kPioTransfer))
			execute(drive.command);
		break;
	case 3:		// initialise
		sh4_sched_request(schedId, -1);
		drive = Drive();
		break;
	case 4: {	// the drive's state and disc type (GD-ROM)
		WriteMem32(r[4], drive.status == kContinue || drive.driveState == kDrivePlay ? kDrivePlay : kDrivePause);
		WriteMem32(r[4] + 4, 0x80);
		r[0] = 0;
		break;
	}
	case 5: {	// after a DMA: r4 callback, r5 its argument
		drive.callback = r[4];
		drive.callbackArg = r[5];
		r[0] = 0;
		if (drive.callback != 0 && drive.dmaEnded) {
			r[4] = drive.callbackArg;
			Sh4cntx.pc = drive.callback;
			drive.dmaEnded = false;
		}
		asic_CancelInterrupt(holly_GDROM_DMA);
		break;
	}
	case 6: case 12: {	// a part of a "multi" request by DMA / PIO: r5 -> address, size
		const u32 dest = ReadMem32(r[5]), size = ReadMem32(r[5] + 4);
		if (drive.status != kContinue || size > drive.readLeft || (size == 0 && r[7] == 6)) {
			r[0] = (u32)kError;
			break;
		}
		if (r[7] == 6)
			multiTransfer(dest, size, true);
		else {
			drive.params[0] = dest;
			drive.params[1] = size;
			drive.command = kPioTransfer;
		}
		r[0] = 0;
		break;
	}
	case 7:		// how much of it is left
		WriteMem32(r[5], drive.readLeft);
		r[0] = drive.status == kContinue ? 0 : 1;
		break;
	case 13:
		if (drive.status == kContinue)
			WriteMem32(r[5], drive.readLeft);
		r[0] = drive.status == kContinue ? 0u : (u32)kError;
		break;
	case 8:		// abort
		if (r[4] == drive.lastId && drive.status > kIdle) {
			drive.readLeft = 0;
			sh4_sched_request(schedId, -1);
			if (drive.status == kBusy)
				drive.status = kComplete;
			r[0] = 0;
		}
		else
			r[0] = (u32)kError;
		break;
	case 9:		// reset
		drive.lastId = ~0u;
		drive.status = kIdle;
		break;
	case 10: r[0] = 0; break;	// sector format
	case 11:
		drive.callback = r[4];
		drive.callbackArg = r[5];
		r[0] = 0;
		break;
	default:
		WARN_LOG(REIOS, "VNBA: unknown GD-ROM function %u", r[7]);
		break;
	}
}

// ---------------------------------------------------------------------------------------------
// The other syscalls
// ---------------------------------------------------------------------------------------------
void systemInfo(u8 out[24])	// 0x8C000068: console ID, factory settings, user settings
{
	memset(out, 0, 24);
	memcpy(out, flash() + 0x1a056, 8);
	memcpy(out + 8, flash() + kFactory, 5);
}

void sysInfo()
{
	u32 *r = Sh4cntx.r;
	switch (r[7]) {
	case 0: {
		u8 d[24];
		systemInfo(d);
		memcpy(GetMemPtr(0x8c000068, 24), d, 24);
		r[0] = 0;
		break;
	}
	case 2: r[0] = r[4] > 9 ? ~0u : 704; break;	// icons
	case 3: r[0] = 0x8c000068; break;
	default: r[0] = ~0u; break;
	}
}

void sysFont()
{
	if (gdLog)
		fprintf(stderr, "BIOS font call %u\n", reg(1));
	Sh4cntx.r[0] = reg(1) == 0 ? 0xa0100020 : 0;	// (its characters are blank: no BIOS)
}

void sysFlash()
{
	u32 *r = Sh4cntx.r;
	switch (r[7]) {
	case 0:		// a partition's offset and size
		if (r[4] < 5) {
			WriteMem32(r[5], kPartitions[r[4]].offset);
			WriteMem32(r[5] + 4, kPartitions[r[4]].size);
			r[0] = 0;
		}
		else
			r[0] = ~0u;
		break;
	case 1:
		for (u32 i = 0; i < r[6]; i++)
			WriteMem8(r[5] + i, flash()[(r[4] + i) & 0x1ffff]);
		r[0] = 0;
		break;
	case 2:		// (a flash can only clear bits)
		for (u32 i = 0; i < r[6]; i++)
			flash()[(r[4] + i) & 0x1ffff] &= ReadMem8(r[5] + i);
		r[0] = r[6];
		break;
	case 3:
		r[0] = ~0u;
		for (const Partition& p : kPartitions)
			if (p.offset == r[4]) {
				memset(flash() + p.offset, 0xff, p.size);
				r[0] = 0;
			}
		break;
	}
}

void boot();

void sysMisc()
{
	u32 *r = Sh4cntx.r;
	switch (r[4]) {
	case 0:
		SB_GDSTARD = 0x0c010000 + ((bootSize + 2047) & ~2047u);
		SB_IML2NRM = 0;
		r[0] = 0xc0bebc;
		VO_BORDER_COL.full = r[0];
		break;
	case 1:		// back to the BIOS menu: there is none, start the game again
		Sh4cntx.pc = 0xa0000000;
		started = false;
		break;
	case 2:		// check the disc
		r[0] = 0;
		readSectors(0x8c008100, vnba::disc::kDataFad, 7);
		break;
	default: break;
	}
}

// ---------------------------------------------------------------------------------------------
// Boot: what the BIOS leaves in memory and registers when it enters the disc's bootstrap
// ---------------------------------------------------------------------------------------------
void vector(u32 table, u32 trap)
{
	WriteMem32(table, trap);
	WriteMem16(trap, REIOS_OPCODE);
}

void boot()
{
	u8 *ram = GetMemPtr(0x8c000000, 0x10000);
	memset(ram, 0xff, 0x10000);
	vector(0x8c0000b0, 0x8c001000);
	vector(0x8c0000b4, 0x8c001002);
	vector(0x8c0000b8, 0x8c001004);
	vector(0x8c0000bc, 0x8c001006);
	vector(0x8c0000c0, 0x8c0010f0);
	vector(0x8c0000e0, 0x8c001008);
	WriteMem32(0x80800000, 0xeafffffe);		// the sound CPU: a loop

	sh4_sched_request(schedId, -1);
	drive = Drive();
	readSectors(0x8c008000, vnba::disc::kDataFad, 16);	// IP.BIN
	readSectors(0x8c010000, bootFad, (bootSize + 2047) / 2048);
	u8 d[24];
	systemInfo(d);
	if (const u8 *b = userBlock(kSysCfg))
		memcpy(d + 16, b + 2, 8);
	memcpy(ram + 0x68, d, 24);

	aica::writeAicaReg(SCIEB_addr, (u16)0x48);
	aica::writeAicaReg(SCILV0_addr, (u8)0x18);
	aica::writeAicaReg(SCILV1_addr, (u8)0x50);
	aica::writeAicaReg(SCILV2_addr, (u8)0x08);
	DMAC_DMAOR.full = 0x8201;
	BSC_PCTRA.full = 0x000a03f0;

	Sh4Context& c = Sh4cntx;
	c.r[15] = 0x8d000000;
	c.gbr = 0x8c000000;
	c.ssr = 0x40000001;
	c.spc = 0x8c000776;
	c.sgr = 0x8d000000;
	c.dbr = 0x8c000010;
	c.vbr = 0x8c000000;
	c.pr = 0xac00043c;
	c.fpul = 0;
	c.pc = 0xac008300;
	c.sr.status = 0x400000f0;
	c.sr.T = 1;
	c.old_sr.status = 0x400000f0;
	c.fpscr.full = c.old_fpscr.full = 0x00040001;
	NOTICE_LOG(BOOT, "VNBA: Dreamcast disc %s started", productId.c_str());
}

} // namespace

const std::string& product() { return productId; }

void load(const std::string& path)
{
	unload();
	disc = vnba::disc::Disc::open(path);
	if (!disc->read(vnba::disc::kDataFad, 1, ip) || memcmp(ip, "SEGA SEGAKATANA", 15) != 0)
		throw FlycastException("Not a Dreamcast disc: " + path);
	productId = trim_trailing_ws(std::string((const char *)ip + 64, 10));
	const std::string bootFile = trim_trailing_ws(std::string((const char *)ip + 96, 16));
	if (!disc->findFile(bootFile, bootFad, bootSize) || bootSize == 0 || bootSize > RAM_SIZE - 0x10000)
		throw FlycastException("The disc's program was not found (" + bootFile + ")");
	const std::string want = vnba::game::profile().discProduct ? vnba::game::profile().discProduct : "";
	if (!want.empty() && productId.compare(0, want.size(), want) != 0)
		WARN_LOG(GDROM, "VNBA: the disc is %s, made for %s", productId.c_str(), want.c_str());
	NOTICE_LOG(GDROM, "VNBA: disc %s [%.128s], program %s (%u bytes)", productId.c_str(), (const char *)ip + 128, bootFile.c_str(), bootSize);

	// the "BIOS": a trap at the reset address, and values some games read from the ROM
	u8 *rom = nvmem::getBiosData();
	memset(rom, 0, settings.platform.bios_size);
	const u16 trap = REIOS_OPCODE;
	memcpy(rom, &trap, 2);

	if (FILE *f = nowide::fopen(flashPath().c_str(), "rb")) {
		std::vector<u8> data(settings.platform.flash_size);
		if (std::fread(data.data(), 1, data.size(), f) == data.size())
			memcpy(flash(), data.data(), data.size());
		std::fclose(f);
	}
	setFlashDefaults();
	if (schedId == -1)
		schedId = sh4_sched_register(0, transferStep);
	drive = Drive();
	started = false;
	mapleLoad();
}

void saveFlash()
{
	if (disc == nullptr)
		return;
	if (FILE *f = nowide::fopen(flashPath().c_str(), "wb")) {
		std::fwrite(flash(), 1, settings.platform.flash_size, f);
		std::fclose(f);
	}
}

void unload()
{
	mapleUnload();
	disc.reset();
	if (schedId != -1)
		sh4_sched_unregister(schedId);
	schedId = -1;
}

u16 readPdtra()
{
	// the game drives two of the port's pins and reads the video cable's type in bits 8-9
	// (0 VGA, 2 RGB, 3 composite); the low bits answer the BIOS library's connection test
	const u32 ctrl = BSC_PCTRA.full & 0xf, out = BSC_PDTRA.full & 0xf;
	u16 v = ctrl == 0x8 || (ctrl == 0xb && out != 2) || (ctrl == 0xc && out == 2) ? 3 : 0;
	return v | (u16)(config::Cable << 8);
}

// the game's program is in RAM as soon as the bootstrap jumps to it
bool bootHook(u32 pc)
{
	if (started || (pc & 0x1fffffff) != vnba::game::profile().entry)
		return false;
	started = true;
	return true;
}
void bootRearm() { started = false; }
bool bootPending() { return !started; }

void serialize(Serializer& ser)
{
	ser << drive;
	ser << started;
	sh4_sched_serialize(ser, schedId);
	mapleSerialize(ser);
}

void deserialize(Deserializer& deser)
{
	deser >> drive;
	deser >> started;
	sh4_sched_deserialize(deser, schedId);
	mapleDeserialize(deser);
}

} // namespace vnba::dc

using namespace vnba::dc;

void DYNACALL reios_trap(Sh4Context *ctx, u32)
{
	const u32 pc = ctx->pc - 2;		// the trap's address
	switch (pc & 0x1fffffff)
	{
	case 0x00000000: boot(); break;
	case 0x0c001000: sysInfo(); break;
	case 0x0c001002: sysFont(); break;
	case 0x0c001004: sysFlash(); break;
	case 0x0c001006: case 0x0c0010f0: sysGdrom(); break;
	case 0x0c001008: sysMisc(); break;
	default: WARN_LOG(REIOS, "VNBA: unknown BIOS trap at %08x", pc); break;
	}
	if (ctx->pc == pc + 2)	// the call did not go elsewhere: return to the game
		ctx->pc = ctx->pr;
}

// a sector of CD audio for the AICA (588 stereo samples)
void libCore_CDDA_Sector(s16 *sector)
{
	if (disc == nullptr || drive.audio != kAudioPlaying) {
		memset(sector, 0, 2352);
		return;
	}
	if (!disc->read(drive.audioAt, 1, (u8 *)sector, 2352) && drive.audioAt >= vnba::disc::kLeadOutFad) {
		drive.audio = kAudioEnded;
		drive.driveState = kDrivePause;
		return;
	}
	if (++drive.audioAt >= drive.audioEnd) {
		if (drive.audioRepeats == 0) {
			drive.audio = kAudioEnded;
			drive.driveState = kDrivePause;
		}
		else {
			if (drive.audioRepeats != 15)	// 15: for ever
				drive.audioRepeats--;
			drive.audioAt = drive.audioStart;
		}
	}
}
