# Simple System Monitor Widget (SSMW)

A small desktop widget for Windows 11 that shows CPU, GPU, RAM, drive space, temperature, CPU power, network and battery.
It is plain C++ on Windows APIs: no third-party libraries, no kernel driver, no administrator rights.

## Download

Get `SSMW.exe` from the [latest release](https://github.com/iMe/SSMW/releases/latest) and run it. It needs no installation;
keep it in a folder you can write to, such as your user folder, so it can update itself.

Windows may warn about an unknown publisher the first time, because the program isn't signed.

## Build

Needs Visual Studio Build Tools with the C++ workload and a Windows 11 SDK.

    .\build.bat

The result is `build\SSMW.exe`, a standalone file.

## Use

- The widget stays in the top right corner of the main screen. Clicks pass through it to what's underneath.
- Right-click the tray icon for the options. Left-click it to show or hide the widget.
- `SSMW.exe --log samples.txt` writes five samples to a file and exits, to see what a PC reports.
- `SSMW.exe --check-update result.txt` writes the result of an update check to a file and exits.

Metrics the PC doesn't provide are left out.

## Updates

SSMW checks GitHub for a newer release when it starts, and when you choose **Check for updates** in the tray menu.
If there is one, it shows a notification and the menu offers **Update to version ...**. Nothing is installed until
you choose that.

Updating downloads the new `SSMW.exe`, checks it against the SHA-256 checksum GitHub publishes for it, and swaps it
in place of the running file. Then the new version starts and the old one exits. If anything fails, the current
version keeps running.

## Releasing

1. Change the version in `src/resource.h` (all four lines) and commit.
2. Tag the commit and push the tag:

       git tag v1.2.3
       git push origin v1.2.3

The [release workflow](.github/workflows/release.yml) checks that the tag matches the version, builds `SSMW.exe` and
publishes it as a release, which is what the app's update check finds.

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
- `src/updater.*` checks for and installs updates, with WinHTTP, `Windows.Data.Json` and BCrypt.
- `src/main.cpp` has the window, tray icon, settings and sampling thread.

Settings are stored in `HKCU\Software\SSMW`. "Start with Windows" adds a value to
`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`.

## License

[MIT](LICENSE)
