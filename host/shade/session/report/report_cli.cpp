// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

#include "session/report/report_cli.hpp"

#include "common/win_util.hpp"
#include "session/report/report_pipe.hpp"

#include <windows.h>

#include <dxgi.h>
#include <shellscalingapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <wtsapi32.h>

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace shade {

namespace {

using Microsoft::WRL::ComPtr;

// How long tar may take to pack the report.
constexpr DWORD kArchiveTimeoutMs = 30'000;

std::string format(const char *fmt, ...) {
	char buf[1024];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buf, sizeof buf, fmt, args);
	va_end(args);
	return buf;
}

bool read_exact(HANDLE pipe, void *data, DWORD len) {
	auto *p = static_cast<uint8_t *>(data);
	while (len > 0) {
		DWORD n = 0;
		if (!ReadFile(pipe, p, len, &n, nullptr) || n == 0) {
			return false;
		}
		p += n;
		len -= n;
	}
	return true;
}

bool read_text(HANDLE pipe, std::string *out) {
	uint8_t len[4];
	if (!read_exact(pipe, len, sizeof len)) {
		return false;
	}
	uint32_t n = len[0] | (len[1] << 8) | (len[2] << 16) | ((uint32_t)len[3] << 24);
	if (n > report::kMaxTextBytes) {
		return false;
	}
	out->resize(n);
	return n == 0 || read_exact(pipe, out->data(), n);
}

// What the running shade-session knows, what its viewer says, and its log.
// When none is running in this Windows session, the texts say that instead.
void ask_running_session(std::string *status, std::string *client, std::string *log) {
	*client = "not asked\n";
	*log = "(none: no running shade-session answered)\n";
	DWORD session = 0;
	ProcessIdToSessionId(GetCurrentProcessId(), &session);
	std::wstring name = report::pipe_name(session);
	HANDLE pipe = INVALID_HANDLE_VALUE;
	for (int attempt = 0; attempt < 2 && pipe == INVALID_HANDLE_VALUE; ++attempt) {
		// Exactly what the pipe grants (report_server.cpp): GENERIC_WRITE would
		// ask for FILE_CREATE_PIPE_INSTANCE too, which it doesn't.
		pipe = CreateFileW(name.c_str(), FILE_READ_DATA | FILE_WRITE_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0,
			nullptr, OPEN_EXISTING, 0, nullptr);
		if (pipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PIPE_BUSY) {
			WaitNamedPipeW(name.c_str(), 10'000); // another report being collected
		} else if (pipe == INVALID_HANDLE_VALUE) {
			break;
		}
	}
	if (pipe == INVALID_HANDLE_VALUE) {
		DWORD error = GetLastError();
		*status = "no running shade-session answered at " + to_utf8(name) + " (" + win_error_text(error) +
			"): is this run inside a session shade streams?\n";
		return;
	}
	ULONG server_session = 0;
	if (!GetNamedPipeServerSessionId(pipe, &server_session) || server_session != session) {
		*status = "the pipe " + to_utf8(name) + " is served from another Windows session; not asked\n";
		CloseHandle(pipe);
		return;
	}
	DWORD written = 0;
	if (!WriteFile(pipe, report::kRequest, sizeof report::kRequest, &written, nullptr) ||
		written != sizeof report::kRequest) {
		*status = "could not send the request to shade-session: " + win_error_text(GetLastError()) + "\n";
		CloseHandle(pipe);
		return;
	}
	std::string s, c, l;
	if (read_text(pipe, &s) && read_text(pipe, &c) && read_text(pipe, &l)) {
		*status = s;
		*client = c;
		*log = l;
	} else {
		*status = "shade-session's answer was cut short\n";
	}
	CloseHandle(pipe);
}

std::wstring reg_string(HKEY root, const wchar_t *key, const wchar_t *value) {
	wchar_t buf[256];
	DWORD size = sizeof buf;
	if (RegGetValueW(root, key, value, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) {
		return L"(unset)";
	}
	return buf;
}

std::string reg_dword(HKEY root, const wchar_t *key, const wchar_t *value) {
	DWORD v = 0;
	DWORD size = sizeof v;
	if (RegGetValueW(root, key, value, RRF_RT_REG_DWORD, nullptr, &v, &size) != ERROR_SUCCESS) {
		return "(unset)";
	}
	return std::to_string(v);
}

// Every value under a key, one per line.
std::string reg_values(HKEY root, const wchar_t *path) {
	HKEY key = nullptr;
	LSTATUS st = RegOpenKeyExW(root, path, 0, KEY_READ, &key);
	if (st != ERROR_SUCCESS) {
		return "  (" + win_error_text((uint32_t)st) + ")\n";
	}
	std::string text;
	for (DWORD i = 0;; ++i) {
		wchar_t name[256];
		DWORD name_len = 256;
		BYTE data[1024];
		DWORD data_len = sizeof data;
		DWORD type = 0;
		st = RegEnumValueW(key, i, name, &name_len, nullptr, &type, data, &data_len);
		if (st == ERROR_NO_MORE_ITEMS) {
			break;
		}
		if (st != ERROR_SUCCESS) {
			text += "  (" + win_error_text((uint32_t)st) + ")\n";
			continue;
		}
		text += "  " + to_utf8(name) + " = ";
		if (type == REG_DWORD && data_len == 4) {
			text += std::to_string(*reinterpret_cast<DWORD *>(data));
		} else if ((type == REG_SZ || type == REG_EXPAND_SZ) && data_len >= 2) {
			text += to_utf8(std::wstring(reinterpret_cast<wchar_t *>(data), data_len / 2 - 1));
		} else {
			text += format("(type %lu, %lu bytes)", type, data_len);
		}
		text += "\n";
	}
	RegCloseKey(key);
	return text.empty() ? "  (no values)\n" : text;
}

std::string settings_text() {
	std::string text = "HKLM\\SOFTWARE\\ghost\\wrds:\n" + reg_values(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ghost\\wrds");
	text += "\nChrome AudioSandboxEnabled: " +
		reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Google\\Chrome", L"AudioSandboxEnabled") + "\n";
	text += "Edge AudioSandboxEnabled: " +
		reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Edge", L"AudioSandboxEnabled") + "\n";
	text += "LetAppsAccessMicrophone (policy): " +
		reg_dword(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\AppPrivacy",
			L"LetAppsAccessMicrophone") +
		"\n";
	text += "Microphone access (this user): " +
		to_utf8(reg_string(HKEY_CURRENT_USER,
			L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone",
			L"Value")) +
		"\n";
	return text;
}

std::string system_text() {
	const wchar_t *nt = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
	std::string text = "Windows: " + to_utf8(reg_string(HKEY_LOCAL_MACHINE, nt, L"ProductName")) + " " +
		to_utf8(reg_string(HKEY_LOCAL_MACHINE, nt, L"DisplayVersion")) + ", build " +
		to_utf8(reg_string(HKEY_LOCAL_MACHINE, nt, L"CurrentBuild")) + "." +
		reg_dword(HKEY_LOCAL_MACHINE, nt, L"UBR") + "\n";
	text += "computer: " + computer_name() + "\n";
	text += "user: " + current_user_name() + "\n";
	DWORD session = 0;
	ProcessIdToSessionId(GetCurrentProcessId(), &session);
	text += format("Windows session: %lu", session);
	wchar_t *winstation = nullptr;
	DWORD size = 0;
	if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSWinStationName, &winstation,
			&size) &&
		winstation) {
		text += ", connected through " + to_utf8(winstation);
		WTSFreeMemory(winstation);
	}
	text += "\n\nmonitors:\n";
	EnumDisplayMonitors(
		nullptr, nullptr,
		[](HMONITOR monitor, HDC, LPRECT, LPARAM out) -> BOOL {
			MONITORINFOEXW info{};
			info.cbSize = sizeof info;
			GetMonitorInfoW(monitor, &info);
			UINT dpi_x = 0, dpi_y = 0;
			GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi_x, &dpi_y);
			DEVMODEW mode{};
			mode.dmSize = sizeof mode;
			EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode);
			*reinterpret_cast<std::string *>(out) +=
				format("  %s: %ldx%ld at (%ld, %ld), %lu Hz, scale %u%%%s\n", to_utf8(info.szDevice).c_str(),
					info.rcMonitor.right - info.rcMonitor.left, info.rcMonitor.bottom - info.rcMonitor.top,
					info.rcMonitor.left, info.rcMonitor.top, mode.dmDisplayFrequency, dpi_x * 100 / 96,
					(info.dwFlags & MONITORINFOF_PRIMARY) ? ", primary" : "");
			return TRUE;
		},
		reinterpret_cast<LPARAM>(&text));
	return text;
}

std::string gpu_text() {
	ComPtr<IDXGIFactory1> factory;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
		return "(no DXGI factory)\n";
	}
	std::string text;
	ComPtr<IDXGIAdapter1> adapter;
	for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
		DXGI_ADAPTER_DESC1 d{};
		adapter->GetDesc1(&d);
		text += format("adapter %u: %s\n  vendor 0x%04x, device 0x%04x, subsystem 0x%08x, revision %u%s\n", i,
			to_utf8(d.Description).c_str(), d.VendorId, d.DeviceId, d.SubSysId, d.Revision,
			(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? ", software" : "");
		text += format("  %llu MiB dedicated video memory, %llu MiB shared\n",
			(unsigned long long)(d.DedicatedVideoMemory >> 20), (unsigned long long)(d.SharedSystemMemory >> 20));
		LARGE_INTEGER umd{};
		if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
			text += format("  driver %u.%u.%u.%u\n", HIWORD(umd.HighPart), LOWORD(umd.HighPart),
				HIWORD(umd.LowPart), LOWORD(umd.LowPart));
		}
		ComPtr<IDXGIOutput> output;
		for (UINT j = 0; adapter->EnumOutputs(j, &output) != DXGI_ERROR_NOT_FOUND; ++j) {
			DXGI_OUTPUT_DESC od{};
			output->GetDesc(&od);
			text += format("  output %u: %s, %ldx%ld at (%ld, %ld)%s\n", j, to_utf8(od.DeviceName).c_str(),
				od.DesktopCoordinates.right - od.DesktopCoordinates.left,
				od.DesktopCoordinates.bottom - od.DesktopCoordinates.top, od.DesktopCoordinates.left,
				od.DesktopCoordinates.top, od.AttachedToDesktop ? "" : ", not attached");
			output.Reset();
		}
		adapter.Reset();
	}
	text += "\ndisplay devices:\n";
	DISPLAY_DEVICEW dev{};
	dev.cb = sizeof dev;
	for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dev, 0); ++i) {
		text += format("  %s: %s%s%s\n", to_utf8(dev.DeviceName).c_str(), to_utf8(dev.DeviceString).c_str(),
			(dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ? ", attached" : "",
			(dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) ? ", primary" : "");
		dev = DISPLAY_DEVICEW{};
		dev.cb = sizeof dev;
	}
	return text;
}

// Packs `name` (a directory in `dir`) into `archive` with Windows's own
// tar, which writes a zip for a .zip name. False if it can't.
bool make_zip(const fs::path &dir, const std::wstring &name, const fs::path &archive) {
	wchar_t system[MAX_PATH];
	GetSystemDirectoryW(system, MAX_PATH);
	std::wstring tar = std::wstring(system) + L"\\tar.exe";
	std::wstring cmd = L"\"" + tar + L"\" -a -c -f \"" + archive.wstring() + L"\" -C \"" + dir.wstring() + L"\" \"" +
		name + L"\"";
	STARTUPINFOW si{};
	si.cb = sizeof si;
	PROCESS_INFORMATION pi{};
	if (!CreateProcessW(tar.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si,
			&pi)) {
		return false;
	}
	DWORD code = 1;
	if (WaitForSingleObject(pi.hProcess, kArchiveTimeoutMs) == WAIT_OBJECT_0) {
		GetExitCodeProcess(pi.hProcess, &code);
	} else {
		TerminateProcess(pi.hProcess, 1);
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return code == 0 && fs::exists(archive);
}

fs::path desktop_directory() {
	PWSTR path = nullptr;
	fs::path result = L".";
	if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &path))) {
		result = path;
	}
	CoTaskMemFree(path);
	return result;
}

} // namespace

int run_report_mode(const char *directory) {
	// Per-monitor DPI aware, as shade-session is: otherwise Windows reports
	// a 200% monitor at half its size and 100%.
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	fs::path out_dir = directory && *directory ? fs::path(from_utf8(directory)) : desktop_directory();
	char stamp[32];
	time_t now = time(nullptr);
	struct tm local;
	localtime_s(&local, &now);
	strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &local);
	std::wstring name = from_utf8(std::string("ghost-report-") + stamp);
	fs::path staging = out_dir / name;
	std::error_code ec;
	fs::create_directories(staging, ec);
	if (ec) {
		fprintf(stderr, "shade-session --report: %s: %s\n", to_utf8(staging.wstring()).c_str(), ec.message().c_str());
		return 1;
	}
	auto add = [&](const wchar_t *file, const std::string &text) {
		std::ofstream(staging / file, std::ios::binary) << text;
	};

	fprintf(stderr, "Asking the running session (and its viewer)...\n");
	std::string status, client, log;
	ask_running_session(&status, &client, &log);
	add(L"shade-status.txt", status);
	add(L"client.txt", client);
	add(L"shade-session.log", log);

	fprintf(stderr, "Collecting settings and system information...\n");
	add(L"settings.txt", settings_text());
	add(L"system.txt", system_text());
	add(L"gpu.txt", gpu_text());
	add(L"README.txt",
		"Made by `shade-session --report`, on the host, in this user's account. Nothing was sent anywhere.\n"
		"shade-session.log is the running session's recent log only.\n"
		"Not included: shade.exe's log and those of ghost-wrds, ghost-idd and ghost-audio, which cover\n"
		"every session on the host (an administrator has them, under %ProgramData%\\ghost), other\n"
		"programs' logs, and anything from the viewer beyond client.txt.\n");

	fs::path archive = out_dir / (name + L".zip");
	if (make_zip(out_dir, name, archive)) {
		fs::remove_all(staging, ec);
		printf("%s\n", to_utf8(archive.wstring()).c_str());
	} else {
		// No archive: the directory is the report.
		fprintf(stderr, "shade-session --report: could not make the zip; the folder is the report\n");
		printf("%s\n", to_utf8(staging.wstring()).c_str());
	}
	return 0;
}

} // namespace shade
