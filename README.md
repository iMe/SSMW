# System Widget

A small desktop widget for Windows 11 that shows CPU, GPU, RAM, drive space, temperature, CPU power, network and battery.
It is plain C++ on Windows APIs: no third-party libraries, no kernel driver, no administrator rights.

## Build

Needs Visual Studio Build Tools with the C++ workload and a Windows 11 SDK.

    .\build.bat

The result is `build\SystemWidget.exe`, a standalone file.

## Use

- The widget stays in the top right corner of the main screen. Clicks pass through it to what's underneath.
- Right-click the tray icon for the options. Left-click it to show or hide the widget.
- `SystemWidget.exe --log samples.txt` writes five samples to a file and exits, to see what a PC reports.

Metrics the PC doesn't provide are left out.

## Where the numbers come from

| Metric | API |
|---|---|
| CPU load (total and per core), clock | PDH `Processor Information`: `% Processor Utility`, `Actual Frequency` |
| Core type | `GetLogicalProcessorInformationEx`. Efficiency cores are teal, performance cores blue. The graph shows the average of each type |
| CPU power | PDH `Energy Meter`, `*_PKG` instances |
| Temperature | PDH `Thermal Zone Information`, hottest zone. The firmware decides what a zone measures |
| GPU load, memory | PDH `GPU Engine` (busiest engine), `GPU Adapter Memory` (dedicated + shared) |
| RAM | `GlobalMemoryStatusEx` |
| Drive space | `GetDiskFreeSpaceExW` for each fixed drive, every 15 seconds |
| Network | `GetIfTable2`, physical adapters only |
| Battery | `GetSystemPowerStatus`, `CallNtPowerInformation` |

## Code

- `src/metrics.*` reads the metrics.
- `src/renderer.*` draws the widget with Direct2D and DirectWrite.
- `src/main.cpp` has the window, tray icon, settings and sampling thread.

Settings are stored in `HKCU\Software\SystemWidget`. "Start with Windows" adds a value to
`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`.
