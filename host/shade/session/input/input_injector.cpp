// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/input/input_injector.hpp"

#include "common/log.hpp"

#include <cmath>

namespace shade {

namespace {

// A key as SendInput takes it: a set-1 scan code, with the E0 prefix as
// KEYEVENTF_EXTENDEDKEY, or a virtual key for the two keys whose scan
// codes Windows doesn't round-trip (Pause's E1 sequence, Num Lock).
struct KeyCode {
	uint16_t scan = 0;
	bool extended = false;
	uint16_t vk = 0;
};

constexpr KeyCode S(uint16_t scan) {
	return {scan, false, 0};
}
constexpr KeyCode E(uint16_t scan) {
	return {scan, true, 0};
}
constexpr KeyCode V(uint16_t vk, bool extended) {
	return {0, extended, vk};
}

// USB HID Keyboard/Keypad page (0x07) usage -> key, from the USB HID
// Usage Tables and Microsoft's keyboard scan code specification.
KeyCode lookup(uint32_t usage) {
	if (usage >= 0x04 && usage <= 0x1d) { // a-z
		static constexpr uint16_t letters[26] = {0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17,
			0x24, 0x25, 0x26, 0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15,
			0x2c};
		return S(letters[usage - 0x04]);
	}
	if (usage >= 0x1e && usage <= 0x27) { // 1-9, 0
		return S((uint16_t)(0x02 + (usage - 0x1e)));
	}
	if (usage >= 0x3a && usage <= 0x43) { // F1-F10
		return S((uint16_t)(0x3b + (usage - 0x3a)));
	}
	if (usage >= 0x68 && usage <= 0x73) { // F13-F24
		static constexpr uint16_t f13[12] = {0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d,
			0x6e, 0x76};
		return S(f13[usage - 0x68]);
	}
	switch (usage) {
	case 0x28: return S(0x1c); // Enter
	case 0x29: return S(0x01); // Escape
	case 0x2a: return S(0x0e); // Backspace
	case 0x2b: return S(0x0f); // Tab
	case 0x2c: return S(0x39); // Space
	case 0x2d: return S(0x0c); // - _
	case 0x2e: return S(0x0d); // = +
	case 0x2f: return S(0x1a); // [ {
	case 0x30: return S(0x1b); // ] }
	case 0x31: return S(0x2b); // \ |
	case 0x32: return S(0x2b); // non-US # ~
	case 0x33: return S(0x27); // ; :
	case 0x34: return S(0x28); // ' "
	case 0x35: return S(0x29); // ` ~
	case 0x36: return S(0x33); // , <
	case 0x37: return S(0x34); // . >
	case 0x38: return S(0x35); // / ?
	case 0x39: return S(0x3a); // Caps Lock
	case 0x44: return S(0x57); // F11
	case 0x45: return S(0x58); // F12
	case 0x46: return E(0x37); // Print Screen
	case 0x47: return S(0x46); // Scroll Lock
	case 0x48: return V(VK_PAUSE, false);
	case 0x49: return E(0x52); // Insert
	case 0x4a: return E(0x47); // Home
	case 0x4b: return E(0x49); // Page Up
	case 0x4c: return E(0x53); // Delete
	case 0x4d: return E(0x4f); // End
	case 0x4e: return E(0x51); // Page Down
	case 0x4f: return E(0x4d); // Right
	case 0x50: return E(0x4b); // Left
	case 0x51: return E(0x50); // Down
	case 0x52: return E(0x48); // Up
	case 0x53: return V(VK_NUMLOCK, true);
	case 0x54: return E(0x35); // Keypad /
	case 0x55: return S(0x37); // Keypad *
	case 0x56: return S(0x4a); // Keypad -
	case 0x57: return S(0x4e); // Keypad +
	case 0x58: return E(0x1c); // Keypad Enter
	case 0x59: return S(0x4f); // Keypad 1
	case 0x5a: return S(0x50); // Keypad 2
	case 0x5b: return S(0x51); // Keypad 3
	case 0x5c: return S(0x4b); // Keypad 4
	case 0x5d: return S(0x4c); // Keypad 5
	case 0x5e: return S(0x4d); // Keypad 6
	case 0x5f: return S(0x47); // Keypad 7
	case 0x60: return S(0x48); // Keypad 8
	case 0x61: return S(0x49); // Keypad 9
	case 0x62: return S(0x52); // Keypad 0
	case 0x63: return S(0x53); // Keypad .
	case 0x64: return S(0x56); // non-US \ |
	case 0x65: return E(0x5d); // Application (menu)
	case 0x66: return E(0x5e); // Power
	case 0x67: return S(0x59); // Keypad =
	case 0x7f: return E(0x20); // Mute
	case 0x80: return E(0x30); // Volume Up
	case 0x81: return E(0x2e); // Volume Down
	case 0x85: return S(0x7e); // Keypad , (Brazilian)
	case 0x87: return S(0x73); // International1 (Ro)
	case 0x88: return S(0x70); // International2 (Katakana/Hiragana)
	case 0x89: return S(0x7d); // International3 (Yen)
	case 0x8a: return S(0x79); // International4 (Henkan)
	case 0x8b: return S(0x7b); // International5 (Muhenkan)
	case 0x90: return S(0xf2); // Lang1 (Hangul/English)
	case 0x91: return S(0xf1); // Lang2 (Hanja)
	case 0xe0: return S(0x1d); // Left Ctrl
	case 0xe1: return S(0x2a); // Left Shift
	case 0xe2: return S(0x38); // Left Alt
	case 0xe3: return E(0x5b); // Left GUI
	case 0xe4: return E(0x1d); // Right Ctrl
	case 0xe5: return S(0x36); // Right Shift
	case 0xe6: return E(0x38); // Right Alt
	case 0xe7: return E(0x5c); // Right GUI
	default: return {};
	}
}

// Linux input-event-codes.h buttons, as the wire names them.
constexpr uint32_t kBtnLeft = 0x110;
constexpr uint32_t kBtnRight = 0x111;
constexpr uint32_t kBtnMiddle = 0x112;
constexpr uint32_t kBtnSide = 0x113;
constexpr uint32_t kBtnExtra = 0x114;

void send(INPUT *inputs, UINT count) {
	UINT sent = SendInput(count, inputs, sizeof(INPUT));
	if (sent != count) {
		// Expected while the secure desktop is up or an elevated window has
		// focus; worth knowing, not worth failing over.
		SHADE_LOG_DEBUG("SendInput delivered %u of %u events (error %lu)", sent, count, GetLastError());
	}
}

} // namespace

void InputInjector::key(uint32_t hid_usage, bool pressed) {
	KeyCode code = lookup(hid_usage);
	if (!code.scan && !code.vk) {
		SHADE_LOG_DEBUG("no Windows key for HID usage 0x%02x", hid_usage);
		return;
	}
	if (pressed) {
		keys_down_.insert(hid_usage);
	} else if (!keys_down_.erase(hid_usage)) {
		return; // never pressed here (pressed before this viewer attached)
	}
	INPUT in{};
	in.type = INPUT_KEYBOARD;
	if (code.vk) {
		in.ki.wVk = code.vk;
		in.ki.wScan = (WORD)MapVirtualKeyW(code.vk, MAPVK_VK_TO_VSC);
	} else {
		in.ki.wScan = code.scan;
		in.ki.dwFlags |= KEYEVENTF_SCANCODE;
	}
	if (code.extended) {
		in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
	}
	if (!pressed) {
		in.ki.dwFlags |= KEYEVENTF_KEYUP;
	}
	send(&in, 1);
}

void InputInjector::pointer_motion(double dx, double dy, bool absolute) {
	INPUT in{};
	in.type = INPUT_MOUSE;
	if (absolute) {
		if (!std::isfinite(dx) || !std::isfinite(dy)) {
			return;
		}
		dx = dx < 0 ? 0 : (dx > 1 ? 1 : dx);
		dy = dy < 0 ? 0 : (dy > 1 ? 1 : dy);
		// Output-relative 0..1 -> a virtual-desktop pixel -> SendInput's
		// 0..65535 over the whole virtual desktop.
		int out_w = output_.right - output_.left;
		int out_h = output_.bottom - output_.top;
		double px = output_.left + dx * (out_w > 1 ? out_w - 1 : 0);
		double py = output_.top + dy * (out_h > 1 ? out_h - 1 : 0);
		int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
		int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
		int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
		int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
		if (vw <= 1 || vh <= 1) {
			return;
		}
		in.mi.dx = (LONG)std::lround((px - vx) * 65535.0 / (vw - 1));
		in.mi.dy = (LONG)std::lround((py - vy) * 65535.0 / (vh - 1));
		in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
	} else {
		// Relative SendInput motion goes through the session's pointer
		// acceleration; the wire's deltas are already what the client's
		// mouse produced, so this is an approximation until raw injection.
		in.mi.dx = (LONG)std::lround(dx);
		in.mi.dy = (LONG)std::lround(dy);
		if (!in.mi.dx && !in.mi.dy) {
			return;
		}
		in.mi.dwFlags = MOUSEEVENTF_MOVE;
	}
	send(&in, 1);
}

void InputInjector::pointer_button(uint32_t button, bool pressed) {
	INPUT in{};
	in.type = INPUT_MOUSE;
	switch (button) {
	case kBtnLeft:
		in.mi.dwFlags = pressed ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
		break;
	case kBtnRight:
		in.mi.dwFlags = pressed ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
		break;
	case kBtnMiddle:
		in.mi.dwFlags = pressed ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
		break;
	case kBtnSide:
	case kBtnExtra:
		in.mi.dwFlags = pressed ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
		in.mi.mouseData = button == kBtnSide ? XBUTTON1 : XBUTTON2;
		break;
	default:
		SHADE_LOG_DEBUG("ignoring pointer button 0x%x", button);
		return;
	}
	if (pressed) {
		buttons_down_.insert(button);
	} else if (!buttons_down_.erase(button)) {
		return;
	}
	send(&in, 1);
}

void InputInjector::pointer_axis(double horizontal, double vertical) {
	if (!std::isfinite(horizontal) || !std::isfinite(vertical)) {
		return;
	}
	// The wire's vertical is positive down; Windows' wheel is positive away
	// from the user (up). Horizontal is positive right on both.
	wheel_v_ += -vertical * WHEEL_DELTA;
	wheel_h_ += horizontal * WHEEL_DELTA;
	INPUT ins[2]{};
	UINT n = 0;
	long v = (long)wheel_v_;
	long h = (long)wheel_h_;
	if (v) {
		wheel_v_ -= v;
		ins[n].type = INPUT_MOUSE;
		ins[n].mi.dwFlags = MOUSEEVENTF_WHEEL;
		ins[n].mi.mouseData = (DWORD)v;
		n++;
	}
	if (h) {
		wheel_h_ -= h;
		ins[n].type = INPUT_MOUSE;
		ins[n].mi.dwFlags = MOUSEEVENTF_HWHEEL;
		ins[n].mi.mouseData = (DWORD)h;
		n++;
	}
	if (n) {
		send(ins, n);
	}
}

void InputInjector::release_all() {
	std::set<uint32_t> keys = keys_down_;
	for (uint32_t usage : keys) {
		key(usage, false);
	}
	std::set<uint32_t> buttons = buttons_down_;
	for (uint32_t button : buttons) {
		pointer_button(button, false);
	}
	wheel_v_ = wheel_h_ = 0;
}

} // namespace shade
