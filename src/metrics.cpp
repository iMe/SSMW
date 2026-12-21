#include "metrics.h"

#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <pdhmsg.h>
#include <powrprof.h>

#include <algorithm>
#include <string>
#include <string_view>

Metrics::Metrics() {
    if (PdhOpenQueryW(nullptr, 0, &query_) != ERROR_SUCCESS) {
        query_ = nullptr;
    } else {
        // Counters this PC doesn't have stay null and are reported as "no value".
        cpuUtility_ = AddCounter(L"\\Processor Information(_Total)\\% Processor Utility");
        coreUtility_ = AddCounter(L"\\Processor Information(*)\\% Processor Utility");
        cpuFrequency_ = AddCounter(L"\\Processor Information(_Total)\\Actual Frequency");
        energy_ = AddCounter(L"\\Energy Meter(*)\\Power");
        thermal_ = AddCounter(L"\\Thermal Zone Information(*)\\High Precision Temperature");
        gpuEngine_ = AddCounter(L"\\GPU Engine(*)\\Utilization Percentage");
        gpuDedicated_ = AddCounter(L"\\GPU Adapter Memory(*)\\Dedicated Usage");
        gpuShared_ = AddCounter(L"\\GPU Adapter Memory(*)\\Shared Usage");
        PdhCollectQueryData(query_);  // baseline for the rate counters
    }
    FindEfficiencyCores();
    Snapshot baseline;
    SampleNetwork(baseline);
}

Metrics::~Metrics() {
    if (query_) PdhCloseQuery(query_);
}

PDH_HCOUNTER Metrics::AddCounter(const wchar_t* path) {
    // The "English" variant works whatever the Windows display language is.
    PDH_HCOUNTER counter = nullptr;
    return PdhAddEnglishCounterW(query_, path, 0, &counter) == ERROR_SUCCESS ? counter : nullptr;
}

std::optional<double> Metrics::ReadValue(PDH_HCOUNTER counter) const {
    PDH_FMT_COUNTERVALUE value{};
    if (!counter ||
        PdhGetFormattedCounterValue(counter, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, nullptr, &value) != ERROR_SUCCESS)
        return std::nullopt;
    return value.doubleValue;
}

template <class Visitor>
void Metrics::ReadInstances(PDH_HCOUNTER counter, Visitor visit) {
    if (!counter) return;
    constexpr DWORD format = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100;
    DWORD bytes = 0;
    DWORD count = 0;
    if (PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, nullptr) != static_cast<PDH_STATUS>(PDH_MORE_DATA))
        return;
    if (buffer_.size() < bytes) buffer_.resize(bytes);
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buffer_.data());
    if (PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, items) != ERROR_SUCCESS) return;
    for (DWORD i = 0; i < count; ++i) {
        const DWORD status = items[i].FmtValue.CStatus;
        if (status == PDH_CSTATUS_VALID_DATA || status == PDH_CSTATUS_NEW_DATA)
            visit(std::wstring_view(items[i].szName), items[i].FmtValue.doubleValue);
    }
}

void Metrics::FindEfficiencyCores() {
    DWORD bytes = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes);
    std::vector<std::byte> buffer(bytes);
    const auto info = [&](size_t offset) {
        return reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
    };
    if (bytes == 0 || !GetLogicalProcessorInformationEx(RelationProcessorCore, info(0), &bytes)) return;

    // A higher class means a faster core. When all cores are alike they share one class.
    BYTE fastest = 0;
    for (size_t offset = 0; offset < bytes; offset += info(offset)->Size)
        fastest = std::max(fastest, info(offset)->Processor.EfficiencyClass);
    for (size_t offset = 0; offset < bytes; offset += info(offset)->Size) {
        const PROCESSOR_RELATIONSHIP& core = info(offset)->Processor;
        if (core.EfficiencyClass == fastest) continue;
        for (int number = 0; number < 64; ++number)
            if (core.GroupMask[0].Mask & (KAFFINITY{1} << number)) efficiencyCores_.insert({core.GroupMask[0].Group, number});
    }
}

void Metrics::SampleCounters(Snapshot& s) {
    if (!query_ || PdhCollectQueryData(query_) != ERROR_SUCCESS) return;

    // Utility is relative to the base clock, so it passes 100 when boosting. Task Manager caps it too.
    if (auto v = ReadValue(cpuUtility_)) s.cpuPercent = std::clamp(*v, 0.0, 100.0);

    // Instances are "group,number", plus "group,_Total" and "_Total". Sorted by number, not as text.
    std::map<std::pair<int, int>, double> cores;
    ReadInstances(coreUtility_, [&](std::wstring_view name, double percent) {
        const size_t comma = name.find(L',');
        if (comma == std::wstring_view::npos || name.ends_with(L"_Total")) return;
        const int group = _wtoi(std::wstring(name.substr(0, comma)).c_str());
        const int number = _wtoi(std::wstring(name.substr(comma + 1)).c_str());
        cores[{group, number}] = std::clamp(percent, 0.0, 100.0);
    });
    for (const auto& [core, percent] : cores) s.cores.push_back({percent, efficiencyCores_.contains(core)});

    if (auto v = ReadValue(cpuFrequency_); v && *v > 0) s.cpuGhz = *v / 1000.0;

    // Milliwatts, one "..._PKG" instance per CPU package. The other instances are parts of it.
    ReadInstances(energy_, [&](std::wstring_view name, double milliwatts) {
        if (name.ends_with(L"_PKG")) s.cpuWatts = s.cpuWatts.value_or(0) + milliwatts / 1000.0;
    });

    // Tenths of a kelvin. Zones the firmware leaves unimplemented report 0 K or nonsense.
    ReadInstances(thermal_, [&](std::wstring_view, double decikelvin) {
        const double celsius = decikelvin / 10.0 - 273.15;
        if (celsius > 0 && celsius < 130) s.temperatureC = std::max(s.temperatureC.value_or(celsius), celsius);
    });

    // One instance per process and engine: "pid_1_luid_0x0_0x1_phys_0_eng_0_engtype_3D".
    // Like Task Manager, add up the processes on each engine and report the busiest engine.
    std::map<std::wstring, double, std::less<>> engines;
    ReadInstances(gpuEngine_, [&](std::wstring_view name, double percent) {
        const size_t begin = name.find(L"luid_");
        const size_t end = name.find(L"_engtype_");
        if (begin == std::wstring_view::npos || end == std::wstring_view::npos || end < begin) return;
        engines[std::wstring(name.substr(begin, end - begin))] += percent;
    });
    for (const auto& [engine, percent] : engines)
        s.gpuPercent = std::max(s.gpuPercent.value_or(0), std::clamp(percent, 0.0, 100.0));

    // Dedicated plus shared per adapter, then the adapter using most (skips software adapters).
    std::map<std::wstring, double, std::less<>> adapters;
    const auto addMemory = [&](std::wstring_view name, double bytes) { adapters[std::wstring(name)] += bytes; };
    ReadInstances(gpuDedicated_, addMemory);
    ReadInstances(gpuShared_, addMemory);
    for (const auto& [adapter, bytes] : adapters)
        s.gpuMemoryBytes = std::max(s.gpuMemoryBytes.value_or(0), bytes);
}

void Metrics::SampleNetwork(Snapshot& s) {
    MIB_IF_TABLE2* table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR) return;

    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - netTime_).count();
    const bool haveBaseline = netTime_ != std::chrono::steady_clock::time_point{};

    std::map<uint64_t, Octets> current;
    uint64_t down = 0;
    uint64_t up = 0;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IF_ROW2& row = table->Table[i];
        // Physical adapters only. Filter, VPN and virtual adapters would count the same bytes again.
        if (!row.InterfaceAndOperStatusFlags.HardwareInterface || row.InterfaceAndOperStatusFlags.FilterInterface)
            continue;
        const Octets octets{row.InOctets, row.OutOctets};
        current[row.InterfaceLuid.Value] = octets;
        if (const auto old = netPrevious_.find(row.InterfaceLuid.Value); old != netPrevious_.end()) {
            // Counters restart from zero when an adapter is reset.
            if (octets.in >= old->second.in) down += octets.in - old->second.in;
            if (octets.out >= old->second.out) up += octets.out - old->second.out;
        }
    }
    FreeMibTable(table);

    if (haveBaseline && seconds > 0 && !current.empty()) {
        s.netDownBytesPerSec = down / seconds;
        s.netUpBytesPerSec = up / seconds;
    }
    netPrevious_ = std::move(current);
    netTime_ = now;
}

void Metrics::SampleDrives(Snapshot& s) {
    // Free space changes slowly, so don't query the disks every second.
    constexpr auto interval = std::chrono::seconds(15);
    const auto now = std::chrono::steady_clock::now();
    if (drivesTime_ == std::chrono::steady_clock::time_point{} || now - drivesTime_ >= interval) {
        drivesTime_ = now;
        drives_.clear();
        const DWORD present = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(present & (1u << i))) continue;
            const wchar_t root[] = {static_cast<wchar_t>(L'A' + i), L':', L'\\', L'\0'};
            if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
            ULARGE_INTEGER total{};
            ULARGE_INTEGER free{};
            // Fails for drives that can't be read, such as unformatted ones or ones locked by BitLocker.
            if (!GetDiskFreeSpaceExW(root, nullptr, &total, &free) || total.QuadPart == 0) continue;
            drives_.push_back({root[0], static_cast<double>(total.QuadPart - free.QuadPart),
                               static_cast<double>(total.QuadPart)});
        }
    }
    s.drives = drives_;
}

static void SampleMemory(Snapshot& s) {
    MEMORYSTATUSEX memory{sizeof(memory)};
    if (!GlobalMemoryStatusEx(&memory)) return;
    s.ramTotalBytes = static_cast<double>(memory.ullTotalPhys);
    s.ramUsedBytes = static_cast<double>(memory.ullTotalPhys - memory.ullAvailPhys);
}

static void SampleBattery(Snapshot& s) {
    SYSTEM_POWER_STATUS power{};
    constexpr BYTE noBattery = 128;
    constexpr BYTE unknown = 255;
    if (!GetSystemPowerStatus(&power) || (power.BatteryFlag & noBattery) || power.BatteryLifePercent == unknown)
        return;

    Battery battery;
    battery.percent = power.BatteryLifePercent;
    battery.pluggedIn = power.ACLineStatus == 1;

    SYSTEM_BATTERY_STATE state{};
    if (CallNtPowerInformation(SystemBatteryState, nullptr, 0, &state, sizeof(state)) == 0 && state.BatteryPresent) {
        battery.charging = state.Charging;
        // Signed milliwatts stored in a DWORD, negative while discharging. 0x80000000 means unknown.
        if (state.Rate != 0 && state.Rate != 0x80000000)
            battery.watts = std::abs(static_cast<double>(static_cast<LONG>(state.Rate))) / 1000.0;
    }
    if (!battery.pluggedIn && power.BatteryLifeTime != static_cast<DWORD>(-1))
        battery.minutesRemaining = static_cast<int>(power.BatteryLifeTime / 60);
    s.battery = battery;
}

Snapshot Metrics::Sample() {
    Snapshot s;
    SampleCounters(s);
    SampleNetwork(s);
    SampleMemory(s);
    SampleDrives(s);
    SampleBattery(s);
    return s;
}
