// VIRTUA NBA - RECOMP: X76F100 serial flash (phase 2, milestone 5).
//
// A 112-byte secure serial flash with read and write passwords, used twice on a NAOMI:
// the main board's ID chip (bit-banged by the BIOS through the SH-4 port PDTRA) and the ROM
// board's ID chip (through cartridge register 0x5F7078/0x5F707C). The BIOS reads both while
// booting; the game never touches them.
//
// Protocol (I2C-like, clocked by the host):
//   chip select low enables the chip; a reset pulse (RST rising while selected) starts the
//   "response to reset" stream: 4 bytes shifted out LSB first on falling clock edges.
//   A start condition (SDA falling while SCL high) begins a transaction: command byte, 8 password
//   bytes, then 0x55 (acknowledge polling); afterwards data bytes are read (MSB first, rising
//   clock edges, the host acks each byte with SDA low) or written in 8-byte pages.
//   Command bits 4-1 select an 8-byte sector; bit 0 = read, bit 7 = write.
// Passwords are accepted whatever they are (as on Flycast, the BIOS uses the right ones anyway).
//
// The state is saved in the same order as Flycast's X76F100SerialFlash so save states stay
// compatible.
#pragma once
#include "types.h"
#include "serialize.h"
#include <cstring>

namespace vnba::naomi {

class X76F100
{
public:
	// image: 4 bytes response to reset, 8 write password, 8 read password, 112 data
	void setImage(const u8 *image)
	{
		memcpy(resetResponse_, image, 4);
		memcpy(writePassword_, image + 4, 8);
		memcpy(readPassword_, image + 12, 8);
		memcpy(data_, image + 20, sizeof(data_));
	}
	const u8 *data() const { return data_; }

	void reset()
	{
		scl_ = sclEdge_ = sdaIn_ = sdaOut_ = rst_ = cs_ = false;
		state_ = Idle;
		bit_ = byte_ = cmd_ = shift_ = 0;
		memset(page_, 0, sizeof(page_));
	}

	bool readSDA() const { return cs_ ? true : sdaOut_; }

	void writeCS(bool v)
	{
		if (cs_ != v) {	// any edge stops the current transaction
			state_ = Idle;
			if (v)
				sdaOut_ = false;
		}
		cs_ = v;
	}

	void writeRST(bool v)
	{
		if (v && !rst_ && !cs_) {
			state_ = ResetResponse;
			bit_ = 0;
			byte_ = 0;
		}
		rst_ = v;
	}

	void writeSCL(bool v)
	{
		if (!cs_)
			clock(v);
		sclEdge_ = scl_ != v;
		scl_ = v;
	}

	void writeSDA(bool v)
	{
		// start / stop conditions: SDA changes while the clock stays high
		if (scl_ && !sclEdge_ && !cs_) {
			if (!sdaIn_ && v) {			// stop
				state_ = Idle;
				sdaOut_ = false;
			}
			if (sdaIn_ && !v) {			// start
				if (state_ == Idle)
					state_ = Command;
				bit_ = byte_ = shift_ = 0;
				sdaOut_ = false;
			}
		}
		sdaIn_ = v;
	}

	void serialize(Serializer& ser) const
	{
		ser << page_;
		ser << scl_;
		ser << sclEdge_;
		ser << sdaIn_;
		ser << sdaOut_;
		ser << rst_;
		ser << cs_;
		ser << state_;
		ser << cmd_;
		ser << byte_;
		ser << bit_;
		ser << shift_;
	}
	void deserialize(Deserializer& deser)
	{
		deser >> page_;
		deser >> scl_;
		deser >> sclEdge_;
		deser >> sdaIn_;
		deser >> sdaOut_;
		deser >> rst_;
		deser >> cs_;
		deser >> state_;
		deser >> cmd_;
		deser >> byte_;
		deser >> bit_;
		deser >> shift_;
	}

private:
	// same numbering as Flycast's, it is saved in states
	enum State : int { Idle, ResetResponse, Command, Password, AckPolling, Reading, Writing };

	int offset() const	// position in the data array of the current byte, -1 past the end
	{
		const int o = ((cmd_ >> 1) & 0xf) * 8 + byte_;
		return o < (int)sizeof(data_) ? o : -1;
	}

	void clock(bool v)
	{
		const bool rising = !scl_ && v;
		const bool falling = scl_ && !v;
		switch (state_)
		{
		case Idle:
			break;
		case ResetResponse:
			if (falling) {
				if (bit_ == 0)
					shift_ = resetResponse_[byte_];
				sdaOut_ = shift_ & 1;
				shift_ >>= 1;
				if (++bit_ == 8) {
					bit_ = 0;
					byte_ = (byte_ + 1) % 4;
				}
			}
			break;
		case Command:
		case Password:
		case AckPolling:
		case Writing:
			if (!rising)
				break;
			if (bit_ < 8) {	// shift in, MSB first
				shift_ = (u8)(shift_ << 1) | (sdaIn_ ? 1 : 0);
				bit_++;
				break;
			}
			// 9th clock: the byte is complete, the chip acknowledges
			sdaOut_ = false;
			byteReceived(shift_);
			bit_ = 0;
			shift_ = 0;
			break;
		case Reading:
			if (!rising)
				break;
			if (bit_ < 8) {	// shift out, MSB first
				if (bit_ == 0) {
					const int o = offset();
					shift_ = o >= 0 ? data_[o] : 0;
				}
				sdaOut_ = (shift_ >> 7) & 1;
				shift_ <<= 1;
				bit_++;
			}
			else {
				bit_ = 0;
				sdaOut_ = false;
				if (!sdaIn_)	// host acknowledged: next byte
					byte_++;
			}
			break;
		}
	}

	void byteReceived(u8 b)
	{
		switch (state_)
		{
		case Command:
			cmd_ = b;
			state_ = Password;
			break;
		case Password:
			page_[byte_++] = b;
			if (byte_ == sizeof(page_))
				state_ = AckPolling;	// password not checked
			break;
		case AckPolling:
			if (b == 0x55) {
				if ((cmd_ & 0x81) == 0x81)
					state_ = Reading;
				else if ((cmd_ & 0x81) == 0x80)
					state_ = Writing;
			}
			break;
		case Writing:
			if (byte_ >= sizeof(page_))	// no restart after the password: ignored
				break;
			page_[byte_++] = b;
			if (byte_ == sizeof(page_)) {
				if (cmd_ == 0xfc)		// change write password: (not stored, as on Flycast)
					memcpy(page_, writePassword_, sizeof(page_));
				else if (cmd_ == 0xfe)	// change read password
					memcpy(page_, readPassword_, sizeof(page_));
				else
					for (byte_ = 0; byte_ < sizeof(page_); byte_++) {
						const int o = offset();
						if (o < 0)
							break;
						data_[o] = page_[byte_];
					}
				byte_ = 0;
			}
			break;
		default:
			break;
		}
	}

	u8 data_[112] {};
	u8 readPassword_[8] {};
	u8 writePassword_[8] {};
	u8 resetResponse_[4] { 0x19, 0x00, 0xaa, 0x55 };
	// saved state
	u8 page_[8] {};
	bool scl_ = false;
	bool sclEdge_ = false;
	bool sdaIn_ = false;
	bool sdaOut_ = false;
	bool rst_ = false;
	bool cs_ = false;
	State state_ = Idle;
	u8 cmd_ = 0;
	u8 byte_ = 0;
	u8 bit_ = 0;
	u8 shift_ = 0;
};

} // namespace vnba::naomi
