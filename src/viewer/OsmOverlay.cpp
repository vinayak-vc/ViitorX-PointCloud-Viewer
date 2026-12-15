#include "viewer/OsmOverlay.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#endif

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace pf {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kWgs84A = 6378137.0;
constexpr double kWgs84E2 = 0.0066943799901413165;

double deg2rad(double d) { return d * (kPi / 180.0); }
double rad2deg(double r) { return r * (180.0 / kPi); }

std::string truncTag(const std::string& s, size_t maxLen = 128) {
    if (s.size() <= maxLen) return s;
    return s.substr(0, maxLen);
}

float parseHeightMeters(const std::string& raw, float fallback) {
    if (raw.empty()) return fallback;
    char* end = nullptr;
    double v = std::strtod(raw.c_str(), &end);
    if (end == raw.c_str() || !std::isfinite(v) || v <= 0.1 || v > 1500.0) return fallback;
    // Handle feet suffix if present ("30 ft")
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (end[0] == 'f' && end[1] == 't') v *= 0.3048;
    return (float)v;
}

bool invert3x3(const double m[3][3], double inv[3][3]) {
    const double a = m[0][0], b = m[0][1], c = m[0][2];
    const double d = m[1][0], e = m[1][1], f = m[1][2];
    const double g = m[2][0], h = m[2][1], i = m[2][2];
    const double A = e * i - f * h;
    const double B = -(d * i - f * g);
    const double C = d * h - e * g;
    const double det = a * A + b * B + c * C;
    if (std::fabs(det) < 1e-12) return false;
    const double invDet = 1.0 / det;
    inv[0][0] = A * invDet;
    inv[0][1] = -(b * i - c * h) * invDet;
    inv[0][2] = (b * f - c * e) * invDet;
    inv[1][0] = B * invDet;
    inv[1][1] = (a * i - c * g) * invDet;
    inv[1][2] = -(a * f - c * e) * invDet;
    inv[2][0] = C * invDet;
    inv[2][1] = -(a * h - b * g) * invDet;
    inv[2][2] = (a * e - b * d) * invDet;
    return true;
}

std::string toLowerAscii(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string urlEncodeForm(const std::string& s) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}
} // namespace

void osmWgs84ToEnu(const Recon360Geo& geo, double lat, double lon, double alt,
                    double& outE, double& outN, double& outU) {
    const double lat0 = deg2rad(geo.originLat);
    const double sLat = std::sin(lat0), cLat = std::cos(lat0);
    const double dN = 1.0 - kWgs84E2 * sLat * sLat;
    const double rN = kWgs84A / std::sqrt(dN);
    const double rM = kWgs84A * (1.0 - kWgs84E2) / std::pow(dN, 1.5);
    outE = deg2rad(lon - geo.originLon) * (rN + geo.originAlt) * cLat;
    outN = deg2rad(lat - geo.originLat) * (rM + geo.originAlt);
    outU = alt - geo.originAlt;
}

void osmEnuToWgs84(const Recon360Geo& geo, double e, double n, double u,
                    double& outLat, double& outLon, double& outAlt) {
    const double lat0 = deg2rad(geo.originLat);
    const double sLat = std::sin(lat0), cLat = std::cos(lat0);
    const double dN = 1.0 - kWgs84E2 * sLat * sLat;
    const double rN = kWgs84A / std::sqrt(dN);
    const double rM = kWgs84A * (1.0 - kWgs84E2) / std::pow(dN, 1.5);
    outLat = geo.originLat + rad2deg(n / (rM + geo.originAlt));
    outLon = geo.originLon + rad2deg(e / ((rN + geo.originAlt) * std::max(cLat, 1e-6)));
    outAlt = geo.originAlt + u;
}

double osmEstimateGroundEnuZ(const Recon360Geo& geo, const SplatCloudData& splats, SplatUpAxis splatAxis) {
    if (!geo.ok || !splats.ok || splats.splats.empty()) return 0.0;
    const size_t n = splats.splats.size();
    const size_t step = std::max<size_t>(1, n / 50000);
    std::vector<double> zs;
    zs.reserve(n / step + 1);
    for (size_t i = 0; i < n; i += step) {
        const auto& sp = splats.splats[i];
        if (sp.opacity < 0.2f) continue;
        const Vec3d pZ = reorientPoint(Vec3d(sp.position.x, sp.position.y, sp.position.z), splatAxis, SplatUpAxis::ZUp);
        const double ez = geo.scale * (geo.R[2][0] * pZ.x + geo.R[2][1] * pZ.y + geo.R[2][2] * pZ.z) + geo.t[2];
        zs.push_back(ez);
    }
    if (zs.empty()) return 0.0;
    size_t idx = std::min(zs.size() - 1, zs.size() / 20); // p5
    std::nth_element(zs.begin(), zs.begin() + idx, zs.end());
    return zs[idx];
}

bool osmComputeSceneBboxWgs84(
    const Recon360Geo& geo,
    const SplatCloudData& splats,
    SplatUpAxis splatAxis,
    double& outSouth, double& outWest, double& outNorth, double& outEast,
    std::string& outErr,
    double padMeters,
    double maxSpanMeters,
    const Recon360CameraPath* capturePath,
    bool clampToCap,
    double* outSpanEM,
    double* outSpanNM,
    bool* outWasClamped) {
    if (outWasClamped) *outWasClamped = false;
    if (!geo.ok) { outErr = "Scene is not georeferenced (missing geo sidecar)."; return false; }

    auto mapZUpToEN = [&](const Vec3d& pZ, double& ex, double& ey) {
        ex = geo.scale * (geo.R[0][0] * pZ.x + geo.R[0][1] * pZ.y + geo.R[0][2] * pZ.z) + geo.t[0];
        ey = geo.scale * (geo.R[1][0] * pZ.x + geo.R[1][1] * pZ.y + geo.R[1][2] * pZ.z) + geo.t[1];
    };

    double minE = 0.0, maxE = 0.0, minN = 0.0, maxN = 0.0;
    if (capturePath && capturePath->ok && capturePath->pos.size() >= 2) {
        minE =  1e30; maxE = -1e30;
        minN =  1e30; maxN = -1e30;
        for (const auto& cp : capturePath->pos) {
            double ex = 0.0, ey = 0.0;
            mapZUpToEN(Vec3d(cp[0], cp[1], cp[2]), ex, ey);
            minE = std::min(minE, ex);
            maxE = std::max(maxE, ex);
            minN = std::min(minN, ey);
            maxN = std::max(maxN, ey);
        }
        minE -= padMeters; maxE += padMeters;
        minN -= padMeters; maxN += padMeters;
    } else {
        if (!splats.ok || splats.splats.empty()) { outErr = "No splat bounds available."; return false; }
        // Fallback when no capture cameras exist: use p10..p90 XY bounds over opaque splats
        // so far 360 background shell splats do not blow up the 2 km cap.
        const size_t n = splats.splats.size();
        const size_t step = std::max<size_t>(1, n / 50000);
        std::vector<double> es, ns;
        es.reserve(n / step + 1);
        ns.reserve(n / step + 1);
        for (size_t i = 0; i < n; i += step) {
            const auto& sp = splats.splats[i];
            if (sp.opacity < 0.2f) continue;
            const Vec3d pZ = reorientPoint(Vec3d(sp.position.x, sp.position.y, sp.position.z), splatAxis, SplatUpAxis::ZUp);
            double ex = 0.0, ey = 0.0;
            mapZUpToEN(pZ, ex, ey);
            es.push_back(ex);
            ns.push_back(ey);
        }
        if (es.size() < 2) {
            outErr = "Not enough opaque splats to determine scene bounding box.";
            return false;
        }
        auto pct = [](std::vector<double>& v, double q) -> double {
            size_t idx = std::min(v.size() - 1, (size_t)(q * (double)(v.size() - 1)));
            std::nth_element(v.begin(), v.begin() + idx, v.end());
            return v[idx];
        };
        minE = pct(es, 0.10) - padMeters;
        maxE = pct(es, 0.90) + padMeters;
        minN = pct(ns, 0.10) - padMeters;
        maxN = pct(ns, 0.90) + padMeters;
    }

    double spanE = maxE - minE;
    double spanN = maxN - minN;
    if (outSpanEM) *outSpanEM = spanE;
    if (outSpanNM) *outSpanNM = spanN;

    if (spanE > maxSpanMeters || spanN > maxSpanMeters) {
        if (!clampToCap) {
            std::ostringstream ss;
            ss << "Scene bbox (" << (int)spanE << "m x " << (int)spanN
               << "m) exceeds " << (int)maxSpanMeters << "m cap; refusing Overpass query.";
            outErr = ss.str();
            return false;
        }
        const double cE = (minE + maxE) * 0.5;
        const double cN = (minN + maxN) * 0.5;
        const double halfE = std::min(spanE, maxSpanMeters) * 0.5;
        const double halfN = std::min(spanN, maxSpanMeters) * 0.5;
        minE = cE - halfE; maxE = cE + halfE;
        minN = cN - halfN; maxN = cN + halfN;
        spanE = maxE - minE;
        spanN = maxN - minN;
        if (outSpanEM) *outSpanEM = spanE;
        if (outSpanNM) *outSpanNM = spanN;
        if (outWasClamped) *outWasClamped = true;
    }
    double altDummy = 0.0;
    osmEnuToWgs84(geo, minE, minN, 0.0, outSouth, outWest, altDummy);
    osmEnuToWgs84(geo, maxE, maxN, 0.0, outNorth, outEast, altDummy);
    return true;
}

std::string osmBuildOverpassQuery(double south, double west, double north, double east) {
    char buf[256];
    std::snprintf(
        buf, sizeof(buf),
        "[out:json][timeout:25];(way[\"building\"](%.6f,%.6f,%.6f,%.6f);"
        "relation[\"building\"](%.6f,%.6f,%.6f,%.6f););out geom tags;",
        south, west, north, east, south, west, north, east);
    return std::string(buf);
}

bool osmWgs84ToSplatLocal(
    const Recon360Geo& geo,
    const Vec3d& splatCenter,
    SplatUpAxis splatAxis,
    double lat, double lon, double enuZ,
    double& outX, double& outY, double& outZ) {
    if (!geo.ok || !(geo.scale > 0.0)) return false;
    double invR[3][3];
    if (!invert3x3(geo.R, invR)) return false;
    double ex = 0.0, ey = 0.0, ez = 0.0;
    osmWgs84ToEnu(geo, lat, lon, geo.originAlt + enuZ, ex, ey, ez);
    const double dx = (ex - geo.t[0]) / geo.scale;
    const double dy = (ey - geo.t[1]) / geo.scale;
    const double dz = (ez - geo.t[2]) / geo.scale;
    const Vec3d pZUp(
        invR[0][0] * dx + invR[0][1] * dy + invR[0][2] * dz,
        invR[1][0] * dx + invR[1][1] * dy + invR[1][2] * dz,
        invR[2][0] * dx + invR[2][1] * dy + invR[2][2] * dz);
    const Vec3d pAx = reorientPoint(pZUp, SplatUpAxis::ZUp, splatAxis);
    outX = pAx.x - splatCenter.x;
    outY = pAx.y - splatCenter.y;
    outZ = pAx.z - splatCenter.z;
    return true;
}

bool osmSplatLocalToWgs84(
    const Recon360Geo& geo,
    const Vec3d& splatCenter,
    SplatUpAxis splatAxis,
    double lx, double ly, double lz,
    double& outLat, double& outLon, double& outAlt) {
    if (!geo.ok || !(geo.scale > 0.0)) return false;
    const Vec3d pZUp = reorientPoint(
        Vec3d(lx + splatCenter.x, ly + splatCenter.y, lz + splatCenter.z),
        splatAxis, SplatUpAxis::ZUp);
    const double ex = geo.scale * (geo.R[0][0] * pZUp.x + geo.R[0][1] * pZUp.y + geo.R[0][2] * pZUp.z) + geo.t[0];
    const double ey = geo.scale * (geo.R[1][0] * pZUp.x + geo.R[1][1] * pZUp.y + geo.R[1][2] * pZUp.z) + geo.t[1];
    const double ez = geo.scale * (geo.R[2][0] * pZUp.x + geo.R[2][1] * pZUp.y + geo.R[2][2] * pZUp.z) + geo.t[2];
    osmEnuToWgs84(geo, ex, ey, ez, outLat, outLon, outAlt);
    return true;
}

bool osmParseOverpassResponse(
    const std::string& jsonStr,
    OsmSceneData& out,
    std::string& outErr,
    size_t maxBytes,
    size_t maxFeatures) {
    out = OsmSceneData{};
    if (jsonStr.size() > maxBytes) {
        outErr = "Overpass response exceeds size cap.";
        return false;
    }
    json root;
    try {
        root = json::parse(jsonStr);
    } catch (const std::exception& e) {
        outErr = std::string("Invalid Overpass JSON: ") + e.what();
        return false;
    }
    if (!root.is_object() || !root.contains("elements") || !root["elements"].is_array()) {
        outErr = "Overpass JSON missing elements array.";
        return false;
    }

    auto extractTags = [](const json& tags, OsmBuilding& b) {
        if (!tags.is_object()) return;
        if (tags.contains("name") && tags["name"].is_string())
            b.name = truncTag(tags["name"].get<std::string>());
        if (tags.contains("building") && tags["building"].is_string())
            b.buildingType = truncTag(tags["building"].get<std::string>());
        std::string street = (tags.contains("addr:street") && tags["addr:street"].is_string())
                                 ? truncTag(tags["addr:street"].get<std::string>()) : "";
        std::string num = (tags.contains("addr:housenumber") && tags["addr:housenumber"].is_string())
                              ? truncTag(tags["addr:housenumber"].get<std::string>(), 32) : "";
        if (!num.empty() && !street.empty()) b.addr = num + " " + street;
        else if (!street.empty()) b.addr = street;
        else if (!num.empty()) b.addr = num;

        if (tags.contains("building:levels") && tags["building:levels"].is_string()) {
            double lv = std::strtod(tags["building:levels"].get<std::string>().c_str(), nullptr);
            if (std::isfinite(lv) && lv > 0.0 && lv <= 200.0) b.levels = (int)std::lround(lv);
        }
        float defH = (b.levels > 0) ? (float)b.levels * 3.0f : 6.0f;
        if (tags.contains("height") && tags["height"].is_string())
            b.heightM = parseHeightMeters(tags["height"].get<std::string>(), defH);
        else
            b.heightM = defH;
    };

    auto parseGeomArray = [](const json& geom, std::vector<OsmBuilding::LatLon>& pts) {
        if (!geom.is_array()) return;
        pts.reserve(std::min<size_t>(geom.size(), 2048));
        for (const auto& node : geom) {
            if (pts.size() >= 2048) break;
            if (!node.is_object()) continue;
            if (!node.contains("lat") || !node.contains("lon")) continue;
            if (!node["lat"].is_number() || !node["lon"].is_number()) continue;
            double la = node["lat"].get<double>();
            double lo = node["lon"].get<double>();
            if (std::isfinite(la) && std::isfinite(lo) && la >= -90.0 && la <= 90.0 && lo >= -180.0 && lo <= 180.0)
                pts.push_back({la, lo});
        }
    };

    for (const auto& el : root["elements"]) {
        if (out.buildings.size() >= maxFeatures) break;
        if (!el.is_object()) continue;
        std::string type = el.value("type", "");
        if (!el.contains("tags") || !el["tags"].is_object() || !el["tags"].contains("building")) continue;

        OsmBuilding b;
        b.id = el.value("id", (uint64_t)0);
        extractTags(el["tags"], b);
        if (type == "way" && el.contains("geometry")) {
            parseGeomArray(el["geometry"], b.footprint);
        } else if (type == "relation" && el.contains("members") && el["members"].is_array()) {
            for (const auto& mem : el["members"]) {
                if (!mem.is_object()) continue;
                if (mem.value("role", "") == "outer" && mem.contains("geometry")) {
                    parseGeomArray(mem["geometry"], b.footprint);
                    if (b.footprint.size() >= 3) break;
                }
            }
        }
        if (b.footprint.size() >= 3) out.buildings.push_back(std::move(b));
    }
    out.ok = true;
    return true;
}

bool osmSaveCache(const std::string& cachePath, const OsmSceneData& data, std::string& outErr) {
    try {
        json j;
        j["version"] = 1;
        j["bbox"] = {data.south, data.west, data.north, data.east};
        json arr = json::array();
        for (const auto& b : data.buildings) {
            json jb;
            jb["id"] = b.id;
            if (!b.name.empty()) jb["name"] = b.name;
            if (!b.buildingType.empty()) jb["building"] = b.buildingType;
            if (!b.addr.empty()) jb["addr"] = b.addr;
            jb["heightM"] = b.heightM;
            jb["levels"] = b.levels;
            json fp = json::array();
            for (const auto& p : b.footprint) fp.push_back({p.lat, p.lon});
            jb["footprint"] = std::move(fp);
            arr.push_back(std::move(jb));
        }
        j["buildings"] = std::move(arr);
        const std::string tmp = cachePath + ".tmp";
        std::ofstream f(tmp, std::ios::binary);
        if (!f.is_open()) { outErr = "Cannot write OSM cache: " + cachePath; return false; }
        f << j.dump(2);
        f.close();
        if (!f) { outErr = "Failed flushing OSM cache."; return false; }
        std::error_code ec;
        fs::rename(fs::u8path(tmp), fs::u8path(cachePath), ec);
        if (ec) {
            fs::remove(fs::u8path(cachePath), ec);
            fs::rename(fs::u8path(tmp), fs::u8path(cachePath), ec);
            if (ec) { outErr = ec.message(); return false; }
        }
        return true;
    } catch (const std::exception& e) {
        outErr = e.what();
        return false;
    }
}

bool osmLoadCache(const std::string& cachePath, OsmSceneData& out) {
    out = OsmSceneData{};
    try {
        std::error_code ec;
        const uintmax_t fsize = fs::file_size(fs::u8path(cachePath), ec);
        if (ec || fsize > 20u * 1024u * 1024u) return false;
        std::ifstream f(cachePath, std::ios::binary);
        if (!f.is_open()) return false;
        json j = json::parse(f);
        if (!j.is_object() || j.value("version", 0) != 1 || !j.contains("buildings") || !j["buildings"].is_array())
            return false;
        if (j.contains("bbox") && j["bbox"].is_array() && j["bbox"].size() == 4) {
            out.south = j["bbox"][0].get<double>();
            out.west  = j["bbox"][1].get<double>();
            out.north = j["bbox"][2].get<double>();
            out.east  = j["bbox"][3].get<double>();
        }
        for (const auto& jb : j["buildings"]) {
            if (out.buildings.size() >= 5000u) break;
            if (!jb.is_object() || !jb.contains("footprint") || !jb["footprint"].is_array()) continue;
            OsmBuilding b;
            b.id = jb.value("id", (uint64_t)0);
            b.name = truncTag(jb.value("name", std::string()));
            b.buildingType = truncTag(jb.value("building", std::string()));
            b.addr = truncTag(jb.value("addr", std::string()));
            b.heightM = std::clamp(jb.value("heightM", 6.0f), 0.5f, 1500.0f);
            b.levels = std::clamp(jb.value("levels", 0), 0, 200);
            for (const auto& pt : jb["footprint"]) {
                if (b.footprint.size() >= 2048u) break;
                if (pt.is_array() && pt.size() == 2 && pt[0].is_number() && pt[1].is_number())
                    b.footprint.push_back({pt[0].get<double>(), pt[1].get<double>()});
            }
            if (b.footprint.size() >= 3) out.buildings.push_back(std::move(b));
        }
        out.ok = true;
        return true;
    } catch (...) {
        return false;
    }
}

std::string osmExtractHttpsHost(const std::string& url) {
    const std::string prefix = "https://";
    if (url.size() <= prefix.size()) return "";
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower((unsigned char)url[i]) != prefix[i]) return "";
    }
    size_t start = prefix.size();
    size_t end = url.find_first_of(":/?#", start);
    if (end == std::string::npos) end = url.size();
    return toLowerAscii(url.substr(start, end - start));
}

bool osmIsAllowedHost(const std::string& host, const std::string& configuredHost) {
    const std::string h = toLowerAscii(host);
    if (h.empty()) return false;
    if (!configuredHost.empty() && h == toLowerAscii(configuredHost)) return true;
    static const char* kAllow[] = {
        "overpass-api.de",
        "lz4.overpass-api.de",
        "z.overpass-api.de",
        "overpass.kumi.systems",
        "maps.mail.ru",
    };
    for (const char* a : kAllow) {
        if (h == a) return true;
    }
    return false;
}

bool osmFetchOverpassHttps(
    const std::string& endpointUrl,
    const std::string& query,
    const std::string& appVersion,
    int& outHttpStatus,
    std::string& outBody,
    std::string& outErr,
    size_t maxBytes) {
    outHttpStatus = 0;
    outBody.clear();
    const std::string cfgHost = osmExtractHttpsHost(endpointUrl);
    if (cfgHost.empty()) {
        outErr = "Only HTTPS Overpass endpoints are allowed.";
        return false;
    }
    if (!osmIsAllowedHost(cfgHost)) {
        outErr = "Overpass host '" + cfgHost + "' is not on the HTTPS allow-list.";
        return false;
    }

#ifdef _WIN32
    auto widen = [](const std::string& s) -> std::wstring {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
        return w;
    };

    const std::wstring ua = widen("PointForge/" + (appVersion.empty() ? std::string("1.0") : appVersion));
    HINTERNET hSession = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { outErr = "WinHttpOpen failed."; return false; }

    WinHttpSetTimeouts(hSession, 10000, 10000, 15000, 30000);

    std::wstring wUrl = widen(endpointUrl);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256] = {}, pathBuf[1024] = {};
    uc.lpszHostName = hostBuf; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = pathBuf;  uc.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(wUrl.c_str(), (DWORD)wUrl.size(), 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) {
        WinHttpCloseHandle(hSession);
        outErr = "Invalid HTTPS Overpass URL.";
        return false;
    }

    HINTERNET hConnect = WinHttpConnect(hSession, uc.lpszHostName, uc.nPort, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); outErr = "WinHttpConnect failed."; return false; }

    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"POST", uc.lpszUrlPath, nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq) {
        WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
        outErr = "WinHttpOpenRequest failed.";
        return false;
    }

    // Disable automatic redirects so we can enforce HTTPS + allow-list on any redirect target.
    DWORD redirPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redirPolicy, sizeof(redirPolicy));

    const std::string postData = "data=" + urlEncodeForm(query);
    const wchar_t* hdrs = L"Content-Type: application/x-www-form-urlencoded\r\nAccept: application/json\r\n";
    BOOL ok = WinHttpSendRequest(hReq, hdrs, (DWORD)-1L, (LPVOID)postData.data(), (DWORD)postData.size(), (DWORD)postData.size(), 0);
    if (ok) ok = WinHttpReceiveResponse(hReq, nullptr);

    if (!ok) {
        DWORD errCode = GetLastError();
        WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
        outErr = "Overpass request failed (WinHTTP error " + std::to_string(errCode) + ").";
        return false;
    }

    DWORD status = 0, statusSize = sizeof(status);
    WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX);
    outHttpStatus = (int)status;

    if (status == 429) {
        WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
        outErr = "Overpass rate limit (HTTP 429). Wait at least 1 minute before retrying.";
        return false;
    }
    if (status == 504) {
        WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
        outErr = "Overpass gateway timeout (HTTP 504). Try again later or use a smaller scene.";
        return false;
    }
    if (status < 200 || status >= 300) {
        WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
        outErr = "Overpass HTTP error " + std::to_string(status) + ".";
        return false;
    }

    char buf[16384];
    DWORD avail = 0;
    while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0) {
        DWORD toRead = std::min<DWORD>(avail, sizeof(buf));
        DWORD readBytes = 0;
        if (!WinHttpReadData(hReq, buf, toRead, &readBytes) || readBytes == 0) break;
        if (outBody.size() + readBytes > maxBytes) {
            WinHttpCloseHandle(hReq); WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession);
            outErr = "Overpass response exceeded 20 MB cap.";
            outBody.clear();
            return false;
        }
        outBody.append(buf, readBytes);
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return true;
#else
    (void)query; (void)appVersion; (void)maxBytes;
    outErr = "HTTPS Overpass fetch requires Windows WinHTTP.";
    return false;
#endif
}

} // namespace pf
