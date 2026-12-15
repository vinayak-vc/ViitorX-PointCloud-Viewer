#include "viewer/SplatRenderer.h"
#include "viewer/EmbeddedShaders.h"
#include "common/Log.h"
#include <glm/gtc/packing.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace pf {

using SteadyClock = std::chrono::steady_clock;
static double msSince(SteadyClock::time_point t0) {
    return std::chrono::duration<double, std::milli>(SteadyClock::now() - t0).count();
}

// Order-preserving map float -> uint32 (flip sign bit for positives, invert all
// bits for negatives), so unsigned integer order matches float order.
static inline uint32_t floatToSortableKey(float f) {
    uint32_t u;
    std::memcpy(&u, &f, sizeof(u));
    return (u & 0x80000000u) ? ~u : (u | 0x80000000u);
}

SplatRenderer::SplatRenderer() = default;

SplatRenderer::~SplatRenderer() {
    clear();
}

void SplatRenderer::startWorker() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = false;
    }
    worker_ = std::thread(&SplatRenderer::workerLoop, this);
}

void SplatRenderer::stopWorker() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        stop_ = true;
        jobPending_ = false;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void SplatRenderer::waitForWorkerIdle() {
    std::unique_lock<std::mutex> lk(mtx_);
    jobPending_ = false;                       // cancel anything not yet started
    cv_.wait(lk, [this] { return !busy_; });   // let a running job finish
    resultReady_ = false;
}

void SplatRenderer::clear() {
    stopWorker();
    if (quadVbo_) { glDeleteBuffers(1, &quadVbo_); quadVbo_ = 0; }
    if (quadVao_) { glDeleteVertexArrays(1, &quadVao_); quadVao_ = 0; }
    if (dataTex_) { glDeleteTextures(1, &dataTex_); dataTex_ = 0; }
    if (idxTex_)  { glDeleteTextures(1, &idxTex_);  idxTex_ = 0; }
    if (flagsTex_){ glDeleteTextures(1, &flagsTex_);flagsTex_ = 0; }
    if (labelTex_){ glDeleteTextures(1, &labelTex_);labelTex_ = 0; }
    if (classStateTex_){ glDeleteTextures(1, &classStateTex_);classStateTex_ = 0; }
    if (shTex_)   { glDeleteTextures(1, &shTex_);   shTex_ = 0; }
    if (dataBuf_) { glDeleteBuffers(1, &dataBuf_); dataBuf_ = 0; }
    if (idxBuf_)  { glDeleteBuffers(1, &idxBuf_);  idxBuf_ = 0; }
    if (flagsBuf_){ glDeleteBuffers(1, &flagsBuf_);flagsBuf_ = 0; }
    if (labelBuf_){ glDeleteBuffers(1, &labelBuf_);labelBuf_ = 0; }
    if (classStateBuf_){ glDeleteBuffers(1, &classStateBuf_);classStateBuf_ = 0; }
    if (shBuf_)   { glDeleteBuffers(1, &shBuf_);   shBuf_ = 0; }
    hasFlags_ = false;
    hasLabels_ = false;
    hasClassState_ = false;
    hasSH_ = false;
    if (timerQ_[0]) { glDeleteQueries(2, timerQ_); timerQ_[0] = timerQ_[1] = 0; }
    timerInFlight_[0] = timerInFlight_[1] = false;
    positions_.clear();
    radii_.clear();
    opacities_.clear();
    mainIdx_.clear();
    fullOrder_.clear();
    workIdx_.clear();
    workerHasOrder_ = false;
    publishedFullOrder_ = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        resultIdx_.clear();
        resultReady_ = false;
    }
    count_ = 0;
    haveLastVP_ = false;
    initialized_ = false;
}

bool SplatRenderer::init() {
    if (initialized_) return true;

    if (!shader_.loadFromSource(kSplatVertSrc, kSplatFragSrc)) {
        logError("SplatRenderer: Failed to compile splat shaders");
        return false;
    }

    // Static 2D quad geometry (-1,-1) to (1,1); the only vertex attribute.
    static const float kQuadCorners[8] = {
        -1.0f, -1.0f,
         1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f,  1.0f
    };

    glGenVertexArrays(1, &quadVao_);
    glGenBuffers(1, &quadVbo_);
    glBindVertexArray(quadVao_);
    glBindBuffer(GL_ARRAY_BUFFER, quadVbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kQuadCorners), kQuadCorners, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void*)0);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    // Splat data + draw list as texture buffers (GL 3.1+, fine on 3.3 core).
    glGenBuffers(1, &dataBuf_);
    glGenTextures(1, &dataTex_);
    glGenBuffers(1, &idxBuf_);
    glGenTextures(1, &idxTex_);
    glGenBuffers(1, &flagsBuf_);
    glGenTextures(1, &flagsTex_);
    glGenBuffers(1, &labelBuf_);
    glGenTextures(1, &labelTex_);
    glGenBuffers(1, &classStateBuf_);
    glGenTextures(1, &classStateTex_);
    glGenBuffers(1, &shBuf_);
    glGenTextures(1, &shTex_);
    glGenQueries(2, timerQ_);

    startWorker();
    initialized_ = true;
    logInfo("SplatRenderer: Initialized GPU texture-buffer splatting with background sort + culling");
    return true;
}

void SplatRenderer::upload(const SplatCloudData& data) {
    if (!initialized_ && !init()) return;
    const auto uploadT0 = SteadyClock::now();

    if (data.splats.empty()) {
        clear();
        return;
    }

    // Stop the sort thread from reading the old arrays before we replace them.
    waitForWorkerIdle();
    workerHasOrder_ = false;
    publishedFullOrder_ = false;
    hasLabels_ = false;
    hasClassState_ = false;

    hasFlags_ = false;
    const size_t n = data.splats.size();
    positions_.resize(n);
    radii_.resize(n);
    opacities_.resize(n);

    // 4 texels (RGBA32F) per splat:
    //   t0 = (position.xyz, opacity)  t1 = (scale.xyz, 0)
    //   t2 = (rot w, x, y, z)         t3 = (colour.rgb, 0)
    // Positions are RELATIVE to the cloud centre for float precision; main.cpp
    // places the cloud with worldOffset = centre - sceneOrigin.
    std::vector<glm::vec4> texels(n * 4);
    for (size_t i = 0; i < n; ++i) {
        const auto& s = data.splats[i];
        glm::vec3 p((float)(s.position.x - data.center.x),
                    (float)(s.position.y - data.center.y),
                    (float)(s.position.z - data.center.z));
        positions_[i] = p;
        // 3 sigma bounding radius, used for frustum culling.
        radii_[i] = 3.0f * std::max((float)s.scale.x, std::max((float)s.scale.y, (float)s.scale.z));
        opacities_[i] = s.opacity;
        texels[i * 4 + 0] = glm::vec4(p, s.opacity);
        texels[i * 4 + 1] = glm::vec4(s.scale.x, s.scale.y, s.scale.z, 0.0f);
        texels[i * 4 + 2] = glm::vec4(s.quaternion[0], s.quaternion[1], s.quaternion[2], s.quaternion[3]);
        texels[i * 4 + 3] = glm::vec4(s.color[0], s.color[1], s.color[2], 0.0f);
    }

    glBindBuffer(GL_TEXTURE_BUFFER, dataBuf_);
    glBufferData(GL_TEXTURE_BUFFER, texels.size() * sizeof(glm::vec4), texels.data(), GL_STATIC_DRAW);
    glBindTexture(GL_TEXTURE_BUFFER, dataTex_);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32F, dataBuf_);

    // Draw list starts as every splat in load order until the first job completes.
    mainIdx_.resize(n);
    for (size_t i = 0; i < n; ++i) mainIdx_[i] = static_cast<uint32_t>(i);
    glBindBuffer(GL_TEXTURE_BUFFER, idxBuf_);
    glBufferData(GL_TEXTURE_BUFFER, n * sizeof(uint32_t), mainIdx_.data(), GL_DYNAMIC_DRAW);
    glBindTexture(GL_TEXTURE_BUFFER, idxTex_);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_R32UI, idxBuf_);

    // Upload SH rest coefficients as 12 x RGBA16F texels per splat (48 half-floats)
    // when available (e.g. 45 floats for degree 3).
    const size_t shLen = data.splats[0].sh_rest.size();
    if (shLen >= 9) {
        std::vector<uint16_t> shHalf(n * 48, 0);
        for (size_t i = 0; i < n; ++i) {
            const auto& sr = data.splats[i].sh_rest;
            const size_t copyN = std::min<size_t>(sr.size(), 45);
            uint16_t* dst = &shHalf[i * 48];
            for (size_t k = 0; k < copyN; ++k) dst[k] = glm::packHalf1x16(sr[k]);
        }
        glBindBuffer(GL_TEXTURE_BUFFER, shBuf_);
        glBufferData(GL_TEXTURE_BUFFER, shHalf.size() * sizeof(uint16_t), shHalf.data(), GL_STATIC_DRAW);
        glBindTexture(GL_TEXTURE_BUFFER, shTex_);
        glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA16F, shBuf_);
        hasSH_ = true;
    } else {
        hasSH_ = false;
    }

    glBindBuffer(GL_TEXTURE_BUFFER, 0);
    glBindTexture(GL_TEXTURE_BUFFER, 0);

    count_ = n;
    haveLastVP_ = false;   // force a job on the next draw

    timings_.uploadMs = msSince(uploadT0);
    logInfo("SplatRenderer: Uploaded " + std::to_string(count_) + " splats to GPU");
}

// Full back-to-front order for a view direction. Runs on the sort thread.
// Depth of splat p is dot(zAxis, p) + const, so only the view DIRECTION matters.
void SplatRenderer::sortFull(const glm::vec3& zAxis) {
    const size_t n = positions_.size();
    std::vector<uint32_t>& out = fullOrder_;
    out.resize(n);
    keys_.resize(n);
    keysTmp_.resize(n);
    idxTmp_.resize(n);

    // Ascending depth = farthest first: back-to-front for "over" compositing.
    for (size_t i = 0; i < n; ++i) {
        const glm::vec3& p = positions_[i];
        keys_[i] = floatToSortableKey(zAxis.x * p.x + zAxis.y * p.y + zAxis.z * p.z);
        out[i] = static_cast<uint32_t>(i);
    }

    // LSD radix sort, 4 passes x 8 bits. After an even number of passes the
    // result is back in `out`.
    for (int shift = 0; shift < 32; shift += 8) {
        size_t hist[256] = {0};
        for (size_t i = 0; i < n; ++i) hist[(keys_[i] >> shift) & 0xFFu]++;
        size_t sum = 0;
        for (int b = 0; b < 256; ++b) { size_t c = hist[b]; hist[b] = sum; sum += c; }
        for (size_t i = 0; i < n; ++i) {
            size_t dst = hist[(keys_[i] >> shift) & 0xFFu]++;
            keysTmp_[dst] = keys_[i];
            idxTmp_[dst] = out[i];
        }
        keys_.swap(keysTmp_);
        out.swap(idxTmp_);
    }

    workerDir_ = zAxis;
    workerHasOrder_ = true;
}

// Build the back-to-front draw list. Runs on the sort thread.
bool SplatRenderer::computeJob(const Job& job, std::vector<uint32_t>& out) {
    // Re-sort only when the view direction changed; otherwise reuse the order.
    bool resorted = false;
    if (!workerHasOrder_ || glm::dot(job.zAxis, workerDir_) <= 0.9999f) {
        sortFull(job.zAxis);
        resorted = true;
    }

    if (!job.cull) {
        // Full order: the vertex shader culls against the CURRENT camera, so a
        // list that lags the camera never drops on-screen splats.
        if (!resorted && publishedFullOrder_) return false;   // nothing new to upload
        out = fullOrder_;
        publishedFullOrder_ = true;
        return true;
    }
    publishedFullOrder_ = false;

    // Pre-cull: keep splats whose bounding sphere touches all six (guard-banded)
    // frustum planes AND whose projected radius is at least minPx. The planes
    // and minPx are deliberately generous (see draw()); the shader does the
    // exact test.
    out.clear();
    for (uint32_t i : fullOrder_) {
        const glm::vec3& p = positions_[i];
        const float r = radii_[i];

        bool inside = true;
        for (int k = 0; k < 6; ++k) {
            const glm::vec4& pl = job.planes[k];
            if (pl.x * p.x + pl.y * p.y + pl.z * p.z + pl.w < -r) { inside = false; break; }
        }
        if (!inside) continue;

        if (job.minPx > 0.0f) {
            // Projected radius in pixels. Ortho has no depth term.
            float px;
            if (job.ortho) {
                px = r * job.focalPx;
            } else {
                const float depth = -(job.depthRow.x * p.x + job.depthRow.y * p.y +
                                      job.depthRow.z * p.z + job.depthRow.w);
                px = (depth > 1e-4f) ? r * job.focalPx / depth : 1e30f;
            }
            if (px < job.minPx) continue;
        }
        out.push_back(i);
    }
    return true;
}

void SplatRenderer::workerLoop() {
    std::unique_lock<std::mutex> lk(mtx_);
    while (true) {
        cv_.wait(lk, [this] { return stop_ || jobPending_; });
        if (stop_) return;

        jobPending_ = false;
        busy_ = true;
        const Job job = job_;
        lk.unlock();

        const auto t0 = SteadyClock::now();
        const bool changed = computeJob(job, workIdx_);
        const double ms = msSince(t0);

        lk.lock();
        if (changed) {
            std::swap(resultIdx_, workIdx_);   // publish the finished draw list
            resultReady_ = true;
            resultMs_ = ms;
        }
        busy_ = false;
        cv_.notify_all();
    }
}

void SplatRenderer::draw(const glm::mat4& proj, const glm::mat4& view, const glm::vec2& viewportSize) {
    if (!initialized_ || count_ == 0) return;

    // 1) Pick up the newest finished draw list (never waits for the job).
    timings_.sortedThisFrame = false;
    bool haveNew = false;
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (resultReady_) {
            std::swap(resultIdx_, mainIdx_);
            resultReady_ = false;
            haveNew = true;
            timings_.sortMs = resultMs_;
        }
    }
    if (haveNew && !mainIdx_.empty()) {
        // Only the visible splats' indices go up: 4 bytes each.
        glBindBuffer(GL_TEXTURE_BUFFER, idxBuf_);
        glBufferSubData(GL_TEXTURE_BUFFER, 0, mainIdx_.size() * sizeof(uint32_t), mainIdx_.data());
        glBindBuffer(GL_TEXTURE_BUFFER, 0);
        timings_.sortedThisFrame = true;
    }
    timings_.visible = mainIdx_.size();

    // 2) Submit a job when the camera moved and the worker is free. The
    //    matrix is cloud space (view includes the cloud's model offset).
    //    This must run even when the current list is empty: an empty list
    //    (e.g. after looking at empty space with cpuCull on) would otherwise
    //    never be replaced and the view would stay blank.
    const glm::mat4 vp = proj * view;
    if (!haveLastVP_ || vp != lastVP_) {
        Job job;
        job.zAxis = glm::normalize(glm::vec3(view[0][2], view[1][2], view[2][2]));
        job.depthRow = glm::vec4(view[0][2], view[1][2], view[2][2], view[3][2]);
        job.focalPx = proj[1][1] * viewportSize.y * 0.5f;   // same focal as the shader
        job.ortho = proj[3][3] > 0.5f;
        job.cull = cpuCull;
        // The list lags the camera, so pre-cull generously: half the LOD
        // threshold and a frustum widened by kGuard (the shader is exact).
        job.minPx = minPixelRadius * 0.5f;
        constexpr float kGuard = 1.75f;
        glm::mat4 guardProj = proj;
        guardProj[0][0] /= kGuard;
        guardProj[1][1] /= kGuard;
        const glm::mat4 cullVp = guardProj * view;

        // Gribb-Hartmann frustum planes from the rows of the guard-banded vp.
        const glm::vec4 row0(cullVp[0][0], cullVp[1][0], cullVp[2][0], cullVp[3][0]);
        const glm::vec4 row1(cullVp[0][1], cullVp[1][1], cullVp[2][1], cullVp[3][1]);
        const glm::vec4 row2(cullVp[0][2], cullVp[1][2], cullVp[2][2], cullVp[3][2]);
        const glm::vec4 row3(cullVp[0][3], cullVp[1][3], cullVp[2][3], cullVp[3][3]);
        const glm::vec4 raw[6] = {
            row3 + row0, row3 - row0,   // left, right
            row3 + row1, row3 - row1,   // bottom, top
            row3 + row2, row3 - row2    // near, far
        };
        for (int k = 0; k < 6; ++k) {
            const float len = glm::length(glm::vec3(raw[k]));
            job.planes[k] = (len > 0.0f) ? raw[k] / len : raw[k];
        }

        std::lock_guard<std::mutex> lk(mtx_);
        if (!busy_ && !jobPending_) {
            job_ = job;
            jobPending_ = true;
            lastVP_ = vp;
            haveLastVP_ = true;
            cv_.notify_all();
        }
    }

    if (mainIdx_.empty()) return;

    // 3) Draw the listed splats in the current order (the shader culls).
    shader_.use();
    shader_.setInt("uData", 0);   // texture unit 0: splat data
    shader_.setInt("uIdx", 1);    // texture unit 1: draw list
    shader_.setMat4("uProj", &proj[0][0]);
    shader_.setMat4("uView", &view[0][0]);
    shader_.setVec2("uViewportSize", viewportSize.x, viewportSize.y);
    shader_.setFloat("uMinPx", minPixelRadius);
    shader_.setFloat("uNearCull", nearCull);
    shader_.setFloat("uMinOpacity", 0.0f);
    shader_.setFloat("uAlphaCutoff", 0.0f);
    shader_.setInt("uFlags", 2);
    shader_.setInt("uHasFlags", hasFlags_ ? 1 : 0);
    shader_.setInt("uLabels", 4);
    shader_.setInt("uHasLabels", hasLabels_ ? 1 : 0);
    shader_.setInt("uClassState", 5);
    shader_.setInt("uHasClassState", hasClassState_ ? 1 : 0);
    shader_.setInt("uRenderMode", renderMode);
    shader_.setFloat("uPointPx", pointPx);
    shader_.setInt("uSplatColorMode", colorMode);
    shader_.setVec2("uSplatZBounds", zBounds.x, zBounds.y);
    shader_.setVec2("uSplatDepthRange", depthRange.x, depthRange.y);
    shader_.setFloat("uSplatContourStep", contourStep);
    shader_.setFloat("uSplatUnitScale", unitScale);
    shader_.setFloat("uSplatZOffset", zOffset);
    const int useSH = hasSH_ ? shDegree : 0;
    shader_.setInt("uSH", 3);
    shader_.setInt("uUseSH", useSH);
    const glm::vec3 camLocal = glm::vec3(glm::inverse(view)[3]);
    shader_.setVec3("uCamLocal", camLocal.x, camLocal.y, camLocal.z);
    shader_.setMat3("uDirToFile", &dirToFile[0][0]);
    shader_.setMat3("uModelRot", &modelRot[0][0]);
    if (clipEnabled) {
        shader_.setVec3("uClipMin", clipMin.x, clipMin.y, clipMin.z);
        shader_.setVec3("uClipMax", clipMax.x, clipMax.y, clipMax.z);
    } else {
        shader_.setVec3("uClipMin", -1e9f, -1e9f, -1e9f);
        shader_.setVec3("uClipMax",  1e9f,  1e9f,  1e9f);
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_BUFFER, dataTex_);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_BUFFER, idxTex_);
    if (hasFlags_) {
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_BUFFER, flagsTex_);
    }
    if (useSH > 0) {
        glActiveTexture(GL_TEXTURE3);
        glBindTexture(GL_TEXTURE_BUFFER, shTex_);
    }
    if (hasLabels_) {
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_BUFFER, labelTex_);
    }
    if (hasClassState_) {
        glActiveTexture(GL_TEXTURE5);
        glBindTexture(GL_TEXTURE_BUFFER, classStateTex_);
    }

    if (renderMode == 1 || renderMode == 3) {
        glDisable(GL_BLEND);
        glDepthMask(GL_TRUE);
    } else {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glDepthMask(GL_FALSE); // alpha-blended splats don't write depth
    }

    glBindVertexArray(quadVao_);

    // GPU timer: collect any finished query (non-blocking), then time this draw
    // with a free slot. If both slots are still pending, skip timing this frame.
    for (int i = 0; i < 2; ++i) {
        if (!timerInFlight_[i]) continue;
        GLint available = 0;
        glGetQueryObjectiv(timerQ_[i], GL_QUERY_RESULT_AVAILABLE, &available);
        if (available) {
            GLuint64 ns = 0;
            glGetQueryObjectui64v(timerQ_[i], GL_QUERY_RESULT, &ns);
            timings_.gpuMs = static_cast<double>(ns) * 1e-6;
            timerInFlight_[i] = false;
        }
    }
    int slot = -1;
    if (!timerInFlight_[0]) slot = 0;
    else if (!timerInFlight_[1]) slot = 1;
    if (slot >= 0) glBeginQuery(GL_TIME_ELAPSED, timerQ_[slot]);

    // One instance per VISIBLE splat; the vertex shader maps gl_InstanceID
    // through the draw list to the splat's record.
    const auto drawT0 = SteadyClock::now();
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, static_cast<GLsizei>(mainIdx_.size()));
    timings_.drawCpuMs = msSince(drawT0);

    if (slot >= 0) {
        glEndQuery(GL_TIME_ELAPSED);
        timerInFlight_[slot] = true;
    }

    glBindVertexArray(0);
    if (useSH) {
        glActiveTexture(GL_TEXTURE3);
        glBindTexture(GL_TEXTURE_BUFFER, 0);
    }
    if (hasFlags_) {
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_BUFFER, 0);
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_BUFFER, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_BUFFER, 0);

    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
}

void SplatRenderer::drawDepth(const glm::mat4& proj, const glm::mat4& view,
                              const glm::vec2& viewportSize, float alphaCutoff) {
    if (!initialized_ || mainIdx_.empty()) return;

    shader_.use();
    shader_.setInt("uData", 0);
    shader_.setInt("uIdx", 1);
    shader_.setMat4("uProj", &proj[0][0]);
    shader_.setMat4("uView", &view[0][0]);
    shader_.setVec2("uViewportSize", viewportSize.x, viewportSize.y);
    shader_.setFloat("uMinPx", minPixelRadius);
    shader_.setFloat("uNearCull", nearCull);
    shader_.setFloat("uMinOpacity", alphaCutoff);
    shader_.setFloat("uAlphaCutoff", alphaCutoff);
    shader_.setInt("uHasFlags", 0);
    shader_.setInt("uRenderMode", 0);
    shader_.setInt("uSplatColorMode", 0);
    shader_.setInt("uUseSH", 0);
    shader_.setMat3("uModelRot", &modelRot[0][0]);
    if (clipEnabled) {
        shader_.setVec3("uClipMin", clipMin.x, clipMin.y, clipMin.z);
        shader_.setVec3("uClipMax", clipMax.x, clipMax.y, clipMax.z);
    } else {
        shader_.setVec3("uClipMin", -1e9f, -1e9f, -1e9f);
        shader_.setVec3("uClipMax",  1e9f,  1e9f,  1e9f);
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_BUFFER, dataTex_);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_BUFFER, idxTex_);

    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glDisable(GL_BLEND);
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);

    glBindVertexArray(quadVao_);
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, static_cast<GLsizei>(mainIdx_.size()));
    glBindVertexArray(0);

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_BUFFER, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_BUFFER, 0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

bool SplatRenderer::pickPoint(const glm::vec3& rayOrigin, const glm::vec3& rayDir,
                              glm::vec3& outHit) const {
    if (positions_.empty()) return false;
    const glm::vec3 rd = glm::normalize(rayDir);
    struct Hit {
        float t;
        float alpha;
    };
    std::vector<Hit> hits;
    hits.reserve(64);

    const size_t n = positions_.size();
    for (size_t i = 0; i < n; ++i) {
        const float op = opacities_[i];
        if (op < 0.02f) continue;
        const float r = radii_[i];
        if (r <= 1e-6f) continue;

        const glm::vec3 d = positions_[i] - rayOrigin;
        const float t = glm::dot(d, rd);
        if (t <= nearCull) continue;

        const float perp2 = glm::dot(d, d) - t * t;
        const float r2 = r * r;
        if (perp2 > r2) continue;

        // 3-sigma radius: sigma = r / 3 -> 0.5 / sigma^2 = 4.5 / r^2
        const float a = std::min(0.99f, op * std::exp(-4.5f * perp2 / r2));
        if (a >= 0.02f) hits.push_back({t, a});
    }
    if (hits.empty()) return false;

    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.t < b.t; });

    float transmittance = 1.0f;
    float bestT = hits[0].t;
    for (const auto& h : hits) {
        transmittance *= (1.0f - h.alpha);
        if (1.0f - transmittance >= 0.5f) {
            outHit = rayOrigin + rd * h.t;
            return true;
        }
    }
    if (1.0f - transmittance >= 0.1f) {
        outHit = rayOrigin + rd * bestT;
        return true;
    }
    return false;
}

void SplatRenderer::setSelectionFlags(const std::vector<uint8_t>& flags) {
    if (!initialized_ || flags.empty() || flags.size() != count_) {
        hasFlags_ = false;
        return;
    }
    glBindBuffer(GL_TEXTURE_BUFFER, flagsBuf_);
    glBufferData(GL_TEXTURE_BUFFER, flags.size(), flags.data(), GL_DYNAMIC_DRAW);
    glBindBuffer(GL_TEXTURE_BUFFER, 0);
    glBindTexture(GL_TEXTURE_BUFFER, flagsTex_);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_R8UI, flagsBuf_);
    glBindTexture(GL_TEXTURE_BUFFER, 0);
    hasFlags_ = true;
}

void SplatRenderer::setLabels(const std::vector<uint16_t>& labels) {
    if (!initialized_ || labels.empty() || labels.size() != count_) {
        hasLabels_ = false;
        return;
    }
    glBindBuffer(GL_TEXTURE_BUFFER, labelBuf_);
    glBufferData(GL_TEXTURE_BUFFER, labels.size() * sizeof(uint16_t), labels.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_TEXTURE_BUFFER, 0);
    glBindTexture(GL_TEXTURE_BUFFER, labelTex_);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_R16UI, labelBuf_);
    glBindTexture(GL_TEXTURE_BUFFER, 0);
    hasLabels_ = true;
}

void SplatRenderer::setClassStates(const std::vector<uint8_t>& states) {
    if (!initialized_ || states.empty()) {
        hasClassState_ = false;
        return;
    }
    glBindBuffer(GL_TEXTURE_BUFFER, classStateBuf_);
    glBufferData(GL_TEXTURE_BUFFER, states.size(), states.data(), GL_DYNAMIC_DRAW);
    glBindBuffer(GL_TEXTURE_BUFFER, 0);
    glBindTexture(GL_TEXTURE_BUFFER, classStateTex_);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_R8UI, classStateBuf_);
    glBindTexture(GL_TEXTURE_BUFFER, 0);
    hasClassState_ = true;
}

} // namespace pf
