#include "viewer/Updater.h"
#include "viewer/EnginePackKey.h"
#include "viewer/EnginePacks.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#endif

namespace fs = std::filesystem;

namespace pf {

namespace {

constexpr const char* kDefaultApiUrl = "https://api.github.com/repos/vinayak-vc/ViitorX-PointCloud-Viewer/releases?per_page=10";
constexpr const char* kDefaultStableUrl = "https://api.github.com/repos/vinayak-vc/ViitorX-PointCloud-Viewer/releases/latest";

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool isHex64(const std::string& s) {
    if (s.size() != 64) return false;
    for (unsigned char c : s) {
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

bool isSafeFilename(const std::string& name) {
    if (name.empty() || name.size() > 180) return false;
    if (name == "." || name == "..") return false;
    for (char c : name) {
        if (c == '/' || c == '\\' || c == ':' || (unsigned char)c < 0x20) return false;
    }
    return name.find("..") == std::string::npos;
}

struct ParsedSemver {
    std::vector<int> nums;
    bool hasPre = false;
    std::string pre;
};

ParsedSemver parseSemver(std::string v) {
    ParsedSemver out;
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
    const size_t plus = v.find('+');
    if (plus != std::string::npos) v.resize(plus);
    const size_t dash = v.find('-');
    if (dash != std::string::npos) {
        out.hasPre = true;
        out.pre = v.substr(dash + 1);
        v.resize(dash);
    }
    std::stringstream ss(v);
    std::string tok;
    while (std::getline(ss, tok, '.')) {
        int val = 0;
        for (char c : tok) {
            if (!std::isdigit((unsigned char)c)) break;
            val = val * 10 + (c - '0');
        }
        out.nums.push_back(val);
    }
    while (out.nums.size() < 3) out.nums.push_back(0);
    return out;
}

#ifdef _WIN32
std::wstring widenUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string narrowUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

struct CrackedUrl {
    bool isHttps = false;
    std::string host;
    INTERNET_PORT port = 0;
    std::wstring pathAndQuery;
};

bool crackUrl(const std::string& url, CrackedUrl& out) {
    std::wstring w = widenUtf8(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256] = {}, pathBuf[2048] = {}, extraBuf[1024] = {};
    uc.lpszHostName = hostBuf; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = pathBuf; uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extraBuf; uc.dwExtraInfoLength = 1024;
    if (!WinHttpCrackUrl(w.c_str(), (DWORD)w.size(), 0, &uc)) return false;
    out.isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    out.host = toLowerAscii(narrowUtf8(std::wstring(uc.lpszHostName, uc.dwHostNameLength)));
    out.port = uc.nPort;
    out.pathAndQuery = std::wstring(uc.lpszUrlPath, uc.dwUrlPathLength) +
                       std::wstring(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (out.pathAndQuery.empty()) out.pathAndQuery = L"/";
    return (uc.nScheme == INTERNET_SCHEME_HTTPS || uc.nScheme == INTERNET_SCHEME_HTTP) && !out.host.empty();
}

bool httpFetch(const std::string& url,
               const std::string& ifNoneMatch,
               uint64_t maxBytes,
               const fs::path* dstFile,
               std::atomic<bool>* cancel,
               const UpdateProgressFn& onProgress,
               int timeoutMs,
               bool allowLoopbackHttp,
               int& outStatus,
               std::string& outEtag,
               std::string& outBody,
               std::string& err) {
    outStatus = 0;
    outEtag.clear();
    outBody.clear();

    std::string curUrl = url;
    for (int hop = 0; hop < 6; ++hop) {
        if (!updaterAllowedUrl(curUrl, allowLoopbackHttp)) {
            err = "Blocked URL outside GitHub release allow-list: " + curUrl;
            return false;
        }
        CrackedUrl cu;
        if (!crackUrl(curUrl, cu)) { err = "Invalid URL: " + curUrl; return false; }

        HINTERNET hSess = WinHttpOpen(L"ViitorXPCViewer-Updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSess) { err = "WinHttpOpen failed"; return false; }
        WinHttpSetTimeouts(hSess, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

        HINTERNET hConn = WinHttpConnect(hSess, widenUtf8(cu.host).c_str(), cu.port, 0);
        if (!hConn) { WinHttpCloseHandle(hSess); err = "WinHttpConnect failed"; return false; }

        DWORD flags = cu.isHttps ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", cu.pathAndQuery.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hReq) { WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess); err = "WinHttpOpenRequest failed"; return false; }

        // Manual redirect handling so every redirect target is checked against the host allow-list.
        DWORD disableRedir = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(hReq, WINHTTP_OPTION_DISABLE_FEATURE, &disableRedir, sizeof(disableRedir));

        std::wstring hdrs = L"Accept: application/vnd.github+json, application/octet-stream\r\n";
        if (!ifNoneMatch.empty() && hop == 0) {
            hdrs += L"If-None-Match: " + widenUtf8(ifNoneMatch) + L"\r\n";
        }
        BOOL sent = WinHttpSendRequest(hReq, hdrs.c_str(), (DWORD)hdrs.size(), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(hReq, nullptr);
        if (!sent) {
            DWORD gle = GetLastError();
            WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
            err = "Network request failed (WinHTTP error " + std::to_string(gle) + ")";
            return false;
        }

        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        outStatus = (int)status;

        if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            wchar_t loc[2048] = {};
            DWORD lsz = sizeof(loc);
            if (!WinHttpQueryHeaders(hReq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX, loc, &lsz, WINHTTP_NO_HEADER_INDEX)) {
                WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
                err = "Redirect missing Location header";
                return false;
            }
            curUrl = narrowUtf8(loc);
            WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
            continue;
        }

        {
            wchar_t et[512] = {};
            DWORD esz = sizeof(et);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_ETAG, WINHTTP_HEADER_NAME_BY_INDEX, et, &esz, WINHTTP_NO_HEADER_INDEX)) {
                outEtag = narrowUtf8(et);
            }
        }

        if (status == 304) {
            WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
            return true;
        }
        if (status != 200) {
            WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
            err = "HTTP " + std::to_string(status) + " from " + cu.host;
            return false;
        }

        uint64_t contentLen = 0;
        {
            wchar_t cl[64] = {};
            DWORD csz = sizeof(cl);
            if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, cl, &csz, WINHTTP_NO_HEADER_INDEX)) {
                contentLen = _wcstoui64(cl, nullptr, 10);
            }
        }

        std::ofstream ofs;
        if (dstFile) {
            ofs.open(*dstFile, std::ios::binary | std::ios::trunc);
            if (!ofs) {
                WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
                err = "Cannot open temp file for writing";
                return false;
            }
        }

        uint64_t totalRead = 0;
        std::vector<char> buf(65536);
        while (true) {
            if (cancel && cancel->load()) {
                WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
                err = "Cancelled";
                return false;
            }
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail)) { err = "WinHttpQueryDataAvailable failed"; break; }
            if (avail == 0) break;
            DWORD toRead = std::min<DWORD>(avail, (DWORD)buf.size());
            DWORD got = 0;
            if (!WinHttpReadData(hReq, buf.data(), toRead, &got)) { err = "WinHttpReadData failed"; break; }
            if (got == 0) break;
            totalRead += got;
            if (totalRead > maxBytes) {
                err = "Response exceeded maximum allowed size";
                break;
            }
            if (dstFile) ofs.write(buf.data(), (std::streamsize)got);
            else outBody.append(buf.data(), got);
            if (onProgress) {
                uint64_t denom = contentLen > 0 ? contentLen : maxBytes;
                onProgress(denom > 0 ? std::min(1.0f, (float)((double)totalRead / (double)denom)) : 0.0f, totalRead, contentLen);
            }
        }
        WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess);
        return err.empty();
    }
    err = "Too many redirects";
    return false;
}
#endif

} // namespace

int updaterCompareVersion(const std::string& a, const std::string& b) {
    const ParsedSemver pa = parseSemver(a);
    const ParsedSemver pb = parseSemver(b);
    const size_t n = std::max(pa.nums.size(), pb.nums.size());
    for (size_t i = 0; i < n; ++i) {
        const int va = (i < pa.nums.size()) ? pa.nums[i] : 0;
        const int vb = (i < pb.nums.size()) ? pb.nums[i] : 0;
        if (va < vb) return -1;
        if (va > vb) return 1;
    }
    if (pa.hasPre != pb.hasPre) return pa.hasPre ? -1 : 1; // 1.0.0-rc1 < 1.0.0
    if (pa.hasPre && pa.pre != pb.pre) return (pa.pre < pb.pre) ? -1 : 1;
    return 0;
}

bool updaterAllowedUrl(const std::string& url, bool allowLoopbackHttp) {
#ifdef _WIN32
    CrackedUrl cu;
    if (!crackUrl(url, cu)) return false;
    if (cu.isHttps) {
        return cu.host == "api.github.com" ||
               cu.host == "github.com" ||
               cu.host == "objects.githubusercontent.com" ||
               cu.host == "release-assets.githubusercontent.com";
    }
    // Plain HTTP allowed ONLY on loopback when explicitly enabled in unit tests.
    return allowLoopbackHttp && (cu.host == "127.0.0.1" || cu.host == "localhost");
#else
    (void)url; (void)allowLoopbackHttp;
    return false;
#endif
}

bool updaterParseManifest(const std::string& jsonText, UpdateManifest& out, std::string& err) {
    try {
        nlohmann::json j = nlohmann::json::parse(jsonText);
        if (!j.is_object()) { err = "update.json root must be an object"; return false; }
        const int schema = j.value("schema", 0);
        if (schema != 1) { err = "unsupported update.json schema"; return false; }
        out.schema = schema;
        out.version = j.value("version", std::string{});
        out.channel = j.value("channel", std::string{});
        out.asset = j.value("asset", std::string{});
        out.size = j.value("size", uint64_t{0});
        out.sha256 = toLowerAscii(j.value("sha256", std::string{}));
        out.minVersion = j.value("minVersion", std::string{});
        out.notes = j.value("notes", std::string{});
        if (out.version.empty()) { err = "update.json missing version"; return false; }
        if (out.channel != "stable" && out.channel != "prerelease") {
            err = "update.json invalid channel"; return false;
        }
        if (!isSafeFilename(out.asset)) { err = "update.json unsafe asset filename"; return false; }
        if (out.size == 0 || out.size > (1024ULL << 20)) { err = "update.json invalid asset size"; return false; }
        if (!isHex64(out.sha256)) { err = "update.json invalid sha256"; return false; }
        return true;
    } catch (const std::exception& e) {
        err = std::string("update.json parse error: ") + e.what();
        return false;
    }
}

UpdateCheckResult updaterCheckForUpdate(const std::string& currentVersion,
                                        bool includePrerelease,
                                        const std::string& cachedEtag,
                                        const std::string& apiBaseUrl,
                                        const std::string& publicKeyHex,
                                        bool allowLoopbackHttp) {
    UpdateCheckResult res;
#ifndef _WIN32
    (void)currentVersion; (void)includePrerelease; (void)cachedEtag; (void)apiBaseUrl; (void)publicKeyHex; (void)allowLoopbackHttp;
    res.error = "Updater is only implemented on Windows";
    return res;
#else
    const std::string key = publicKeyHex.empty() ? std::string(kEnginePackPublicKeyHex) : publicKeyHex;
    if (key.size() != 128) {
        res.error = "No publisher signing key embedded in this build";
        return res;
    }
    const std::string url = !apiBaseUrl.empty()
        ? apiBaseUrl
        : (includePrerelease ? std::string(kDefaultApiUrl) : std::string(kDefaultStableUrl));

    int status = 0;
    std::string etag, body;
    if (!httpFetch(url, cachedEtag, 2u << 20, nullptr, nullptr, nullptr, 5000, allowLoopbackHttp, status, etag, body, res.error)) {
        return res;
    }
    res.etag = etag;
    if (status == 304) {
        res.ok = true;
        res.notModified = true;
        return res;
    }

    try {
        nlohmann::json root = nlohmann::json::parse(body);
        nlohmann::json chosen;
        auto pickFromArray = [&](const nlohmann::json& arr) {
            for (const auto& rel : arr) {
                if (!rel.is_object()) continue;
                if (rel.value("draft", false)) continue;
                if (!includePrerelease && rel.value("prerelease", false)) continue;
                chosen = rel;
                break;
            }
        };
        if (root.is_array()) pickFromArray(root);
        else if (root.is_object()) {
            if (!includePrerelease && root.value("prerelease", false)) {
                res.ok = true;
                return res;
            }
            if (!root.value("draft", false)) chosen = root;
        }
        if (chosen.is_null() || !chosen.contains("assets") || !chosen["assets"].is_array()) {
            res.ok = true;
            return res;
        }

        std::string manifestUrl, sigUrl;
        std::map<std::string, std::string> assetUrls;
        for (const auto& a : chosen["assets"]) {
            if (!a.is_object()) continue;
            const std::string aname = a.value("name", std::string{});
            const std::string aurl = a.value("browser_download_url", std::string{});
            if (aname == "update.json") manifestUrl = aurl;
            else if (aname == "update.json.sig") sigUrl = aurl;
            if (!aname.empty() && !aurl.empty()) assetUrls[aname] = aurl;
        }
        if (manifestUrl.empty() || sigUrl.empty()) {
            res.ok = true; // release has no signed update manifest yet
            return res;
        }

        std::string mBody, mSig, unusedEtag;
        int mStatus = 0;
        if (!httpFetch(manifestUrl, "", 256u << 10, nullptr, nullptr, nullptr, 5000, allowLoopbackHttp, mStatus, unusedEtag, mBody, res.error))
            return res;
        if (!httpFetch(sigUrl, "", 4096, nullptr, nullptr, nullptr, 5000, allowLoopbackHttp, mStatus, unusedEtag, mSig, res.error))
            return res;

        if (!engineVerifySignature(mBody, mSig, key, res.error)) return res;
        if (!updaterParseManifest(mBody, res.manifest, res.error)) return res;

        if (!includePrerelease && res.manifest.channel == "prerelease") {
            res.ok = true;
            return res;
        }
        if (updaterCompareVersion(res.manifest.version, currentVersion) <= 0) {
            res.ok = true; // already up to date (or older release -> reject downgrade)
            return res;
        }
        if (!res.manifest.minVersion.empty() && updaterCompareVersion(currentVersion, res.manifest.minVersion) < 0) {
            res.error = "Current version is below minVersion (" + res.manifest.minVersion + ")";
            return res;
        }
        auto it = assetUrls.find(res.manifest.asset);
        if (it == assetUrls.end() || !updaterAllowedUrl(it->second, allowLoopbackHttp)) {
            res.error = "Signed asset not found or URL rejected: " + res.manifest.asset;
            return res;
        }
        res.manifest.downloadUrl = it->second;
        res.manifest.releaseUrl = chosen.value("html_url", std::string{});
        res.ok = true;
        res.updateAvailable = true;
        return res;
    } catch (const std::exception& e) {
        res.error = std::string("GitHub release JSON parse error: ") + e.what();
        return res;
    }
#endif
}

bool updaterDownloadAndVerify(const UpdateManifest& manifest,
                              const std::string& exePath,
                              std::atomic<bool>& cancel,
                              const UpdateProgressFn& onProgress,
                              bool& outDirNotWritable,
                              std::string& outTmpPath,
                              std::string& err,
                              bool allowLoopbackHttp) {
    outDirNotWritable = false;
    outTmpPath.clear();
#ifndef _WIN32
    (void)manifest; (void)exePath; (void)cancel; (void)onProgress; (void)allowLoopbackHttp;
    err = "Updater is only implemented on Windows";
    return false;
#else
    if (!updaterAllowedUrl(manifest.downloadUrl, allowLoopbackHttp)) {
        err = "Blocked download URL: " + manifest.downloadUrl;
        return false;
    }
    const fs::path exeP = fs::u8path(exePath);
    const fs::path tmpP = fs::u8path(exePath + ".new.tmp");
    {
        std::ofstream testProbe(tmpP, std::ios::binary | std::ios::trunc);
        if (!testProbe) {
            outDirNotWritable = true;
            err = "Application folder is not writable (e.g. Program Files). Download from the release page instead.";
            return false;
        }
    }

    int status = 0;
    std::string unusedEtag, unusedBody;
    if (!httpFetch(manifest.downloadUrl, "", manifest.size + 1024, &tmpP, &cancel, onProgress,
                   30000, allowLoopbackHttp, status, unusedEtag, unusedBody, err)) {
        std::error_code ec;
        fs::remove(tmpP, ec);
        return false;
    }

    std::error_code ec;
    const uint64_t actualSize = fs::file_size(tmpP, ec);
    if (ec || actualSize != manifest.size) {
        fs::remove(tmpP, ec);
        err = "Downloaded file size mismatch (expected " + std::to_string(manifest.size) +
              ", got " + std::to_string(actualSize) + ")";
        return false;
    }

    std::string actualSha;
    if (!engineSha256File(tmpP.u8string(), actualSha, &cancel)) {
        fs::remove(tmpP, ec);
        err = "SHA-256 verification failed or cancelled";
        return false;
    }
    if (toLowerAscii(actualSha) != toLowerAscii(manifest.sha256)) {
        fs::remove(tmpP, ec);
        err = "SHA-256 mismatch - aborting update (expected " + manifest.sha256 + ", got " + actualSha + ")";
        return false;
    }

    outTmpPath = tmpP.u8string();
    return true;
#endif
}

bool updaterApplyAndRestart(const std::string& exePath,
                            const std::string& tmpPath,
                            const std::string& cmdLineArgs,
                            std::string& err) {
#ifndef _WIN32
    (void)exePath; (void)tmpPath; (void)cmdLineArgs;
    err = "Updater is only implemented on Windows";
    return false;
#else
    const std::wstring wExe = widenUtf8(exePath);
    const std::wstring wOld = widenUtf8(exePath + ".old");
    const std::wstring wTmp = widenUtf8(tmpPath);

    DeleteFileW(wOld.c_str());
    if (!MoveFileExW(wExe.c_str(), wOld.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        err = "Could not rename running executable (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    if (!MoveFileExW(wTmp.c_str(), wExe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        // Rollback
        MoveFileExW(wOld.c_str(), wExe.c_str(), MOVEFILE_REPLACE_EXISTING);
        err = "Could not move new executable into place (error " + std::to_string(GetLastError()) + ")";
        return false;
    }

    std::wstring cmd = L"\"" + wExe + L"\"";
    if (!cmdLineArgs.empty()) cmd += L" " + widenUtf8(cmdLineArgs);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(wExe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        err = "Updated on disk, but failed to relaunch (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#endif
}

void updaterCleanupOldExe(const std::string& exePath) {
    if (exePath.empty()) return;
    std::error_code ec;
    fs::remove(fs::u8path(exePath + ".old"), ec);
}

} // namespace pf
