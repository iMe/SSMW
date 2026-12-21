#pragma once

#include <windows.h>

#include <compare>
#include <optional>
#include <string>
#include <string_view>

// Checks GitHub releases for a newer version and installs it, using only Windows APIs.
// The functions block, so call them from a background thread.

struct Version {
    int major = 0;
    int minor = 0;
    int patch = 0;
    auto operator<=>(const Version&) const = default;
};

// Accepts "1.2.3" and "v1.2.3".
std::optional<Version> ParseVersion(std::wstring_view text);

struct Release {
    std::wstring version;  // "1.2.3"
    std::wstring downloadUrl;
    std::string sha256;    // lowercase hex, as published by GitHub
};

struct UpdateCheck {
    enum class Result { UpdateAvailable, UpToDate, NoReleases, Failed } result = Result::Failed;
    Release release;    // set for UpdateAvailable
    std::wstring error; // set for Failed
};

UpdateCheck CheckForUpdate();

// Downloads the release, verifies its checksum and puts it in place of the running program.
// Returns an empty string on success, otherwise a message for the user.
std::wstring DownloadAndInstall(const Release& release);

// Starts the newly installed program, which waits for this process to exit.
bool LaunchUpdatedVersion();

// Deletes the previous version's file, left behind by an update.
void CleanUpAfterUpdate();
