// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
#include "disc.h"
#include "log.h"
#include "netplay.h"
#include "osd.h"

#include <libchdr/chd.h>
#include <libchdr/cdrom.h>
#include <libretro.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <strings.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace deadstation::disc
{
namespace
{

// a 2048-byte data sector by its number (LBA): false past the image or unreadable
using Reader = std::function<bool(uint32_t lba, uint8_t *out)>;

uint32_t le32(const uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

bool endsWith(const std::string& s, const char *tail)
{
	const size_t n = std::strlen(tail);
	return s.size() >= n && strcasecmp(s.c_str() + s.size() - n, tail) == 0;
}

// a raw 2352-byte sector's data: after the header, and a mode 2 sector's subheader
const uint8_t *rawData(const uint8_t *sector)
{
	return sector + (sector[15] == 2 ? 24 : 16);
}

// SYSTEM.CNF's BOOT line, its program's name: its letters and digits up to ';', 9 at most (as the core's CdromId)
std::string serial(const std::string& cnf)
{
	const size_t boot = cnf.find("BOOT");
	if (boot == std::string::npos)
		return "";
	const size_t cdrom = cnf.find("cdrom:", boot);
	if (cdrom == std::string::npos)
		return "";
	size_t end = cnf.find_first_of(";\r\n", cdrom);
	if (end == std::string::npos)
		end = cnf.size();
	const std::string program = cnf.substr(cdrom + 6, end - cdrom - 6);
	const size_t slash = program.find_last_of("\\/");
	std::string id;
	for (char c : slash == std::string::npos ? program : program.substr(slash + 1))
		if (std::isalnum((unsigned char)c) && id.size() < 9)
			id += (char)std::toupper((unsigned char)c);
	return id;
}

// the ISO 9660 file system's SYSTEM.CNF, in the root directory
std::string fromFileSystem(const Reader& read, std::string& why)
{
	uint8_t sector[2048];
	if (!read(16, sector) || sector[0] != 1 || std::memcmp(sector + 1, "CD001", 5) != 0)
	{
		why = "no ISO 9660 volume";
		return "";
	}
	const uint32_t rootAt = le32(sector + 156 + 2);
	const uint32_t rootSize = le32(sector + 156 + 10);
	for (uint32_t done = 0; done < rootSize && done < 64 * 2048; done += 2048)
	{
		if (!read(rootAt + done / 2048, sector))
			break;
		for (uint32_t at = 0; at < 2048 && sector[at] != 0; at += sector[at])
		{
			const uint8_t *record = sector + at;
			const std::string name((const char *)record + 33, record[32]);
			if (strncasecmp(name.c_str(), "SYSTEM.CNF", 10) != 0 || (name.size() > 10 && name[10] != ';'))
				continue;
			const uint32_t fileAt = le32(record + 2);
			const uint32_t size = std::min<uint32_t>(le32(record + 10), 4 * 2048);
			std::string cnf;
			for (uint32_t got = 0; got < size; got += 2048)
			{
				if (!read(fileAt + got / 2048, sector))
				{
					why = "SYSTEM.CNF unreadable";
					return "";
				}
				cnf.append((const char *)sector, std::min<uint32_t>(2048, size - got));
			}
			const std::string id = serial(cnf);
			if (id.empty())
				why = "no BOOT in SYSTEM.CNF";
			return id;
		}
	}
	why = "no SYSTEM.CNF";
	return "";
}

std::string fromChd(const std::string& path, std::string& why)
{
	FILE *file = std::fopen(path.c_str(), "rb");
	chd_file *chd = nullptr;
	if (file == nullptr || chd_open_file(file, CHD_OPEN_READ, nullptr, &chd) != CHDERR_NONE)
	{
		if (file != nullptr)
			std::fclose(file);
		why = "not a CHD it can open";
		return "";
	}
	const chd_header *header = chd_get_header(chd);
	const uint32_t perHunk = header->hunkbytes / CD_FRAME_SIZE;
	// the first track's frames start after its pregap, when the file holds it (as the core reads it)
	uint32_t base = 0;
	char meta[256];
	uint32_t size = 0;
	int track = 0, frames = 0, pregap = 0, postgap = 0;
	char type[64] = "", sub[32] = "", pgtype[32] = "", pgsub[32] = "";
	if (chd_get_metadata(chd, CDROM_TRACK_METADATA2_TAG, 0, meta, sizeof(meta) - 1, &size, nullptr, nullptr) == CHDERR_NONE)
	{
		meta[std::min<uint32_t>(size, sizeof(meta) - 1)] = '\0';
		if (std::sscanf(meta, CDROM_TRACK_METADATA2_FORMAT, &track, type, sub, &frames, &pregap, pgtype, pgsub, &postgap) >= 5)
			base = (uint32_t)std::max(pregap, 0);
	}
	std::vector<uint8_t> hunk(header->hunkbytes);
	uint32_t loaded = UINT32_MAX;
	const std::string id = perHunk == 0 ? "" : fromFileSystem([&](uint32_t lba, uint8_t *out) {
		const uint32_t frame = base + lba;
		const uint32_t want = frame / perHunk;
		if (want >= header->totalhunks)
			return false;
		if (want != loaded)
		{
			if (chd_read(chd, want, hunk.data()) != CHDERR_NONE)
				return false;
			loaded = want;
		}
		std::memcpy(out, rawData(hunk.data() + (frame % perHunk) * CD_FRAME_SIZE), 2048);
		return true;
	}, why);
	chd_close(chd);
	std::fclose(file);
	return id;
}

// a file of sectors: 2352 bytes raw (from its sync bytes), else 2048
std::string fromImage(const std::string& path, std::string& why)
{
	std::ifstream in(path, std::ios::binary);
	uint8_t first[16] = {};
	if (!in.read((char *)first, sizeof(first)))
	{
		why = "image unreadable";
		return "";
	}
	static const uint8_t sync[12] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	const bool raw = std::memcmp(first, sync, 12) == 0;
	return fromFileSystem([&](uint32_t lba, uint8_t *out) {
		uint8_t sector[2352];
		const size_t bytes = raw ? 2352 : 2048;
		in.clear();
		in.seekg((std::streamoff)lba * bytes);
		if (!in.read((char *)sector, bytes))
			return false;
		std::memcpy(out, raw ? rawData(sector) : sector, 2048);
		return true;
	}, why);
}

// a cue sheet's first file, beside it
std::string fromCue(const std::string& path, std::string& why)
{
	std::ifstream in(path);
	for (std::string line; std::getline(in, line); )
	{
		const size_t file = line.find("FILE");
		if (file == std::string::npos)
			continue;
		const size_t open = line.find('"', file), close = open == std::string::npos ? open : line.find('"', open + 1);
		if (close == std::string::npos)
			break;
		std::string bin = line.substr(open + 1, close - open - 1);
		if (bin.empty() || bin[0] != '/')
		{
			const size_t slash = path.find_last_of('/');
			bin = slash == std::string::npos ? bin : path.substr(0, slash + 1) + bin;
		}
		return fromImage(bin, why);
	}
	why = "no FILE in the cue sheet";
	return "";
}

// a PBP's PARAM.SFO: its DISC_ID
std::string fromPbp(const std::string& path, std::string& why)
{
	std::ifstream in(path, std::ios::binary);
	uint8_t head[12];
	if (!in.read((char *)head, sizeof(head)) || std::memcmp(head, "\0PBP", 4) != 0)
	{
		why = "not a PBP";
		return "";
	}
	const uint32_t sfoAt = le32(head + 8);
	std::vector<uint8_t> sfo(4096);
	in.seekg(sfoAt);
	in.read((char *)sfo.data(), sfo.size());
	sfo.resize(in.gcount());
	if (sfo.size() < 20 || std::memcmp(sfo.data(), "\0PSF", 4) != 0)
	{
		why = "no PARAM.SFO";
		return "";
	}
	const uint32_t keys = le32(&sfo[8]), data = le32(&sfo[12]), count = le32(&sfo[16]);
	for (uint32_t i = 0; i < count && 20 + i * 16 + 16 <= sfo.size(); i++)
	{
		const uint8_t *entry = &sfo[20 + i * 16];
		const uint32_t key = keys + (entry[0] | entry[1] << 8), value = data + le32(entry + 12), length = le32(entry + 4);
		if (key + 8 > sfo.size() || value + length > sfo.size() || std::memcmp(&sfo[key], "DISC_ID", 8) != 0)
			continue;
		std::string id;
		for (uint32_t c = 0; c < length && sfo[value + c] != 0; c++)
			if (std::isalnum(sfo[value + c]) && id.size() < 9)
				id += (char)std::toupper(sfo[value + c]);
		if (id.empty())
			why = "an empty DISC_ID";
		return id;
	}
	why = "no DISC_ID in PARAM.SFO";
	return "";
}

// an image's id: "" with why
std::string readId(const std::string& path, std::string& why)
{
	if (endsWith(path, ".chd"))
		return fromChd(path, why);
	if (endsWith(path, ".cue"))
		return fromCue(path, why);
	if (endsWith(path, ".pbp"))
		return fromPbp(path, why);
	if (endsWith(path, ".bin") || endsWith(path, ".img") || endsWith(path, ".iso"))
		return fromImage(path, why);
	why = "a kind of image it cannot read";
	return "";
}

}	// namespace

std::string id(const std::string& path)
{
	std::string why;
	const std::string id = readId(path, why);
	if (id.empty())
		DS_LOG("disc: no id (%s): its settings are the defaults", why.c_str());
	return id;
}

namespace
{

// Which discs are one game's, by their ids, in order (from Redump's list, in libretro-database). Europe's need none: SCES00867,
// SCES10867 and SCES20867 are discs 1 to 3. North America's games, and three of Japan's:
const char *const Games[] = {
	"SLUS01201 SLUS01377",	// Alone in the Dark - The New Nightmare
	"SLUS01253 SLUS01254",	// Arc the Lad Collection - Arc the Lad III
	"SLUS01030 SLUS01081",	// Armored Core - Master of Arena
	"SLUS00083 SLUS00171",	// BrainDead 13
	"SCUS94700 SCUS94701",	// Chronicles of the Sword
	"SLUS01041 SLUS01080",	// Chrono Cross
	"SLUS00543 SLUS00554",	// Colony Wars
	"SLUS00379 SLUS00410",	// Command & Conquer
	"SLUS00431 SLUS00485",	// Command & Conquer - Red Alert
	"SLUS00665 SLUS00667",	// Command & Conquer - Red Alert - Retaliation
	"SLUS00898 SLUS01199",	// Countdown Vampires
	"SLUS01151 SLUS01157",	// Covert Ops - Nuclear Dawn
	"SLUS00128 SLUS00173 SLUS00174",	// D
	"SLUS01440 SLUS01443",	// Dracula - The Last Sanctuary
	"SLUS01284 SLUS01316",	// Dracula - The Resurrection
	"SLUS01092 SLUS01164",	// Dragon Valor
	"SLUS01206 SLUS01346",	// Dragon Warrior VII
	"SLUS01161 SLUS01318",	// Driver 2
	"SLUS01072 SLUS01326",	// Evil Dead - Hail to the King
	"SLUS00920 SLUS01056 SLUS01057 SLUS01058",	// Fear Effect
	"SLUS01266 SLUS01275 SLUS01276 SLUS01277",	// Fear Effect 2 - Retro Helix
	"SLUS01251 SLUS01295 SLUS01296 SLUS01297",	// Final Fantasy IX
	"SCUS94163 SCUS94164 SCUS94165",	// Final Fantasy VII
	"SLUS00892 SLUS00908 SLUS00909 SLUS00910",	// Final Fantasy VIII
	"SLUS00101 SLUS00175 SLUS00176",	// Fox Hunt
	"SLUS00544 SLUS00556",	// G-Police
	"SLUS00986 SLUS01098 SLUS01099",	// Galerians
	"SLUS00319 SLUS00555",	// Golden Nugget
	"SCUS94455 SCUS94488",	// Gran Turismo 2
	"SCUS94457 SCUS94465",	// Grandia
	"SLUS00696 SLUS00741",	// Heart of Darkness
	"SLUS00120 SLUS00182",	// Hive, The
	"SLPM80317 PAPX90059",	// Hyper PlayStation Re-mix 1998 No. 11 (Japan)
	"SLPM80248 PCPX96115",	// Hyper PlayStation Re-mix 1998 No. 7 (Japan)
	"SLPM80470 PCPX96170",	// Hyper PlayStation Re-mix 1999 No. 9 (Japan)
	"SLUS01294 SLUS01314",	// In Cold Blood
	"SLUS00894 SLUS00988 SLUS00989",	// Juggernaut
	"SLUS01051 SLUS01100 SLUS01101 SLUS01102",	// Koudelka
	"SCUS94491 SCUS94584 SCUS94585 SCUS94586",	// Legend of Dragoon, The
	"SLUS00628 SLUS00899",	// Lunar - Silver Star Story Complete
	"SLUS01071 SLUS01239 SLUS01240",	// Lunar 2 - Eternal Blue Complete
	"SLUS00594 SLUS00776",	// Metal Gear Solid
	"SCUS94404 SCUS94407",	// Novastorm
	"SLUS00710 SLUS00731",	// Oddworld - Abe's Exoddus
	"SLUS00662 SLUS00668",	// Parasite Eve
	"SLUS01042 SLUS01055",	// Parasite Eve II
	"SCUS94440 SCUS94441",	// PlayStation Underground 3.1
	"SCUS94442 SCUS94443",	// PlayStation Underground 3.2
	"SCUS94444 SCUS94445",	// PlayStation Underground 3.3
	"SCUS94446 SCUS94447",	// PlayStation Underground 3.4
	"SCUS94565 SCUS94566",	// PlayStation Underground 4.1
	"SCUS94612 SCUS94613",	// PlayStation Underground 4.2
	"SCUS94620 SCUS94621",	// PlayStation Underground 4.3
	"SCUS94191 SCUS94192",	// PlayStation Underground Number 3
	"SCUS94225 SCUS94226",	// PlayStation Underground Number 4
	"SCUS94237 SCUS94238",	// PlayStation Underground Volume 2 Issue 1
	"SCUS94259 SCUS94260",	// PlayStation Underground Volume 2 Issue 2
	"SCUS94298 SCUS94299",	// PlayStation Underground Volume 2 Issue 4
	"SCUS94269 SCUS94270",	// PlayStation Underground Volume 2.3
	"SLUS00165 SLUS00166 SLUS00167",	// Psychic Detective
	"SLUS00421 SLUS00592",	// Resident Evil 2
	"SLUS00748 SLUS00756",	// Resident Evil 2 - Dual Shock Ver.
	"SLUS00681 SLUS00771",	// Rival Schools - United by Fate
	"SLUS00535 SLUS00563 SLUS00564 SLUS00565 SLUS00580",	// Riven - The Sequel to Myst
	"SLUS00468 SLUS00718",	// Shadow Madness
	"SLUS00028 SLUS00137",	// Shockwave Assault
	"SCUS94421 SCUS94422",	// Star Ocean - The Second Story
	"SLUS00381 SLUS00386",	// Star Wars - Rebel Assault II - The Hidden Empire
	"SLUS00423 SLUS00584",	// Street Fighter Collection
	"SCUS94451 SCUS94492",	// Syphon Filter 2
	"SLUS01355 SLUS01367 SLUS01368",	// Tales of Destiny II
	"SLUS00845 SLUS00858",	// Thousand Arms
	"SLUS01156 SLUS01179",	// Valkyrie Profile
	"SCUS94484 SCUS94498",	// Wild Arms 2
	"SLUS00019 SLUS00134 SLUS00135 SLUS00136",	// Wing Commander III - Heart of the Tiger
	"SLUS00270 SLUS00271 SLUS00272 SLUS00273",	// Wing Commander IV - The Price of Freedom
	"SLUS00915 SLUS00949 SLUS00950 SLUS00951",	// X-Files, The
	"SLUS00664 SLUS00669",	// Xenogears
	"SLUS00716 SLUS00762",	// You Don't Know Jack
};
// Japan's and Asia's: disc 1's id, the others' being the next ones. By how many discs, each release of a game
const struct { int discs; const char *firsts; } Runs[] = {
	{ 2,
		"PCPX96043 PCPX96045 PCPX96054 PCPX96063 PCPX96093 PCPX96103 PCPX96118 PCPX96126 PCPX96133 PCPX96142 "
		"PCPX96148 PCPX96156 PCPX96167 PCPX96173 PCPX96178 PCPX96186 SCPS10018 SCPS10040 SCPS10053 SCPS10056 "
		"SCPS10065 SCPS10067 SCPS10069 SCPS10077 SCPS10089 SCPS10094 SCPS10106 SCPS10109 SCPS10116 SCPS10131 "
		"SCPS18004 SCPS18007 SCPS18009 SCPS45170 SCPS45222 SCPS45249 SCPS45308 SCPS45317 SCPS45385 SCPS45397 "
		"SCPS45412 SCPS45447 SCPS45457 SCPS45467 SCPS45478 SCPS45481 SCPS45504 SCPS91208 SCPS91228 SCPS91242 "
		"SCPS91316 SCPS91321 SLPM80113 SLPM80397 SLPM80553 SLPM86048 SLPM86070 SLPM86105 SLPM86111 SLPM86114 "
		"SLPM86126 SLPM86130 SLPM86196 SLPM86224 SLPM86226 SLPM86231 SLPM86247 SLPM86280 SLPM86342 SLPM86361 "
		"SLPM86371 SLPM86379 SLPM86390 SLPM86470 SLPM86500 SLPM86549 SLPM86757 SLPM86775 SLPM86780 SLPM86782 "
		"SLPM86881 SLPM86941 SLPM87091 SLPM87108 SLPM87111 SLPM87113 SLPM87146 SLPM87148 SLPM87184 SLPM87290 "
		"SLPM87324 SLPM87333 SLPM87352 SLPM87354 SLPM87357 SLPM87372 SLPM87378 SLPM87395 SLPM87411 SLPM87413 "
		"SLPS00071 SLPS00080 SLPS00094 SLPS00120 SLPS00144 SLPS00185 SLPS00192 SLPS00215 SLPS00304 SLPS00314 "
		"SLPS00316 SLPS00325 SLPS00370 SLPS00383 SLPS00397 SLPS00451 SLPS00514 SLPS00563 SLPS00590 SLPS00638 "
		"SLPS00645 SLPS00660 SLPS00680 SLPS00715 SLPS00760 SLPS00775 SLPS00800 SLPS00815 SLPS00823 SLPS00826 "
		"SLPS00844 SLPS00867 SLPS00869 SLPS00913 SLPS00946 SLPS00951 SLPS00973 SLPS00976 SLPS00996 SLPS01001 "
		"SLPS01018 SLPS01041 SLPS01068 SLPS01087 SLPS01108 SLPS01142 SLPS01147 SLPS01160 SLPS01213 SLPS01217 "
		"SLPS01222 SLPS01230 SLPS01232 SLPS01240 SLPS01261 SLPS01264 SLPS01274 SLPS01276 SLPS01297 SLPS01340 "
		"SLPS01351 SLPS01377 SLPS01397 SLPS01403 SLPS01432 SLPS01444 SLPS01446 SLPS01495 SLPS01510 SLPS01533 "
		"SLPS01562 SLPS01603 SLPS01609 SLPS01626 SLPS01643 SLPS01657 SLPS01708 SLPS01722 SLPS01780 SLPS01791 "
		"SLPS01818 SLPS01830 SLPS01834 SLPS01840 SLPS01843 SLPS01845 SLPS01855 SLPS01912 SLPS01919 SLPS01921 "
		"SLPS01958 SLPS01972 SLPS01988 SLPS02005 SLPS02020 SLPS02025 SLPS02027 SLPS02045 SLPS02070 SLPS02076 "
		"SLPS02095 SLPS02124 SLPS02148 SLPS02190 SLPS02200 SLPS02206 SLPS02223 SLPS02246 SLPS02280 SLPS02290 "
		"SLPS02364 SLPS02380 SLPS02401 SLPS02480 SLPS02504 SLPS02570 SLPS02576 SLPS02580 SLPS02620 SLPS02641 "
		"SLPS02661 SLPS02665 SLPS02681 SLPS02705 SLPS02775 SLPS02777 SLPS02785 SLPS02825 SLPS02834 SLPS02940 "
		"SLPS02962 SLPS03012 SLPS03058 SLPS03061 SLPS03141 SLPS03154 SLPS03156 SLPS03206 SLPS03220 SLPS03232 "
		"SLPS03237 SLPS03240 SLPS03292 SLPS03415 SLPS03426 SLPS03521 SLPS03523 SLPS03571 SLPS03573 SLPS91043 "
		"SLPS91076 SLPS91096 SLPS91129 SLPS91188 SLPS91200 SLPS91205 SLPS91214 SLPS91444 SLPS91464 SLPS91489 "
		"SLPS91500 SLPS91517 SLPS91527 " },
	{ 3,
		"PCPX96051 SCPS10112 SCPS45483 SCPS91220 SCPS91313 SLPM86100 SLPM86179 SLPM86185 SLPM86210 SLPM86408 "
		"SLPM86475 SLPM86478 SLPM86551 SLPM86554 SLPM86565 SLPM86609 SLPM86821 SLPM86826 SLPM86934 SLPM86976 "
		"SLPM87221 SLPM87246 SLPS00055 SLPS00117 SLPS00133 SLPS00225 SLPS00285 SLPS00290 SLPS00410 SLPS00535 "
		"SLPS00578 SLPS00700 SLPS00846 SLPS01003 SLPS01045 SLPS01051 SLPS01136 SLPS01187 SLPS01190 SLPS01193 "
		"SLPS01291 SLPS01456 SLPS01497 SLPS01507 SLPS01527 SLPS01543 SLPS01671 SLPS01743 SLPS01813 SLPS01872 "
		"SLPS01890 SLPS01895 SLPS01954 SLPS02081 SLPS02182 SLPS02192 SLPS02240 SLPS02340 SLPS02761 SLPS02916 "
		"SLPS02966 SLPS03045 SLPS03050 SLPS03289 SLPS03330 SLPS03333 SLPS91060 SLPS91072 SLPS91100 SLPS91247 " },
	{ 4,
		"SCPS10119 SCPS45014 SCPS45375 SCPS45461 SCPS45500 SLPM84004 SLPM84020 SLPM86135 SLPM86241 SLPM86254 "
		"SLPM86557 SLPM86561 SLPM86568 SLPM87380 SLPM87384 SLPM87388 SLPS00477 SLPS00669 SLPS00706 SLPS01057 "
		"SLPS01082 SLPS01196 SLPS01326 SLPS01611 SLPS01805 SLPS01880 SLPS01995 SLPS02000 SLPS02016 SLPS02060 "
		"SLPS02266 SLPS02393 SLPS02460 SLPS02900 SLPS02912 SLPS02927 SLPS02975 SLPS03340 SLPS91440 " },
	{ 5,
		"SCPS45451 SLPM86350 SLPM86355 SLPM86723 SLPS01180 " },
};

bool european(const std::string& id)
{
	return id.compare(0, 4, "SLES") == 0 || id.compare(0, 4, "SCES") == 0;
}

// the ids of all the discs of a disc's game, in order: none if it is not one of several. (A European one's are what the
// others' would be: whether there are any, and how many, is not known)
std::vector<std::string> idsOf(const std::string& id)
{
	std::vector<std::string> ids;
	if (id.size() != 9)
		return ids;
	const int number = std::atoi(id.c_str() + 4);
	const auto numbered = [&id](int number) {
		char text[16];
		std::snprintf(text, sizeof(text), "%.4s%05d", id.c_str(), number);
		return std::string(text);
	};
	if (european(id))
		for (int i = 0; i < 5; i++)
			ids.push_back(numbered(number % 10000 + i * 10000));
	for (const std::string game : Games)
		if (game.find(id) != std::string::npos)
			for (size_t at = 0; at < game.size(); at += 10)
				ids.push_back(game.substr(at, 9));
	for (const auto& run : Runs)
		for (int i = 0; i < run.discs && ids.empty(); i++)
			if (std::strstr(run.firsts, numbered(number - i).c_str()) != nullptr)
				for (int k = 0; k < run.discs; k++)
					ids.push_back(numbered(number - i + k));
	return ids;
}

// The game's discs: the one started, and the search's result (under mutex, done once it ended). Never freed: the search's
// thread may outlive the game's end.
struct Discs
{
	std::string startedPath;
	int started = 1;					// its number
	std::vector<std::string> ids;		// the game's, by number: none where nothing is searched for
	bool counted = false;				// it is on as many discs as ids

	std::mutex mutex;
	std::condition_variable news;
	bool done = false;
	std::map<int, std::string> found;	// by number, the disc started too
	bool given = false;					// the core has them
};

Discs& discs()
{
	static Discs *d = new Discs;
	return *d;
}

// the disc images in the started disc's folder, their ids read: the ones of this game's discs kept
void search()
{
	Discs& d = discs();
	const auto start = std::chrono::steady_clock::now();
	const std::string folder = d.startedPath.substr(0, d.startedPath.rfind('/') + 1);
	std::set<std::string> files;
	if (DIR *dir = opendir(folder.empty() ? "." : folder.c_str()))
	{
		while (const dirent *entry = readdir(dir))
			if (const std::string file = entry->d_name; file[0] != '.' && folder + file != d.startedPath
					&& (endsWith(file, ".chd") || endsWith(file, ".cue") || endsWith(file, ".pbp") || endsWith(file, ".iso")))
				files.insert(folder + file);
		closedir(dir);
	}
	else
		DS_LOG("disc: the folder %s could not be read: %s", folder.c_str(), strerror(errno));
	for (const std::string& file : files)
	{
		std::string why;
		const auto id = std::find(d.ids.begin(), d.ids.end(), readId(file, why));
		if (id == d.ids.end())
			continue;
		const int number = (int)(id - d.ids.begin()) + 1;
		std::lock_guard<std::mutex> lock(d.mutex);
		if (d.found.emplace(number, file).second)
			DS_LOG("disc: disc %d: %s", number, file.c_str());
		d.news.notify_all();
	}
	DS_LOG("disc: disc %d started; %d disc images read in %d ms", d.started, (int)files.size(),
			(int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
	std::lock_guard<std::mutex> lock(d.mutex);
	d.done = true;
	d.news.notify_all();
}

retro_disk_control_ext_callback drive {};
int chosen = -1;		// Change Disc's pick (the core's index), put in as the menu closes

int count()
{
	return drive.get_num_images != nullptr ? (int)drive.get_num_images() : 0;
}

// The core's list has the disc started first, then the others in their order: a state saved before Deadstation found the
// others, with one disc in the list, has it there too. (An .m3u or a PBP of several: disc 1 is the one started.)
int number(int index)
{
	const int started = discs().started;
	return index == 0 ? started : index < started ? index : index + 1;
}

int indexOf(int disc)
{
	const int started = discs().started;
	return disc == started ? 0 : disc < started ? disc : disc - 1;
}

bool present(int index)
{
	char path[4096] = "";
	return drive.get_image_path((unsigned)index, path, sizeof(path)) && access(path, R_OK) == 0;
}

std::string discName(int index)
{
	return "Disc " + std::to_string(number(index));
}

// the discs found put in the core's list, once the search has ended
void give()
{
	Discs& d = discs();
	if (d.given || d.ids.empty() || count() == 0)
		return;
	d.given = true;
	std::unique_lock<std::mutex> lock(d.mutex);
	d.news.wait(lock, [&d] { return d.done; });
	const int discs = d.counted ? (int)d.ids.size() : d.found.rbegin()->first;
	while (count() < discs && drive.add_image_index())
		;
	for (const auto& [disc, file] : d.found)
		if (disc != d.started)
		{
			const retro_game_info info = { file.c_str(), nullptr, 0, nullptr };
			drive.replace_image_index((unsigned)indexOf(disc), &info);
		}
}

}	// namespace

void find(const std::string& path, const std::string& id)
{
	Discs& d = discs();
	const std::vector<std::string> ids = idsOf(id);
	const auto own = std::find(ids.begin(), ids.end(), id);
	if (own == ids.end())
		return;
	d.startedPath = path;
	d.started = (int)(own - ids.begin()) + 1;
	d.ids = ids;
	d.counted = !european(id);
	d.found[d.started] = path;
	std::thread(search).detach();
}

std::string first()
{
	Discs& d = discs();
	if (d.started == 1)
		return "";
	std::unique_lock<std::mutex> lock(d.mutex);
	d.news.wait(lock, [&d] { return d.done || d.found.count(1) != 0; });
	return d.found.count(1) != 0 ? d.found[1] : "";
}

void setDrive(const retro_disk_control_ext_callback *control)
{
	drive = control != nullptr ? *control : retro_disk_control_ext_callback {};
}

bool changeable()
{
	give();
	return count() > 1 && !netplay::active();
}

std::vector<std::string> names()
{
	give();
	if (count() < 2)
		return { "Disc 1" };
	std::vector<std::string> list;
	for (int disc = 1; disc <= count(); disc++)
		list.push_back("Disc " + std::to_string(disc) + (present(indexOf(disc)) ? "" : " (not found)"));
	return list;
}

int picked()
{
	if (count() < 2)
		return 0;
	return number(chosen >= 0 ? chosen : std::min((int)drive.get_image_index(), count() - 1)) - 1;
}

void pick(int index)
{
	chosen = indexOf(index + 1);
}

void beforeLoad()
{
	give();
}

void afterLoad()
{
	chosen = -1;
	if (const int index = count() > 1 ? (int)drive.get_image_index() : 0; index > 0 && !present(index))
		osd::notify(discName(index) + " not found", 3000);
}

void menuClosed(bool toGame)
{
	const int index = chosen;
	chosen = -1;
	if (!toGame || index < 0 || !changeable() || index >= count())
		return;
	const unsigned now = drive.get_image_index();
	if ((unsigned)index == now)
		return;
	if (!present(index))
	{
		DS_LOG("disc: %s picked, its file not found", discName(index).c_str());
		osd::notify(discName(index) + " not found", 3000);
		return;
	}
	drive.set_eject_state(true);
	const bool in = drive.set_image_index((unsigned)index);
	if (!in)
		drive.set_image_index(now);
	drive.set_eject_state(false);
	DS_LOG("disc: %s %s", discName(index).c_str(), in ? "put in" : "could not be read: the one before put back");
	osd::notify(discName(index) + (in ? "" : " could not be read"), in ? 2000 : 3000);
}

}
