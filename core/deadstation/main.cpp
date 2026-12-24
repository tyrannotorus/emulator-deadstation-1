// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
//
// Deadstation: PCSX ReARMed's core (its libretro interface, linked in) run on the Brick and the Anbernic H700 handhelds
// (device.h), with the shared menu (ui/). Pictures go through Vulkan to fb0 (video.h); SDL2 reads the pad and plays the
// sound; nothing else of SDL runs (its video would take fb0). A handheld with sticks plays a DualShock (controls.h).
//   deadstation <game>        a .chd, .cue, .pbp or an .m3u of them
// Environment (launch.sh): DEADSTATION_HOME (settings, memory cards, save states), DEADSTATION_BIOS (the
// folder with the BIOS), DEADSTATION_ROM (the file NextUI started, for the menu's title). Set here for a recomp module:
// DEADSTATION_VULKAN_DRIVER (an H700's driver, the one opened here).
// Tests: DEADSTATION_STATE=<file> loads that save state once the game is loaded; DEADSTATION_SAVE=<file>
// saves one there as the game quits; DEADSTATION_CORE="key=value,..." sets core options for the run;
// DEADSTATION_RESOLUTION=640|1024 picks the resolution; DEADSTATION_PERF=1 logs a perf line a second;
// DEADSTATION_TEST_SESSION=host|guest starts a two-player session, the other Brick's part played by another program on
// this one, on port DEADSTATION_TEST_PEER_PORT, its memory card from file DEADSTATION_TEST_PEER_CARD (the Brick only);
// DEADSTATION_STICKS=0 plays the standard pad on a handheld with sticks (device.h).
#include "controls.h"
#include "device.h"
#include "disc.h"
#include "link.h"
#include "netplay.h"
#include "log.h"
#include "menu.h"
#include "dead_ui.h"
#include "osd.h"
#include "settings.h"
#include "states.h"
#include "video.h"

#include <libretro.h>
#include <SDL.h>
#include <zlib.h>

#include <dlfcn.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <signal.h>
#include <string>
#include <sys/stat.h>
#include <vector>

using namespace deadstation;

namespace
{
Video video;
Video::Format pixelFormat = Video::Format::RGB565;
std::string homeDir = ".";
std::string biosDir = ".";
SDL_AudioDeviceID audioDevice = 0;
uint32_t audioLimit = 0;		// bytes queued at most (more is dropped)
retro_audio_buffer_status_callback_t audioStatus = nullptr;	// the core's auto frame skip: told the queue's level
SDL_Joystick *joystick = nullptr;
int16_t padBits = 0;			// RETRO_DEVICE_ID_JOYPAD_* bits of port 0
controls::Sticks sticks {};		// port 0's DualShock sticks, on a handheld with sticks
bool fastForward = false;
unsigned presented = 0;			// frames drawn (Show FPS)
std::atomic<bool> quit { false };
std::atomic<bool> shotWanted { false };		// SIGUSR1 (tests): the page on show into /tmp/ds-shot.ppm

// A crash, in the log: the signal, then the code it happened in and the calls that led there (frame records), each as a
// library and an offset in it (llvm-addr2line -e the unstripped build), then the signal's own end
void crashed(int sig, siginfo_t *, void *context)
{
	const auto *uc = (const ucontext_t *)context;
	const auto where = [](const char *what, uintptr_t address) {
		Dl_info dl {};
		const bool found = address != 0 && dladdr((void *)address, &dl) != 0 && dl.dli_fname != nullptr;
		char line[320];
		const int n = snprintf(line, sizeof(line), "Deadstation: crash %s %#lx: %s+%#lx %s\n", what, (unsigned long)address,
				found ? dl.dli_fname : "?", found ? (unsigned long)(address - (uintptr_t)dl.dli_fbase) : 0ul,
				found && dl.dli_sname != nullptr ? dl.dli_sname : "");
		if (n > 0)
			(void)!write(2, line, (size_t)std::min(n, (int)sizeof(line) - 1));
	};
	char head[64];
	const int n = snprintf(head, sizeof(head), "Deadstation: crash: signal %d\n", sig);
	if (n > 0)
		(void)!write(2, head, (size_t)n);
	where("pc", uc->uc_mcontext.pc);
	where("lr", uc->uc_mcontext.regs[30]);
	// the frame records' chain (x29), while it looks like one: aligned, going up the stack
	uintptr_t fp = uc->uc_mcontext.regs[29];
	for (int i = 0; i < 24 && fp != 0 && fp % 16 == 0; i++)
	{
		const uintptr_t *record = (const uintptr_t *)fp;
		where("call", record[1]);
		if (record[0] <= fp)
			break;
		fp = record[0];
	}
}

void logCallback(enum retro_log_level level, const char *fmt, ...)
{
	if (level == RETRO_LOG_DEBUG)
		return;
	va_list args;
	va_start(args, fmt);
	std::fputs("pcsx: ", stderr);
	std::vfprintf(stderr, fmt, args);
	va_end(args);
}

bool environment(unsigned cmd, void *data)
{
	bool handled = false;
	const bool result = settings::environment(cmd, data, handled);
	if (handled)
		return result;
	switch (cmd)
	{
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
		*(const char **)data = biosDir.c_str();
		return true;
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
		*(const char **)data = homeDir.c_str();
		return true;
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
	{
		const auto fmt = *(const retro_pixel_format *)data;
		if (fmt == RETRO_PIXEL_FORMAT_RGB565)
			pixelFormat = Video::Format::RGB565;
		else if (fmt == RETRO_PIXEL_FORMAT_XRGB8888)
			pixelFormat = Video::Format::XRGB8888;
		else
			return false;
		return true;
	}
	case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
		((retro_log_callback *)data)->log = logCallback;
		return true;
	case RETRO_ENVIRONMENT_GET_CAN_DUPE:
	case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
		if (data != nullptr)
			*(bool *)data = true;
		return true;
	case RETRO_ENVIRONMENT_SET_MESSAGE:
	{
		const auto *message = (const retro_message *)data;
		DS_LOG("core: %s", message->msg);
		osd::notify(message->msg, (int)(message->frames * 1000 / 60));
		return true;
	}
	case RETRO_ENVIRONMENT_SET_MESSAGE_EXT:
	{
		const auto *message = (const retro_message_ext *)data;
		DS_LOG("core: %s", message->msg);
		if (message->target != RETRO_MESSAGE_TARGET_LOG)
			osd::notify(message->msg, (int)message->duration);
		return true;
	}
	// a game on several discs (Console's Change Disc)
	case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION:
		*(unsigned *)data = 1;
		return true;
	case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE:
		disc::setDrive((const retro_disk_control_ext_callback *)data);
		return true;
	case RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK:
		// the core's auto frame skip (always on, settings.cpp): told before each frame how full the audio queue is
		audioStatus = data != nullptr ? ((const retro_audio_buffer_status_callback *)data)->callback : nullptr;
		return true;
	default:
		return false;
	}
}

void videoRefresh(const void *data, unsigned width, unsigned height, size_t pitch)
{
	// a two-player start: its page stays up until the other Brick is heard (the first frames run without it)
	if (netplay::active() && !netplay::heardPeer())
		return;
	// data == nullptr: the same frame again; the screen keeps the last one
	static bool undrawn = false;
	if (data != nullptr)
	{
		static unsigned lastW, lastH;
		if (width != lastW || height != lastH)
		{
			DS_LOG("frames %u x %u", width, height);
			lastW = width;
			lastH = height;
		}
		video.keep(data, width, height, pitch, pixelFormat);
		undrawn = true;
	}
	// Fast Forward: a frame the panel has no room for waits for it, the next one taking its place (drawing each would hold the
	// game to the panel's rate)
	if (!undrawn || (fastForward && !video.hasRoom()))
		return;
	undrawn = false;
	// the first frame takes the start page down
	if (menu::starting())
		menu::endStart();
	video.again();
	presented++;
}

void audioSample(int16_t left, int16_t right)
{
	const int16_t frame[2] = { left, right };
	if (audioDevice != 0 && !fastForward && SDL_GetQueuedAudioSize(audioDevice) < audioLimit)
		SDL_QueueAudio(audioDevice, frame, sizeof(frame));
}

size_t audioBatch(const int16_t *data, size_t frames)
{
	if (audioDevice != 0 && !fastForward && SDL_GetQueuedAudioSize(audioDevice) < audioLimit)
		SDL_QueueAudio(audioDevice, data, (Uint32)(frames * 4));
	return frames;
}

void inputPoll()
{
	// a two-player session's pads were settled for this frame by netplay::step
	if (!netplay::active())
	{
		padBits = controls::padBits();
		sticks = controls::sticks();
	}
}

int16_t inputState(unsigned port, unsigned device, unsigned index, unsigned id)
{
	// a DualShock's sticks (port 0, on a handheld with sticks: the port is a DualShock there, padDevice)
	if (device == RETRO_DEVICE_ANALOG)
	{
		if (port != 0 || netplay::active())
			return 0;
		if (index == RETRO_DEVICE_INDEX_ANALOG_LEFT)
			return id == RETRO_DEVICE_ID_ANALOG_X ? sticks.leftX : id == RETRO_DEVICE_ID_ANALOG_Y ? sticks.leftY : 0;
		if (index == RETRO_DEVICE_INDEX_ANALOG_RIGHT)
			return id == RETRO_DEVICE_ID_ANALOG_X ? sticks.rightX : id == RETRO_DEVICE_ID_ANALOG_Y ? sticks.rightY : 0;
		return 0;
	}
	if (port > 1 || device != RETRO_DEVICE_JOYPAD)
		return 0;
	const int16_t bits = netplay::active() ? netplay::pad(port) : port == 0 ? padBits : 0;
	if (id == RETRO_DEVICE_ID_JOYPAD_MASK)
		return bits;
	return id < 16 ? (bits >> id) & 1 : 0;
}


// The PlayStation's pad on each port: a DualShock (the core's analog pad, its analog mode toggled with L1 + R1 + Select,
// pcsx_rearmed_analog_combo) on a handheld with sticks; the standard pad on the Brick and the RG SP, and in a two-player
// session (the Brick's only), whose frames carry the buttons alone
unsigned padDevice()
{
	return device::hasSticks() ? RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 1) : RETRO_DEVICE_JOYPAD;
}

// the first disc of an .m3u (relative to it), else the file itself: what the disc's identity is read from
std::string firstDisc(const std::string& path)
{
	if (path.size() < 4 || strcasecmp(path.c_str() + path.size() - 4, ".m3u") != 0)
		return path;
	std::ifstream in(path);
	for (std::string line; std::getline(in, line); )
	{
		while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
			line.pop_back();
		if (line.empty() || line[0] == '#')
			continue;
		if (line[0] == '/')
			return line;
		const size_t slash = path.find_last_of('/');
		return slash == std::string::npos ? line : path.substr(0, slash + 1) + line;
	}
	return path;
}

// the second memory card's memory (the core's): a two-player session's, in slot 2
extern "C" char Mcd2Data[];

// memory card 1: the core's save RAM, kept as <home>/<game>.srm (card 2 is the core's own file)
std::string memcardPath(const std::string& rom)
{
	std::string name = rom.substr(rom.find_last_of('/') + 1);
	const size_t dot = name.find_last_of('.');
	if (dot != std::string::npos)
		name.resize(dot);
	return homeDir + "/" + name + ".srm";
}

// a card file with a save on it: a directory frame (the first block's 1 to 15) that starts a save
bool cardHasSaves(const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	char block[8192];
	if (!in.read(block, sizeof(block)))
		return false;
	for (int frame = 1; frame < 16; frame++)
		if (block[frame * 128] == 0x51)
			return true;
	return false;
}

// a game's card: disc 1's for all its discs, but a disc's own where it has saves from before Deadstation found the others
std::string gameCard(const std::string& rom)
{
	const std::string own = memcardPath(rom), first = disc::first();
	return first.empty() || cardHasSaves(own) ? own : memcardPath(first);
}

void loadMemcard(const std::string& path)
{
	auto *data = (char *)retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
	const size_t size = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
	std::ifstream in(path, std::ios::binary);
	if (data != nullptr && size != 0 && in)
		in.read(data, (std::streamsize)size);
}

// a card's memory into its file, in one go
void saveCard(const std::string& path, const char *data, size_t size)
{
	if (data == nullptr || size == 0)
		return;
	const std::string tmp = path + ".tmp";
	{
		std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
		out.write(data, (std::streamsize)size);
		if (!out)
		{
			DS_LOG("memory card not saved to %s", path.c_str());
			return;
		}
	}
	std::rename(tmp.c_str(), path.c_str());
}

void saveMemcard(const std::string& path)
{
	saveCard(path, (const char *)retro_get_memory_data(RETRO_MEMORY_SAVE_RAM), retro_get_memory_size(RETRO_MEMORY_SAVE_RAM));
}

// a two-player session starting (the link's page, then the menu's Restart): the same settings on both Bricks
// for determinism, the game loaded again from nothing (a reset keeps RAM), both pads in. As on a PlayStation with two
// controllers, each player brings a card: player 1's in slot 1, player 2's in slot 2 on both Bricks (the link swaps
// them), kept in its owner's file by its owner's Brick. Slot 2 stays in memory, whatever the core's own card file holds.
std::string gamePath;
std::string memcardFile;

void startSession()
{
	settings::force("pcsx_rearmed_drc_thread", "disabled");
	settings::force("pcsx_rearmed_spu_thread", "disabled");
	settings::force("pcsx_rearmed_gpu_thread_rendering", "disabled");
	settings::force("pcsx_rearmed_region", "auto");
	settings::force("pcsx_rearmed_frameskip_type", "disabled");
	settings::force("pcsx_rearmed_cd_turbo", "disabled");
	settings::force("pcsx_rearmed_memcard2", "libretro");
	saveMemcard(memcardFile);
	retro_unload_game();
	retro_deinit();
	retro_init();
	retro_game_info info = { gamePath.c_str(), nullptr, 0, nullptr };
	if (!retro_load_game(&info))
	{
		DS_LOG("netplay: the game could not be loaded again");
		quit = true;
		return;
	}
	retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
	retro_set_controller_port_device(1, RETRO_DEVICE_JOYPAD);
	std::vector<u8> peerCard = link::peerVmu();
	if (const char *test = getenv("DEADSTATION_TEST_PEER_CARD"))
	{
		std::ifstream file(test, std::ios::binary);
		peerCard.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	}
	auto *slot1 = (u8 *)retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
	const size_t size = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
	if (netplay::host())
	{
		loadMemcard(memcardFile);
		if (!peerCard.empty())
			memcpy(Mcd2Data, peerCard.data(), std::min(size, peerCard.size()));
	}
	else
	{
		if (slot1 != nullptr && !peerCard.empty())
			memcpy(slot1, peerCard.data(), std::min(size, peerCard.size()));
		std::ifstream own(memcardFile, std::ios::binary);
		if (own)
			own.read(Mcd2Data, (std::streamsize)size);
	}
	DS_LOG("netplay: the game from its start, as player %d; the cards' CRCs: slot 1 %08lx, slot 2 %08lx", netplay::host() ? 1 : 2,
			slot1 != nullptr ? crc32(0, slot1, (uInt)size) : 0ul, crc32(0, (const Bytef *)Mcd2Data, (uInt)size));
}

// a PNG of the last frame in the SD card's Screenshots folder
void screenshot(const std::string& rom)
{
	std::vector<uint8_t> rgb;
	int w = 0, h = 0;
	if (!video.lastFrame(rgb, w, h))
		return;
	const char *sd = getenv("SDCARD_PATH");
	const std::string dir = std::string(sd != nullptr ? sd : "/mnt/SDCARD") + "/Screenshots";
	mkdir(dir.c_str(), 0755);
	char stamp[32];
	const time_t now = time(nullptr);
	strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
	const std::string path = dir + "/" + ui::gameName(rom) + "." + stamp + ".png";
	std::vector<uint8_t> raw;
	raw.reserve((size_t)(w * 3 + 1) * h);
	for (int y = 0; y < h; y++)
	{
		raw.push_back(0);
		raw.insert(raw.end(), rgb.begin() + (size_t)y * w * 3, rgb.begin() + (size_t)(y + 1) * w * 3);
	}
	uLongf zsize = compressBound((uLong)raw.size());
	std::vector<uint8_t> z(zsize);
	if (compress2(z.data(), &zsize, raw.data(), (uLong)raw.size(), 6) != Z_OK)
		return;
	z.resize(zsize);
	std::ofstream out(path, std::ios::binary);
	const auto be = [&](uint32_t v) { const uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; out.write((const char *)b, 4); };
	const auto chunk = [&](const char *type, const std::vector<uint8_t>& data) {
		be((uint32_t)data.size());
		uLong crc = crc32(0, (const Bytef *)type, 4);
		crc = crc32(crc, data.data(), (uInt)data.size());
		out.write(type, 4);
		out.write((const char *)data.data(), (std::streamsize)data.size());
		be((uint32_t)crc);
	};
	out.write("\x89PNG\r\n\x1a\n", 8);
	std::vector<uint8_t> ihdr = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
			(uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0 };
	chunk("IHDR", ihdr);
	chunk("IDAT", z);
	chunk("IEND", {});
	DS_LOG("screenshot: %s", path.c_str());
	osd::notify("Screenshot saved", 2000);
}

void addNs(timespec& t, long ns)
{
	t.tv_nsec += ns;
	while (t.tv_nsec >= 1000000000L)
	{
		t.tv_nsec -= 1000000000L;
		t.tv_sec++;
	}
}

double secondsBetween(const timespec& a, const timespec& b)
{
	return (double)(b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) * 1e-9;
}

bool ntscGame = false;		// the panel at its rate, whenever the screen is (re)made
double coreFps = 60.0;		// the core's frame rate, the one the panel is brought to

void matchPanel()
{
	if (ntscGame && !video.panel().matchRate(coreFps))
		osd::notify("Panel rate not matched", 3000);
}

bool startVideo()
{
	std::string error;
	if (video.init(settings::nativeResolution(), settings::smoothing(), error))
	{
		matchPanel();
		return true;
	}
	DS_LOG("the screen: %s", error.c_str());
	return false;
}

// the pad's changes since the last call: (input, pressed) pairs
std::vector<std::pair<int, bool>> padEvents()
{
	std::vector<std::pair<int, bool>> events;
	SDL_Event event;
	while (SDL_PollEvent(&event))
	{
		switch (event.type)
		{
		case SDL_QUIT:
			quit = true;
			break;
		case SDL_JOYDEVICEADDED:
			if (joystick == nullptr)
			{
				joystick = SDL_JoystickOpen(event.jdevice.which);
				controls::open(joystick);
			}
			break;
		case SDL_JOYBUTTONDOWN:
		case SDL_JOYBUTTONUP:
			events.push_back({ event.jbutton.button, event.type == SDL_JOYBUTTONDOWN });
			if (static const bool perf = getenv("DEADSTATION_PERF") != nullptr; perf)
				DS_LOG("perf: button %d %s", event.jbutton.button, event.type == SDL_JOYBUTTONDOWN ? "down" : "up");
			break;
		case SDL_JOYHATMOTION:
		{
			static Uint8 lastHat = 0;
			static const Uint8 Bits[] = { SDL_HAT_UP, SDL_HAT_DOWN, SDL_HAT_LEFT, SDL_HAT_RIGHT };
			for (int i = 0; i < 4; i++)
				if ((event.jhat.value & Bits[i]) != (lastHat & Bits[i]))
					events.push_back({ controls::HatUp + i, (event.jhat.value & Bits[i]) != 0 });
			lastHat = event.jhat.value;
			break;
		}
		case SDL_JOYAXISMOTION:
		{
			static bool down[8];
			if (event.jaxis.axis < 8)
			{
				const bool now = event.jaxis.value > 16384;
				if (now != down[event.jaxis.axis])
					events.push_back({ controls::Axis + event.jaxis.axis, now });
				down[event.jaxis.axis] = now;
			}
			break;
		}
		default:
			break;
		}
	}
	return events;
}
}	// namespace

int main(int argc, char **argv)
{
	// a crash: where, in the log (crashed), then as it would have ended (SA_RESETHAND: the signal again, unhandled)
	struct sigaction crash {};
	crash.sa_sigaction = crashed;
	crash.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigemptyset(&crash.sa_mask);
	for (int sig : { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT })
		sigaction(sig, &crash, nullptr);
	// the handheld, from NextUI's $PLATFORM: any other ends it here
	device::kind();
	if (argc == 2 && strcmp(argv[1], "--restore-panel") == 0)
	{
		Panel::restoreLeftRate();
		return 0;
	}
	if (argc < 2)
	{
		std::fprintf(stderr, "usage: deadstation <game>\n");
		return 2;
	}
	const std::string game = argv[1];
	const char *romEnv = getenv("DEADSTATION_ROM");
	const std::string rom = romEnv != nullptr && *romEnv != '\0' ? romEnv : game;
	if (const char *home = getenv("DEADSTATION_HOME"))
		homeDir = home;
	if (const char *bios = getenv("DEADSTATION_BIOS"))
		biosDir = bios;
	DS_LOG("%s on %s, game %s, BIOS from %s", DEADSTATION_VERSION, device::platformName(), game.c_str(), biosDir.c_str());

	// recomp modules marked for deletion deleted, an install cut short tidied away; then the disc's recomp module
	// hosted, if that is its chosen core (no emulator started)
	recomp::tidy();
	if (recomp::get("app.version") != DEADSTATION_APP_VERSION)
		recomp::set("app.version", DEADSTATION_APP_VERSION);
	const std::string disc = firstDisc(game);
	// a recomp module opens the Vulkan driver Deadstation does (an H700 has no Vulkan loader of its own)
	if (const std::string driver = device::vulkanDriver(); !driver.empty())
		setenv("DEADSTATION_VULKAN_DRIVER", driver.c_str(), 1);
	recomp::runChosen(disc, menu::hostedPages([] {
		menu::openHostedControls(
				[] {
					if (SDL_Init(SDL_INIT_JOYSTICK) != 0)
						return false;
					if (SDL_NumJoysticks() > 0)
						joystick = SDL_JoystickOpen(0);
					controls::open(joystick);
					controls::load();
					return joystick != nullptr;
				},
				[] {
					if (joystick != nullptr)
						SDL_JoystickClose(joystick);
					joystick = nullptr;
					controls::open(nullptr);
					SDL_Quit();
				},
				padEvents);
	}));
	// the game's own settings and controls, by its disc id (games/<id>.cfg, games/<id>.controls.cfg), before either is read
	const std::string discId = disc::id(disc);
	DS_LOG("disc %s", discId.empty() ? "(no id)" : discId.c_str());
	options::setGame(discId);
	// (an .m3u names its discs itself)
	if (disc == game)
		disc::find(disc, discId);

	signal(SIGTERM, [](int) { quit = true; });
	signal(SIGUSR1, [](int) { shotWanted = true; });
	signal(SIGINT, [](int) { quit = true; });
	if (const char *core = getenv("DEADSTATION_CORE"))
	{
		std::string list = core;
		for (size_t pos = 0; pos <= list.size(); )
		{
			const size_t comma = std::min(list.find(',', pos), list.size());
			const std::string pair = list.substr(pos, comma - pos);
			const size_t eq = pair.find('=');
			if (eq != std::string::npos)
				settings::force(pair.substr(0, eq), pair.substr(eq + 1));
			pos = comma + 1;
		}
	}

	if (SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_AUDIO) != 0)
	{
		DS_LOG("SDL: %s", SDL_GetError());
		return 1;
	}
	if (SDL_NumJoysticks() > 0)
		joystick = SDL_JoystickOpen(0);
	controls::open(joystick);
	controls::load();
	states::setGame(rom);
	const std::string memcard = gameCard(rom);
	DS_LOG("memory card %s", memcard.c_str());
	gamePath = game;
	memcardFile = memcard;

	if (!startVideo())
	{
		SDL_Quit();
		return 1;
	}
	menu::init(&video, rom, disc, memcard, [] { saveMemcard(memcardFile); });
	osd::init(&video);
	menu::showStart();

	retro_set_environment(environment);
	retro_set_video_refresh(videoRefresh);
	retro_set_audio_sample(audioSample);
	retro_set_audio_sample_batch(audioBatch);
	retro_set_input_poll(inputPoll);
	retro_set_input_state(inputState);
	retro_init();

	retro_game_info info = { game.c_str(), nullptr, 0, nullptr };
	if (!retro_load_game(&info))
	{
		DS_LOG("the core could not load %s", game.c_str());
		menu::showStartError("The game could not be loaded.");
		retro_deinit();
		video.term();
		SDL_Quit();
		return 1;
	}
	retro_set_controller_port_device(0, padDevice());
	DS_LOG("pad: %s", device::hasSticks() ? "a DualShock (L1 + R1 + Select: its analog mode)" : "the standard pad");
	loadMemcard(memcard);
	if (const char *state = getenv("DEADSTATION_STATE"); state != nullptr && *state != '\0')
		DS_LOG("test: state %s %s", state, states::load(state) ? "loaded" : "NOT loaded");

	retro_system_av_info av{};
	retro_get_system_av_info(&av);
	const double fps = av.timing.fps > 0 ? av.timing.fps : 60.0;
	const int rate = av.timing.sample_rate > 0 ? (int)av.timing.sample_rate : 44100;
	DS_LOG("core: %.3f fps, %d Hz sound, %u x %u", fps, rate, av.geometry.base_width, av.geometry.base_height);
	// (a PAL game's 50 Hz is too far from the panel's to match)
	ntscGame = fps > 55.0;
	coreFps = fps;
	matchPanel();
	SDL_AudioSpec want{}, have{};
	want.freq = rate;
	want.format = AUDIO_S16SYS;
	want.channels = 2;
	want.samples = 512;
	audioDevice = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
	if (audioDevice == 0)
		DS_LOG("no sound: %s", SDL_GetError());
	else
	{
		audioLimit = (uint32_t)(have.freq * 4 / 10);		// 100 ms
		SDL_PauseAudioDevice(audioDevice, 0);
	}

	// one core frame per frame period; the presents wait only when the GPU or the panel falls behind
	const long period = (long)(1e9 / fps);
	timespec next{};
	clock_gettime(CLOCK_MONOTONIC, &next);
	timespec statFrom = next;
	unsigned frames = 0;
	unsigned shownFrom = 0;
	// perf: the audio queue at its lowest before a frame, and the frames the core was told it was short
	uint32_t queuedMin = ~0u;
	unsigned framesShort = 0;
	// perf: the core's time per frame (retro_run), its worst, and the frames it took longer than one period
	const bool perfEverySecond = getenv("DEADSTATION_PERF") != nullptr;
	double runTime = 0, runWorst = 0;
	unsigned over = 0;
	int exitCode = 0;
	bool showFps = settings::showFps();	// as Options has it, read when the menu closes
	bool session = false;			// this run became a two-player session (save states off, card rules)
	uint32_t sessionFrame = 0;
	const char *testSession = getenv("DEADSTATION_TEST_SESSION");
	// (two players link two Bricks: never on an H700)
	if (testSession != nullptr && device::h700())
	{
		DS_LOG("test: no two-player session on an H700 handheld");
		testSession = nullptr;
	}
	while (!quit)
	{
		if (testSession != nullptr && presented >= 60)
		{
			netplay::begin(strcmp(testSession, "host") == 0, "127.0.0.1", 2);
			testSession = nullptr;
			if (menu::open())
				ui::finish(ui::Result::Restart);
		}
		const auto events = padEvents();
		if (menu::isOpen())
		{
			for (const auto& [code, pressed] : events)
				menu::input(code, pressed);
			const menu::Result result = menu::frame();
			if (result == menu::Result::Open)
			{
				// a picture shown: straight on, the flip waiting for the panel's refresh; nothing moving: the pad, 8 ms on
				if (!ui::shown())
					SDL_Delay(8);
				continue;
			}
			if (result == menu::Result::Quit)
				break;
			if (result == menu::Result::Switch)
			{
				exitCode = recomp::SwitchExit;
				break;
			}
			if (result == menu::Result::Restart)
			{
				if (netplay::active())
				{
					menu::showStartTwoPlayers();
					startSession();
					session = true;
					sessionFrame = 0;
				}
				else
					retro_reset();
			}
			else if (netplay::active())
				netplay::setPaused(false);
			showFps = settings::showFps();
			controls::menuClosed();
			// back in the game: settings that remake the screen, then the clock from now
			if (settings::changed() & (settings::Resolution | settings::Smoothing))
			{
				video.term();
				if (!startVideo())
					break;
				osd::again();
				video.again();
			}
			if (audioDevice != 0)
			{
				SDL_ClearQueuedAudio(audioDevice);
				SDL_PauseAudioDevice(audioDevice, 0);
			}
			clock_gettime(CLOCK_MONOTONIC, &next);
			continue;
		}
		bool openMenu = false;
		for (const auto& [code, pressed] : events)
		{
			if (!pressed)
				continue;
			if (code == controls::MenuButton)
				openMenu = true;
			else if (netplay::active())
				continue;		// no save states or screenshots' worth of pause in a session
			else if (code == controls::binding(controls::SaveState))
				osd::notify(menu::saveSlot() ? "State saved" : "The game could not be saved", 2000);
			else if (code == controls::binding(controls::LoadState))
			{
				if (!menu::slotExists())
					osd::notify("Save state not found", 2000);
				else if (!menu::loadSlot())
					osd::notify("The game could not be loaded", 2000);
			}
			else if (code == controls::binding(controls::Screenshot))
				screenshot(rom);
		}
		if (openMenu)
		{
			if (audioDevice != 0)
				SDL_PauseAudioDevice(audioDevice, 1);
			if (netplay::active())
			{
				netplay::setPaused(true);
				if (menu::openSession())
					continue;
				netplay::setPaused(false);
			}
			else if (menu::open())
				continue;
			if (audioDevice != 0)
				SDL_PauseAudioDevice(audioDevice, 0);
		}
		fastForward = !netplay::active() && controls::held(controls::FastForward);
		// a session: this frame's pads from both Bricks; the frame waits for the other's
		if (netplay::active())
		{
			if (!netplay::step(controls::padBits()))
			{
				if (netplay::pauseState().pause != netplay::Pause::None)
				{
					if (audioDevice != 0)
						SDL_PauseAudioDevice(audioDevice, 1);
					menu::openSession();
				}
				continue;
			}
			padBits = netplay::pad(0);
		}
		if (shotWanted.exchange(false))
		{
			// what the display shows, read back from fb0 uncached (a read() of /dev/fb0 can be stale)
			std::vector<uint8_t> rgb;
			int w = 0, h = 0;
			video.panel().drain();
			if (video.panel().readShown(rgb, w, h))
			{
				std::ofstream out("/tmp/ds-shot.ppm.tmp", std::ios::binary);
				out << "P6\n" << w << " " << h << "\n255\n";
				out.write((const char *)rgb.data(), (std::streamsize)rgb.size());
				out.close();
				std::rename("/tmp/ds-shot.ppm.tmp", "/tmp/ds-shot.ppm");
			}
		}

		timespec before{};
		clock_gettime(CLOCK_MONOTONIC, &before);
		const unsigned presentedBefore = presented;
		// the core's auto frame skip: the queue's level, and whether the sound may run dry: this frame starts more
		// than 4 ms late (the last ran over its period) with less than a third of the queue's 100 ms left; the core
		// then skips drawing it to catch up. Never on time: the loop waits for the next frame's time whatever the core
		// took, so a skip could not help (the queue itself sits at 15-30 ms at full speed, Bloody Roar II 2026-11-07).
		// Fast Forward: the frames the panel has no room for skipped, not drawn for nothing (videoRefresh)
		if (audioStatus != nullptr && fastForward)
			audioStatus(true, 0, !video.hasRoom());
		else if (audioStatus != nullptr)
		{
			const bool active = audioDevice != 0;
			const uint32_t queued = active ? SDL_GetQueuedAudioSize(audioDevice) : 0;
			const bool low = active && secondsBetween(next, before) > 0.004 && queued < audioLimit / 3;
			audioStatus(active, active ? (unsigned)std::min<uint64_t>(100, (uint64_t)queued * 100 / audioLimit) : 0, low);
			if (active)
				queuedMin = std::min(queuedMin, queued);
			framesShort += low;
		}
		retro_run();
		// (not over the start page: the text's last frame again would take its place)
		if (!menu::starting())
			osd::frame(presented != presentedBefore, showFps, fastForward);
		frames++;
		if (netplay::active())
			netplay::frameDone(++sessionFrame, (const uint8_t *)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM),
					retro_get_memory_size(RETRO_MEMORY_SYSTEM_RAM));
		timespec now{};
		clock_gettime(CLOCK_MONOTONIC, &now);
		const double took = secondsBetween(before, now);
		runTime += took;
		runWorst = std::max(runWorst, took);
		if (took * 1e9 > period)
			over++;
		if (!fastForward)
		{
			addNs(next, period);
			const double behind = secondsBetween(next, now);
			if (behind > 0.1)
				next = now;		// too far behind: start counting again
			else if (behind < 0)
				clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, nullptr);
		}
		else
			next = now;
		const double span = secondsBetween(statFrom, now);
		if (span >= 1.0)
		{
			const double shown = (presented - shownFrom) / span;
			static int perfCount = 0;
			if (perfEverySecond || ++perfCount % 10 == 0)
			{
				const double waited = video.takeWaited();
				DS_LOG("perf: %.1f frames/s run, %.1f drawn, core %.2f ms a frame, worst %.2f, %u over %.2f, present wait %.2f ms a frame, audio queued min %.1f ms, %u frames short",
						frames / span, shown, frames != 0 ? (runTime - waited) * 1e3 / frames : 0.0, runWorst * 1e3, over, period * 1e-6,
						frames != 0 ? waited * 1e3 / frames : 0.0, queuedMin != ~0u ? queuedMin * 1e3 / 4 / rate : -1.0, framesShort);
				if (perfEverySecond && device::hasSticks())
					DS_LOG("perf: sticks %d %d %d %d (SDL), %d %d %d %d (the core's)", sticks.raw[0], sticks.raw[1], sticks.raw[2], sticks.raw[3],
							sticks.leftX, sticks.leftY, sticks.rightX, sticks.rightY);
				// the GPU's time a frame drawn: the frame's copy into its texture (and a layer's own passes), then the page's pass
				if (perfEverySecond && video.timestampNs() > 0 && presented > shownFrom)
				{
					double upload = 0, page = 0;
					video.takeGpu(upload, page);
					DS_LOG("perf: gpu %.2f ms a frame drawn copying it in, %.2f ms drawing the page", upload * 1e3 / (presented - shownFrom),
							page * 1e3 / (presented - shownFrom));
				}
			}
			runTime = runWorst = 0;
			over = 0;
			frames = 0;
			queuedMin = ~0u;
			framesShort = 0;
			shownFrom = presented;
			statFrom = now;
		}
	}

	DS_LOG("quitting");
	if (const char *save = getenv("DEADSTATION_SAVE"); save != nullptr && *save != '\0')
		DS_LOG("test: state %s %s", save, states::save(save, {}, 0, 0) ? "saved" : "NOT saved");
	// each player's card to its file, by its own Brick: a session's player 2's is in slot 2
	if (session && !netplay::host())
		saveCard(memcard, Mcd2Data, retro_get_memory_size(RETRO_MEMORY_SAVE_RAM));
	else
		saveMemcard(memcard);
	netplay::leave();
	link::stop();
	link::finish();
	if (audioDevice != 0)
		SDL_CloseAudioDevice(audioDevice);
	retro_unload_game();
	retro_deinit();
	video.term();
	if (joystick != nullptr)
		SDL_JoystickClose(joystick);
	SDL_Quit();
	return exitCode;
}
