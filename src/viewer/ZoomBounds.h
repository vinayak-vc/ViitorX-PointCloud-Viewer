#pragma once

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>

namespace pf {

// Keep the camera within maxFactor * extent of the robust scene centre so
// zooming out or flying away cannot push the scene past the far plane.
inline glm::vec3 clampZoomCamera(const glm::vec3& pos, const glm::vec3& centre,
                                 float extent, float maxFactor = 3.0f,
                                 bool* outClamped = nullptr) {
    if (outClamped) *outClamped = false;
    if (!(extent > 0.0f) || !(maxFactor > 0.0f)) return pos;
    const float maxDist = std::max(0.5f, extent * maxFactor);
    const glm::vec3 d = pos - centre;
    const float len = glm::length(d);
    if (len <= maxDist || len < 1e-6f) return pos;
    if (outClamped) *outClamped = true;
    return centre + (d / len) * maxDist;
}

// Scale farZ with distance to the scene centre and keep nearZ/farZ ratio safe
// for 24-bit depth precision.
inline void computeAdaptiveClipPlanes(const glm::vec3& pos, const glm::vec3& centre,
                                      float extent, float& outNearZ, float& outFarZ) {
    const float ext = std::max(0.5f, extent);
    const float dist = glm::length(pos - centre);
    outFarZ = std::max(ext * 8.0f, dist + ext * 2.0f);
    outNearZ = std::max(ext / 20000.0f, outFarZ / 200000.0f);
}

// Slab intersection between ray (ro + t * rd) and AABB [boxMin, boxMax].
// Returns true if the ray intersects the box at any t >= 0 (tNear may be < 0
// when ro is inside the box).
inline bool rayBoxIntersect(const glm::vec3& ro, const glm::vec3& rd,
                            const glm::vec3& boxMin, const glm::vec3& boxMax,
                            float& outTNear, float& outTFar) {
    float tmin = -1e30f;
    float tmax =  1e30f;
    for (int i = 0; i < 3; ++i) {
        if (std::fabs(rd[i]) < 1e-8f) {
            if (ro[i] < boxMin[i] || ro[i] > boxMax[i]) return false;
        } else {
            const float invD = 1.0f / rd[i];
            float t0 = (boxMin[i] - ro[i]) * invD;
            float t1 = (boxMax[i] - ro[i]) * invD;
            if (t0 > t1) std::swap(t0, t1);
            tmin = std::max(tmin, t0);
            tmax = std::min(tmax, t1);
            if (tmin > tmax) return false;
        }
    }
    if (tmax < 0.0f) return false;
    outTNear = tmin;
    outTFar = tmax;
    return true;
}

// Compute the next camera position for a no-depth-hit mouse wheel zoom (sky or
// gap between splats):
// - Zoom out (dz < 0): bounded refDist <= extent, clamped to 3x extent from centre.
// - Zoom in  (dz > 0): bounded step <= 5% of extent, never exits the robust
//   scene box if already inside, and dollies toward the entry point if outside.
inline glm::vec3 noHitZoomStep(const glm::vec3& camPos, const glm::vec3& rd,
                               const glm::vec3& pivot,
                               const glm::vec3& boxMin, const glm::vec3& boxMax,
                               const glm::vec3& sceneCentre, float sceneExtent,
                               float dz, bool* outHitLimit = nullptr) {
    if (outHitLimit) *outHitLimit = false;
    const float ext = std::max(0.5f, sceneExtent);
    const float stepFrac = 1.0f - std::pow(0.85f, dz);
    const float rawRef = glm::length(camPos - pivot);

    if (dz < 0.0f) {
        const float refDist = std::clamp(rawRef, ext * 0.02f, ext);
        const float step = refDist * stepFrac; // negative
        const glm::vec3 nextPos = camPos + rd * step;
        return clampZoomCamera(nextPos, sceneCentre, ext, 3.0f, outHitLimit);
    }

    const float refDist = std::max(rawRef, ext * 0.02f);
    float step = std::min(refDist * stepFrac, ext * 0.05f);

    const bool insideBox =
        camPos.x >= boxMin.x && camPos.x <= boxMax.x &&
        camPos.y >= boxMin.y && camPos.y <= boxMax.y &&
        camPos.z >= boxMin.z && camPos.z <= boxMax.z;

    float tNear = 0.0f, tFar = 0.0f;
    if (rayBoxIntersect(camPos, rd, boxMin, boxMax, tNear, tFar)) {
        if (insideBox) {
            const float margin = ext * 0.01f;
            const float maxAdvance = std::max(0.0f, tFar - margin);
            if (step > maxAdvance) {
                step = maxAdvance;
                if (outHitLimit) *outHitLimit = true;
            }
        } else if (tNear > 0.0f) {
            step = std::min(step, tNear);
        }
    } else if (!insideBox) {
        // Looking away from the scene while outside: do not fly further into void.
        if (outHitLimit) *outHitLimit = true;
        return camPos;
    }

    return clampZoomCamera(camPos + rd * step, sceneCentre, ext, 3.0f);
}

} // namespace pf
