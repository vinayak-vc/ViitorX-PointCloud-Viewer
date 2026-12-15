#pragma once
#include "io/SplatReader.h"
#include "viewer/Recon360.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pf {

struct OsmBuilding {
    uint64_t id = 0;
    std::string name;
    std::string buildingType; // e.g. "apartments", "commercial", "yes"
    std::string addr;
    float heightM = 6.0f;
    int levels = 0;
    // Footprint vertices in WGS84 (lat, lon)
    struct LatLon { double lat = 0.0, lon = 0.0; };
    std::vector<LatLon> footprint;
};

struct OsmSceneData {
    bool ok = false;
    double south = 0.0, west = 0.0, north = 0.0, east = 0.0;
    std::vector<OsmBuilding> buildings;
};

// Computes WGS84 bounding box from capture-camera centres (preferred) or p10..p90
// opaque splat bounds (fallback) -> ENU -> lat/lon, padded by padMeters.
// Refuses areas larger than maxSpanMeters x maxSpanMeters unless clampToCap is true.
bool osmComputeSceneBboxWgs84(
    const Recon360Geo& geo,
    const SplatCloudData& splats,
    SplatUpAxis splatAxis,
    double& outSouth, double& outWest, double& outNorth, double& outEast,
    std::string& outErr,
    double padMeters = 150.0,
    double maxSpanMeters = 2000.0,
    const Recon360CameraPath* capturePath = nullptr,
    bool clampToCap = false,
    double* outSpanEM = nullptr,
    double* outSpanNM = nullptr,
    bool* outWasClamped = nullptr);

// Builds an Overpass QL query strictly from numeric bbox bounds (no user string interpolation).
std::string osmBuildOverpassQuery(double south, double west, double north, double east);

// Converts WGS84 (lat, lon, alt) -> local ENU (m) relative to geo origin.
void osmWgs84ToEnu(const Recon360Geo& geo, double lat, double lon, double alt,
                    double& outE, double& outN, double& outU);

// Converts ENU (m) -> WGS84 (lat, lon, alt) relative to geo origin.
void osmEnuToWgs84(const Recon360Geo& geo, double e, double n, double u,
                    double& outLat, double& outLon, double& outAlt);

// Estimates ground ENU Z (p5 of ENU-up over opaque splats).
double osmEstimateGroundEnuZ(const Recon360Geo& geo, const SplatCloudData& splats, SplatUpAxis splatAxis);

// Projects WGS84 (lat, lon) at enuZ -> splat local centred coordinates (pre-modelRot, pre-worldOffset).
bool osmWgs84ToSplatLocal(
    const Recon360Geo& geo,
    const Vec3d& splatCenter,
    SplatUpAxis splatAxis,
    double lat, double lon, double enuZ,
    double& outX, double& outY, double& outZ);

// Inverse of osmWgs84ToSplatLocal: splat local centred coordinates -> WGS84 (lat, lon, alt).
bool osmSplatLocalToWgs84(
    const Recon360Geo& geo,
    const Vec3d& splatCenter,
    SplatUpAxis splatAxis,
    double lx, double ly, double lz,
    double& outLat, double& outLon, double& outAlt);

// Parses Overpass JSON untrusted response with strict bounds checks.
bool osmParseOverpassResponse(
    const std::string& jsonStr,
    OsmSceneData& out,
    std::string& outErr,
    size_t maxBytes = 20u * 1024u * 1024u,
    size_t maxFeatures = 5000u);

// Disk cache (<ply>.osm.json).
bool osmSaveCache(const std::string& cachePath, const OsmSceneData& data, std::string& outErr);
bool osmLoadCache(const std::string& cachePath, OsmSceneData& out);

// Extracts host from URL; returns empty string if not valid https:// URL.
std::string osmExtractHttpsHost(const std::string& url);

// Checks whether host is on the Overpass allow-list (or matches configured endpoint host).
bool osmIsAllowedHost(const std::string& host, const std::string& configuredHost = "");

// HTTPS-only POST/GET to Overpass API via WinHTTP (worker-thread safe).
// Enforces HTTPS, allow-listed redirects, generic User-Agent "PointForge/<ver>", timeouts, and 20 MB cap.
bool osmFetchOverpassHttps(
    const std::string& endpointUrl,
    const std::string& query,
    const std::string& appVersion,
    int& outHttpStatus,
    std::string& outBody,
    std::string& outErr,
    size_t maxBytes = 20u * 1024u * 1024u);

} // namespace pf
