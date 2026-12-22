// NAOMI recompilation base: ROM and BIOS loader. Replaces Flycast's hw/naomi/naomi_cart.cpp loader,
// its game table (naomi_roms.cpp), archive readers and EEPROM setup (naomi_flashrom.cpp).
//
// The ROM sets come from the game's profile (vnba::game::profile()): the first set is the main one
// (roms/<romZip>); a child set may leave out the files it shares with it. Each file is looked up by
// CRC (any name), then by name, in the set's zip then in the main set's zip. The BIOS comes from
// the profile's biosZip (data folder, then the game's folder, then the game zips): the revision for
// the selected region (config::Region: 0 Japan, 1 USA, 2 Export, 3 Korea), or any revision found
// (the region then follows it).
#include "vnba_loader.h"
#include "vnba/game/vnba_game.h"
#include "cfg/option.h"
#include "hw/flashrom/nvmem.h"
#include "hw/naomi/naomi_cart.h"	// RomBootID
#include "stdclass.h"
#include <nowide/cstdio.hpp>
#include <zlib.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <iterator>
#include <vector>

bool aot_boot_snapshot_available();
bool aot_boot_use_fallback();
bool bios_loaded;	// a BIOS image was loaded (the boot snapshot can do without)

namespace vnba::loader {
namespace {

// ---- zip archives (stored and deflated entries, as MAME sets use) ----

class Zip
{
public:
	struct Entry {
		std::string name;
		u32 crc;
		u32 method;
		u32 compressedSize;
		u32 size;
		u32 localOffset;
	};

	static std::unique_ptr<Zip> open(const std::string& path)
	{
		FILE *f = nowide::fopen(path.c_str(), "rb");
		if (f == nullptr)
			return nullptr;
		std::unique_ptr<Zip> zip(new Zip(f));
		if (!zip->readDirectory())
			return nullptr;
		return zip;
	}
	~Zip() { std::fclose(file); }

	const Entry *findByCrc(u32 crc) const {
		for (const Entry& e : entries)
			if (e.crc == crc)
				return &e;
		return nullptr;
	}
	const Entry *findByName(const char *name) const {
		for (const Entry& e : entries) {
			const size_t slash = e.name.find_last_of('/');
			const std::string base = slash == std::string::npos ? e.name : e.name.substr(slash + 1);
			if (strcasecmp(base.c_str(), name) == 0)
				return &e;
		}
		return nullptr;
	}

	// reads up to 'len' bytes of the entry; returns the number read
	u32 read(const Entry& e, u8 *dst, u32 len)
	{
		u8 local[30];
		if (std::fseek(file, e.localOffset, SEEK_SET) != 0 || std::fread(local, 1, 30, file) != 30
				|| le32(local) != 0x04034b50)
			return 0;
		const long dataPos = e.localOffset + 30 + le16(local + 26) + le16(local + 28);
		std::vector<u8> comp(e.compressedSize);
		if (std::fseek(file, dataPos, SEEK_SET) != 0
				|| std::fread(comp.data(), 1, comp.size(), file) != comp.size())
			return 0;
		if (e.method == 0) {
			const u32 n = std::min(len, e.size);
			memcpy(dst, comp.data(), n);
			return n;
		}
		if (e.method != 8)
			return 0;
		std::vector<u8> out(e.size);
		z_stream zs {};
		if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
			return 0;
		zs.next_in = comp.data();
		zs.avail_in = (uInt)comp.size();
		zs.next_out = out.data();
		zs.avail_out = (uInt)out.size();
		const int rc = inflate(&zs, Z_FINISH);
		inflateEnd(&zs);
		if (rc != Z_STREAM_END)
			return 0;
		const u32 n = std::min(len, e.size);
		memcpy(dst, out.data(), n);
		return n;
	}

private:
	explicit Zip(FILE *f) : file(f) {}
	static u32 le16(const u8 *p) { return p[0] | (p[1] << 8); }
	static u32 le32(const u8 *p) { return le16(p) | (le16(p + 2) << 16); }

	bool readDirectory()
	{
		// end of central directory record, in the last 64 KB + 22 bytes
		if (std::fseek(file, 0, SEEK_END) != 0)
			return false;
		const long fileSize = std::ftell(file);
		const long tail = std::min<long>(fileSize, 0x10000 + 22);
		std::vector<u8> buf(tail);
		if (std::fseek(file, fileSize - tail, SEEK_SET) != 0 || std::fread(buf.data(), 1, tail, file) != (size_t)tail)
			return false;
		long eocd = -1;
		for (long i = tail - 22; i >= 0; i--)
			if (le32(&buf[i]) == 0x06054b50) {
				eocd = i;
				break;
			}
		if (eocd < 0)
			return false;
		const u32 count = le16(&buf[eocd + 10]);
		const u32 dirSize = le32(&buf[eocd + 12]);
		const u32 dirOffset = le32(&buf[eocd + 16]);
		std::vector<u8> dir(dirSize);
		if (std::fseek(file, dirOffset, SEEK_SET) != 0 || std::fread(dir.data(), 1, dirSize, file) != dirSize)
			return false;
		u32 p = 0;
		for (u32 i = 0; i < count; i++)
		{
			if (p + 46 > dirSize || le32(&dir[p]) != 0x02014b50)
				return false;
			Entry e;
			e.method = le16(&dir[p + 10]);
			e.crc = le32(&dir[p + 16]);
			e.compressedSize = le32(&dir[p + 20]);
			e.size = le32(&dir[p + 24]);
			const u32 nameLen = le16(&dir[p + 28]);
			const u32 extraLen = le16(&dir[p + 30]);
			const u32 commentLen = le16(&dir[p + 32]);
			e.localOffset = le32(&dir[p + 42]);
			if (p + 46 + nameLen > dirSize)
				return false;
			e.name.assign((const char *)&dir[p + 46], nameLen);
			entries.push_back(e);
			p += 46 + nameLen + extraLen + commentLen;
		}
		return true;
	}

	FILE *file;
	std::vector<Entry> entries;
};

// ---- the sets (the game's profile) ----

using vnba::game::RomFile;
using vnba::game::RomSet;
using vnba::game::BiosFile;
const vnba::game::Profile& game() { return vnba::game::profile(); }

std::vector<u8> romImage;
std::string currentSet;
std::string gamePath;
std::string dataFolder;

std::string folderOf(const std::string& path)
{
	const size_t slash = path.find_last_of("/\\");
	return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
}

std::string baseName(const std::string& path)
{
	const size_t slash = path.find_last_of("/\\");
	std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
	const size_t dot = name.find_last_of('.');
	return dot == std::string::npos ? name : name.substr(0, dot);
}

// opens a file of the set or the BIOS in the given archives (by CRC, then by name)
const Zip::Entry *find(const std::vector<Zip *>& zips, u32 crc, const char *name, Zip *&in)
{
	for (Zip *z : zips)
		if (const Zip::Entry *e = z->findByCrc(crc)) {
			in = z;
			return e;
		}
	for (Zip *z : zips)
		if (const Zip::Entry *e = z->findByName(name)) {
			in = z;
			return e;
		}
	return nullptr;
}

bool loadBios(const std::vector<Zip *>& zips, int region)
{
	u8 *bios = nvmem::getBiosData();
	for (int i = 0; i < game().biosCount; i++)
	{
		const BiosFile& b = game().bios[i];
		if (region != -1 && b.region != region)
			continue;
		Zip *zip;
		const Zip::Entry *e = find(zips, b.crc, b.name, zip);
		if (e == nullptr)
			continue;
		if (zip->read(*e, bios, game().biosSize) == 0)
			continue;
		NOTICE_LOG(NAOMI, "VNBA: BIOS %s", b.name);
		if (region == -1 && b.region >= 0)	// (a BIOS without region, Atomiswave: the setting stays)
			config::Region.override(b.region);
		return true;
	}
	return false;
}

// the BIOS for config::Region (or any, which then sets the region)
void loadBios()
{
	std::vector<std::unique_ptr<Zip>> owned;
	std::vector<Zip *> zips;
	auto add = [&](const std::string& path) {
		if (auto z = Zip::open(path)) {
			zips.push_back(z.get());
			owned.push_back(std::move(z));
		}
	};
	add(dataFolder + game().biosZip);
	add(folderOf(gamePath) + game().biosZip);
	add(gamePath);
	if (currentSet != game().sets[0].name)
		add(folderOf(gamePath) + game().romZip);

	if (loadBios(zips, config::Region) || loadBios(zips, -1)) {
		bios_loaded = true;
		return;
	}
	WARN_LOG(NAOMI, "VNBA: no NAOMI BIOS found");
	// the boot snapshot starts the game without the BIOS
	if (!bios_loaded && !aot_boot_snapshot_available() && !aot_boot_use_fallback())
		throw FlycastException(std::string("Error: cannot load BIOS ") + game().biosZip);
	bios_loaded = true;
}

// ---- EEPROM records: two copies of each, with a CRC ----

u16 eepromCrc(const u8 *buf, int size)
{
	int n = 0xdebdeb00;
	auto step = [&]() {
		for (int c = 0; c < 8; c++)
			n = (n & 0x80000000) ? (n << 1) + 0x10210000 : n << 1;
	};
	for (int i = 0; i < size; i++) {
		n &= 0xffffff00;
		n += buf[i];
		step();
	}
	step();
	return n >> 16;
}

// system record (bytes 2-17, copy at 20) and game record (44..., length at 39, copy after it)
void eepromWrite(u8 *eeprom, u32 offset, u8 value)
{
	if (offset >= 2 && offset < 18) {
		eeprom[offset] = value;
		eeprom[offset + 18] = value;
		const u16 crc = eepromCrc(eeprom + 2, 16);
		memcpy(&eeprom[0], &crc, 2);
		memcpy(&eeprom[18], &crc, 2);
	}
	else if (offset >= 44 && (int)offset - 44 < eeprom[39]) {
		eeprom[offset] = value;
		eeprom[offset + eeprom[39]] = value;
		const u16 crc = eepromCrc(eeprom + 44, eeprom[39]);
		memcpy(&eeprom[36], &crc, 2);
		memcpy(&eeprom[40], &crc, 2);
	}
}

} // namespace

void load(const std::string& path, const std::string& dataDir)
{
	unload();
	gamePath = path;
	dataFolder = dataDir;
	if (!dataFolder.empty() && dataFolder.back() != '/' && dataFolder.back() != '\\')
		dataFolder += '/';

	const std::string name = baseName(path);
	const RomSet *set = nullptr;
	for (int i = 0; i < game().setCount; i++)
		if (name == game().sets[i].name)
			set = &game().sets[i];
	if (set == nullptr)
		set = &game().sets[0];	// a renamed zip: look the files up by CRC
	currentSet = set->name;

	std::vector<std::unique_ptr<Zip>> owned;
	std::vector<Zip *> zips;
	if (auto z = Zip::open(path)) {
		zips.push_back(z.get());
		owned.push_back(std::move(z));
	}
	if (set != &game().sets[0])
		if (auto z = Zip::open(folderOf(path) + game().romZip)) {
			zips.push_back(z.get());
			owned.push_back(std::move(z));
		}
	if (zips.empty())
		throw FlycastException(strprintf("Cannot open %s", path.c_str()));

	loadBios();

	romImage.assign(game().romSize, 0xff);
	for (int i = 0; i < set->count; i++)
	{
		const RomFile& f = set->files[i];
		if (f.load == vnba::game::RomLoad::Copy) {
			if ((u64)f.offset + f.length > romImage.size() || (u64)f.source + f.length > romImage.size())
				throw FlycastException("Invalid ROM layout");
			memmove(&romImage[f.offset], &romImage[f.source], f.length);
			continue;
		}
		Zip *zip;
		const Zip::Entry *e = find(zips, f.crc, f.name, zip);
		if (e == nullptr)
			throw FlycastException(strprintf("Cannot find %s", f.name));
		if (f.load == vnba::game::RomLoad::InterleavedWord) {
			// 16-bit words every 4 bytes: this chip holds every other word
			std::vector<u8> buf(f.length);
			if ((u64)f.offset + (u64)f.length * 2 - 2 > romImage.size() || zip->read(*e, buf.data(), f.length) == 0)
				throw FlycastException(strprintf("Cannot read %s", f.name));
			for (u32 k = 0; k + 1 < f.length; k += 2)
				memcpy(&romImage[f.offset + k * 2], &buf[k], 2);
			continue;
		}
		if ((u64)f.offset + f.length > romImage.size() || zip->read(*e, &romImage[f.offset], f.length) == 0)
			throw FlycastException(strprintf("Cannot read %s", f.name));
	}

	settings.content.gameId = set->name;
	settings.content.title = set->title;
	RomBootID bootId;
	memcpy(&bootId, romImage.data(), sizeof(bootId));
	const std::string gameId = trim_trailing_ws(std::string(bootId.gameTitle[0], &bootId.gameTitle[0][32]));
	if (!memcmp(bootId.boardName, "NAOMI", 5) && !gameId.empty())
		settings.content.gameId = gameId;
	NOTICE_LOG(NAOMI, "VNBA: %s [%s]", set->title, settings.content.gameId.c_str());
}

void unload()
{
	romImage.clear();
	romImage.shrink_to_fit();
	currentSet.clear();
	bios_loaded = false;
}

const u8 *rom()
{
	return romImage.empty() ? nullptr : romImage.data();
}

u32 romSize()
{
	return (u32)romImage.size();
}

const std::string& setName()
{
	return currentSet;
}

void configureEeprom(u8 *eeprom)
{
	if (romImage.size() < sizeof(RomBootID))
		return;
	RomBootID bootId;
	memcpy(&bootId, romImage.data(), sizeof(bootId));
	if (memcmp(bootId.boardName, "NAOMI", 5) != 0) {
		WARN_LOG(NAOMI, "VNBA: no NAOMI ROM header");
		return;
	}
	auto write = [&](u32 offset, u8 value) { eepromWrite(eeprom, offset, value); };

	// first start of this game: its default settings
	if (memcmp(bootId.gameID, &eeprom[3], sizeof(bootId.gameID)) != 0)
	{
		NOTICE_LOG(NAOMI, "VNBA: initializing the EEPROM for %.32s", bootId.gameTitle[0]);
		for (int i = 0; i < 4; i++)
			write(3 + i, bootId.gameID[i]);
		write(7, 9);
		write(8, (bootId.cabinet & 8) ? 0x30 : (bootId.cabinet & 4) ? 0x20 : (bootId.cabinet & 2) ? 0x10 : 0);
		if (bootId.coinFlag[0][0] == 1)
		{
			const u8 *c = bootId.coinFlag[0];
			write(2, (c[1] & 1) | 0x10);
			if (c[2] == 1)	// individual coin chutes
				write(8, eeprom[8] | 1);
			write(9, c[3] - 1);
			write(10, std::max(c[6], (u8)1));
			write(11, std::max(c[4], (u8)1));
			write(12, std::max(c[5], (u8)1));
			write(13, c[7]);
			write(14, c[8] | (c[9] << 4));
			write(15, c[10] | (c[11] << 4));
			write(16, c[12] | (c[13] << 4));
			write(17, c[14] | (c[15] << 4));
		}
		else
		{
			write(2, (bootId.vertical & 2) ? 0x11 : 0x10);
			write(9, 0);
			write(10, 1);
			write(11, 1);
			write(12, 1);
			write(13, 0);
			write(14, 0x11);
			write(15, 0x11);
			write(16, 0x11);
			write(17, 0x11);
		}
	}
	// monitor orientation
	if (bootId.vertical == 2) {
		write(2, eeprom[2] | 1);
		config::Rotate90.override(true);
	}
	else if (bootId.vertical == 1)
		write(2, eeprom[2] & ~1);
	// number of players the cabinet supports
	if (bootId.cabinet != 0 && bootId.cabinet < 0x10)
	{
		const int players = eeprom[8] >> 4;
		if (!(bootId.cabinet & (1 << players)))
		{
			const u8 chute = eeprom[8] & 1;
			const u8 v = (bootId.cabinet & 8) ? 0x30 : (bootId.cabinet & 4) ? 0x20
					: (bootId.cabinet & 2) ? 0x10 : 0;
			write(8, v | chute);
		}
	}
	// region the game supports
	if (bootId.country != 0 && (bootId.country & (1 << config::Region)) == 0)
	{
		if (bootId.country & 2)
			config::Region.override(1);
		else if (bootId.country & 4)
			config::Region.override(2);
		else if (bootId.country & 1)
			config::Region.override(0);
		else if (bootId.country & 8)
			config::Region.override(3);
		loadBios();
	}
	if (config::ForceFreePlay)
		write(9, 27 - 1);
}

// for the games' patches (vnba::game::eepromWrite)
void eepromSet(u8 *eeprom, u32 offset, u8 value) { eepromWrite(eeprom, offset, value); }

} // namespace vnba::loader

namespace vnba::game {
void eepromWrite(u8 *eeprom, u32 offset, u8 value) { vnba::loader::eepromSet(eeprom, offset, value); }

// the NAOMI BIOS revisions in naomi.zip, per region
const BiosFile kNaomiBios[] = {
	{ 0, "epr-21576h.ic27", 0xd4895685 },
	{ 0, "epr-21576g.ic27", 0xd2a1c6bf },
	{ 2, "epr-21578h.ic27", 0x7b452946 },
	{ 2, "epr-21578g.ic27", 0x55413214 },
	{ 1, "epr-21577h.ic27", 0xfdf17452 },
	{ 1, "epr-21577g.ic27", 0x25f64af7 },
	{ 3, "epr-21579d.ic27", 0x33513691 },
	{ 3, "epr-21576h_multi.ic27", 0xcce01f1f },
};
const int kNaomiBiosCount = (int)std::size(kNaomiBios);
} // namespace vnba::game
