// SPDX-FileCopyrightText: 2026 Arara Project
// SPDX-License-Identifier: GPL-3.0+

#pragma once

// Start and Select held together open Arara's menu. Many games take the same pair as their own soft reset
// and go back to the title screen, so a game never sees both at once: from the moment they meet until
// both are up, neither is pressed. Alone, each reaches the game as always.
struct MenuChordFilter
{
	float select = 0.0f;
	float start = 0.0f;
	bool held = false;

	void Update(bool is_start, float value)
	{
		(is_start ? start : select) = value;
		if (select > 0.0f && start > 0.0f)
			held = true;
		else if (select <= 0.0f && start <= 0.0f)
			held = false;
	}
	float Select() const { return held ? 0.0f : select; }
	float Start() const { return held ? 0.0f : start; }
};
