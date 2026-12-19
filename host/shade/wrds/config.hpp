// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Settings under HKLM\SOFTWARE\ghost\wrds, read when they're needed, so
// they change without a TermService restart. Most exist to find out what
// TermService accepts from a provider with no kernel drivers:
//
//   InputHandles   DWORD  what GetInputHandles answers when the session's
//                         keyboard and mouse can't be made
//                         (input_devices.hpp): 0 E_NOTIMPL (default), 1
//                         S_OK with no handles
//   VideoHandle    DWORD  the same, for GetVideoHandle
//   IddHardwareId  SZ     the remote-session IDD's hardware ID; empty (the
//                         default) means the provider offers no
//                         IWRdsWddmIddProps
//   ProtocolType   DWORD  what the session reports as its protocol
//                         (WTSClientProtocolType): default 2, RDP
//   SettingsGroups DWORD  the settings groups OnConnected offers first
//   AudioPlayback  DWORD  whether sessions get audio devices: 1 (default), 0
//   AudioEnumeratorDll SZ the DLL that gives them: ghost-audio.dll
//   AudioCapture   DWORD  whether they include a microphone: 1 (default), 0;
//                         read by ghost-audio.dll and shade, not
//                         here
//   ClientScale    DWORD  whether sessions take the viewer's scale: 1
//                         (default), 0; read by shade, not here
//   DriveRedirection DWORD whether TermService's drive redirection
//                         (RDPDR) is given a channel to shade, which
//                         shows the viewer's shared folders as
//                         \\tsclient\<name>: 1 (default), 0
//   ChannelByteMode DWORD  that channel's pipe as a byte stream rather
//                         than one message a PDU: 0 (default), 1

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace wrds::config {

unsigned long input_handles();
unsigned long video_handle();
std::wstring idd_hardware_id();
unsigned short protocol_type();
// LicenseCertType DWORD: the server certificate licensing asks for
// (license.cpp): 1 proprietary (default, which every server has), 2 X.509.
unsigned long license_cert_type();
// SettingsGroups DWORD: the settings groups (connection.hpp's SettingsGroup
// bits) OnConnected offers first; absent (the default), whichever
// TermService last took.
bool settings_groups(unsigned& groups);
// AudioPlayback DWORD: whether sessions get audio devices, from
// audio_enumerator_dll() (connection.cpp): 1 (the default), or 0 for no
// audio.
bool audio_playback();
// AudioEnumeratorDll SZ: the DLL that gives sessions their audio devices
// (WTS_QUERY_AUDIOENUM_DLL); absent, ghost-audio.dll beside this one.
std::wstring audio_enumerator_dll();
// DriveRedirection DWORD: whether RDPDR gets a channel (connection.cpp):
// 1 (the default), or 0 for none, which leaves drive redirection off.
bool drive_redirection();
// ChannelByteMode DWORD: whether a channel's pipe is a byte stream (1)
// rather than message mode (0, the default).
bool channel_byte_mode();

// Who may connect through `winstation`: its own Security value, or the
// WinStations DefaultSecurity RDP and Horizon use, as a self-relative
// security descriptor. TermService insists on one with each connection.
std::vector<uint8_t> winstation_security(const std::wstring& winstation);

}  // namespace wrds::config
