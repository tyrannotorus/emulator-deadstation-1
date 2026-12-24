// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
#version 450
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

void main()
{
	color = vec4(texture(tex, uv).rgb, 1.0);
}
