// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

// ghost-idd: the display of a GDP session TermService creates through
// ghost-wrds. A UMDF indirect display driver (IddCx) for remote sessions:
// ghost-wrds names its hardware ID to TermService (IWRdsWddmIddProps), and
// TermService creates a device with it for each session
// (SWD\RemoteDisplayEnum\ghost_remoteidd&SessionId_N), which loads this.
//
// It gives the session one monitor, the size the session should be, and
// takes the frames Windows composes for it -- so the session has a display
// output, and shade-session, inside it, captures it with Desktop
// Duplication as it would a console's. (Encoding straight from the swap
// chain here, which would save that copy, can come later.)
//
// Without a display adapter of its own the session renders on whatever
// the OS picks (a GPU, or WARP).

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <IddCx.h>

#include "ghost_idd_ioctl.h"

#include <avrt.h>
#include <d3d11.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace {

// --- logging: %ProgramData%\ghost\idd\idd.log, and the debugger ---

void log(_Printf_format_string_ const wchar_t* fmt, ...)
{
    wchar_t msg[768];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t line[900];
    _snwprintf_s(line, _TRUNCATE, L"%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu] %s\r\n", t.wYear, t.wMonth, t.wDay,
                 t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId(), msg);
    OutputDebugStringW(line);

    wchar_t path[MAX_PATH];
    if (ExpandEnvironmentStringsW(L"%ProgramData%\\ghost\\idd\\idd.log", path, MAX_PATH) == 0) {
        return;
    }
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        return;
    }
    char utf8[1800];
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof utf8, nullptr, nullptr);
    if (n > 1) {
        DWORD written = 0;
        WriteFile(f, utf8, static_cast<DWORD>(n - 1), &written, nullptr);
    }
    CloseHandle(f);
}

// --- modes ---

struct Size {
    DWORD width;
    DWORD height;
};

// What the monitor offers; the first is what the session starts at.
constexpr Size kModes[] = {
    {1920, 1080}, {2560, 1440}, {3840, 2160}, {2560, 1600}, {1920, 1200}, {1680, 1050}, {1600, 900},
    {1440, 900},  {1366, 768},  {1280, 1024}, {1280, 800},  {1280, 720},  {1024, 768},
};
constexpr DWORD kRefresh = 60;

void fill_signal_info(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& mode, Size size, bool monitor_mode)
{
    mode = {};
    mode.totalSize.cx = mode.activeSize.cx = size.width;
    mode.totalSize.cy = mode.activeSize.cy = size.height;
    // A monitor mode's divider is 0, a target mode's 1.
    mode.AdditionalSignalInfo.vSyncFreqDivider = monitor_mode ? 0 : 1;
    mode.AdditionalSignalInfo.videoStandard = 255;
    mode.vSyncFreq.Numerator = kRefresh;
    mode.vSyncFreq.Denominator = 1;
    mode.hSyncFreq.Numerator = kRefresh * size.height;
    mode.hSyncFreq.Denominator = 1;
    mode.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    mode.pixelRate = static_cast<UINT64>(kRefresh) * size.width * size.height;
}

// --- the swap chain: frames Windows composed for the monitor ---

class SwapChainWorker {
public:
    SwapChainWorker(IDDCX_MONITOR monitor, IDDCX_SWAPCHAIN swapchain, LUID render_adapter, HANDLE next_surface)
        : monitor_(monitor),
          swapchain_(swapchain),
          render_adapter_(render_adapter),
          next_surface_(next_surface),
          stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
          cursor_changed_(CreateEventW(nullptr, FALSE, FALSE, nullptr))
    {
        thread_ = std::thread([this] { run(); });
    }

    ~SwapChainWorker()
    {
        SetEvent(stop_);
        if (thread_.joinable()) {
            thread_.join();
        }
        CloseHandle(stop_);
        CloseHandle(cursor_changed_);
    }

    SwapChainWorker(const SwapChainWorker&) = delete;
    SwapChainWorker& operator=(const SwapChainWorker&) = delete;

    // Has the monitor's pointer passed to the driver rather than drawn into
    // the frames: the viewer draws the pointer itself (shade-session sends
    // its shape and position), and a second, older copy in the picture
    // trails it. Windows forgets this with each new swap chain.
    void setup_hardware_cursor()
    {
        IDARG_IN_SETUP_HWCURSOR in{};
        in.CursorInfo.Size = sizeof in.CursorInfo;
        in.CursorInfo.ColorXorCursorSupport = IDDCX_XOR_CURSOR_SUPPORT_FULL;
        in.CursorInfo.AlphaCursorSupport = TRUE;
        in.CursorInfo.MaxX = kMaxCursor;
        in.CursorInfo.MaxY = kMaxCursor;
        in.hNewCursorDataAvailable = cursor_changed_;
        NTSTATUS status = IddCxMonitorSetupHardwareCursor(monitor_, &in);
        log(L"hardware cursor: 0x%08lx", status);
    }

private:
    // The largest pointer, a side: what accessibility settings make.
    static constexpr UINT kMaxCursor = 256;

    // Takes Windows's news of the pointer, which nothing here needs: the
    // session reads the pointer itself (GetCursorInfo).
    void drain_cursor()
    {
        IDARG_IN_QUERY_HWCURSOR in{};
        in.LastShapeId = cursor_shape_id_;
        in.ShapeBufferSizeInBytes = static_cast<UINT>(cursor_shape_.size());
        in.pShapeBuffer = cursor_shape_.data();
        IDARG_OUT_QUERY_HWCURSOR out{};
        if (SUCCEEDED(IddCxMonitorQueryHardwareCursor(monitor_, &in, &out)) && out.IsCursorShapeUpdated) {
            cursor_shape_id_ = out.CursorShapeInfo.ShapeId;
        }
    }

    void run()
    {
        DWORD task = 0;
        HANDLE av = AvSetMmThreadCharacteristicsW(L"Distribution", &task);
        process();
        if (av) {
            AvRevertMmThreadCharacteristics(av);
        }
        // The swap chain is ours to delete; the OS makes a new one if it
        // still wants the monitor.
        WdfObjectDelete(reinterpret_cast<WDFOBJECT>(swapchain_));
    }

    void process()
    {
        IDXGIFactory5* factory = nullptr;
        IDXGIAdapter1* adapter = nullptr;
        ID3D11Device* device = nullptr;
        IDXGIDevice* dxgi = nullptr;
        HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hr)) {
            hr = factory->EnumAdapterByLuid(render_adapter_, IID_PPV_ARGS(&adapter));
        }
        if (SUCCEEDED(hr)) {
            hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
        }
        if (SUCCEEDED(hr)) {
            hr = device->QueryInterface(IID_PPV_ARGS(&dxgi));
        }
        if (SUCCEEDED(hr)) {
            IDARG_IN_SWAPCHAINSETDEVICE set{};
            set.pDevice = dxgi;
            hr = IddCxSwapChainSetDevice(swapchain_, &set);
        }
        if (FAILED(hr)) {
            log(L"swap chain: no device on the render adapter (0x%08lx)", hr);
        } else {
            log(L"swap chain: rendering on adapter %08lx:%08lx", render_adapter_.HighPart, render_adapter_.LowPart);
            drain();
        }
        if (dxgi) dxgi->Release();
        if (device) device->Release();
        if (adapter) adapter->Release();
        if (factory) factory->Release();
    }

    void drain()
    {
        unsigned long long frames = 0;
        for (;;) {
            IDARG_OUT_RELEASEANDACQUIREBUFFER buffer{};
            HRESULT hr = IddCxSwapChainReleaseAndAcquireBuffer(swapchain_, &buffer);
            if (hr == E_PENDING) {
                HANDLE waits[] = {next_surface_, stop_, cursor_changed_};
                DWORD w = WaitForMultipleObjects(3, waits, FALSE, 100);
                if (w == WAIT_OBJECT_0 + 1) {
                    break;
                }
                if (w == WAIT_OBJECT_0 + 2) {
                    drain_cursor();
                }
                continue;
            }
            if (FAILED(hr)) {
                // Abandoned (DXGI_ERROR_ACCESS_LOST and such): the OS will
                // assign a new one.
                log(L"swap chain: ended after %llu frames (0x%08lx)", frames, hr);
                break;
            }
            // Nothing to do with the frame here: Desktop Duplication, in the
            // session, has it too.
            if (buffer.MetaData.pSurface) {
                buffer.MetaData.pSurface->Release();
            }
            IddCxSwapChainFinishedProcessingFrame(swapchain_);
            ++frames;
            if (WaitForSingleObject(cursor_changed_, 0) == WAIT_OBJECT_0) {
                drain_cursor();
            }
            if (WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) {
                break;
            }
        }
    }

    IDDCX_MONITOR monitor_;
    IDDCX_SWAPCHAIN swapchain_;
    LUID render_adapter_;
    HANDLE next_surface_;
    HANDLE stop_;
    HANDLE cursor_changed_;
    std::vector<BYTE> cursor_shape_ = std::vector<BYTE>(kMaxCursor * kMaxCursor * 4);
    DWORD cursor_shape_id_ = 0;
    std::thread thread_;
};

// --- the device, its adapter and monitor ---

struct DeviceContext {
    IDDCX_ADAPTER adapter;
    IDDCX_MONITOR monitor;
    SwapChainWorker* worker;
    // The session's size: the first mode offered, and the one set.
    Size size;
    // Its DPI scale in percent, a hint Windows may override.
    UINT scale;
};
WDF_DECLARE_CONTEXT_TYPE(DeviceContext);

struct AdapterContext {
    WDFDEVICE device;
};
WDF_DECLARE_CONTEXT_TYPE(AdapterContext);

struct MonitorContext {
    WDFDEVICE device;
};
WDF_DECLARE_CONTEXT_TYPE(MonitorContext);

EVT_WDF_DRIVER_DEVICE_ADD device_add;
EVT_WDF_DEVICE_D0_ENTRY device_d0_entry;
EVT_WDF_OBJECT_CONTEXT_CLEANUP device_cleanup;
EVT_IDD_CX_DEVICE_IO_CONTROL device_io_control;
EVT_IDD_CX_ADAPTER_INIT_FINISHED adapter_init_finished;
EVT_IDD_CX_ADAPTER_COMMIT_MODES adapter_commit_modes;
EVT_IDD_CX_PARSE_MONITOR_DESCRIPTION parse_monitor_description;
EVT_IDD_CX_MONITOR_GET_DEFAULT_DESCRIPTION_MODES monitor_default_modes;
EVT_IDD_CX_MONITOR_QUERY_TARGET_MODES monitor_query_target_modes;
EVT_IDD_CX_MONITOR_ASSIGN_SWAPCHAIN monitor_assign_swapchain;
EVT_IDD_CX_MONITOR_UNASSIGN_SWAPCHAIN monitor_unassign_swapchain;
EVT_IDD_CX_MONITOR_GET_PHYSICAL_SIZE monitor_physical_size;

constexpr UINT kMaxModes = ARRAYSIZE(kModes) + 1;

// The sizes the monitor offers: `current` first, then the usual ones.
UINT mode_sizes(Size current, Size (&out)[kMaxModes])
{
    UINT n = 0;
    out[n++] = current;
    for (const Size& s : kModes) {
        if (s.width != current.width || s.height != current.height) {
            out[n++] = s;
        }
    }
    return n;
}

DeviceContext* monitor_device(IDDCX_MONITOR monitor)
{
    return WdfObjectGet_DeviceContext(WdfObjectGet_MonitorContext(monitor)->device);
}

// Fills `modes` (up to `capacity`) with the monitor modes; how many there are.
UINT monitor_modes(Size current, IDDCX_MONITOR_MODE* modes, UINT capacity)
{
    Size sizes[kMaxModes];
    const UINT count = mode_sizes(current, sizes);
    for (UINT i = 0; modes && i < count && i < capacity; ++i) {
        modes[i] = {};
        modes[i].Size = sizeof modes[i];
        modes[i].Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        fill_signal_info(modes[i].MonitorVideoSignalInfo, sizes[i], true);
    }
    return count;
}

// The same, as target modes.
UINT target_modes(Size current, IDDCX_TARGET_MODE* modes, UINT capacity)
{
    Size sizes[kMaxModes];
    const UINT count = mode_sizes(current, sizes);
    for (UINT i = 0; modes && i < count && i < capacity; ++i) {
        modes[i] = {};
        modes[i].Size = sizeof modes[i];
        fill_signal_info(modes[i].TargetVideoSignalInfo.targetVideoSignalInfo, sizes[i], false);
    }
    return count;
}

// Lays the session out as one monitor of the device's size: a remote
// session's layout is the driver's to say, as an RDP client's monitors are.
NTSTATUS apply_layout(DeviceContext* ctx)
{
    IDDCX_DISPLAYCONFIGPATH path{};
    path.Size = sizeof path;
    path.MonitorObject = ctx->monitor;
    path.Position = {0, 0};
    path.Resolution = {ctx->size.width, ctx->size.height};
    path.Rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
    path.RefreshRate = {kRefresh, 1};
    path.VSyncFreqDivider = 1;
    // A hint, as an RDP client's desktop scale factor is: Windows keeps the
    // session's DPI configuration valid, and may pick another.
    path.MonitorScaleFactor = ctx->scale;
    IDARG_IN_ADAPTERDISPLAYCONFIGUPDATE update{};
    update.PathCount = 1;
    update.pPaths = &path;
    NTSTATUS status = IddCxAdapterDisplayConfigUpdate(ctx->adapter, &update);
    log(L"layout %lux%lu at %u%%: 0x%08lx", ctx->size.width, ctx->size.height, ctx->scale, status);
    return status;
}

// IOCTL_GHOST_IDD_SET_SIZE: offers the new size first, then lays the
// session out at it and its scale. The scale alone needs only the layout.
NTSTATUS set_size(DeviceContext* ctx, const GhostIddSize& want)
{
    if (!ghost_idd_size_ok(want.width, want.height)) {
        return STATUS_INVALID_PARAMETER;
    }
    const UINT scale = want.scale_percent == 0
                           ? ctx->scale
                           : (std::clamp<UINT>)(want.scale_percent, kGhostIddMinScale, kGhostIddMaxScale);
    if (!ctx->monitor) {
        // Before the monitor arrives: it arrives at this size and scale.
        ctx->size = {want.width, want.height};
        ctx->scale = scale;
        return STATUS_SUCCESS;
    }
    const bool resize = want.width != ctx->size.width || want.height != ctx->size.height;
    if (!resize && scale == ctx->scale) {
        return STATUS_SUCCESS;
    }
    const Size previous = ctx->size;
    const UINT previous_scale = ctx->scale;
    ctx->size = {want.width, want.height};
    ctx->scale = scale;
    if (!resize) {
        NTSTATUS status = apply_layout(ctx);
        if (!NT_SUCCESS(status)) {
            ctx->scale = previous_scale;
        }
        return status;
    }
    IDDCX_TARGET_MODE modes[kMaxModes];
    IDARG_IN_UPDATEMODES update{};
    update.Reason = IDDCX_UPDATE_REASON_OTHER;
    update.TargetModeCount = target_modes(ctx->size, modes, kMaxModes);
    update.pTargetModes = modes;
    NTSTATUS status = IddCxMonitorUpdateModes(ctx->monitor, &update);
    if (NT_SUCCESS(status)) {
        status = apply_layout(ctx);
    } else {
        log(L"IddCxMonitorUpdateModes failed: 0x%08lx", status);
    }
    if (!NT_SUCCESS(status)) {
        ctx->size = previous;
        ctx->scale = previous_scale;
    }
    return status;
}

NTSTATUS device_add(WDFDRIVER, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&power);
    power.EvtDeviceD0Entry = device_d0_entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &power);

    IDD_CX_CLIENT_CONFIG config;
    IDD_CX_CLIENT_CONFIG_INIT(&config);
    config.EvtIddCxDeviceIoControl = device_io_control;
    config.EvtIddCxAdapterInitFinished = adapter_init_finished;
    config.EvtIddCxAdapterCommitModes = adapter_commit_modes;
    config.EvtIddCxParseMonitorDescription = parse_monitor_description;
    config.EvtIddCxMonitorGetDefaultDescriptionModes = monitor_default_modes;
    config.EvtIddCxMonitorQueryTargetModes = monitor_query_target_modes;
    config.EvtIddCxMonitorAssignSwapChain = monitor_assign_swapchain;
    config.EvtIddCxMonitorUnassignSwapChain = monitor_unassign_swapchain;
    config.EvtIddCxMonitorGetPhysicalSize = monitor_physical_size;
    NTSTATUS status = IddCxDeviceInitConfig(init, &config);
    if (!NT_SUCCESS(status)) {
        log(L"IddCxDeviceInitConfig failed: 0x%08lx", status);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, DeviceContext);
    attributes.EvtCleanupCallback = device_cleanup;
    WDFDEVICE device = nullptr;
    status = WdfDeviceCreate(&init, &attributes, &device);
    if (!NT_SUCCESS(status)) {
        log(L"WdfDeviceCreate failed: 0x%08lx", status);
        return status;
    }
    DeviceContext* ctx = WdfObjectGet_DeviceContext(device);
    *ctx = {};
    ctx->size = kModes[0];
    ctx->scale = kGhostIddMinScale;
    status = IddCxDeviceInitialize(device);
    log(L"device added (IddCxDeviceInitialize: 0x%08lx)", status);
    return status;
}

void device_cleanup(WDFOBJECT object)
{
    DeviceContext* ctx = WdfObjectGet_DeviceContext(object);
    delete ctx->worker;
    ctx->worker = nullptr;
    log(L"device removed");
}

NTSTATUS device_d0_entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE)
{
    IDDCX_ENDPOINT_VERSION version{};
    version.Size = sizeof version;
    version.MajorVer = 1;

    IDDCX_ADAPTER_CAPS caps{};
    caps.Size = sizeof caps;
    IDARG_OUT_GETVERSION iddcx{};
    IddCxGetVersion(&iddcx);
    log(L"IddCx 0x%lx", iddcx.IddCxVersion);

    // Much as Microsoft's RdpIdd gives them. IddCxAdapterInitAsync refuses
    // a remote adapter whose transmission type is a network one
    // (STATUS_INVALID_PARAMETER), odd as that is for a remote display;
    // RdpIdd says USB, and a wired type of any kind is taken.
    caps.Flags = static_cast<IDDCX_ADAPTER_FLAGS>(IDDCX_ADAPTER_FLAGS_REMOTE_SESSION_DRIVER |
                                                  IDDCX_ADAPTER_FLAGS_USE_SMALLEST_MODE);
    caps.MaxDisplayPipelineRate = ~0ull;
    caps.MaxMonitorsSupported = 16;
    caps.EndPointDiagnostics.Size = sizeof caps.EndPointDiagnostics;
    caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    caps.EndPointDiagnostics.pEndPointFriendlyName = L"ghost";
    caps.EndPointDiagnostics.pEndPointModelName = L"GDP session";
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"ghost";
    caps.EndPointDiagnostics.pHardwareVersion = &version;
    caps.EndPointDiagnostics.pFirmwareVersion = &version;
    caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;

    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, AdapterContext);
    IDARG_IN_ADAPTER_INIT in{};
    in.WdfDevice = device;
    in.pCaps = &caps;
    in.ObjectAttributes = &attributes;
    IDARG_OUT_ADAPTER_INIT out{};
    NTSTATUS status = IddCxAdapterInitAsync(&in, &out);
    if (!NT_SUCCESS(status)) {
        log(L"IddCxAdapterInitAsync failed: 0x%08lx", status);
        return status;
    }
    WdfObjectGet_AdapterContext(out.AdapterObject)->device = device;
    WdfObjectGet_DeviceContext(device)->adapter = out.AdapterObject;
    return STATUS_SUCCESS;
}

void device_io_control(WDFDEVICE device, WDFREQUEST request, size_t output_length, size_t input_length, ULONG code)
{
    if (code != IOCTL_GHOST_IDD_SET_SIZE) {
        log(L"IOCTL 0x%08lx (%zu in, %zu out): not supported", code, input_length, output_length);
        WdfRequestComplete(request, STATUS_NOT_SUPPORTED);
        return;
    }
    void* buffer = nullptr;
    size_t length = 0;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(request, kGhostIddSizeMinLength, &buffer, &length);
    if (NT_SUCCESS(status)) {
        // An older ghost-wrds's has no scale_percent: 0, which keeps the scale.
        GhostIddSize want{};
        memcpy(&want, buffer, (std::min)(length, sizeof want));
        status = set_size(WdfObjectGet_DeviceContext(device), want);
        log(L"set size %ux%u at %u%%: 0x%08lx", want.width, want.height, want.scale_percent, status);
    }
    WdfRequestComplete(request, status);
}

NTSTATUS adapter_init_finished(IDDCX_ADAPTER adapter, const IDARG_IN_ADAPTER_INIT_FINISHED* args)
{
    if (!NT_SUCCESS(args->AdapterInitStatus)) {
        log(L"adapter init failed: 0x%08lx", args->AdapterInitStatus);
        return STATUS_SUCCESS;
    }
    WDFDEVICE device = WdfObjectGet_AdapterContext(adapter)->device;

    // EDID-less, as a remote driver may be: the OS asks for default modes
    // and the physical size.
    IDDCX_MONITOR_INFO info{};
    info.Size = sizeof info;
    info.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED;
    info.ConnectorIndex = 0;
    info.MonitorDescription.Size = sizeof info.MonitorDescription;
    info.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    info.MonitorDescription.DataSize = 0;
    info.MonitorDescription.pData = nullptr;
    CoCreateGuid(&info.MonitorContainerId);

    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, MonitorContext);
    IDARG_IN_MONITORCREATE create{};
    create.ObjectAttributes = &attributes;
    create.pMonitorInfo = &info;
    IDARG_OUT_MONITORCREATE created{};
    NTSTATUS status = IddCxMonitorCreate(adapter, &create, &created);
    if (!NT_SUCCESS(status)) {
        log(L"IddCxMonitorCreate failed: 0x%08lx", status);
        return status;
    }
    WdfObjectGet_MonitorContext(created.MonitorObject)->device = device;
    WdfObjectGet_DeviceContext(device)->monitor = created.MonitorObject;

    IDARG_OUT_MONITORARRIVAL arrival{};
    status = IddCxMonitorArrival(created.MonitorObject, &arrival);
    if (!NT_SUCCESS(status)) {
        log(L"IddCxMonitorArrival failed: 0x%08lx", status);
        return status;
    }
    log(L"monitor arrived: adapter %08lx:%08lx, target %u", arrival.OsAdapterLuid.HighPart,
        arrival.OsAdapterLuid.LowPart, arrival.OsTargetId);

    apply_layout(WdfObjectGet_DeviceContext(device));
    return STATUS_SUCCESS;
}

NTSTATUS adapter_commit_modes(IDDCX_ADAPTER, const IDARG_IN_COMMITMODES* args)
{
    for (UINT i = 0; i < args->PathCount; ++i) {
        const IDDCX_PATH& p = args->pPaths[i];
        log(L"commit: path %u %s, %ldx%ld", i, (p.Flags & IDDCX_PATH_FLAGS_ACTIVE) ? L"active" : L"inactive",
            p.TargetVideoSignalInfo.activeSize.cx, p.TargetVideoSignalInfo.activeSize.cy);
    }
    return STATUS_SUCCESS;
}

NTSTATUS parse_monitor_description(const IDARG_IN_PARSEMONITORDESCRIPTION* in, IDARG_OUT_PARSEMONITORDESCRIPTION* out)
{
    // Only for a monitor with a description, which ours hasn't; the same
    // modes regardless.
    out->MonitorModeBufferOutputCount = monitor_modes(kModes[0], nullptr, 0);
    out->PreferredMonitorModeIdx = 0;
    if (in->MonitorModeBufferInputCount == 0) {
        return STATUS_SUCCESS;
    }
    if (in->MonitorModeBufferInputCount < out->MonitorModeBufferOutputCount) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    monitor_modes(kModes[0], in->pMonitorModes, in->MonitorModeBufferInputCount);
    return STATUS_SUCCESS;
}

NTSTATUS monitor_default_modes(IDDCX_MONITOR monitor, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* in,
                               IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* out)
{
    const Size current = monitor_device(monitor)->size;
    out->DefaultMonitorModeBufferOutputCount = monitor_modes(current, nullptr, 0);
    out->PreferredMonitorModeIdx = 0;
    if (in->DefaultMonitorModeBufferInputCount == 0) {
        return STATUS_SUCCESS;
    }
    if (in->DefaultMonitorModeBufferInputCount < out->DefaultMonitorModeBufferOutputCount) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    monitor_modes(current, in->pDefaultMonitorModes, in->DefaultMonitorModeBufferInputCount);
    return STATUS_SUCCESS;
}

NTSTATUS monitor_query_target_modes(IDDCX_MONITOR monitor, const IDARG_IN_QUERYTARGETMODES* in, IDARG_OUT_QUERYTARGETMODES* out)
{
    const Size current = monitor_device(monitor)->size;
    const UINT count = target_modes(current, nullptr, 0);
    out->TargetModeBufferOutputCount = count;
    if (in->TargetModeBufferInputCount == 0) {
        return STATUS_SUCCESS;
    }
    if (in->TargetModeBufferInputCount < count) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    target_modes(current, in->pTargetModes, in->TargetModeBufferInputCount);
    return STATUS_SUCCESS;
}

NTSTATUS monitor_assign_swapchain(IDDCX_MONITOR monitor, const IDARG_IN_SETSWAPCHAIN* in)
{
    DeviceContext* ctx = WdfObjectGet_DeviceContext(WdfObjectGet_MonitorContext(monitor)->device);
    delete ctx->worker;
    ctx->worker =
        new (std::nothrow) SwapChainWorker(monitor, in->hSwapChain, in->RenderAdapterLuid, in->hNextSurfaceAvailable);
    log(L"swap chain assigned");
    if (ctx->worker) {
        ctx->worker->setup_hardware_cursor();
    }
    return ctx->worker ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

NTSTATUS monitor_unassign_swapchain(IDDCX_MONITOR monitor)
{
    DeviceContext* ctx = WdfObjectGet_DeviceContext(WdfObjectGet_MonitorContext(monitor)->device);
    delete ctx->worker;
    ctx->worker = nullptr;
    log(L"swap chain unassigned");
    return STATUS_SUCCESS;
}

NTSTATUS monitor_physical_size(IDDCX_MONITOR, IDARG_OUT_MONITORGETPHYSICALSIZE* out)
{
    // A 24" 16:9 panel: 96 DPI at 1920x1080, so 100% scaling.
    out->PhysicalWidth = 508;
    out->PhysicalHeight = 286;
    return STATUS_SUCCESS;
}

}  // namespace

extern "C" DRIVER_INITIALIZE DriverEntry;

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driver_object, PUNICODE_STRING registry_path)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, device_add);
    NTSTATUS status = WdfDriverCreate(driver_object, registry_path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
    log(L"driver loaded (WdfDriverCreate: 0x%08lx)", status);
    return status;
}
