#include "controls.h"
#include "dead_ui.h"
#include "device.h"

#include <libretro.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sys/stat.h>

namespace deadstation::controls
{
namespace
{

// the Brick's buttons as SDL numbers them; an H700's the same, its L3 and R3 (the stick clicks, where it has sticks) the
// Brick's FN1 and FN2
enum : int { PadB = 0, PadA = 1, PadY = 2, PadX = 3, PadL1 = 4, PadR1 = 5, PadSelect = 6, PadStart = 7,
	PadFn1 = 9, PadFn2 = 10, PadMinus = 13, PadPlus = 14 };
enum : int { AxisL2 = 2, AxisR2 = 5 };
// the sticks, where there are some: the left on axes 0 and 1, the right on 3 and 4, right and down positive
enum : int { AxisLeftX = 0, AxisLeftY = 1, AxisRightX = 3, AxisRightY = 4 };
// their radial dead zone, as Deadcast plays its stick (its mappings' dead_zone 10)
constexpr float StickDeadZone = 0.10f;

const std::vector<Control> Controls {
	{ Up, "Up", "" }, { Down, "Down", "" }, { Left, "Left", "" }, { Right, "Right", "" },
	{ Cross, "Cross", "" }, { Circle, "Circle", "" }, { Square, "Square", "" }, { Triangle, "Triangle", "" },
	{ L1, "L1", "" }, { R1, "R1", "" }, { L2, "L2", "" }, { R2, "R2", "" },
	{ Select, "Select", "" }, { Start, "Start", "" }, { L3, "L3", "" }, { R3, "R3", "" },
	{ SaveState, "Save State", "Saves the game in the slot picked last." },
	{ LoadState, "Load State", "Loads the game from the slot picked last." },
	{ Screenshot, "Screenshot", "Saves a picture of the screen in Screenshots." },
	{ FastForward, "Fast Forward", "While held, the game runs as fast as it can." },
};

// by position, as the PlayStation's pad: the Brick's B (south) is Cross. FN2 and FN1 save and load a state; on a handheld
// with sticks they are its stick clicks, the DualShock's L3 and R3 (defaults()).
const int Defaults[Count] = {
	HatUp, HatDown, HatLeft, HatRight, PadB, PadA, PadY, PadX, PadL1, PadR1, Axis + AxisL2, Axis + AxisR2,
	PadSelect, PadStart, None, None, PadFn2, PadFn1, None, None,
};

int defaults(int f)
{
	if (device::hasSticks())
	{
		if (f == L3)
			return PadFn1;
		if (f == R3)
			return PadFn2;
		if (f == SaveState || f == LoadState)
			return None;
	}
	return Defaults[f];
}

int bindings[Count];
SDL_Joystick *pad = nullptr;

// the defaults
std::string path()
{
	return recomp::home() + "/controls.cfg";
}

// the game's own: games/<disc id>.controls.cfg, "" without a game
std::string gamePath()
{
	return options::gameFile(".controls.cfg");
}

void writeTo(const std::string& file)
{
	if (file == gamePath())
		mkdir((recomp::home() + "/games").c_str(), 0755);
	std::ofstream out(file, std::ios::trunc);
	for (const Control& c : list())
		out << c.name << " = " << bindings[c.function] << "\n";
}

// a change: for the game (without one, the defaults)
void save()
{
	writeTo(gamePath().empty() ? path() : gamePath());
}

}	// namespace

const std::vector<Control>& list()
{
	static const std::vector<Control> shown = [] {
		std::vector<Control> l;
		for (const Control& c : Controls)
			if (device::hasSticks() || (c.function != L3 && c.function != R3))
				l.push_back(c);
		return l;
	}();
	return shown;
}

void saveAsDefault()
{
	writeTo(path());
	if (!gamePath().empty())
		remove(gamePath().c_str());
}

void load()
{
	for (int i = 0; i < Count; i++)
		bindings[i] = defaults(i);
	// the game's, else the defaults
	const std::string own = gamePath();
	std::ifstream in(!own.empty() && std::ifstream(own).good() ? own : path());
	std::map<std::string, int> read;
	for (std::string line; std::getline(in, line); )
	{
		const size_t eq = line.find(" = ");
		if (eq != std::string::npos)
			read[line.substr(0, eq)] = std::atoi(line.c_str() + eq + 3);
	}
	for (const Control& c : list())
		if (auto r = read.find(c.name); r != read.end())
			bindings[c.function] = r->second;
}

int binding(Function f)
{
	return bindings[f];
}

std::string inputName(int input)
{
	switch (input)
	{
	case None: return "NONE";
	case PadB: return "B";
	case PadA: return "A";
	case PadY: return "Y";
	case PadX: return "X";
	case PadL1: return "L1";
	case PadR1: return "R1";
	case PadSelect: return "SELECT";
	case PadStart: return "START";
	case MenuButton: return "MENU";
	case PadFn1: return device::h700() ? "L3" : "FN1";
	case PadFn2: return device::h700() ? "R3" : "FN2";
	case PadMinus: return "MINUS";
	case PadPlus: return "PLUS";
	case HatUp: return "UP";
	case HatDown: return "DOWN";
	case HatLeft: return "LEFT";
	case HatRight: return "RIGHT";
	case Axis + AxisL2: return "L2";
	case Axis + AxisR2: return "R2";
	default:
		return input >= Axis ? "AXIS " + std::to_string(input - Axis) : "BUTTON " + std::to_string(input);
	}
}

void bind(Function f, int input)
{
	for (int& b : bindings)
		if (b == input)
			b = None;
	bindings[f] = input;
	save();
}

void unbind(Function f)
{
	bindings[f] = None;
	save();
}

void open(SDL_Joystick *joystick)
{
	pad = joystick;
}

bool pressed(int input)
{
	if (pad == nullptr || input == None)
		return false;
	if (input >= Axis)
		return SDL_JoystickGetAxis(pad, input - Axis) > 16384;
	if (input >= HatUp)
	{
		const Uint8 hat = SDL_JoystickNumHats(pad) > 0 ? SDL_JoystickGetHat(pad, 0) : 0;
		static const Uint8 Bits[] = { SDL_HAT_UP, SDL_HAT_DOWN, SDL_HAT_LEFT, SDL_HAT_RIGHT };
		return (hat & Bits[input - HatUp]) != 0;
	}
	return SDL_JoystickGetButton(pad, input) != 0;
}

bool held(Function f)
{
	return pressed(bindings[f]);
}

int16_t padBits()
{
	static const unsigned Ids[] = {
		RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_RIGHT,
		RETRO_DEVICE_ID_JOYPAD_B, RETRO_DEVICE_ID_JOYPAD_A, RETRO_DEVICE_ID_JOYPAD_Y, RETRO_DEVICE_ID_JOYPAD_X,
		RETRO_DEVICE_ID_JOYPAD_L, RETRO_DEVICE_ID_JOYPAD_R, RETRO_DEVICE_ID_JOYPAD_L2, RETRO_DEVICE_ID_JOYPAD_R2,
		RETRO_DEVICE_ID_JOYPAD_SELECT, RETRO_DEVICE_ID_JOYPAD_START, RETRO_DEVICE_ID_JOYPAD_L3, RETRO_DEVICE_ID_JOYPAD_R3,
	};
	int16_t bits = 0;
	for (int f = Up; f <= R3; f++)
		if (held((Function)f))
			bits |= (int16_t)(1 << Ids[f]);
	return bits;
}

Sticks sticks()
{
	Sticks s {};
	if (pad == nullptr || !device::hasSticks())
		return s;
	s.raw[0] = SDL_JoystickGetAxis(pad, AxisLeftX);
	s.raw[1] = SDL_JoystickGetAxis(pad, AxisLeftY);
	s.raw[2] = SDL_JoystickGetAxis(pad, AxisRightX);
	s.raw[3] = SDL_JoystickGetAxis(pad, AxisRightY);
	// each stick's radial dead zone, each axis rescaled from the zone's edge, to the core's full range
	const auto stick = [](int rawX, int rawY, int16_t& outX, int16_t& outY) {
		const float x = std::clamp(rawX / 32767.f, -1.f, 1.f), y = std::clamp(rawY / 32767.f, -1.f, 1.f);
		const float r = std::sqrt(x * x + y * y);
		outX = outY = 0;
		if (r < StickDeadZone || r <= 0.f)
			return;
		const auto rescaled = [r](float v) {
			const float n = std::abs(v), zone = n * StickDeadZone / r;
			return std::copysign(std::min(1.f, (n - zone) / (1.f - zone)), v);
		};
		outX = (int16_t)std::lround(rescaled(x) * 32767.f);
		outY = (int16_t)std::lround(rescaled(y) * 32767.f);
	};
	stick(s.raw[0], s.raw[1], s.leftX, s.leftY);
	stick(s.raw[2], s.raw[3], s.rightX, s.rightY);
	return s;
}

}
