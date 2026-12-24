// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
//
// The handheld Deadstation runs on, from NextUI's $PLATFORM: the TrimUI Brick (tg5040) or an Anbernic H700 handheld (h700:
// the RG40XXH, the RG SP). The one binary serves both; what differs is asked here.
#pragma once
#include <string>

namespace deadstation::device
{

enum class Kind { Brick, H700 };

// $PLATFORM as NextUI sets it; any other value (or none) ends the emulator with the reason in its log, before anything
// is drawn
Kind kind();
inline bool brick() { return kind() == Kind::Brick; }
inline bool h700() { return kind() == Kind::H700; }
// "tg5040" or "h700"
const char *platformName();
// a tg5040 that is a Brick Pro, by NextUI's $DEVICE: the Brick with two sticks (L3 and R3 their clicks) and L4 and R4
bool brickPro();
// The Vulkan driver to open directly: the H700's, malisx2 in the pak's lib/ (beside the executable; shell/h700/build.sh),
// the system's driver being OpenGL ES only. Empty on the Brick, whose system Vulkan loader is used, or if the executable's
// own path cannot be read.
std::string vulkanDriver();
// Whether the handheld has analog sticks, by its pad's input device: the RG40XXH's two ("ANBERNIC-keys": ABS_Z and ABS_RX
// the left, ABS_RY and ABS_RZ the right); a Brick Pro's two by its name (brickPro). The Brick and the RG SP have none (the
// Brick's SDL pad lists stick axes it does not have, so never by SDL's axis count). DEADSTATION_STICKS=0 (tests only): none,
// as on an RG SP.
bool hasSticks();

}
