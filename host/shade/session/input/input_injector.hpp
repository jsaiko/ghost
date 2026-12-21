// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Keyboard and pointer input (gdp-spec.md §8.2) injected into this
// session. Keys go in as scan codes, so the session's own keyboard layout
// applies, as the spec asks.
//
// In a Windows session ghost-wrds made, through the keyboard and mouse it
// made for the session (set_devices; wrds/input_devices.hpp), as an RDP
// client's input goes: Windows takes it as a real keyboard's and mouse's,
// on whatever desktop has input, and shows the pointer for it -- a session
// whose only input is SendInput's has no mouse, and no pointer.
//
// Otherwise (a console or RDP session, which has devices of its own) with
// SendInput, which reaches only the desktop its thread is attached to and,
// under UIPI, only windows at or below its integrity level. As the service
// starts it -- as SYSTEM, in the user's Windows session -- shade
// follows the input desktop and reaches everything: sign-in, the lock
// screen, UAC, elevated windows. Started as a user, it reaches none of
// those.
//
// Neither path repeats a held key: a keyboard's typematic repeat comes
// from the keyboard itself, and spectre sends one press per key (on a
// Linux host, the Wayland clients repeat it). So this repeats the key
// pressed last, as a keyboard would, at the session's keyboard delay and
// rate.
#pragma once

#include <windows.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <set>
#include <thread>

namespace shade {

class InputInjector {
public:
	InputInjector() = default;
	~InputInjector();
	InputInjector(const InputInjector &) = delete;
	InputInjector &operator=(const InputInjector &) = delete;

	// The session's keyboard and mouse to send input through (either may be
	// null), which this then owns; null for both: SendInput. Any thread.
	void set_devices(HANDLE keyboard, HANDLE mouse);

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
	// Through the devices if there are, with SendInput if not.
	void send(INPUT *inputs, UINT count);
	// False, sending nothing, unless the devices can take all of it.
	bool send_to_devices(INPUT *inputs, UINT count);
	// Sends the repeats of repeat_usage_ while it is held.
	void repeat_loop();

	std::mutex devices_mutex_;
	// Held across a key's state change and its sending, so a repeat never
	// goes out after its key's release.
	std::mutex keys_mutex_;
	std::condition_variable repeat_cv_;
	std::thread repeat_thread_;
	bool stopping_ = false;
	uint32_t repeat_usage_ = 0; // 0: none
	std::chrono::steady_clock::time_point next_repeat_;
	std::chrono::steady_clock::duration repeat_period_{};
	HANDLE keyboard_ = nullptr;
	HANDLE mouse_ = nullptr;
	RECT output_{0, 0, 0, 0};
	std::set<uint32_t> keys_down_;
	std::set<uint32_t> buttons_down_;
	// Fractions of a WHEEL_DELTA not sent yet.
	double wheel_v_ = 0;
	double wheel_h_ = 0;
};

} // namespace shade
