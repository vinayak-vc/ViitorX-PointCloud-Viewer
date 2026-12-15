#pragma once
#include <GL/glew.h>
#include "io/SplatReader.h"
#include "viewer/Shader.h"
#include <glm/glm.hpp>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace pf {

// Gaussian splat renderer (OpenGL 3.3 core).
//
// Data layout:
//   * Splat records live on the GPU once per load, in a texture buffer (4 RGBA32F
//     texels per splat). They are never re-uploaded while the camera moves.
//   * The draw list is an index list (R32UI texture buffer) holding only the
//     VISIBLE splats in back-to-front order. Typically a few bytes per visible splat.
//
// A background thread builds the draw list and re-sorts only when the view
// direction changes. The render loop never waits for it: it uses the newest
// finished list, which may lag the camera by several frames while it turns.
//
// Culling therefore happens in the VERTEX SHADER against the current camera
// (frustum, screen-size LOD, behind-eye), every frame. By default the draw list
// is the full back-to-front order, so a lagging list can never leave holes
// ("black patches") where splats were outside the OLD frustum. cpuCull = true
// pre-culls the list on the sort thread against a widened frustum: fewer
// vertices for very large clouds, at the risk of gaps during very fast turns.
class SplatRenderer {
public:
    SplatRenderer();
    ~SplatRenderer();

    // Initialize GL resources and compile shaders
    bool init();

    // Free GPU buffers, stop the sort thread and reset
    void clear();

    // Upload splat data to the GPU
    void upload(const SplatCloudData& data);

    // Render loaded splats
    void draw(const glm::mat4& proj, const glm::mat4& view, const glm::vec2& viewportSize);

    // Depth-only pass for splats with alpha >= alphaCutoff (populates offscreen
    // FBO depth for cursor unprojection, hover XYZ, zoom-to-cursor, and focus).
    void drawDepth(const glm::mat4& proj, const glm::mat4& view, const glm::vec2& viewportSize,
                   float alphaCutoff = 0.35f);

    // CPU ray test against splat spheres: returns the first position along the ray
    // where accumulated opacity crosses 0.5 (or the best hit if >= 0.1).
    bool pickPoint(const glm::vec3& rayOrigin, const glm::vec3& rayDir,
                   glm::vec3& outHit) const;

    // Upload per-splat selection flags (bit 0 = selected). Pass empty vector to clear.
    void setSelectionFlags(const std::vector<uint8_t>& flags);

    // Upload per-splat semantic/instance labels (0 = unlabeled) and per-class states
    // (bit 0 = hidden, bit 1 = highlighted).
    void setLabels(const std::vector<uint16_t>& labels);
    void setClassStates(const std::vector<uint8_t>& states);
    bool hasLabels() const { return hasLabels_; }

    // Optional axis-aligned crop box in cloud-local centred space.
    bool      clipEnabled = false;
    glm::vec3 clipMin{-1e9f, -1e9f, -1e9f};
    glm::vec3 clipMax{ 1e9f,  1e9f,  1e9f};
    glm::mat3 modelRot{1.0f};

    // View & colour modes (BT-8).
    int       renderMode = 0;      // 0=Gaussian, 1=Points, 2=Ellipse rings, 3=Solid
    float     pointPx = 3.0f;      // Point radius (px) for renderMode == 1
    int       colorMode = 0;       // 0=True Color, 1=Opacity, 2=Scale, 3=Selection, 4=Height, 5=Depth
    glm::vec2 zBounds{0.0f, 100.0f}; // Elevation range in modelRot-aligned local Z
    glm::vec2 depthRange{0.5f, 150.0f}; // Camera distance range
    float     contourStep = 0.0f;  // Contour interval in scaled units (0 = off)
    float     unitScale = 1.0f;
    float     zOffset = 0.0f;
    int       shDegree = 0;        // 0=Off (DC), 1=Degree 1, 3=Degree 3
    glm::mat3 dirToFile{1.0f};     // Cloud-local to file frame for SH evaluation
    bool      hasSH() const { return hasSH_; }

    // LOD: splats whose projected radius is below this many pixels are not drawn.
    // Their contribution is sub-pixel, so skipping them trades little detail for
    // GPU time. 0 disables LOD.
    float minPixelRadius = 0.5f;
    // Splats closer than this to the eye (scene units) are skipped. Smaller =
    // you can walk closer to surfaces; too small = huge blurry blobs in front.
    float nearCull = 0.02f;

    // Pre-cull the draw list on the sort thread (guard-banded frustum + relaxed
    // LOD). Off by default: the vertex shader culls exactly, every frame.
    bool cpuCull = false;

    size_t splatCount() const { return count_; }
    // Approximate GPU memory: 4 RGBA32F texels per splat + one uint draw-list slot.
    size_t gpuBytes() const { return count_ * (4 * sizeof(float) * 4 + sizeof(uint32_t)); }
    bool isReady() const { return initialized_ && count_ > 0; }

    // Per-frame timings for the Performance panel.
    struct Timings {
        double uploadMs = 0.0;          // CPU: last upload() (one-off per load)
        double sortMs = 0.0;            // CPU (sort thread): time of the last completed job
        bool   sortedThisFrame = false; // a new draw list was uploaded this frame
        size_t visible = 0;             // splats in the current draw list (the GPU culls further)
        double drawCpuMs = 0.0;         // CPU: time to submit the draw call
        double gpuMs = 0.0;             // GPU: draw time from a timer query (read 1-2 frames late)
    };
    const Timings& timings() const { return timings_; }

private:
    // One request to the sort thread: view direction + frustum planes (in cloud space).
    struct Job {
        glm::vec3 zAxis{0.0f};
        glm::vec4 planes[6]{};   // normalised (xyz = normal, w = d): dot(n,p)+d >= 0 is inside
        glm::vec4 depthRow{0.0f}; // view row 2: camera z = dot(xyz, p) + w (negative = in front)
        float focalPx = 0.0f;     // proj[1][1] * viewportH * 0.5 (pixels per unit at depth 1)
        bool  ortho = false;
        float minPx = 0.0f;       // LOD: skip splats whose projected radius is below this
        bool  cull = false;       // false: list = full sorted order (GPU culls)
    };

    // Sort thread
    void startWorker();
    void stopWorker();
    void workerLoop();
    // Returns false when the result would equal the list already published
    // (full-order mode, no re-sort), so nothing needs to be re-uploaded.
    bool computeJob(const Job& job, std::vector<uint32_t>& out);
    void sortFull(const glm::vec3& zAxis);
    void waitForWorkerIdle();

    GLuint quadVao_ = 0;
    GLuint quadVbo_ = 0;

    // GPU data (texture buffers)
    GLuint dataBuf_ = 0, dataTex_ = 0;   // 4 x vec4 per splat
    GLuint idxBuf_ = 0, idxTex_ = 0;     // uint per visible splat (back-to-front)
    GLuint flagsBuf_ = 0, flagsTex_ = 0; // uint8 per splat (bit 0 = selected)
    bool   hasFlags_ = false;
    GLuint labelBuf_ = 0, labelTex_ = 0; // uint16 per splat (0 = unlabeled)
    bool   hasLabels_ = false;
    GLuint classStateBuf_ = 0, classStateTex_ = 0; // uint8 per class (bit 0 = hidden, bit 1 = highlight)
    bool   hasClassState_ = false;
    GLuint shBuf_ = 0, shTex_ = 0;       // 12 x RGBA16F per splat (45 SH floats)
    bool   hasSH_ = false;

    size_t count_ = 0;
    bool initialized_ = false;
    Shader shader_;

    // Per splat, read by the sort thread (read-only while a job runs; upload()
    // waits for idle before changing them).
    std::vector<glm::vec3> positions_;   // relative to cloud centre
    std::vector<float>     radii_;       // bounding radius = 3 * max(scale)
    std::vector<float>     opacities_;   // per-splat opacity [0, 1]

    // Main thread: submission state and the list currently drawn.
    glm::mat4 lastVP_{1.0f};
    bool      haveLastVP_ = false;
    std::vector<uint32_t> mainIdx_;      // draw list currently on the GPU

    // Sort thread -> main hand-off, guarded by mtx_.
    std::vector<uint32_t> resultIdx_;
    bool   resultReady_ = false;
    double resultMs_ = 0.0;

    // Sort thread state (guarded by mtx_ for job hand-off; the rest worker-only).
    std::thread worker_;
    std::mutex mtx_;
    std::condition_variable cv_;
    bool jobPending_ = false;
    bool busy_ = false;
    bool stop_ = false;
    Job  job_{};
    std::vector<uint32_t> workIdx_;      // worker only
    std::vector<uint32_t> fullOrder_;    // worker only: all splats, back-to-front for workerDir_
    glm::vec3 workerDir_{0.0f};          // worker only
    bool workerHasOrder_ = false;        // worker only
    bool publishedFullOrder_ = false;    // worker only: last published list == fullOrder_
    std::vector<uint32_t> keys_, keysTmp_, idxTmp_;  // worker scratch

    Timings timings_;
    // Two GPU timer queries used alternately so reading one never stalls.
    GLuint timerQ_[2] = {0, 0};
    bool   timerInFlight_[2] = {false, false};
};

} // namespace pf
