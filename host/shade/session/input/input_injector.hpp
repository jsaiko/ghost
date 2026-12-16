// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Keyboard and pointer input (gdp-spec.md §8.2) injected into this
// session with SendInput. Keys go in as scan codes, so the session's own
// keyboard layout applies, as the spec asks.
//
// SendInput reaches only the desktop this process's thread is attached to
// and, under UIPI, only windows at or below its integrity level: an
// unelevated shade-session cannot type into an elevated window, nor reach
// the secure desktop (UAC, the lock screen). That needs the SYSTEM helper
// planned for later.
#pragma once

#include <windows.h>

#include <cstdint>
#include <set>

namespace shade {

class InputInjector {
public:
	// The captured output, in virtual-desktop coordinates: absolute pointer
	// positions (0..1 over the output) are mapped into it.
	void set_output_rect(const RECT &rect) { output_ = rect; }

	void key(uint32_t hid_usage, bool pressed);
	void pointer_motion(double dx, double dy, bool absolute);
	// `button` is a Linux BTN_* code, as the wire carries it.
	void pointer_button(uint32_t button, bool pressed);
	// Wheel notches, positive right and down (gdp-spec.md §8.2).
	void pointer_axis(double horizontal, double vertical);

	// Releases every key and button this injector pressed: when the viewer
	// goes, so nothing stays held in the session.
	void release_all();

private:
	RECT output_{0, 0, 0, 0};
	std::set<uint32_t> keys_down_;
	std::set<uint32_t> buttons_down_;
	// Fractions of a WHEEL_DELTA not sent yet.
	double wheel_v_ = 0;
	double wheel_h_ = 0;
};

} // namespace shade
