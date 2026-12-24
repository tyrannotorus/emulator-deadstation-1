// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
//
// A PlayStation disc's id, as its SYSTEM.CNF names its program (BOOT = cdrom:\SLUS_005.94;1: SLUS00594, as the core's
// CdromId), read from the image before the core starts: its settings are the game's own by it (options.h, game()).
//
// And a game on several discs: the disc in the drive changed as a player would. Its other discs are found by their ids, never
// by their file names, in the folder of the disc started. A PlayStation disc does not say it is one of several, so
// the games' ids are listed (disc.cpp). An .m3u of the discs or a PBP holding them does for any other.
// The disc started stays the game's name for its save states and settings. The core lists the discs and records the one in the
// drive in its save states, which put it back as they load.
#pragma once
#include <string>
#include <vector>

struct retro_disk_control_ext_callback;

namespace deadstation::disc
{

// a CHD, a cue sheet (its first file), a .bin or .img (2352-byte sectors), an .iso (2048), or a PBP (its PARAM.SFO's
// DISC_ID): "" without one, why logged
std::string id(const std::string& path);

// as the game starts: the other discs looked for on a thread, if this disc (its id) can be one of several
void find(const std::string& path, const std::string& id);
// disc 1's file, waited for, when another disc was started: "" without one
std::string first();

// the core's disc drive (RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE)
void setDrive(const retro_disk_control_ext_callback *control);
// several discs, and no two-player session (a module's host has no core running: none there)
bool changeable();
// Console's Change Disc: "Disc 1" to the game's last, one whose file is missing saying so (a game on one disc: "Disc 1", the
// row greyed); the disc in the drive, or the one picked since; a disc picked (by its index)
std::vector<std::string> names();
int picked();
void pick(int index);
// around a save state's load: the discs found given to the core, which puts the state's own in; then the pick dropped, and a
// notice if that disc's file is missing
void beforeLoad();
void afterLoad();
// the menu closed: back to the game, the disc picked put in (the lid opened, the core closing it about 2 s later); otherwise
// (Quit, Restart) the pick dropped
void menuClosed(bool toGame);

}
