// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
//
// The handheld's controls (the Brick's trimui_inputd Xbox 360 pad, an H700's gpio pad, both through SDL's joystick API with
// the same numbers) and what each does: the PlayStation's buttons and Deadstation's own functions, remapped in Options >
// Controls and kept for each game (games/<disc id>.controls.cfg), else in <home>/controls.cfg. MENU is always the menu.
// A handheld with sticks (the RG40XXH, the Brick Pro: device::hasSticks) plays a DualShock: its sticks the DualShock's (fixed), its stick
// clicks L3 and R3 (remappable, as the other buttons).
#pragma once
#include <SDL.h>

#include <cstdint>
#include <string>
#include <vector>

namespace deadstation::controls
{

// an input: a button (its number), a d-pad direction (HatUp..HatRight) or a trigger (Axis + its axis)
enum : int { None = -1, HatUp = 256, HatDown, HatLeft, HatRight, Axis = 512 };
constexpr int MenuButton = 8;

enum Function : int
{
	Up, Down, Left, Right, Cross, Circle, Square, Triangle, L1, R1, L2, R2, Select, Start, L3, R3,
	SaveState, LoadState, Screenshot, FastForward, Count
};
struct Control
{
	Function function;
	const char *name;
	const char *desc;
};
// those Options shows: L3 and R3 only on a handheld with sticks
const std::vector<Control>& list();

// the game's own controls (options::gameFile, games/<disc id>.controls.cfg: each change kept there), else the defaults
// (<home>/controls.cfg, which saveAsDefault() writes from the game's; every game's own are then deleted, so that all follow
// it; false if that could not be done)
bool saveAsDefault();
void load();				// the game's, else the defaults, else the built-in ones
int binding(Function f);
std::string inputName(int input);
// one control does one thing: taken from whatever had it; saved at once
void bind(Function f, int input);
void unbind(Function f);

// the pad's state now
void open(SDL_Joystick *joystick);
bool pressed(int input);
bool held(Function f);
// RETRO_DEVICE_ID_JOYPAD_* bits for the PlayStation's buttons
int16_t padBits();
// the menu closed: its A or B still held is not the game's until let go
void menuClosed();
// the DualShock's sticks now, as the core reads them (RETRO_DEVICE_ANALOG: -0x7fff..0x7fff, right and down positive), from
// SDL's axes 0 and 1 (the left) and 3 and 4 (the right) with a radial dead zone; all 0 without sticks
struct Sticks
{
	int16_t leftX, leftY, rightX, rightY;
	int raw[4];		// SDL's values, for the log
};
Sticks sticks();

}
