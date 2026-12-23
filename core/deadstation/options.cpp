// Deadstation's settings, as Options shows them (ui/src/options.h).
// No BIOS row: the PlayStation's own BIOS always plays (its startup screen too), the core's built-in one only when there
// is no BIOS file.
#include "options.h"
#include "device.h"
#include "disc.h"

namespace deadui::options
{

const std::vector<Page>& pages()
{
	static const std::vector<Page> list {
		{ "Console", "PlayStation settings.", {
			{ "core", "pcsx_rearmed_region", "Region", "Applies on restart.",
					{ { "Auto", 0 }, { "NTSC", 1 }, { "PAL", 2 } }, false, 1 },
			{ "core", "pcsx_rearmed_cd_turbo", "Fast CD-ROM", "Faster disc loading.", { { "Off", 0 }, { "On", 1 } }, false, 1 },
		}, {}, {
			{ "Change Disc", "Changes as the menu closes.", deadstation::disc::names, deadstation::disc::picked,
					deadstation::disc::pick, deadstation::disc::changeable },
		} },
		{ "Emulator", "Deadstation settings.", {
			{ "deadstation", "ShowFPS", "Show FPS", "Frame rate overlay.", { { "Off", 0 }, { "On", 1 } }, true, 0 },
			// the core's 1x (0) and 2x (1), by the handheld's sizes: the Brick's fb0 640 x 480 (scaled by the display engine)
			// or the panel's own 1024 x 768; an H700's screen, 640 x 480, at the PlayStation's 320 x 240 or twice it
			{ "deadstation", "Resolution", "Resolution", "Rendering resolution.",
					{ { deadstation::device::h700() ? "320x240" : "640x480", 0 }, { deadstation::device::h700() ? "640x480" : "1024x768", 1 } },
					false, 1 },
			{ "deadstation", "Smoothing", "Smoothing", "Picture scaling.",
					{ { "Sharp", 0 }, { "Smooth", 1 } }, false, 1 },
			{ "core", "pcsx_rearmed_dithering", "Dithering", "Color dithering.",
					{ { "Off", 0 }, { "On", 1 } }, false, 1 },
			{ "core", "pcsx_rearmed_spu_reverb", "Audio Reverb", "Sound reverb.", { { "Off", 0 }, { "On", 1 } }, false, 1 },
			{ "core", "pcsx_rearmed_spu_interpolation", "Audio Interpolation", "Sound smoothing.",
					{ { "Simple", 0 }, { "Gaussian", 1 }, { "Cubic", 2 }, { "Off", 3 } }, false, 0 },
		} },
	};
	return list;
}

}
