// VIRTUA NBA - RECOMP: own Maple bus, MIE and JVS I/O board (phase 2, milestone 5).
// Replaces Flycast's hw/maple/maple_if.cpp and, for the NAOMI, its JVS devices
// (maple_jvs.cpp) when VNBA_OWN_MAPLE is on.
//
// The NAOMI reads its controls through Maple bus A: the "MIE" (a Z80 microcontroller on the
// main board, port 5 of bus 0) bridges Maple to the JVS serial bus, where the I/O board
// (837-13551, 2 players, 13 switches each, 2 coin slots, 8 analog channels) answers.
// The MIE also holds the game's 128-byte EEPROM (settings, coin options...).
// What Virtua NBA and the BIOS send (VNBA_NAOMI_SURVEY, see vnba/docs/naomi_survey.md):
//   Maple: device request / reset (0x01, 0x03), firmware upload (0x80, the game uploads the MIE
//          program at start), get ID (0x82), JVS command (0x86). Only bus A; buses B-D empty.
//   MIE 0x86: 0x01 status, 0x03 EEPROM read, 0x0B EEPROM write, 0x13 store repeated request,
//          0x15 receive, 0x17 / 0x21 transmit, 0x31 DIP switches.
//   JVS: 0xF0 reset, 0xF1 address, 0x10-0x14 identification, 0x20 switches, 0x21 coins,
//          0x22 analog inputs (all three every frame).
// The other commands are kept with the same answers as Flycast (they cost little).
//
// Maple DMA: the command list is processed at once when started (by SB_MDST or at vblank when
// the vblank trigger is selected); the answers are written to RAM and the "Maple DMA end"
// interrupt raised after the time the bus would take (2 Mbit/s out, 740 kbit/s in).
//
// Save states: same layout as Flycast's (maple_cfg.cpp writes the list, this module the MIE),
// except that the unused Dreamcast controllers and memory cards Flycast puts on buses B and C
// are not saved any more (they are skipped when an older state is loaded).
#include "vnba_atomiswave.h"
#include "vnba/dc/vnba_dc.h"
#include "types.h"
#include "hw/maple/maple_if.h"
#include "hw/maple/maple_cfg.h"
#include "hw/maple/maple_devs.h"
#include "hw/holly/holly_intc.h"
#include "hw/holly/sb.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "hw/naomi/naomi_cart.h"
#ifdef VNBA_OWN_FRONT
#include "vnba/front/vnba_front.h"
#include "vnba/game/vnba_game.h"
#else
#include "network/ggpo.h"
#endif
#include "oslib/oslib.h"
#include "oslib/storage.h"
#include "serialize.h"
#include <xxhash.h>
#include <nowide/cstdio.hpp>

#include <algorithm>
#include <array>
#include <iterator>
#include <memory>
#include <vector>

#ifdef VNBA_OWN_FRONT
// The project's runtime has no other Maple device: the MIE below is the only one, and this module
// also keeps the device list in save states (Flycast's layout, see mcfg_SerializeDevices).
MapleInputState mapleInputState[4];	// the frontend's controls at the last poll
u8 *EEPROM;							// the MIE's EEPROM (for the loader's defaults)
u8 *naomi_default_eeprom;			// none: the loader writes the defaults
// the game's controls (its profile), in the form of Flycast's ROM table
static InputDescriptors *gameInputs()
{
	static InputDescriptors d = [] {
		InputDescriptors r{};
		const vnba::game::Profile& g = vnba::game::profile();
		for (int i = 0; i < g.buttonCount && i < (int)std::size(r.buttons) - 1; i++)
			r.buttons[i] = { g.buttons[i].naomiKey, g.buttons[i].name };
		return r;
	}();
	return &d;
}
InputDescriptors *NaomiGameInputs = gameInputs();
#else
// Shared with Flycast's maple_cfg.cpp (device list and save states)
std::shared_ptr<maple_device> MapleDevices[MAPLE_PORTS][6];
#endif
int maple_schid = -1;
bool maple_ddt_pending_reset;
std::vector<std::pair<u32, std::vector<u32>>> mapleDmaOut;
bool SDCKBOccupied;

namespace vnba::maple {
namespace {

// ---------------------------------------------------------------------------------------------
// JVS I/O board 837-13551
// ---------------------------------------------------------------------------------------------
bool lastCoinSwitch[4];	// shared by the boards, as on Flycast

class JvsBoard
{
public:
	explicit JvsBoard(u8 node) : nodeId(node)
	{
		// game specific button mapping (Flycast's ROM table, still loaded by Flycast)
		for (u32 i = 0; i < 32; i++)
			mapping[i] = 1u << i;
		p1Mapping.fill(0);
		p2Mapping.fill(0);
		if (NaomiGameInputs == nullptr)
			return;
		for (const ButtonDescriptor& b : NaomiGameInputs->buttons) {
			if (b.source == 0)
				break;
			int key = 0;
			while (key < 32 && (1u << key) != b.source)
				key++;
			if (key == 32)
				continue;
			p1Mapping[key] = b.p1_target;
			p2Mapping[key] = b.p2_target;
			if (b.target != 0)
				mapping[key] = b.target;
			else if (b.p1_target != 0 || b.p2_target != 0)
				mapping[key] = 0;
		}
	}

	// One JVS packet (without sync, node and length) -> answer, with sync, length and checksum
	u32 message(const u8 *in, u32 inLen, u8 *out);

	void serialize(Serializer& ser) const
	{
		ser << nodeId;
		ser << (gunPlayers > 0);	// light gun as analog (Flycast's layout)
		ser << coinCount;
	}
	void deserialize(Deserializer& deser)
	{
		deser >> nodeId;
		deser.skip<bool>();
		deser >> coinCount;
	}

private:
	static constexpr u32 kPlayers = 2;
	static constexpr u32 kSwitches = 13;
	static constexpr u32 kCoinSlots = 2;
	static constexpr u32 kAnalogs = 8;
	static constexpr u32 kOutputs = 6;
	static constexpr const char *kId = "SEGA ENTERPRISES,LTD.;I/O BD JVS;837-13551 ;Ver1.00;98/10";

	void readSwitches(const u32 *buttons, u32 *v) const;
	// light guns (the game's profile): their position off the screen, or reloading
	const int gunPlayers = vnba::game::profile().lightGuns;
	static bool gunOff(u32 player, u32 buttons)
	{
		const MapleInputState& st = mapleInputState[player];
		return st.absPos.x < 0 || st.absPos.x > 639 || st.absPos.y < 0 || st.absPos.y > 479
				|| (buttons & NAOMI_RELOAD_KEY) != 0;
	}
	static u16 analogAxis(u32 player, u32 axis, bool inverted)
	{
		u16 v = axis < 4 ? mapleInputState[player].fullAxes[axis] + 0x8000 : 0x8000;
		return inverted ? 0xffff - v : v;
	}

	u8 nodeId;
	std::array<u32, 32> mapping;
	std::array<u32, 32> p1Mapping;
	std::array<u32, 32> p2Mapping;
	int coinCount[4] {};
};

// switch bits for each player, from the frontend's NAOMI key bits
void JvsBoard::readSwitches(const u32 *buttons, u32 *v) const
{
	memset(v, 0, sizeof(u32) * 4);
	for (u32 player = 0; player < 4; player++)
	{
		for (u32 i = 0; i < 32; i++)	// always-on switches
			if (mapping[i] == 0xffffffff) {
				if (p2Mapping[i] == 0)
					v[player] |= 1 << i;
				else if (player == 0)
					v[1] |= p2Mapping[i];
			}
		u32 keys = buttons[player];
		if (keys == 0)
			continue;
		if (keys & NAOMI_RELOAD_KEY)
			keys |= NAOMI_BTN0_KEY;
		// light gun (reported as analog channels): pulling the trigger off the screen, or reloading,
		// also presses button 2, the off-screen sensor
		if ((int)player < gunPlayers && (keys & NAOMI_BTN0_KEY) && gunOff(player, buttons[player]))
			keys |= NAOMI_BTN1_KEY;
		if (player == 1)
			for (u32 i = 0; i < 32; i++)
				if (keys & (1 << i))
					v[0] |= p1Mapping[i];
		for (u32 i = 0; i < 32; i++)
			if ((keys & (1 << i)) && mapping[i] != 0xffffffff)
				v[player] |= mapping[i];
		if (player == 0) {
			bool p2Inputs = false;
			for (u32 i = 0; i < 32; i++) {
				if (keys & (1 << i))
					v[1] |= p2Mapping[i];
				if (p2Mapping[i] != 0)
					p2Inputs = true;
			}
			if (p2Inputs)	// player 1 also drives player 2's inputs: single player game
				break;
		}
	}
}

u32 JvsBoard::message(const u8 *in, u32 inLen, u8 *out)
{
	const u8 cmd = in[0];
	if (cmd == 0xF0)	// bus reset
		return 0;
	if (cmd == 0xF1 && (inLen < 2 || in[1] != nodeId))	// address for another board
		return 0;

	u32 n = 0;
	auto put = [&](u8 b) { out[n++] = b; };
	put(0xE0);	// sync
	put(0);		// to the master
	const u32 lengthAt = n++;

	switch (cmd)
	{
	case 0xF1:	// set address
		put(1); put(1); put(5);
		break;
	case 0x10:	// identification
		put(1); put(1);
		for (const char *p = kId; *p != 0; p++)
			put(*p);
		put(0);
		break;
	case 0x11:	// command format version 1.1
		put(1); put(1); put(0x11);
		break;
	case 0x12:	// JVS version 2.0
		put(1); put(1); put(0x20);
		break;
	case 0x13:	// communication version 1.0
		put(1); put(1); put(0x10);
		break;
	case 0x14:	// features
		put(1); put(1);
		put(1); put(kPlayers); put(kSwitches); put(0);	// switches
		put(2); put(kCoinSlots); put(0); put(0);		// coin slots
		put(3); put(kAnalogs); put(0x10); put(0);		// analog inputs, 16 bits
		put(0x12); put(kOutputs); put(0); put(0);		// general purpose outputs
		put(0);
		break;
	case 0x15:	// main board ID
		put(1); put(1);
		break;
	case 0x70:	// vendor specific
		put(1); put(1);
		if (in[2] == 3) {
			put(0x10);
			for (int i = 0; i < 16; i++)
				put(0x7f);
		}
		else {
			put(2); put(3); put(1);
		}
		break;
	default:
		if ((cmd >= 0x20 && cmd <= 0x38) || cmd == 0x74)
		{
			u32 buttons[4];
			for (int p = 0; p < 4; p++) {
				buttons[p] = ~mapleInputState[p].kcode;
				// opposite directions cancel
				if ((buttons[p] & (NAOMI_UP_KEY | NAOMI_DOWN_KEY)) == (NAOMI_UP_KEY | NAOMI_DOWN_KEY))
					buttons[p] &= ~(NAOMI_UP_KEY | NAOMI_DOWN_KEY);
				if ((buttons[p] & (NAOMI_LEFT_KEY | NAOMI_RIGHT_KEY)) == (NAOMI_LEFT_KEY | NAOMI_RIGHT_KEY))
					buttons[p] &= ~(NAOMI_LEFT_KEY | NAOMI_RIGHT_KEY);
			}
			put(1);	// status
			for (u32 i = 0; i < inLen; )
			{
				switch (in[i])
				{
				case 0x20:	// switches: system byte, then 1 or 2 bytes per player
				{
					put(1);
					u32 v[4];
					readSwitches(buttons, v);
					put((v[0] & NAOMI_TEST_KEY) ? 0x80 : 0);
					for (u32 p = 0; p < in[i + 1]; p++) {
						put(v[p] >> 8);
						if (in[i + 2] == 2)
							put(v[p]);
					}
					i += 3;
					break;
				}
				case 0x21:	// coin counters
					put(1);
					for (u32 slot = 0; slot < in[i + 1]; slot++) {
						const bool sw = (buttons[slot] & NAOMI_COIN_KEY) != 0;
						if (sw && !lastCoinSwitch[slot])
							coinCount[slot]++;
						lastCoinSwitch[slot] = sw;
						put((coinCount[slot] >> 8) & 0x3f);
						put(coinCount[slot]);
					}
					i += 2;
					break;
				case 0x22:	// analog inputs, 16 bits each
				{
					put(1);
					u32 ch = 0;
					// light guns first: x, y per player, 0 off the screen
					for (; (int)(ch / 2) < gunPlayers && ch / 2 < kPlayers && ch < in[i + 1]; ch += 2)
					{
						const u32 p = ch / 2;
						u16 x = 0, y = 0;
						if (!gunOff(p, buttons[p])) {
							x = (u16)(mapleInputState[p].absPos.x * 0xFFFF / 639);
							y = (u16)(mapleInputState[p].absPos.y * 0xFFFF / 479);
						}
						put(x >> 8); put(x);
						put(y >> 8); put(y);
					}
					u32 player = 0;
					u32 axis = ch;
					for (; ch < in[i + 1]; ch++, axis++)
					{
						u16 value;
						if (NaomiGameInputs != nullptr)
						{
							// the game's axes for player 1, then the same for the next players
							if (axis >= std::size(NaomiGameInputs->axes) || NaomiGameInputs->axes[axis].name == nullptr) {
								player++;
								axis = 0;
							}
							if (player < 4)
							{
								const AxisDescriptor& d = NaomiGameInputs->axes[axis];
								if (d.type == Half) {
									switch (d.axis) {
									case 4: value = mapleInputState[player].halfAxes[PJTI_R]; break;
									case 5: value = mapleInputState[player].halfAxes[PJTI_L]; break;
									case 6: value = mapleInputState[player].halfAxes[PJTI_R2]; break;
									case 7: value = mapleInputState[player].halfAxes[PJTI_L2]; break;
									default: value = 0; break;
									}
									if (d.inverted)
										value = 0xffffu - value;
									if (value >= 0x8000 && value < 0x8100)
										value = 0x8100;
								}
								else
									value = analogAxis(player, d.axis, d.inverted);
							}
							else
								value = 0x8000;
						}
						else
							value = analogAxis(player, axis, false);
						// the board's low byte behaves as signed: compensate
						value = std::min<u16>(0xff7f, value);
						if (value & 0x80)
							value += 0x100;
						put(value >> 8);
						put(value);
					}
					i += 2;
					break;
				}
				case 0x23:	// rotary encoders, from the mouse (no channel on this board, kept as on Flycast)
				{
					put(1);
					static s16 rotX, rotY;
					rotX += mapleInputState[0].relPos.x * 3;
					rotY -= mapleInputState[0].relPos.y * 3;
					mapleInputState[0].relPos.x = 0;
					mapleInputState[0].relPos.y = 0;
					for (u32 ch = 0; ch < in[i + 1]; ch++) {
						const s16 v = ch == 0 ? rotX : ch == 1 ? rotY : 0;
						put(v >> 8);
						put(v);
					}
					i += 2;
					break;
				}
				case 0x25:	// screen position (light gun), from the pointer
				{
					put(1);
					const int p = std::min(std::max(in[i + 1] - 1, 0), 3);
					u16 x = 0, y = 0;
					if ((buttons[p] & NAOMI_RELOAD_KEY) == 0) {
						x = mapleInputState[p].absPos.x;
						y = mapleInputState[p].absPos.y;
					}
					put(x >> 8); put(x); put(y >> 8); put(y);
					i += 2;
					break;
				}
				case 0x30:	// decrease coin counter
					if (in[i + 1] > 0 && in[i + 1] - 1 < 4)
						coinCount[in[i + 1] - 1] -= (in[i + 2] << 8) + in[i + 3];
					put(1);
					i += 4;
					break;
				case 0x32:	// general purpose outputs (lamps): ignored
				case 0x33:	// analog outputs: ignored
					put(1);
					i += in[i + 1] + 2;
					break;
				case 0x74:	// serial port (printer): "ready"
					i += in[i + 1] + 2;
					put(1);
					put(0xf);
					break;
				default:
					INFO_LOG(MAPLE, "VNBA JVS: unknown input request %x", in[i]);
					put(2);	// command error, the rest is ignored
					i = inLen;
					break;
				}
			}
		}
		else
		{
			INFO_LOG(MAPLE, "VNBA JVS: unknown command %x", cmd);
			put(2);
		}
		break;
	}
	out[lengthAt] = n - 2;
	u8 sum = 0;
	for (u32 i = 1; i < n; i++)
		sum += out[i];
	put(sum);
	return n;
}

// ---------------------------------------------------------------------------------------------
// MIE: Maple <-> JVS bridge with the game EEPROM
// ---------------------------------------------------------------------------------------------
#ifdef VNBA_OWN_FRONT
#define VNBA_MAPLE_OVERRIDE
class Mie
#else
#define VNBA_MAPLE_OVERRIDE override
class Mie : public maple_device
#endif
{
public:
	Mie()
	{
		boards.emplace_back(1);
		const std::string path = eepromPath();
		FILE *f = nowide::fopen(path.c_str(), "rb");
		if (f != nullptr) {
			if (std::fread(eeprom, 1, sizeof(eeprom), f) != sizeof(eeprom))
				WARN_LOG(MAPLE, "VNBA: truncated EEPROM file %s", path.c_str());
			std::fclose(f);
		}
		else if (naomi_default_eeprom != nullptr)
			memcpy(eeprom, naomi_default_eeprom, sizeof(eeprom));
		else
			memset(eeprom, 0, sizeof(eeprom));
		EEPROM = eeprom;	// for Flycast's loader (naomi_cart_ConfigureEEPROM)
	}
	~Mie() VNBA_MAPLE_OVERRIDE {
		if (EEPROM == eeprom)
			EEPROM = nullptr;
	}

	MapleDeviceType get_device_type() VNBA_MAPLE_OVERRIDE { return MDT_NaomiJamma; }
	u32 RawDma(const u32 *in, u32 inLen, u32 *out) VNBA_MAPLE_OVERRIDE;

	void serialize(Serializer& ser) const VNBA_MAPLE_OVERRIDE
	{
#ifdef VNBA_OWN_FRONT
		ser << playerNum;
#else
		maple_device::serialize(ser);
#endif
		ser << crazyMode;
		ser << hotd2p;
		ser << repeatRequest;
		ser << receiveLength;
		ser << receiveBuffer;
		ser << eeprom;
		ser << (u32)boards.size();
		for (const JvsBoard& b : boards)
			b.serialize(ser);
	}
	void deserialize(Deserializer& deser) VNBA_MAPLE_OVERRIDE
	{
		if (deser.version() < Deserializer::V35)
			throw Deserializer::Exception("VNBA: save state too old");
#ifdef VNBA_OWN_FRONT
		deser >> playerNum;
#else
		maple_device::deserialize(deser);
#endif
		deser >> crazyMode;
		deser >> hotd2p;
		deser >> repeatRequest;
		deser >> receiveLength;
		deser >> receiveBuffer;
		deser >> eeprom;
		u32 count;
		deser >> count;
		for (u32 i = 0; i < count; i++)
			if (i < boards.size())
				boards[i].deserialize(deser);
			else
				throw Deserializer::Exception("VNBA: unexpected JVS board");
	}

private:
	static std::string eepromPath() { return hostfs::getArcadeFlashPath() + ".eeprom"; }

	// output helpers
	u8 *outp = nullptr;
	u32 outLen = 0;
	void w8(u8 v) { *outp++ = v; outLen++; }
	void w32(u32 v) { memcpy(outp, &v, 4); outp += 4; outLen += 4; }
	void wbytes(const void *p, u32 n) { memcpy(outp, p, n); outp += n; outLen += n; }
	void reply(u8 code, u8 words = 0) { w8(code); w8(0); w8(0x20); w8(words); }

	void jvsCommand(const u8 *in, u32 inLen);
	void send(u32 node, u32 channel, u32 len, const u8 *data);
	void sendWithRepeat(u32 node, u32 channel, bool repeat, u32 len, const u8 *data, bool repeatFirst);
	void receive(u32 channel);
	u8 senseLine(u32 node) const { return node == boards.size() ? 0x8E : 0x8F; }

	std::vector<JvsBoard> boards;
	// games that upload their own MIE program use variants of the protocol (Flycast's names):
	// Crazy Taxi and The House of the Dead 2 swap the 0x13 / 0x17 commands ("crazy" mode), the HOTD2
	// prototype also transmits on 0x15
	bool crazyMode = false;
	bool hotd2p = false;
	u8 repeatRequest[32][256] {};	// per node: length, then the request appended to transmissions
	u8 receiveBuffer[32][258] {};	// per channel: answers waiting to be read
	u32 receiveLength[32] {};
	u8 eeprom[128];
#ifdef VNBA_OWN_FRONT
	u8 playerNum = 0;	// Flycast's maple_device field, kept in states
#endif
};

// firmware being uploaded (not saved, as on Flycast)
std::unique_ptr<u8[]> firmware;

u32 Mie::RawDma(const u32 *inWords, u32 inLen, u32 *outWords)
{
	const u8 *in = (const u8 *)inWords + 4;
	const u32 dataLen = inLen - 4;
	const u32 cmd = inWords[0] & 0xff;
	static int mapleLog = getenv("VNBA_MAPLE_LOG") ? atoi(getenv("VNBA_MAPLE_LOG")) : 0;	// tests
	if (mapleLog > 0) {
		mapleLog--;
		fprintf(stderr, "MAPLE cmd %02x len %u:", cmd, inLen);
		for (u32 k = 0; k < std::min(inLen, 24u); k++) fprintf(stderr, " %02x", ((const u8 *)inWords)[k]);
		fprintf(stderr, "\n");
	}
	outp = (u8 *)outWords;
	outLen = 0;

	// standard Maple replies: header with the answer code, addresses swapped, data size
	auto standard = [&](u32 code) {
		const u32 reci = (inWords[0] >> 8) & 0xff;
		const u32 sender = (inWords[0] >> 16) & 0xff;
		outWords[0] = code | (sender << 8) | (reci << 16) | (((outLen - 4) / 4) << 24);
		return outLen;
	};
	switch (cmd)
	{
	case MDC_JVSSelfTest:
		outp += 4; outLen += 4;
		w32(0);
		return standard(MDRS_JVSSelfTestReply);
	case MDC_DeviceRequest:
		outp += 4; outLen += 4;
		return standard(MDRS_DeviceStatus);
	case MDC_AllStatusReq:
		outp += 4; outLen += 4;
		return standard(MDRS_DeviceStatusAll);
	case MDC_DeviceReset:
	case MDC_DeviceKill:
		outp += 4; outLen += 4;
		return standard(MDRS_DeviceReply);

	case MDC_JVSCommand:
		jvsCommand(in, dataLen);
		break;

	case MDC_JVSUploadFirmware:
	{
		constexpr u32 kSize = 0x10000;
		if (!firmware) {
			firmware.reset(new u8[kSize + 0x20]);
			memset(firmware.get(), 0, kSize + 0x20);
		}
		if (in[1] == 0xff) {	// end of upload
			const u32 hash = XXH32(firmware.get(), kSize, 0);
			INFO_LOG(MAPLE, "VNBA: MIE program uploaded, hash %08x", hash);
			hotd2p = hash == 0xa6784e26;
			crazyMode = hash == 0xa7c50459	// Crazy Taxi
					|| hash == 0xae841e36	// The House of the Dead 2
					|| hotd2p;
			firmware.reset();
			for (auto& r : repeatRequest)
				r[0] = 0;
			reply(MDRS_DeviceReply);
			break;
		}
		const u32 bytes = in[0] == 0xff ? 0x1C : 0x18;
		const u16 addr = (in[2] << 8) | in[3];
		memcpy(firmware.get() + addr, in + 4, bytes);
		u8 sum = 0;
		for (int i = 0; i < 0x1C; i++)
			sum += in[i];
		reply(MDC_JVSUploadFirmware, 1);
		w32(sum);
		reply(MDRS_DeviceReply);
		break;
	}

	case MDC_JVSGetId:
	{
		static const char id[56] = "315-6149    COPYRIGHT SEGA ENTERPRISES CO,LTD.  1998";
		reply(MDRS_JVSGetIdReply, 7);
		wbytes(id, 28);
		reply(MDRS_JVSGetIdReply, 5);
		wbytes(id + 28, 20);
		break;
	}

	default:
		INFO_LOG(MAPLE, "VNBA MIE: unknown Maple command %x", cmd);
		reply(MDRE_UnknownCmd);
		break;
	}
	return outLen;
}

void Mie::send(u32 node, u32 channel, u32 len, const u8 *data)
{
	if (node - 1 >= boards.size())
		return;
	u8 answer[256];
	const u32 n = boards[node - 1].message(data, len, answer);
	static int jvsLog = getenv("VNBA_JVS_LOG") ? atoi(getenv("VNBA_JVS_LOG")) : 0;	// tests: packets to log
	if (jvsLog > 0) {
		jvsLog--;
		fprintf(stderr, "JVS %u >", node);
		for (u32 k = 0; k < len; k++) fprintf(stderr, " %02x", data[k]);
		fprintf(stderr, "  <");
		for (u32 k = 0; k < n; k++) fprintf(stderr, " %02x", answer[k]);
		fprintf(stderr, "\n");
	}
	if (n == 0 || receiveLength[channel] + n + 3 > sizeof(receiveBuffer[0]))
		return;
	u8 *p = &receiveBuffer[channel][receiveLength[channel]];
	if (crazyMode) {	// that program's framing: status, length, answer
		p[0] = 0;	// ok
		p[1] = n;
		memcpy(p + 2, answer, n);
		receiveLength[channel] += n + 2;
		return;
	}
	p[0] = node;
	p[1] = 0;	// ok
	p[2] = n;
	memcpy(p + 3, answer, n);
	receiveLength[channel] += n + 3;
}

void Mie::sendWithRepeat(u32 node, u32 channel, bool repeat, u32 len, const u8 *data, bool repeatFirst)
{
	u8 buf[512];
	if (data != nullptr)
		memcpy(buf, data, len);
	if (node == 0xff) {	// broadcast
		for (u32 i = 0; i < boards.size(); i++)
			send(i + 1, channel, len, buf);
		return;
	}
	if (node < 1 || node > 32)
		return;
	const u32 rlen = repeatRequest[node - 1][0];
	if (repeat && rlen > 0) {
		if (repeatFirst) {
			memmove(buf + rlen, buf, len);
			memcpy(buf, &repeatRequest[node - 1][1], rlen);
		}
		else
			memcpy(buf + len, &repeatRequest[node - 1][1], rlen);
		len += rlen;
	}
	send(node, channel, len, buf);
}

void Mie::receive(u32 channel)
{
	constexpr u32 kHeader = 5 * 4 + 3;
	const u32 words = (receiveLength[channel] + kHeader - 1) / 4 + 1;
	if (receiveLength[channel] == 0) {
		reply(MDRS_JVSReply, 5);
		w8(0x32);
	}
	else {
		reply(MDRS_JVSReply, words);
		w8(0x16);
	}
	w8(0xff); w8(0xff); w8(0xff);
	w32(0xffffff00);
	w32(0);
	w32(0);
	if (receiveLength[channel] == 0) {
		w32(0);
		return;
	}
	w8(0);
	w8(channel);
	w8(crazyMode ? 0x8E : senseLine(receiveBuffer[channel][0]));
	const u32 pad = words * 4 - kHeader;
	memcpy(outp, receiveBuffer[channel], receiveLength[channel]);
	memset(outp + receiveLength[channel], 0, pad - receiveLength[channel]);
	outp += pad;
	outLen += pad;
	receiveLength[channel] = 0;
}

void Mie::jvsCommand(const u8 *in, u32 inLen)
{
	if (inLen == 0) {
		reply(MDRS_JVSReply);
		return;
	}
	u32 sub = in[0];
	if (crazyMode && (sub == 0x13 || sub == 0x17))	// that program's protocol: 0x13 and 0x17 swapped
		sub ^= 0x13 ^ 0x17;
	u8 node = 0;
	const u8 *cmd = nullptr;
	u32 len = 0;
	u8 channel = 0;
	if (inLen >= 3) {
		if (sub != 0x13 && inLen >= 8) {
			node = in[6];
			len = in[7];
			cmd = &in[8];
			channel = in[5] & 0x1f;
		}
		else {
			node = in[1];
			len = in[2];
			cmd = &in[3];
		}
	}
	// standard answer to the transmit requests
	auto txReply = [&](u8 code, u8 sense) {
		reply(MDRS_JVSReply, 1);
		w8(code);
		w8(channel);
		w8(sense);
		w8(0);
	};
	switch (sub)
	{
	case 0x13:	// store the request appended to later transmissions
		if (len > 0 && node > 0 && node <= 0x1f) {
			repeatRequest[node - 1][0] = len;
			memcpy(&repeatRequest[node - 1][1], cmd, len);
		}
		reply(MDRS_JVSReply, 1);
		w8(in[0] + 1);
		w8(0);
		w8(len + 1);
		w8(0);
		break;
	case 0x15:	// receive
		receive(in[1]);
		if (hotd2p) {	// that prototype's program also transmits here
			sendWithRepeat(node, channel, true, len, cmd, false);
			txReply(0x18, senseLine(node));
		}
		break;
	case 0x17:	// transmit
		receiveLength[channel] = 0;
		sendWithRepeat(node, channel, false, len, cmd, false);
		txReply(0x18, 0x8E);
		break;
	case 0x19:	// transmit with the stored request first
		receiveLength[channel] = 0;
		sendWithRepeat(node, channel, true, len, cmd, true);
		txReply(0x18, senseLine(node));
		break;
	case 0x21:	// transmit with the stored request after
		receiveLength[channel] = 0;
		sendWithRepeat(node, channel, true, len, cmd, false);
		txReply(0x18, senseLine(node));
		break;
	case 0x35:	// receive, then several transmissions
		receive(channel);
		[[fallthrough]];
	case 0x27:	// several transmissions
	{
		receiveLength[channel] = 0;
		const u32 count = in[6];
		u32 i = 7;
		for (u32 c = 0; c < count; c++) {
			node = in[i];
			len = in[i + 1];
			cmd = &in[i + 2];
			i += len + 2;
			sendWithRepeat(node, channel, true, len, cmd, false);
		}
		txReply(0x26, senseLine(node));
		break;
	}
	case 0x33:	// receive, then transmit
		receive(channel);
		sendWithRepeat(node, channel, true, len, cmd, false);
		txReply(0x18, senseLine(node));
		break;

	case 0x0B:	// EEPROM write, saved to disk at once
	{
		const int addr = in[1] % sizeof(eeprom);
		const int size = std::min((int)sizeof(eeprom) - addr, (int)in[2]);
		memcpy(eeprom + addr, in + 4, size);
		const std::string path = eepromPath();
		if (FILE *f = nowide::fopen(path.c_str(), "wb")) {
			std::fwrite(eeprom, 1, sizeof(eeprom), f);
			std::fclose(f);
		}
		else
			WARN_LOG(MAPLE, "VNBA: cannot save the EEPROM to %s", path.c_str());
		reply(MDRS_JVSReply, 1);
		wbytes(eeprom, 4);
		break;
	}
	case 0x03:	// EEPROM read: from the address to the end
	{
		if (vnba::game::profile().eepromRead)	// the game's settings there (free play...)
			vnba::game::profile().eepromRead(eeprom);
		const int addr = in[1] % sizeof(eeprom);
		reply(MDRS_JVSReply, sizeof(eeprom) / 4);
		wbytes(eeprom + addr, sizeof(eeprom) - addr);
		break;
	}
	case 0x31:	// DIP switches and board inputs
		reply(MDRS_JVSReply, 5);
		w8(0x32);
		w8(0xff); w8(0xff); w8(0xff);
		w8(0x00);
		w8(0xff);
		w8(0xf9);	// bit 0: 1 = VGA (31 kHz) monitor
		w8(0xff);
		w32(0); w32(0); w32(0);
		break;
	case 0x01:
		reply(MDRS_JVSReply, 1);
		w8(2); w8(0); w8(0); w8(0);
		break;

	// RS-422 port: nothing connected
	case 0x41:
	case 0x47:
	case 0x49:
	case 0x4b:
	case 0x4f:
		break;
	case 0x4d:	// receive: no data
		reply(MDRS_JVSReply, 1);
		w8(0); w8(0); w8(0); w8(0xff);
		break;

	default:
		INFO_LOG(MAPLE, "VNBA MIE: unknown JVS sub-command %x", sub);
		reply(MDRE_UnknownCmd);
		break;
	}
}

// ---------------------------------------------------------------------------------------------
// Maple DMA
// ---------------------------------------------------------------------------------------------
enum { OpStart = 0, OpOccupy = 2, OpReset = 3, OpOccupyCancel = 4, OpNop = 7 };

#ifdef VNBA_OWN_FRONT
std::shared_ptr<Mie> mie;	// on bus A
Mie *busDevice(u32 bus) { return bus == 0 ? mie.get() : nullptr; }
#else
maple_device *busDevice(u32 bus) { return MapleDevices[bus][5].get(); }
#endif

void doDma()
{
	u32 addr = SB_MDSTAR;
#ifdef VNBA_OWN_FRONT
	vnba::front::pollInput(mapleInputState);	// the frontend's input for this poll
#else
	ggpo::getInput(mapleInputState);	// the frontend's input for this poll
#endif

	const bool swap = SB_MMSEL == 0;	// big-endian words
	u32 bytesOut = 0;
	u32 bytesIn = 0;
	for (bool last = false; !last; )
	{
		const u32 h1 = ReadMem32_nommu(addr);
		u32 reply = ReadMem32_nommu(addr + 4) & 0x1FFFFFE0;
		last = (h1 >> 31) == 1;
		const u32 words = (h1 & 0xff) + 1;
		const u32 op = (h1 >> 8) & 7;
		const u32 bus = (h1 >> 16) & 3;
		switch (op)
		{
		case OpStart:
		{
			if (GetMemPtr(reply, 1) == nullptr) {
				INFO_LOG(MAPLE, "VNBA Maple: answer address %x not in RAM", reply);
				reply = 0;
			}
			u32 *frame = (u32 *)GetMemPtr(addr + 8, words * 4);
			if (frame == nullptr) {
				WARN_LOG(MAPLE, "VNBA Maple: command table %x not in RAM", addr);
				SB_MDST = 0;
				mapleDmaOut.clear();
				return;
			}
			const u32 head = swap ? SWAP32(frame[0]) : frame[0];
			const bool aw = settings.platform.isAtomiswave();	// controllers on buses A and B
			const bool console = settings.platform.isConsole();	// Dreamcast: controller and memory card
			auto *dev = aw || console ? nullptr : busDevice(bus);
			u32 dcBuf[256];
			int dcLen = -1;
			if (console) {
				u32 dcIn[256];
				for (u32 i = 0; i < words; i++)
					dcIn[i] = swap ? SWAP32(frame[i]) : frame[i];
				dcLen = vnba::dc::mapleDma(bus, dcIn, words * 4, dcBuf);
			}
			if (dcLen > 0) {
				bytesIn += words * 4 + 3;
				bytesOut += dcLen + 3;
				if (swap)
					for (int i = 0; i < dcLen / 4; i++)
						dcBuf[i] = SWAP32(dcBuf[i]);
				mapleDmaOut.emplace_back(reply, std::vector<u32>(dcBuf, dcBuf + dcLen / 4));
			}
			else if (dev != nullptr || (aw && bus < 2))
			{
				static u32 inBuf[256];
				const u32 *data = frame;
				if (swap) {
					inBuf[0] = head;
					for (u32 i = 1; i < words; i++)
						inBuf[i] = SWAP32(frame[i]);
					data = inBuf;
				}
				u32 outBuf[256];
				const u32 outLen = aw ? (u32)vnba::aw::controllerDma(bus, data, words * 4, outBuf) : dev->RawDma(data, words * 4, outBuf);
				bytesIn += words * 4 + 3;	// start, parity and stop
				bytesOut += outLen + 3;
				if (swap)
					for (u32 i = 0; i < outLen / 4; i++)
						outBuf[i] = SWAP32(outBuf[i]);
				mapleDmaOut.emplace_back(reply, std::vector<u32>(outBuf, outBuf + outLen / 4));
			}
			else
				mapleDmaOut.emplace_back(reply, std::vector<u32>(1, 0xFFFFFFFF));	// no device
			addr += (2 + words) * 4;
			break;
		}
		case OpOccupy:	// light gun timing: no light gun
			if (busDevice(bus) != nullptr)
				bytesIn++;
			addr += 4;
			break;
		case OpOccupyCancel:
			SDCKBOccupied = false;
			addr += 4;
			break;
		case OpReset:
			addr += 4;
			bytesIn++;
			break;
		case OpNop:
			addr += 4;
			break;
		default:
			INFO_LOG(MAPLE, "VNBA Maple: unknown operation %d", op);
			addr += 4;
			break;
		}
	}
	if (!SDCKBOccupied) {
		u32 cycles = sh4CyclesForXfer(bytesIn, 2'000'000 / 8) + sh4CyclesForXfer(bytesOut, 740'000 / 8);
		sh4_sched_request(maple_schid, std::min<u32>(cycles, SH4_MAIN_CLOCK));
	}
}

int dmaEnd(int, int, int, void *)
{
	if (SB_MDEN & 1) {
		for (const auto& [dst, words] : mapleDmaOut) {
			if (dst == 0) {
				asic_RaiseInterrupt(holly_MAPLE_OVERRUN);
				continue;
			}
			memcpy(GetMemPtr(dst, words.size() * 4), words.data(), words.size() * 4);
		}
		SB_MDST = 0;
		asic_RaiseInterrupt(holly_MAPLE_DMA);
	}
	else
		SB_MDST = 0;	// aborted
	mapleDmaOut.clear();
	return 0;
}

void writeMdst(u32, u32 data)
{
	if ((data & 1) && (SB_MDEN & 1)) {
		SB_MDST = 1;
		doDma();
	}
}

void writeMden(u32, u32 data)
{
	SB_MDEN = data & 1;
}

void writeMshtcl(u32, u32 data)
{
	if (data & 1)
		maple_ddt_pending_reset = false;
}

void writeMdapro(u32, u32 data)
{
	if ((data >> 16) == 0x6155)
		SB_MDAPRO = data & 0x00007f7f;
}

} // namespace

#ifndef VNBA_OWN_FRONT
std::shared_ptr<maple_device> createMie()
{
	return std::make_shared<Mie>();
}
#endif

} // namespace vnba::maple

using namespace vnba::maple;

void maple_vblank()
{
	if ((SB_MDEN & 1) == 0)
		return;
	if (SB_MDTSEL == 1) {	// vblank trigger
		if (!maple_ddt_pending_reset) {
			SB_MDST = 1;
			doDma();
			if ((SB_MSYS >> 12) & 1)	// single shot
				maple_ddt_pending_reset = true;
		}
	}
	else {
		maple_ddt_pending_reset = false;
		if (SDCKBOccupied)
			dmaEnd(0, 0, 0, nullptr);
	}
	SDCKBOccupied = false;
}

void maple_Init()
{
	hollyRegs.setWriteHandler<SB_MDST_addr>(writeMdst);
	hollyRegs.setWriteHandler<SB_MDEN_addr>(writeMden);
	hollyRegs.setWriteHandler<SB_MSHTCL_addr>(writeMshtcl);
	hollyRegs.setWriteOnly<SB_MDAPRO_addr>(writeMdapro);
	maple_schid = sh4_sched_register(0, dmaEnd);
}

void maple_Reset(bool)
{
	maple_ddt_pending_reset = false;
	SB_MDTSEL = 0;
	SB_MDEN = 0;
	SB_MDST = 0;
	SB_MSYS = 0x3A980000;
	SB_MSHTCL = 0;
	SB_MDAPRO = 0x00007F00;
	SB_MMSEL = 1;
	mapleDmaOut.clear();
}

void maple_Term()
{
	mcfg_DestroyDevices();
	sh4_sched_unregister(maple_schid);
	maple_schid = -1;
}

// Device hot-plugging is a Dreamcast feature; the arcade's devices are fixed
void maple_ReconnectDevices() {}
void maple_ReconnectDevice(int, int) {}

#ifdef VNBA_OWN_FRONT
// ---- device list (Flycast's maple_cfg.cpp layout in save states) ----

void mcfg_CreateDevices()
{
	if (mie == nullptr)
		mie = std::make_shared<Mie>();
}

// full = false: on loading a state, the MIE stays (its EEPROM comes from the state)
void mcfg_DestroyDevices(bool full)
{
	if (full)
		mie.reset();
}

void mcfg_SerializeDevices(Serializer& ser)
{
	ser << maple_ddt_pending_reset;
	ser << SDCKBOccupied;
	ser << (u32)mapleDmaOut.size();
	for (const auto& [address, words] : mapleDmaOut) {
		ser << address;
		ser << (u32)words.size();
		ser.serialize(words.data(), words.size());
	}
	for (int bus = 0; bus < MAPLE_PORTS; bus++)
		for (int port = 0; port < 6; port++)
		{
			const bool here = bus == 0 && port == 5 && mie != nullptr;
			ser << (u8)(here ? MDT_NaomiJamma : MDT_None);
			if (here)
				mie->serialize(ser);
		}
}

void mcfg_DeserializeDevices(Deserializer& deser)
{
	if (deser.version() < Deserializer::V47)
		throw Deserializer::Exception("VNBA: save state too old");
	deser >> maple_ddt_pending_reset;
	deser >> SDCKBOccupied;
	mapleDmaOut.clear();
	u32 count;
	deser >> count;
	for (u32 i = 0; i < count; i++) {
		u32 address, size;
		deser >> address;
		deser >> size;
		mapleDmaOut.emplace_back(address, std::vector<u32>(size));
		deser.deserialize(mapleDmaOut.back().second.data(), size);
	}
	for (int bus = 0; bus < MAPLE_PORTS; bus++)
		for (int port = 0; port < 6; port++)
		{
			u8 type;
			deser >> type;
			if (type == MDT_None)
				continue;
			if (type == MDT_SegaController) {		// older state: Flycast's controller on bus B / C
				deser.skip<u8>();
				continue;
			}
			if (type == MDT_SegaVMU) {				// and its memory card
				deser.skip(1 + 128 * 1024 + 192 + 48 * 32);
				continue;
			}
			if (type != MDT_NaomiJamma || bus != 0 || port != 5 || mie == nullptr)
				throw Deserializer::Exception("VNBA: unexpected Maple device in save state");
			mie->deserialize(deser);
		}
}
#endif
