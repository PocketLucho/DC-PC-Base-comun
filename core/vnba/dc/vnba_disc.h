// NAOMI recompilation base: disc images of Dreamcast games (GD-ROM): .chd (libchdr) and .gdi.
// Sector addresses are FADs (sector number + 150), as the GD-ROM drive uses them.
#pragma once
#include "types.h"
#include <memory>
#include <string>
#include <vector>

struct _chd_file;	// libchdr

namespace vnba::disc {

constexpr u32 kDataFad = 45150;		// the high-density area: track 3, the game's data
constexpr u32 kLeadOutFad = 549300;

struct Track {
	u32 start = 0, end = 0;	// FADs, both included
	bool data = false;
	u32 sectorSize = 2352;	// as stored in the image
	// .gdi: the track's file; .chd: position of the track in the image
	FILE *file = nullptr;
	s64 offset = 0;			// file: bytes; chd: sectors, both relative to FAD 0
	bool swapAudio = false;
};

class Disc
{
public:
	// throws FlycastException with a message for the user
	static std::unique_ptr<Disc> open(const std::string& path);
	~Disc();

	// 2048-byte data sectors, or 2352-byte audio ones; what is not in the image reads as zeros
	// (returns false if any was missing)
	bool read(u32 fad, u32 count, u8 *dst, u32 sectorSize = 2048);
	const std::vector<Track>& tracks() const { return list; }
	// the track that contains 'fad' (1..n, 0xAA in the lead out) and the sectors since its start
	u32 trackAt(u32 fad, u32& elapsed) const;
	// table of contents of an area (0: single density, 1: high density), 102 words, big endian as the drive
	void toc(u32 *out, int area) const;
	// a file in the root folder of the data area: its first sector and size
	bool findFile(const std::string& name, u32& fad, u32& size);

private:
	bool rawSector(const Track& t, u32 fad, u8 *dst);
	void openChd(const std::string& path);
	void openGdi(const std::string& path);

	std::vector<Track> list;
	::_chd_file *chd = nullptr;
	u32 sectorsPerHunk = 0;
	// the last hunks read: data and CD audio streams alternate
	struct Hunk { u32 index = ~0u; u32 used = 0; std::vector<u8> data; };
	Hunk cache[8];
	u32 useCount = 0;
};

} // namespace vnba::disc
