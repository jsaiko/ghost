// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// A session's keyboard and mouse, made as Microsoft's RDP provider
// (rdpcorets.dll) makes them: software devices TS_INPT\TS_KBD and
// TS_INPT\TS_MOU, tagged with the session's id, which Windows's own
// terminpt.sys drives ("Remote Desktop Keyboard/Mouse Device"). Without
// them a session has no keyboard or mouse at all, and Windows hides its
// pointer.
//
// What terminpt.sys takes, none of it documented, found by reading it and
// rdpcorets.dll:
//  - Its control device opens as \\.\TermInptCDO\<session id><PDO name>
//    (the PDO name begins with a backslash), and only to NT SERVICE\
//    TermService: to this provider, which TermService loads.
//  - IOCTL 0x38880C (from session 0) returns a handle the device's input
//    can be read from: what GetInputHandles gives TermService, which hands
//    it to the session's window manager as its keyboard or mouse.
//  - IOCTL 0x388804 takes KEYBOARD_INPUT_DATA records, 0x388808
//    MOUSE_INPUT_DATA ones (ntddkbd.h, ntddmou.h): input, as a real
//    keyboard or mouse would give it.
//
// The devices last as long as this object.

#pragma once

#include <windows.h>
#include <swdevice.h>

#include <string>

namespace wrds {

constexpr DWORD kIoctlOpenInput = 0x38880C;
constexpr DWORD kIoctlKeyboardInput = 0x388804;
constexpr DWORD kIoctlMouseInput = 0x388808;

class InputDevices {
public:
    InputDevices() = default;
    ~InputDevices();
    InputDevices(const InputDevices&) = delete;
    InputDevices& operator=(const InputDevices&) = delete;

    // Makes both devices for `session`; `tag` keeps their instance ids
    // apart from another connection's. False, with why, if either can't be.
    bool create(unsigned long session, unsigned tag, std::wstring& error);

    // For GetInputHandles: TermService owns them once it has them.
    HANDLE keyboard_read() const { return keyboard_.read; }
    HANDLE mouse_read() const { return mouse_.read; }
    // What input is sent through (kIoctlKeyboardInput, kIoctlMouseInput).
    HANDLE keyboard_control() const { return keyboard_.control; }
    HANDLE mouse_control() const { return mouse_.control; }

private:
    struct Device {
        HSWDEVICE sw = nullptr;
        HANDLE control = nullptr;
        HANDLE read = nullptr;
    };
    static bool create_one(unsigned long session, unsigned tag, bool keyboard, Device& device, std::wstring& error);
    static void destroy(Device& device);

    Device keyboard_;
    Device mouse_;
};

}  // namespace wrds
