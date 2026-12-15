#pragma once
// Self-updater for ViitorXPCViewer from GitHub Releases.
// Security model:
//  - HTTPS-only to GitHub release hosts (plus loopback HTTP for local tests).
//  - Verifies ECDSA P-256 signature on update.json (.sig) with the publisher key.
//  - Rejects downgrades/replays (version must be > currentVersion).
//  - Verifies exact byte size + SHA-256 of the downloaded exe before replacing.

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

namespace pf {

struct UpdateManifest {
    int         schema = 1;
    std::string version;
    std::string channel;      // "stable" | "prerelease"
    std::string asset;        // single filename, e.g. ViitorXPCViewer_v10183.exe
    uint64_t    size = 0;
    std::string sha256;       // 64 lowercase hex chars
    std::string minVersion;   // optional
    std::string notes;        // short release notes
    std::string downloadUrl;  // resolved asset URL (verified against host allow-list)
    std::string releaseUrl;   // HTML release page URL (fallback when dir not writable)
};

struct UpdateCheckResult {
    bool           ok = false;
    bool           notModified = false; // HTTP 304 (ETag hit)
    bool           updateAvailable = false;
    std::string    etag;
    std::string    error;
    UpdateManifest manifest;
};

using UpdateProgressFn = std::function<void(float fraction, uint64_t doneBytes, uint64_t totalBytes)>;

// Compares semantic versions (strips optional leading 'v').
// Returns -1 if a < b, 0 if a == b, +1 if a > b.
int updaterCompareVersion(const std::string& a, const std::string& b);

// Validates URL scheme + host allow-list:
// https://api.github.com, https://github.com, https://objects.githubusercontent.com,
// https://release-assets.githubusercontent.com. Loopback HTTP is rejected unless allowLoopbackHttp=true (tests only).
bool updaterAllowedUrl(const std::string& url, bool allowLoopbackHttp = false);

// Parses and validates update.json fields (does not verify signature).
bool updaterParseManifest(const std::string& jsonText, UpdateManifest& out, std::string& err);

// Queries GitHub Releases (or `apiBaseUrl` in tests), verifies update.json.sig with
// `publicKeyHex` ("" = embedded kEnginePackPublicKeyHex), and checks version > currentVersion.
UpdateCheckResult updaterCheckForUpdate(const std::string& currentVersion,
                                        bool includePrerelease,
                                        const std::string& cachedEtag = "",
                                        const std::string& apiBaseUrl = "",
                                        const std::string& publicKeyHex = "",
                                        bool allowLoopbackHttp = false);

// Downloads manifest.downloadUrl to `<exePath>.new.tmp`, verifies size + SHA-256.
// Sets outDirNotWritable=true if the exe directory cannot be written (e.g. Program Files).
bool updaterDownloadAndVerify(const UpdateManifest& manifest,
                              const std::string& exePath,
                              std::atomic<bool>& cancel,
                              const UpdateProgressFn& onProgress,
                              bool& outDirNotWritable,
                              std::string& outTmpPath,
                              std::string& err,
                              bool allowLoopbackHttp = false);

// Renames running exePath -> exePath.old, moves tmpPath -> exePath, relaunches with cmdLineArgs.
bool updaterApplyAndRestart(const std::string& exePath,
                            const std::string& tmpPath,
                            const std::string& cmdLineArgs,
                            std::string& err);

// Best-effort cleanup of any *.old leftover from a previous update next to exePath.
void updaterCleanupOldExe(const std::string& exePath);

} // namespace pf
