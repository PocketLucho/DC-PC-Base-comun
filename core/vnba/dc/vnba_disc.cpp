// NAOMI recompilation base: disc images of Dreamcast games (see vnba_disc.h).
#include "vnba_disc.h"
#include "stdclass.h"
#include <libchdr/chd.h>
#include <nowide/cstdio.hpp>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace vnba::disc {
namespace {

constexpr u32 kChdSector = 2352 + 96;	// CHD CD images: raw sector + subcode

std::string extensionOf(const std::string& path)
{
	const size_t dot = path.find_last_of('.');
	std::string e = dot == std::string::npos ? std::string() : path.substr(dot + 1);
	for (char& c : e)
		c = (char)tolower((u8)c);
	return e;
}

s64 fileSizeOf(FILE *f)
{
	std::fseek(f, 0, SEEK_END);
#ifdef _WIN32
	const s64 n = _ftelli64(f);
#else
	const s64 n = ftello(f);
#endif
	std::fseek(f, 0, SEEK_SET);
	return n;
}

bool seekTo(FILE *f, s64 pos)
{
#ifdef _WIN32
	return _fseeki64(f, pos, SEEK_SET) == 0;
#else
	return fseeko(f, pos, SEEK_SET) == 0;
#endif
}

u32 bigEndian(u32 v) { return (v << 24) | ((v & 0xff00) << 8) | ((v >> 8) & 0xff00) | (v >> 24); }

} // namespace

std::unique_ptr<Disc> Disc::open(const std::string& path)
{
	std::unique_ptr<Disc> d(new Disc());
	const std::string ext = extensionOf(path);
	if (ext == "chd")
		d->openChd(path);
	else if (ext == "gdi")
		d->openGdi(path);
	else
		throw FlycastException("Unknown disc image: use .chd or .gdi");
	if (d->list.size() < 3 || d->list[2].start != kDataFad)
		throw FlycastException("Not a Dreamcast GD-ROM image: " + path);
	return d;
}

Disc::~Disc()
{
	for (Track& t : list)
		if (t.file != nullptr)
			std::fclose(t.file);
	if (chd != nullptr)
		chd_close(chd);
}

void Disc::openChd(const std::string& path)
{
	FILE *f = nowide::fopen(path.c_str(), "rb");
	if (f == nullptr)
		throw FlycastException("Cannot open " + path);
	chd_file *c = nullptr;
	if (chd_open_file(f, CHD_OPEN_READ, nullptr, &c) != CHDERR_NONE)
		throw FlycastException("Invalid CHD file: " + path);
	chd = c;
	const chd_header *h = chd_get_header(c);
	if (h->hunkbytes == 0 || h->hunkbytes % kChdSector != 0)
		throw FlycastException("Not a disc CHD: " + path);
	sectorsPerHunk = h->hunkbytes / kChdSector;

	u32 fad = 150;		// on the disc
	u32 stored = 0;		// in the image (each track padded to 4 sectors)
	for (;;)
	{
		char text[512], type[32] = "", sub[32] = "", pgType[32] = "", pgSub[32] = "";
		int id = 0, frames = 0, pad = 0, pregap = 0, postgap = 0;
		u32 len, tag;
		u8 flags;
		const u32 i = (u32)list.size();
		bool swapAudio = true;	// audio is stored big endian (not in the oldest GD-ROM format)
		if (chd_get_metadata(c, GDROM_TRACK_METADATA_TAG, i, text, sizeof(text), &len, &tag, &flags) != CHDERR_NONE) {
			swapAudio = false;
			if (chd_get_metadata(c, GDROM_OLD_METADATA_TAG, i, text, sizeof(text), &len, &tag, &flags) != CHDERR_NONE)
				break;
		}
		text[sizeof(text) - 1] = 0;
		if (sscanf(text, "TRACK:%d TYPE:%31s SUBTYPE:%31s FRAMES:%d PAD:%d PREGAP:%d PGTYPE:%31s PGSUB:%31s POSTGAP:%d",
				&id, type, sub, &frames, &pad, &pregap, pgType, pgSub, &postgap) < 5 || id != (int)i + 1 || frames <= 0)
			throw FlycastException("Invalid CHD track list: " + path);
		const u32 inFile = pregap > 0 && pgType[0] == 'V' ? (u32)pregap : 0;	// the pregap is stored too
		Track t;
		t.data = strcmp(type, "AUDIO") != 0;
		t.sectorSize = !strcmp(type, "MODE1") || !strcmp(type, "MODE1/2048") ? 2048
				: !strcmp(type, "MODE2") || !strcmp(type, "MODE2/2336") ? 2336 : 2352;
		t.swapAudio = !t.data && swapAudio;
		t.start = fad + pregap;
		fad = t.start + frames - inFile;
		t.end = fad - 1 - pad;
		t.offset = (s64)stored + inFile - t.start;
		stored += (frames + 3) & ~3;
		list.push_back(t);
	}
}

void Disc::openGdi(const std::string& path)
{
	FILE *f = nowide::fopen(path.c_str(), "rb");
	if (f == nullptr)
		throw FlycastException("Cannot open " + path);
	std::string text(16384, '\0');
	text.resize(std::fread(&text[0], 1, text.size(), f));
	std::fclose(f);
	const size_t slash = get_last_slash_pos(path);
	const std::string folder = slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
	std::istringstream in(text);
	int count = 0;
	in >> count;
	for (int i = 0; i < count; i++)
	{
		// number, first sector, control (4 data, 0 audio), sector size, "file", offset
		u32 number = 0, lba = 0, ctrl = 0, size = 0;
		s64 offset = 0;
		std::string name;
		in >> number >> lba >> ctrl >> size >> std::ws;
		if (in.peek() == '"') {
			in.get();
			std::getline(in, name, '"');
		}
		else
			in >> name;
		in >> offset;
		if (!in || number != (u32)i + 1 || (size != 2352 && size != 2048))
			throw FlycastException("Invalid GDI file: " + path);
		Track t;
		t.file = nowide::fopen((folder + name).c_str(), "rb");
		if (t.file == nullptr)
			throw FlycastException("Cannot open the disc's track " + folder + name);
		t.start = lba + 150;
		t.data = (ctrl & 4) != 0;
		t.sectorSize = size;
		t.offset = offset - (s64)t.start * size;
		const s64 bytes = fileSizeOf(t.file) - offset;
		t.end = t.start + (u32)std::max<s64>(bytes / size, 1) - 1;
		list.push_back(t);
	}
}

bool Disc::rawSector(const Track& t, u32 fad, u8 *dst)
{
	if (t.file != nullptr)
		return seekTo(t.file, t.offset + (s64)fad * t.sectorSize) && std::fread(dst, 1, t.sectorSize, t.file) == t.sectorSize;
	const s64 pos = t.offset + fad;
	if (pos < 0)
		return false;
	const u32 index = (u32)(pos / sectorsPerHunk);
	Hunk *h = &cache[0];
	for (Hunk& c : cache) {
		if (c.index == index) {
			h = &c;
			break;
		}
		if (c.used < h->used)
			h = &c;	// the least recently used
	}
	if (h->index != index) {
		h->data.resize(sectorsPerHunk * kChdSector);
		h->index = ~0u;
		if (chd_read(chd, index, h->data.data()) != CHDERR_NONE)
			return false;
		h->index = index;
	}
	h->used = ++useCount;
	memcpy(dst, &h->data[(pos % sectorsPerHunk) * kChdSector], t.sectorSize);
	if (t.swapAudio)
		for (u32 i = 0; i + 1 < t.sectorSize; i += 2)
			std::swap(dst[i], dst[i + 1]);
	return true;
}

bool Disc::read(u32 fad, u32 count, u8 *dst, u32 sectorSize)
{
	bool all = true;
	for (u32 i = 0; i < count; i++, fad++, dst += sectorSize)
	{
		u8 raw[2352];
		const Track *track = nullptr;
		for (const Track& t : list)
			if (fad >= t.start && fad <= t.end)
				track = &t;
		if (track == nullptr || !rawSector(*track, fad, raw)) {
			memset(dst, 0, sectorSize);
			all = false;
			continue;
		}
		if (track->sectorSize == sectorSize)
			memcpy(dst, raw, sectorSize);
		else if (sectorSize == 2048)	// the user data of a raw sector: mode 1 at 16, mode 2 at 24 (2336: at 8)
			memcpy(dst, raw + (track->sectorSize == 2336 ? 8 : raw[15] == 1 ? 16 : 24), 2048);
		else {
			memset(dst, 0, sectorSize);
			memcpy(dst, raw, std::min(sectorSize, track->sectorSize));
		}
	}
	return all;
}

u32 Disc::trackAt(u32 fad, u32& elapsed) const
{
	elapsed = 0;
	if (fad >= kLeadOutFad)
		return 0xAA;
	u32 n = 0;
	for (u32 i = 0; i < list.size(); i++)
		if (fad >= list[i].start) {
			n = i + 1;
			elapsed = fad - list[i].start;
		}
	return n;
}

void Disc::toc(u32 *out, int area) const
{
	memset(out, 0xff, 102 * 4);
	auto entry = [](bool data, u32 value) { return bigEndian(((data ? 0x41u : 0x01u) << 24) | value); };	// control, ADR 1
	const u32 first = area == 1 ? 3 : 1, last = area == 1 ? (u32)list.size() : 2;
	for (u32 i = first; i <= last; i++)
		out[i - 1] = entry(list[i - 1].data, list[i - 1].start);
	out[99] = entry(list[first - 1].data, first << 16);
	out[100] = entry(list[last - 1].data, last << 16);
	out[101] = entry(true, area == 1 ? kLeadOutFad : list[1].end + 1);
}

bool Disc::findFile(const std::string& name, u32& fad, u32& size)
{
	auto le32 = [](const u8 *p) { return (u32)(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24)); };
	u8 pvd[2048];
	if (!read(kDataFad + 16, 1, pvd) || pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) != 0)
		return false;
	const u32 dirLba = le32(pvd + 156 + 2), dirSize = std::min<u32>(le32(pvd + 156 + 10), 1u << 20);
	std::vector<u8> dir((dirSize + 2047) & ~2047u);
	if (!read(dirLba + 150, (u32)dir.size() / 2048, dir.data()))
		return false;
	for (size_t p = 0; p + 34 < dir.size(); )
	{
		const u32 len = dir[p];
		if (len == 0) {		// records do not cross sectors
			p = (p / 2048 + 1) * 2048;
			continue;
		}
		const u32 nameLen = dir[p + 32];
		if (p + 33 + nameLen > dir.size())
			break;
		std::string entry((const char *)&dir[p + 33], nameLen);
		entry = entry.substr(0, entry.find(';'));
		if ((dir[p + 25] & 2) == 0 && strcasecmp(entry.c_str(), name.c_str()) == 0) {
			fad = le32(&dir[p + 2]) + 150;
			size = le32(&dir[p + 10]);
			return true;
		}
		p += len;
	}
	return false;
}

} // namespace vnba::disc
