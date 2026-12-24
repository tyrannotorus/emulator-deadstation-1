// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
#include "device.h"
#include "log.h"

#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace deadstation::device
{

namespace
{

Kind detect()
{
	const char *platform = getenv("PLATFORM");
	if (platform != nullptr && strcmp(platform, "tg5040") == 0)
		return Kind::Brick;
	if (platform != nullptr && strcmp(platform, "h700") == 0)
		return Kind::H700;
	DS_LOG("runs on NextUI's tg5040 or h700, not on PLATFORM=%s", platform != nullptr ? platform : "(none)");
	exit(1);
}

// a Brick Pro, or an H700's pad ("ANBERNIC-keys") reporting both sticks' axes
bool sticksFound()
{
	if (brick() && !brickPro())
		return false;
	if (const char *test = getenv("DEADSTATION_STICKS"); test != nullptr && strcmp(test, "0") == 0)
	{
		DS_LOG("test: no sticks (DEADSTATION_STICKS=0)");
		return false;
	}
	if (brickPro())
		return true;
	for (int i = 0; i < 16; i++)
	{
		char path[32], name[128] = {};
		snprintf(path, sizeof(path), "/dev/input/event%d", i);
		const int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		unsigned long abs[(ABS_MAX + 1 + 8 * sizeof(unsigned long) - 1) / (8 * sizeof(unsigned long))] = {};
		const bool pad = ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && strcmp(name, "ANBERNIC-keys") == 0;
		const bool read = pad && ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) >= 0;
		close(fd);
		if (!pad)
			continue;
		const auto has = [&abs](int code) { return (abs[code / (8 * sizeof(unsigned long))] >> (code % (8 * sizeof(unsigned long)))) & 1; };
		const bool sticks = read && has(ABS_Z) && has(ABS_RX) && has(ABS_RY) && has(ABS_RZ);
		DS_LOG("pad %s (%s): %s", name, path, sticks ? "two sticks" : "no sticks");
		return sticks;
	}
	DS_LOG("no ANBERNIC-keys pad found: no sticks");
	return false;
}

}

Kind kind()
{
	static const Kind k = detect();
	return k;
}

const char *platformName()
{
	return brick() ? "tg5040" : "h700";
}

bool brickPro()
{
	static const bool pro = [] {
		const char *name = getenv("DEVICE");
		return brick() && name != nullptr && strcmp(name, "brickpro") == 0;
	}();
	return pro;
}

std::string vulkanDriver()
{
	if (brick())
		return "";
	char exe[512];
	const ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (len <= 0)
		return "";
	exe[len] = '\0';
	const std::string path(exe);
	return path.substr(0, path.rfind('/')) + "/lib/libvulkan_malisx2.so";
}

bool hasSticks()
{
	static const bool sticks = sticksFound();
	return sticks;
}

}
