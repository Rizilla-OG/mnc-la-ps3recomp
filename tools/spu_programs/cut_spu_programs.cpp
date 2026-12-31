// mnc: cuts the SPU programs out of the user's own copy of the game.
//
// The PS3's SPUs run small programs of their own. Midnight Club LA has a few that lie in its EBOOT as
// ELF files, which ps3recomp finds by itself. The others are bare code: the SPURS jobs that draw, cull and collide,
// and the plugins of the sound mixer. Nothing in the EBOOT says where they start or end, so this table does. The
// mixer's MP3 decoder is not in the game at all: the game loads it from the console's firmware, and so do we.
//
// Each program is checked by its hash before it is written, so a game of another version or region ends in a clear
// message instead of a broken build. Nothing of the programs themselves is in this file.
//
// The two tasks, one for collisions and one that unpacks data, are ELF files already. They are here as well because the
// port needs translations of its own of them (port/mnc_spu_tasks.cmake).
//
// Usage: cut_spu_programs <EBOOT.elf> <flashMP3.pic> <output folder>
//   EBOOT.elf     the decrypted EBOOT.BIN
//   flashMP3.pic  from the firmware, dev_flash/sys/external/
// It writes <name>.bin for each program and prints a line for each, "<kind> <name> <base> <entry>", which are the
// arguments that ps3recomp's tools/wrap_spu_elf.py needs to make an ELF file of it (not for the tasks).
//
// Build: c++ -std=c++20 -O2 -Wall -Wextra -o cut_spu_programs cut_spu_programs.cpp

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numeric>
#include <span>
#include <string>
#include <vector>

namespace
{

enum class Source
{
	Eboot,
	Mp3Module,
};

struct SpuProgram
{
	const char *kind; // job = SPURS job, sound = plugin of the sound mixer, task = SPURS task
	const char *name; // ends in the first digits of its hash (jobs) or of its first word (sound)
	Source source;
	uint32_t offset; // in the file
	uint32_t size;
	uint32_t base; // where it lies in the SPU's local store
	uint32_t entry; // and where it starts
	uint64_t hash; // FNV-1a, 64 bits, as the runtime tells SPU programs apart
	// The mixer always loads a second plugin right behind some of them and calls it from there. The two are translated as one
	// program, and the hash is that of both together. A size of 0 means there is none.
	uint32_t behindOffset = 0;
	uint32_t behindSize = 0;
};

constexpr SpuProgram programs[] = {
	{"job", "mcjob_1130", Source::Eboot, 0xA59C00, 0x07580, 0, 0, 0x11306815D2659FEB},
	{"job", "mcjob_18b4", Source::Eboot, 0xA7DD00, 0x01190, 0, 0, 0x18B428E8E04B2B77},
	{"job", "mcjob_2a64", Source::Eboot, 0xAAC400, 0x11B10, 0, 0, 0x2A642621B68BF967},
	{"job", "mcjob_3e13", Source::Eboot, 0xAD3680, 0x0C120, 0, 0, 0x3E132866F36CBB0E},
	{"job", "mcjob_4be1", Source::Eboot, 0xAD2D00, 0x00910, 0, 0, 0x4BE1210ADA9DD413},
	{"job", "mcjob_5452", Source::Eboot, 0xA31800, 0x031D0, 0, 0, 0x5452D2FEE066FEE4},
	{"job", "mcjob_6ea2", Source::Eboot, 0xA61200, 0x13E20, 0, 0, 0x6EA21198ABC0512D},
	{"job", "mcjob_7d4d", Source::Eboot, 0xA34A00, 0x13E10, 0, 0, 0x7D4D618A027A05BE},
	{"job", "mcjob_8128", Source::Eboot, 0xA7EF00, 0x05180, 0, 0, 0x812860024735DBB4},
	{"job", "mcjob_82ac", Source::Eboot, 0xA9E900, 0x0DAB0, 0, 0, 0x82AC4AC3A749AE61},
	{"job", "mcjob_8abf", Source::Eboot, 0xA9D880, 0x01030, 0, 0, 0x8ABFF5B0E7F720E9},
	{"job", "mcjob_91db", Source::Eboot, 0xA48880, 0x11300, 0, 0, 0x91DB82A27A3CFB70},
	{"job", "mcjob_c19a", Source::Eboot, 0xA84100, 0x19750, 0, 0, 0xC19AC68EDD8A8438},
	{"job", "mcjob_f8ed", Source::Eboot, 0xA75080, 0x08C50, 0, 0, 0xF8ED1BD2AFCFF323},
	{"sound", "msdsp_4298f802", Source::Eboot, 0xBB5480, 0x02F80, 0x35F00, 0x35F10, 0xD0168B4D22DA6FE3},
	{"sound", "msdsp_42c61c02", Source::Eboot, 0xBADC80, 0x02500, 0x35F00, 0x35F10, 0xF576CD6B219DC00B},
	{"sound", "msdsp_42fc7c02", Source::Eboot, 0xBB2580, 0x00E80, 0x35F00, 0x35F10, 0xE353DFE34FFA879D, 0xBB0400, 0x00B00},
	{"sound", "msdsp_43a8fe02", Source::Eboot, 0xBB1180, 0x00E80, 0x35F00, 0x35F10, 0xC7470E9AAA876199, 0xBB3A00, 0x01700},
	{"task", "mctask_0ef3", Source::Eboot, 0xB7D800, 0x06BE0, 0, 0, 0x0EF35DA8F0E075E7},
	{"task", "mctask_5061", Source::Eboot, 0xB8F680, 0x1E45C, 0, 0, 0x50619AB3E3BE50B7},
	{"sound", "mscode_43831202", Source::Mp3Module, 0x000100, 0x10380, 0x19800, 0x19810, 0x3AAF264145BDE663},
};

// The whole file. Empty when it cannot be read.
std::vector<char>
ReadFile(const char *path)
{
	std::ifstream file(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

uint64_t
HashOf(const std::span<const char> bytes)
{
	constexpr uint64_t Start = 0x14650FB0739D0383; // the runtime's own (spu_workload.c)
	return std::accumulate(bytes.begin(), bytes.end(), Start, [](const uint64_t hash, const char byte)
		{ return (hash ^ static_cast<uint8_t>(byte)) * 0x100000001B3; });
}

// Checks a program and writes it. Result: false, with a message, when it is not the one we know or cannot be written.
bool
CutProgram(const SpuProgram &program, const std::vector<char> &file, const std::filesystem::path &folder)
{
	if (file.size() < static_cast<size_t>(program.offset) + program.size
		|| file.size() < static_cast<size_t>(program.behindOffset) + program.behindSize)
	{
		fprintf(stderr, "%s: the file ends before it\n", program.name);
		return false;
	}
	std::vector<char> bytes(file.begin() + program.offset, file.begin() + program.offset + program.size);
	bytes.insert(bytes.end(), file.begin() + program.behindOffset, file.begin() + program.behindOffset + program.behindSize);
	if (const uint64_t hash = HashOf(bytes); hash != program.hash)
	{
		fprintf(stderr, "%s: hash %016" PRIX64 " instead of %016" PRIX64 "\n", program.name, hash, program.hash);
		return false;
	}
	std::ofstream out(folder / (std::string(program.name) + ".bin"), std::ios::binary);
	out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
	out.close();
	if (!out)
	{
		fprintf(stderr, "%s: cannot write to %s\n", program.name, folder.c_str());
		return false;
	}
	printf("%s %s 0x%X 0x%X\n", program.kind, program.name, program.base, program.entry);
	return true;
}

} // namespace

int
main(int argc, char **argv)
{
	if (argc != 4)
	{
		fprintf(stderr, "usage: %s <EBOOT.elf> <flashMP3.pic> <output folder>\n", argv[0]);
		return 2;
	}
	const std::vector<char> eboot = ReadFile(argv[1]);
	const std::vector<char> mp3Module = ReadFile(argv[2]);
	if (eboot.empty() || mp3Module.empty())
	{
		fprintf(stderr, "cannot read %s\n", eboot.empty() ? argv[1] : argv[2]);
		return 1;
	}
	const std::filesystem::path folder = argv[3];
	std::error_code error;
	std::filesystem::create_directories(folder, error);
	if (error)
	{
		fprintf(stderr, "cannot make %s: %s\n", folder.c_str(), error.message().c_str());
		return 1;
	}
	const auto wrong = std::count_if(std::begin(programs), std::end(programs), [&](const SpuProgram &program)
		{ return !CutProgram(program, program.source == Source::Eboot ? eboot : mp3Module, folder); });
	if (wrong != 0)
	{
		fprintf(stderr, "%td of %zu programs are not the known ones. This needs the Complete Edition's EBOOT, decrypted, and the firmware's flashMP3.pic.\n",
			wrong, std::size(programs));
		return 1;
	}
	return 0;
}
