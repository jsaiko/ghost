// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// Force-included into wrds_test's build of the provider: a pipe of its own,
// with the real one's ACL less its NetworkService entry. The test's account
// is the pipe's owner (OW), as NetworkService is in TermService, so this
// also proves the owner can make more instances.

#pragma once

#define WRDS_PIPE_NAME L"\\\\.\\pipe\\ghost-wrds-test"
#define WRDS_PIPE_SDDL L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;FRFW;;;OW)"

// No real input devices: they would be PnP devices on the machine running
// the test, and TermService's alone to open. GetInputHandles reports none.
#define WRDS_NO_INPUT_DEVICES 1
