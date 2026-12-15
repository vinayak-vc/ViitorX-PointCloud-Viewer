#pragma once
// Auto-vendored copies of shaders/point.vert and shaders/point.frag, embedded so
// the standalone viewer needs no external shaders/ folder. Keep in sync with the
// files under shaders/ (the source of truth for editing).
namespace pf {

inline const char* kPointVertSrc = R"GLSL(#version 330 core

// Per-vertex: position is relative to the octree cube centre (kept in float for
// GPU precision; the centre is re-added on the CPU side via the view matrix).
layout(location = 0) in vec3  inPos;
layout(location = 1) in vec3  inColor;
layout(location = 2) in float inIntensity;   // normalised 0..1 (from uint16)
layout(location = 3) in float inClass;       // ASPRS class code 0..255

uniform mat4  uMVP;
uniform float uPointSize;    // base size in pixels
uniform float uAttenuation;  // 0 = constant pixel size, 1 = perspective attenuation
uniform float uViewportH;    // viewport height in pixels (for attenuation)

out vec3  vColor;
out vec3  vWorldPos;
out float vIntensity;
out float vClass;

void main() {
    vec4 clip = uMVP * vec4(inPos, 1.0);
    gl_Position = clip;

    float size = uPointSize;
    if (uAttenuation > 0.5 && clip.w > 0.0) {
        // larger when near, smaller when far
        size = uPointSize * (uViewportH * 0.001) / clip.w;
    }
    gl_PointSize = clamp(size, 1.0, 64.0);

    vColor = inColor;
    vWorldPos = inPos;
    vIntensity = inIntensity;
    vClass = inClass;
}
)GLSL";

inline const char* kPointFragSrc = R"GLSL(#version 330 core

in vec3  vColor;
in vec3  vWorldPos;
in float vIntensity;
in float vClass;
out vec4 fragColor;

uniform int  uRound;      // 1 = draw circular points, 0 = square
uniform int  uColorMode;  // 0 True, 1 Elevation, 2 Solid, 3 Intensity, 4 Classification
uniform vec2 uZBounds;    // For elevation (minZ, maxZ) relative to center
uniform vec3 uSolidColor; // For solid color mode

uniform vec3 uClipMin;    // For clipping planes
uniform vec3 uClipMax;

// Simple colormap (Turbo-like)
vec3 turbo(float x) {
    x = clamp(x, 0.0, 1.0);
    vec4 k = vec4(0.13, 0.99, 0.97, -0.49);
    vec4 c = vec4(
        3.24 * x - 2.15,
        -5.5 * x * x + 6.32 * x - 0.72,
        -4.5 * x * x + 1.25 * x + 0.88,
        1.0
    );
    // Approximation for a nice jet/turbo map
    return clamp(vec3(c.x, c.y, c.z), 0.0, 1.0);
}

// ASPRS LAS classification palette (common codes; others -> yellowish).
vec3 classColor(float c) {
    int k = int(c + 0.5);
    if (k == 2) return vec3(0.55, 0.35, 0.17); // ground
    if (k == 3) return vec3(0.30, 0.70, 0.25); // low vegetation
    if (k == 4) return vec3(0.20, 0.55, 0.18); // medium vegetation
    if (k == 5) return vec3(0.10, 0.40, 0.12); // high vegetation
    if (k == 6) return vec3(0.85, 0.20, 0.20); // building
    if (k == 7) return vec3(1.00, 0.40, 0.70); // low point / noise
    if (k == 9) return vec3(0.20, 0.45, 0.95); // water
    if (k == 1) return vec3(0.70, 0.70, 0.70); // unclassified
    if (k == 0) return vec3(0.50, 0.50, 0.50); // created, never classified
    return vec3(0.90, 0.80, 0.30);             // other
}

void main() {
    // Clipping planes
    if (vWorldPos.x < uClipMin.x || vWorldPos.x > uClipMax.x ||
        vWorldPos.y < uClipMin.y || vWorldPos.y > uClipMax.y ||
        vWorldPos.z < uClipMin.z || vWorldPos.z > uClipMax.z) {
        discard;
    }

    if (uRound == 1) {
        vec2 c = gl_PointCoord * 2.0 - 1.0;
        if (dot(c, c) > 1.0) discard;
    }

    vec3 outColor = vColor;
    if (uColorMode == 1) {
        float z = vWorldPos.z;
        float range = uZBounds.y - uZBounds.x;
        float t = range > 0.001 ? (z - uZBounds.x) / range : 0.5;
        outColor = turbo(t);
    } else if (uColorMode == 2) {
        outColor = uSolidColor;
    } else if (uColorMode == 3) {
        outColor = turbo(vIntensity);
    } else if (uColorMode == 4) {
        outColor = classColor(vClass);
    }

    fragColor = vec4(outColor, 1.0);
}
)GLSL";

// ---- Post-process: fullscreen triangle + Eye-Dome Lighting -----------------
// One pass that copies the offscreen colour buffer to the screen and, when
// uEdlOn, darkens depth discontinuities for much better depth perception on
// uncoloured clouds. No vertex buffer needed (gl_VertexID fullscreen triangle).
inline const char* kEdlVertSrc = R"GLSL(#version 330 core
out vec2 vUv;
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    vUv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

inline const char* kEdlFragSrc = R"GLSL(#version 330 core
in vec2 vUv;
out vec4 fragColor;

uniform sampler2D uColor;
uniform sampler2D uDepth;
uniform vec2  uTexel;     // 1/width, 1/height
uniform float uStrength;  // EDL darkening strength
uniform float uRadius;    // neighbour sample distance in pixels
uniform int   uEdlOn;

void main() {
    vec3 c = texture(uColor, vUv).rgb;
    if (uEdlOn == 0) { fragColor = vec4(c, 1.0); return; }

    float d = texture(uDepth, vUv).r;
    if (d >= 1.0) { fragColor = vec4(c, 1.0); return; } // background

    // Sum positive depth differences to 4 neighbours -> response at silhouettes.
    vec2 o[4] = vec2[4](vec2(1,0), vec2(-1,0), vec2(0,1), vec2(0,-1));
    float sum = 0.0;
    for (int i = 0; i < 4; ++i) {
        float dn = texture(uDepth, vUv + o[i] * uTexel * uRadius).r;
        sum += max(0.0, d - dn);
    }
    float response = sum * 0.25;
    float shade = exp(-uStrength * response * 4000.0);
    fragColor = vec4(c * shade, 1.0);
}
)GLSL";

// ---- Measurement polyline: flat-colour lines + point markers, drawn as real
// scene geometry (into the same offscreen FBO the point cloud renders to) so
// it's captured by the web-remote video stream, not just an ImGui overlay
// only the PC's own screen would see.
inline const char* kLineVertSrc = R"GLSL(#version 330 core
layout(location = 0) in vec3 inPos;
uniform mat4 uMVP;
void main() {
    gl_Position = uMVP * vec4(inPos, 1.0);
    gl_PointSize = 8.0;
}
)GLSL";

inline const char* kLineFragSrc = R"GLSL(#version 330 core
out vec4 fragColor;
uniform vec3 uColor;
uniform float uAlpha;
void main() {
    fragColor = vec4(uColor, uAlpha);
}
)GLSL";

// ---- 3D Gaussian Splatting Shaders -----------------------------------------
inline const char* kSplatVertSrc = R"GLSL(#version 330 core
layout(location = 0) in vec2 inQuadCorner;

// Splat records: 4 RGBA32F texels per splat (see SplatRenderer::upload).
uniform samplerBuffer uData;
// Back-to-front draw order: one uint per draw slot.
uniform usamplerBuffer uIdx;

uniform mat4 uProj;
uniform mat4 uView;
uniform vec2 uViewportSize;
uniform float uMinPx;   // LOD: cull splats whose 3-sigma radius is below this (px); 0 = off
uniform float uNearCull; // splats closer than this to the eye (scene units) are skipped
uniform float uMinOpacity; // vertex-stage opacity floor (0 = off; >0 for depth pass)
uniform usamplerBuffer uFlags;
uniform int uHasFlags;
uniform vec3 uClipMin;
uniform vec3 uClipMax;

out vec3 vColor;
out float vOpacity;
out vec3 vConic;
out vec2 vCoord;
out float vSelected;

// Rotation matrix from quaternion (w,x,y,z). GLSL mat3(...) takes COLUMNS, so
// each column below is a column of the standard R (R[row][col]). Passing rows
// would produce R^T and orient every anisotropic splat incorrectly.
mat3 quaternionToRotation(vec4 q) {
    float w = q.x, x = q.y, y = q.z, z = q.w;
    return mat3(
        1.0 - 2.0*(y*y + z*z), 2.0*(x*y + w*z),     2.0*(x*z - w*y),     // column 0
        2.0*(x*y - w*z),     1.0 - 2.0*(x*x + z*z), 2.0*(y*z + w*x),     // column 1
        2.0*(x*z + w*y),     2.0*(y*z - w*x),     1.0 - 2.0*(x*x + y*y)  // column 2
    );
}

void main() {
    // Fetch this instance's splat via the sorted index.
    uint sid = texelFetch(uIdx, gl_InstanceID).r;
    int base = int(sid) * 4;
    vec4 t0 = texelFetch(uData, base);
    vec4 t1 = texelFetch(uData, base + 1);
    vec4 t2 = texelFetch(uData, base + 2);
    vec4 t3 = texelFetch(uData, base + 3);
    vec3 inPos     = t0.xyz;
    float inOpacity = t0.w;
    vec3 inScale   = t1.xyz;
    vec4 inRot     = t2;       // w, x, y, z
    vec3 inColor   = t3.xyz;

    vColor = inColor;
    vOpacity = inOpacity;
    vSelected = (uHasFlags != 0 && (texelFetch(uFlags, int(sid)).r & 1u) != 0u) ? 1.0 : 0.0;

    if (any(lessThan(inPos, uClipMin)) || any(greaterThan(inPos, uClipMax))) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }

    // Splats that can never reach 1/255 alpha (or depth-pass cutoff) contribute nothing.
    if (inOpacity < max(1.0 / 255.0, uMinOpacity)) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }

    vec4 camPos = uView * vec4(inPos, 1.0);
    // Cull splats behind or too close to the eye. Near-eye splats have a
    // J ~ 1/z footprint that covers the whole screen (the "big colour" blob).
    // The distance is a uniform: 3DGS scenes come in arbitrary units (COLMAP),
    // so a fixed 0.2 could be metres of street and hide everything nearby.
    if (camPos.z >= -uNearCull) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }

    // Screen-size LOD against the CURRENT camera (the draw list may lag it).
    // Same metric as the CPU pre-cull: 3 * max(scale) projected, no dilation.
    float focalLod = uProj[1][1] * uViewportSize.y * 0.5;
    float boundPx = 3.0 * max(inScale.x, max(inScale.y, inScale.z)) * focalLod;
    if (uProj[3][3] < 0.5) boundPx /= -camPos.z;
    if (uMinPx > 0.0 && boundPx < uMinPx) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }

    mat3 R = quaternionToRotation(inRot);
    mat3 S = mat3(
        inScale.x, 0.0, 0.0,
        0.0, inScale.y, 0.0,
        0.0, 0.0, inScale.z
    );
    mat3 M = R * S;
    mat3 Sigma = M * transpose(M);

    mat3 W = mat3(uView);

    float focalX = uProj[0][0] * uViewportSize.x * 0.5;
    float focalY = uProj[1][1] * uViewportSize.y * 0.5;

    // Projection-aware Jacobian. Perspective (uProj[3][3] == 0) divides by depth;
    // orthographic (uProj[3][3] == 1) has no depth term, so the splat footprint
    // stays constant in world units instead of shrinking to a point.
    bool isOrtho = uProj[3][3] > 0.5;

    float z = camPos.z;
    float invZ = 1.0 / z;
    float invZ2 = invZ * invZ;

    mat3 J;
    if (isOrtho) {
        J = mat3(
            focalX, 0.0, 0.0,
            0.0, focalY, 0.0,
            0.0, 0.0, 0.0
        );
    } else {
        // Clamp the view-space x/z, y/z to ~1.3x the frustum half-extent (the
        // standard 3DGS trick). Keeps the Jacobian bounded for splats near the
        // edge of view, which would otherwise produce huge, wrong footprints.
        float limX = 1.3 / uProj[0][0];
        float limY = 1.3 / uProj[1][1];
        float tx = clamp(camPos.x * invZ, -limX, limX) * z;
        float ty = clamp(camPos.y * invZ, -limY, limY) * z;
        J = mat3(
            focalX * invZ, 0.0, 0.0,
            0.0, focalY * invZ, 0.0,
            -focalX * tx * invZ2, -focalY * ty * invZ2, 0.0
        );
    }

    // 2D covariance: Sigma' = J W Sigma W^T J^T. Here J and W are in true
    // (non-transposed) form, so A = J*W and cov2D = A Sigma A^T.
    mat3 T = J * W;
    mat3 cov2D_3 = T * Sigma * transpose(T);

    float covA = cov2D_3[0][0] + 0.3;
    float covB = cov2D_3[0][1];
    float covC = cov2D_3[1][1] + 0.3;

    float det = covA * covC - covB * covB;
    if (det <= 0.0) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }

    float invDet = 1.0 / det;
    vConic = vec3(covC * invDet, -covB * invDet, covA * invDet);

    // Visible extent in sigmas: 3 for opaque splats, less for faint ones (alpha =
    // opacity * exp(-0.5 d^2) drops below 1/255 at d = sqrt(2 ln(255 opacity))).
    float extent = min(3.0, sqrt(2.0 * log(max(255.0 * inOpacity, 1.0001))));
    // Tight quad: half-extents of the ellipse's bounding box per axis, instead
    // of a square of the largest radius. Thin splats cover far fewer pixels.
    vec2 halfPx = max(ceil(extent * sqrt(vec2(covA, covC))), vec2(1.0));
    // Giant footprints (camera inside or right against a splat) are dropped,
    // not clamped: clamping the quad cuts the Gaussian off at the quad edge and
    // shows as hard-edged rectangles. Limit: one viewport (larger side).
    if (max(halfPx.x, halfPx.y) > max(uViewportSize.x, uViewportSize.y)) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }

    vec4 clipPos = uProj * camPos;
    vec2 pointCenter = clipPos.xy / clipPos.w;
    // Frustum: skip quads entirely outside the screen (current camera).
    vec2 radiusNdc = halfPx * 2.0 / uViewportSize;
    if (any(greaterThan(abs(pointCenter), vec2(1.0) + radiusNdc))) {
        gl_Position = vec4(0.0, 0.0, 2.0, 1.0);
        return;
    }
    vec2 offset = inQuadCorner * radiusNdc;

    vCoord = inQuadCorner * halfPx;
    gl_Position = vec4(pointCenter + offset, clipPos.z / clipPos.w, 1.0);
}
)GLSL";

inline const char* kSplatFragSrc = R"GLSL(#version 330 core
in vec3 vColor;
in float vOpacity;
in vec3 vConic;
in vec2 vCoord;
in float vSelected;

uniform float uAlphaCutoff; // >0 for depth-only pass: discard fragments below cutoff

out vec4 fragColor;

void main() {
    float d2 = vConic.x * vCoord.x * vCoord.x + 2.0 * vConic.y * vCoord.x * vCoord.y + vConic.z * vCoord.y * vCoord.y;
    float power = -0.5 * d2;
    if (power > 0.0) discard;

    float alpha = min(0.99, vOpacity * exp(power));
    if (alpha < 1.0 / 255.0) discard;
    if (uAlphaCutoff > 0.0 && alpha < uAlphaCutoff) discard;

    vec3 col = (vSelected > 0.5) ? mix(vColor, vec3(1.0, 0.65, 0.10), 0.70) : vColor;
    fragColor = vec4(col * alpha, alpha);
}
)GLSL";

} // namespace pf
