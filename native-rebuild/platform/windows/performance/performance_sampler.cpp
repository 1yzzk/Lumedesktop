#include "platform/windows/performance/performance_sampler.h"
#include <winsock2.h>
#include <windows.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <wbemidl.h>
#include <algorithm>
#include <cmath>

namespace lume::platform::windows {
namespace {
std::uint64_t Ticks(FILETIME value) {
    return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}
std::optional<performance::CpuCounters> Cpu() {
    // GetSystemTimes is restricted to the calling thread's primary group on
    // machines with >64 processors. Visit each group and restore affinity.
    GROUP_AFFINITY original{};
    if (!GetThreadGroupAffinity(GetCurrentThread(), &original)) return {};
    const WORD groups = GetActiveProcessorGroupCount();
    performance::CpuCounters result;
    for (WORD group = 0; group < groups; ++group) {
        GROUP_AFFINITY affinity{};
        affinity.Group = group;
        affinity.Mask = 1;
        if (groups > 1 && !SetThreadGroupAffinity(GetCurrentThread(), &affinity, nullptr)) {
            SetThreadGroupAffinity(GetCurrentThread(), &original, nullptr);
            return {};
        }
        FILETIME idle{}, kernel{}, user{};
        const bool ok = GetSystemTimes(&idle, &kernel, &user) != FALSE;
        if (ok) {
            result.idle += Ticks(idle);
            result.total += Ticks(kernel) + Ticks(user);
            result.processors += GetActiveProcessorCount(group);
        }
        if (!ok) {
            if (groups > 1) SetThreadGroupAffinity(GetCurrentThread(), &original, nullptr);
            return {};
        }
    }
    if (groups > 1 && !SetThreadGroupAffinity(GetCurrentThread(), &original, nullptr)) return {};
    return result;
}
std::optional<std::vector<performance::NetworkCounters>> Network() {
    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR) return {};
    struct Release { PMIB_IF_TABLE2 table; ~Release() { FreeMibTable(table); } } release{table};
    std::vector<performance::NetworkCounters> result;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const auto& adapter = table->Table[i];
        // Same physical-link filter as original native/performance-monitor.cc.
        if (adapter.OperStatus != IfOperStatusUp ||
            !adapter.InterfaceAndOperStatusFlags.HardwareInterface ||
            adapter.Type == IF_TYPE_SOFTWARE_LOOPBACK || adapter.Type == IF_TYPE_TUNNEL) continue;
        result.push_back({adapter.InterfaceLuid.Value, adapter.InOctets, adapter.OutOctets});
    }
    return result;
}
}
// GPU temperature via NVML, loaded dynamically so non-NVIDIA machines and
// machines without the driver library simply report no temperature.
struct Nvml {
    using Init = int (*)();
    using Shutdown = int (*)();
    using HandleByIndex = int (*)(unsigned, void**);
    using GetTemperature = int (*)(void*, int, unsigned*);
    HMODULE module = nullptr;
    Shutdown shutdown = nullptr;
    HandleByIndex handleByIndex = nullptr;
    GetTemperature getTemperature = nullptr;
    void* device = nullptr;
    bool tried = false;
    ~Nvml() {
        if (shutdown) shutdown();
        if (module) FreeLibrary(module);
    }
    std::optional<double> Temperature() {
        if (!tried) {
            tried = true;
            module = LoadLibraryW(L"nvml.dll");
            if (!module) return {};
            const auto init = reinterpret_cast<Init>(GetProcAddress(module, "nvmlInit_v2"));
            shutdown = reinterpret_cast<Shutdown>(GetProcAddress(module, "nvmlShutdown"));
            handleByIndex = reinterpret_cast<HandleByIndex>(GetProcAddress(module, "nvmlDeviceGetHandleByIndex_v2"));
            getTemperature = reinterpret_cast<GetTemperature>(GetProcAddress(module, "nvmlDeviceGetTemperature"));
            if (!init || !handleByIndex || !getTemperature || init() != 0 ||
                handleByIndex(0, &device) != 0 || !device) {
                if (shutdown) shutdown();
                FreeLibrary(module);
                module = nullptr; shutdown = nullptr; device = nullptr;
                return {};
            }
        }
        if (!device || !getTemperature) return {};
        unsigned temp = 0;
        // NVML_TEMPERATURE_GPU == 0.
        if (getTemperature(device, 0, &temp) != 0 || temp == 0 || temp > 130) return {};
        return static_cast<double>(temp);
    }
};

// CPU temperature from the ACPI thermal zone (root\WMI). Many desktops do
// not expose it or report a fixed value; anything implausible is dropped
// and the UI then shows no temperature rather than a made-up number.
std::optional<double> CpuTemperature() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct ComGuard { HRESULT hr; ~ComGuard() { if (SUCCEEDED(hr)) CoUninitialize(); } } guard{com};
    CLSID clsid{};
    if (FAILED(CLSIDFromString(L"{4590F811-1D3A-11D0-891F-00AA004B2E24}", &clsid))) return {};
    IWbemLocator* locator = nullptr;
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER,
                                __uuidof(IWbemLocator), reinterpret_cast<void**>(&locator))) || !locator)
        return {};
    struct Release { IUnknown* p; ~Release() { if (p) p->Release(); } };
    Release releaseLocator{locator};
    IWbemServices* services = nullptr;
    BSTR ns = SysAllocString(L"ROOT\\WMI");
    const HRESULT connected = locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services);
    SysFreeString(ns);
    if (FAILED(connected) || !services) return {};
    Release releaseServices{services};
    CoSetProxyBlanket(services, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                      RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    IEnumWbemClassObject* rows = nullptr;
    BSTR query = SysAllocString(L"SELECT CurrentTemperature FROM MSAcpi_ThermalZoneTemperature");
    BSTR language = SysAllocString(L"WQL");
    const HRESULT queried = services->ExecQuery(language, query,
        WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &rows);
    SysFreeString(query);
    SysFreeString(language);
    if (FAILED(queried) || !rows) return {};
    Release releaseRows{rows};
    IWbemClassObject* row = nullptr;
    ULONG returned = 0;
    std::optional<double> best;
    while (rows->Next(2000, 1, &row, &returned) == WBEM_S_NO_ERROR && returned && row) {
        VARIANT value{};
        if (SUCCEEDED(row->Get(L"CurrentTemperature", 0, &value, nullptr, nullptr)) &&
            value.vt == VT_I4) {
            // Tenths of a Kelvin.
            const double celsius = value.lVal / 10.0 - 273.15;
            if (celsius > 5 && celsius < 125 && (!best || celsius > *best)) best = celsius;
        }
        VariantClear(&value);
        row->Release();
        row = nullptr;
    }
    return best;
}
struct PerformanceSampler::State {
    PDH_HQUERY query = nullptr;
    PDH_HCOUNTER counter = nullptr;
    ULONGLONG retryAt = 0;
    bool warm = false;
    Nvml nvml;
    ULONGLONG tempAt = 0;
    std::optional<double> cpuTemp, gpuTemp;
    ~State() { Close(); }
    void Close() {
        if (query) PdhCloseQuery(query);
        query = nullptr;
        counter = nullptr;
        warm = false;
    }
    std::optional<std::vector<performance::GpuEngine>> Gpu() {
        const auto now = GetTickCount64();
        if (!query) {
            if (now < retryAt) return {};
            if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS ||
                PdhAddEnglishCounterW(query, L"\\GPU Engine(*)\\Utilization Percentage", 0, &counter) != ERROR_SUCCESS) {
                retryAt = now + 30000;
                Close(); return {};
            }
        }
        if (PdhCollectQueryData(query) != ERROR_SUCCESS) {
            retryAt = now + 30000;
            Close(); return {};
        }
        if (!warm) { warm = true; return {}; }
        DWORD bytes = 0, count = 0;
        constexpr DWORD format = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100;
        auto status = PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, nullptr);
        if (status == ERROR_SUCCESS && count == 0) return std::vector<performance::GpuEngine>{};
        if (status != static_cast<PDH_STATUS>(PDH_MORE_DATA) || bytes == 0 || bytes > 16 * 1024 * 1024) return {};
        std::vector<BYTE> buffer(bytes);
        auto* values = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer.data());
        if (PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, values) != ERROR_SUCCESS) return {};
        std::vector<performance::GpuEngine> result;
        result.reserve(count);
        for (DWORD i = 0; i < count; ++i) {
            const auto& item = values[i];
            if (!item.szName || (item.FmtValue.CStatus != PDH_CSTATUS_VALID_DATA &&
                item.FmtValue.CStatus != PDH_CSTATUS_NEW_DATA)) continue;
            result.push_back({item.szName, item.FmtValue.doubleValue});
        }
        return result;
    }
};
PerformanceSampler::PerformanceSampler() : state_(std::make_unique<State>()) {}
PerformanceSampler::~PerformanceSampler() = default;
void PerformanceSampler::ReleaseGpu() { state_->Close(); }
performance::RawSample PerformanceSampler::Read(PerformanceDemand demand) {
    performance::RawSample result;
    result.monotonicMillis = GetTickCount64();
    if (demand.cpu) result.cpu = Cpu();
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (demand.memory && GlobalMemoryStatusEx(&memory)) {
        result.totalMemory = memory.ullTotalPhys;
        result.freeMemory = memory.ullAvailPhys;
    }
    if (demand.network) result.interfaces = Network();
    if (demand.gpu) result.engines = state_->Gpu();
    else ReleaseGpu();
    // Temperatures move slowly and WMI is not cheap: refresh every 2s.
    const auto now = GetTickCount64();
    if ((demand.cpu || demand.gpu) && now >= state_->tempAt) {
        state_->tempAt = now + 2000;
        if (demand.cpu) state_->cpuTemp = CpuTemperature();
        if (demand.gpu) state_->gpuTemp = state_->nvml.Temperature();
    }
    if (demand.cpu) result.cpuTemp = state_->cpuTemp;
    if (demand.gpu) result.gpuTemp = state_->gpuTemp;
    return result;
}
}
