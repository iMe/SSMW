#pragma once

#include <winsock2.h>
#include <windows.h>
#include <pdh.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

struct Battery {
    int percent = 0;
    bool pluggedIn = false;
    bool charging = false;
    std::optional<double> watts;          // magnitude of the charge or discharge rate
    std::optional<int> minutesRemaining;  // only while discharging
};

struct Core {
    double percent = 0;
    bool efficiency = false;  // an efficiency core on a CPU that mixes core types
};

struct Drive {
    wchar_t letter = 0;
    double usedBytes = 0;
    double totalBytes = 0;
};

// One reading of everything. An empty optional means this PC (or this sample) has no value.
struct Snapshot {
    std::optional<double> cpuPercent;
    std::vector<Core> cores;              // one per logical processor, in Windows' order
    std::optional<double> cpuGhz;
    std::optional<double> cpuWatts;
    std::optional<double> temperatureC;   // hottest ACPI thermal zone
    std::optional<double> gpuPercent;
    std::optional<double> gpuMemoryBytes;
    std::optional<double> ramUsedBytes;
    std::optional<double> ramTotalBytes;
    std::vector<Drive> drives;            // readable fixed drives, by letter
    std::optional<double> netDownBytesPerSec;
    std::optional<double> netUpBytesPerSec;
    std::optional<Battery> battery;
};

// Reads system metrics through documented Windows APIs, without elevation.
// Not thread-safe: create and use it on one thread.
class Metrics {
public:
    Metrics();
    ~Metrics();
    Metrics(const Metrics&) = delete;
    Metrics& operator=(const Metrics&) = delete;

    // Rates are averaged over the time since the previous call.
    Snapshot Sample();

private:
    struct Octets {
        uint64_t in = 0;
        uint64_t out = 0;
    };

    PDH_HCOUNTER AddCounter(const wchar_t* path);
    std::optional<double> ReadValue(PDH_HCOUNTER counter) const;
    template <class Visitor>
    void ReadInstances(PDH_HCOUNTER counter, Visitor visit);

    void FindEfficiencyCores();
    void SampleCounters(Snapshot& s);
    void SampleNetwork(Snapshot& s);
    void SampleDrives(Snapshot& s);

    PDH_HQUERY query_ = nullptr;
    PDH_HCOUNTER cpuUtility_ = nullptr;
    PDH_HCOUNTER coreUtility_ = nullptr;
    PDH_HCOUNTER cpuFrequency_ = nullptr;
    PDH_HCOUNTER energy_ = nullptr;
    PDH_HCOUNTER thermal_ = nullptr;
    PDH_HCOUNTER gpuEngine_ = nullptr;
    PDH_HCOUNTER gpuDedicated_ = nullptr;
    PDH_HCOUNTER gpuShared_ = nullptr;
    std::vector<std::byte> buffer_;
    std::set<std::pair<int, int>> efficiencyCores_;  // group, number

    std::map<uint64_t, Octets> netPrevious_;
    std::chrono::steady_clock::time_point netTime_{};

    std::vector<Drive> drives_;
    std::chrono::steady_clock::time_point drivesTime_{};
};
