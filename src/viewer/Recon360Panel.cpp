#include <GL/glew.h>   // must precede any system GL header
#include "viewer/Recon360Panel.h"
#include "common/FileDialog.h"
#include "common/Log.h"

#include "imgui.h"
#include <nlohmann/json.hpp>

#include <SDL.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>

namespace fs = std::filesystem;

namespace pf {

namespace {

const char* kMethods[] = {"splatfacto", "splatfacto-big"};
const char* kMatching[] = {"sequential", "exhaustive", "vocab_tree"};
const int kDownscales[] = {1, 2, 4, 8};
const ImVec4 kGood(0.45f, 0.85f, 0.45f, 1), kWarn(1.0f, 0.75f, 0.3f, 1), kBad(1.0f, 0.4f, 0.4f, 1),
             kDim(0.6f, 0.6f, 0.6f, 1);

std::string fmtTime(double s) {
    if (s < 0) s = 0;
    int t = (int)s;
    char b[32];
    if (t >= 3600) snprintf(b, sizeof(b), "%d:%02d:%02d", t / 3600, (t / 60) % 60, t % 60);
    else snprintf(b, sizeof(b), "%02d:%02d", t / 60, t % 60);
    return b;
}

std::string fmtBytes(uint64_t b) {
    char buf[32];
    if (b >= (1ull << 30)) snprintf(buf, sizeof(buf), "%.2f GB", b / double(1ull << 30));
    else snprintf(buf, sizeof(buf), "%.1f MB", b / double(1ull << 20));
    return buf;
}

std::string fmtCount(uint64_t n) {
    std::string s = std::to_string(n);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert((size_t)i, ",");
    return s;
}

template <typename T> bool ready(const std::future<T>& f) {
    return f.valid() && f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

std::string stemSafe(const std::string& path) {
    std::string stem = fs::u8path(path).stem().u8string();
    std::string out;
    for (char c : stem) out += (std::isalnum((unsigned char)c) || c == '-' || c == '_') ? c : '_';
    return out.empty() ? "scene" : out.substr(0, 80);
}

void helpMarker(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    ImGui::SetItemTooltip("%s", text);
}

void wrapped(const ImVec4& col, const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

int parseDriverMajor(const std::string& drv) {
    if (drv.empty()) return 0;
    try {
        size_t dot = drv.find('.');
        std::string maj = (dot != std::string::npos) ? drv.substr(0, dot) : drv;
        return std::stoi(maj);
    } catch (...) {
        return 0;
    }
}

bool checkLichtfeldAvailability(const Recon360Settings* s, const Recon360Doctor& doctor,
                                std::string* outExe = nullptr, std::string* outTip = nullptr) {
    Recon360Settings def;
    std::string exe = recon360FindLichtfeld(s ? *s : def);
    if (outExe) *outExe = exe;
    if (exe.empty()) {
        if (outTip) *outTip = "LichtFeld-Studio.exe not found. Set the path in Preferences > 360 Reconstruction > Environment.";
        return false;
    }
    if (doctor.ran) {
        if (doctor.gpuName.empty()) {
            if (outTip) *outTip = "LichtFeld requires an NVIDIA GPU with driver >= 570.";
            return false;
        }
        if (doctor.gpuComputeCap > 0.0f && doctor.gpuComputeCap < 7.5f) {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.1f", doctor.gpuComputeCap);
            if (outTip) *outTip = std::string("LichtFeld requires GPU compute capability >= 7.5 (Turing or later). Detected: ") + buf;
            return false;
        }
        int drvMajor = parseDriverMajor(doctor.gpuDriver);
        if (drvMajor > 0 && drvMajor < 570) {
            if (outTip) *outTip = "LichtFeld requires NVIDIA driver >= 570 (detected driver " + doctor.gpuDriver + ").";
            return false;
        }
    }
    return true;
}

} // namespace

bool Recon360Panel::isVideoFile(const std::string& path) {
    std::string ext = fs::u8path(path).extension().u8string();
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    return ext == ".mp4" || ext == ".mov" || ext == ".mkv";
}

void Recon360Panel::show(const std::string& videoPath) {
    open = true;
    settingsSynced = false;                               // re-sync wizard engine prefs when opened
    unfinishedDirty = true;                               // jobs may have stopped since last time
    if (step >= 4 && job && !job->finished()) return;   // a run is in progress: just bring it up
    if (step >= 4 && batchMode) {
        bool running = false;
        for (const auto& j : batchJobs) running = running || !j->finished();
        if (running) return;                              // batch still running: just bring it up
    }
    if (step >= 4) { step = 0; job.reset(); }
    if (!videoPath.empty()) {
        batchMode = false;                                // a dropped / chosen video = single mode
        snprintf(videoBuf, sizeof(videoBuf), "%s", videoPath.c_str());
        probedPath.clear();     // force a new probe
        step = 0;
    }
}

void Recon360Panel::shutdownGL() {
    if (frameTex) { glDeleteTextures(1, &frameTex); frameTex = 0; }
}

void Recon360Panel::startProbe(Recon360PanelHost& host) {
    if (probeFut.valid()) return;
    probedPath = videoBuf;
    probe = Recon360Probe{};
    projectionConfirmed = false;
    frameRgb.clear();
    frameErr.clear();
    shutdownGL();          // drop the previous video's preview (UI thread owns the GL context)
    const Recon360Settings s = *host.settings;
    const std::string v = probedPath;
    probeFut = std::async(std::launch::async, [s, v]() { return recon360ProbeVideo(s, v, 0, -1); });
}

void Recon360Panel::startDoctor(Recon360PanelHost& host, bool quick) {
    if (doctorFut.valid()) return;
    const Recon360Settings s = *host.settings;
    doctorDeep = !quick;
    doctorFut = std::async(std::launch::async, [s, quick]() { return recon360RunDoctor(s, quick); });
}

void Recon360Panel::applyPreset(int idx) {
    presetIdx = idx;
    if (idx < 0 || idx >= (int)presets.size()) return;   // Custom keeps current values
    const Recon360Preset& p = presets[(size_t)idx];
    methodIdx = p.method == "splatfacto-big" ? 1 : 0;
    iterations = p.iterations;
    int df = p.downscaleFactor;
    if (engineIdx == 0) {
        df = (idx == 0) ? 2 : 1;
    }
    for (int i = 0; i < 4; ++i) if (kDownscales[i] == df) downscaleIdx = i;
    shDegree = p.shDegree;
    scaleReg = p.useScaleRegularization;
    viewsIdx = p.imagesPerEquirect == 14 ? 1 : 0;
    for (int i = 0; i < 3; ++i) if (p.matchingMethod == kMatching[i]) matchingIdx = i;
    useCullAlpha = useDensify = useCullScale = false;
    if (framesAuto && probe.ok)
        targetFrames = recon360FramesForWindow(p, (endSec > startSec ? endSec : probe.durationSeconds) - startSec);
}

void Recon360Panel::pollAsync() {
    if (ready(probeFut)) {
        probe = probeFut.get();
        if (probe.ok) {
            startSec = 0;
            endSec = (float)probe.durationSeconds;
            if (!projectBuf[0]) snprintf(projectBuf, sizeof(projectBuf), "%s", stemSafe(probedPath).c_str());
            if (!plyBuf[0]) snprintf(plyBuf, sizeof(plyBuf), "%s_splat.ply", stemSafe(probedPath).c_str());
            if (!parentBuf[0]) {
                const fs::path parent = fs::u8path(probedPath).parent_path() / "PointForge360";
                snprintf(parentBuf, sizeof(parentBuf), "%s", parent.u8string().c_str());
            }
            applyPreset(presetIdx < 3 ? presetIdx : 1);
        }
    }
    if (ready(doctorFut)) doctor = doctorFut.get();
    if (ready(maskFut)) {
        MaskResult r = maskFut.get();
        if (r.ok && r.rgb.size() == frameRgb.size()) {
            maskRgb = std::move(r.rgb);
            maskKey = r.key;
            maskFraction = r.masked;
            maskErr.clear();
            showMaskOverlay = true;
            frameDirty = true;
        } else {
            maskErr = r.ok ? "preview frame changed" : r.err;
        }
    }
    if (ready(frameFut)) {
        FrameResult r = frameFut.get();
        if (r.ok) {
            frameRgb = std::move(r.rgb);
            frameW = r.w;
            frameH = r.h;
            frameDirty = true;
            maskRgb.clear();          // overlay belongs to the previous frame
            maskKey.clear();
            showMaskOverlay = false;
        } else {
            frameErr = "Preview unavailable: " + r.err;
        }
    }
}

bool Recon360Panel::outputProblem(std::string& msg, bool& isResume) const {
    isResume = false;
    if (!projectBuf[0]) { msg = "Enter a project name."; return true; }
    for (const char* c = projectBuf; *c; ++c)
        if (std::strchr("<>:\"/\\|?*", *c)) { msg = "Project name contains a character Windows does not allow."; return true; }
    std::string ply = plyBuf;
    if (ply.size() < 5 || ply.substr(ply.size() - 4) != ".ply" || ply.find_first_of("<>:\"/\\|?*") != std::string::npos) {
        msg = "PLY file name must be a plain name ending in .ply.";
        return true;
    }
    std::error_code ec;
    const fs::path parent = fs::u8path(parentBuf);
    if (!parentBuf[0] || !fs::is_directory(parent, ec)) {
        // Allow a not-yet-existing parent if ITS parent exists (we create one level).
        if (!parentBuf[0] || !fs::is_directory(parent.parent_path(), ec)) {
            msg = "Output folder does not exist.";
            return true;
        }
    }
    const fs::path dir = parent / fs::u8path(projectBuf);
    if (fs::exists(dir, ec)) {
        if (fs::exists(dir / "state.json", ec)) {
            isResume = true;
            if (fs::exists(dir / "export" / fs::u8path(ply), ec)) {
                msg = "A reconstruction with this PLY name already exists in this project. Choose a new PLY name "
                      "or project to avoid overwriting it.";
                return true;
            }
            return false;
        }
        if (!fs::is_empty(dir, ec)) {
            msg = "That project folder already exists and is not a PointForge 360 workspace. Choose another name.";
            return true;
        }
    }
    return false;
}

Recon360JobSpec Recon360Panel::buildSpec(const std::string& video, const Recon360Probe& pr, const std::string& outputDir,
                                         const std::string& plyName, bool confirmed, bool fullLength,
                                         int index, const Recon360Settings* s) const {
    Recon360JobSpec sp;
    char id[64];
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    // Batch jobs are queued within the same second: the index keeps ids (and manifest files) unique.
    snprintf(id, sizeof(id), "pf360_%04d%02d%02d_%02d%02d%02d_%03d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, index);
    sp.jobId = id;
    sp.videoPath = video;
    sp.outputDir = outputDir;
    sp.plyFileName = plyName;
    sp.projectionConfirmed = confirmed || !pr.requiresConfirmation;
    if (fullLength) {
        // Batch: whole video; frame count from the preset's rate for THIS video's length.
        sp.startSeconds = 0;
        sp.endSeconds = -1;
        const int pi = presetIdx < (int)presets.size() ? presetIdx : 1;
        sp.targetFrames = (framesAuto && pi < (int)presets.size())
                              ? recon360FramesForWindow(presets[(size_t)pi], pr.durationSeconds)
                              : targetFrames;
    } else {
        sp.startSeconds = startSec;
        sp.endSeconds = (endSec > 0 && endSec < pr.durationSeconds - 0.01) ? endSec : -1;
        sp.targetFrames = targetFrames;
    }
    sp.imagesPerEquirect = viewsIdx == 1 ? 14 : 8;
    sp.cropTop = crop[0]; sp.cropBottom = crop[1]; sp.cropLeft = crop[2]; sp.cropRight = crop[3];
    sp.matchingMethod = kMatching[matchingIdx];
    sp.cameraSolver = solverIdx == 1 ? "glomap" : "colmap";
    sp.loopDetection = loopDetection && matchingIdx == 0;
    sp.globalRefinement = refineIdx == 0 ? "thorough" : refineIdx == 2 ? "fast" : "balanced";
    sp.gpuBundleAdjustment = gpuBA;
    sp.qualityPreset = presetIdx < (int)presets.size() ? presets[(size_t)presetIdx].key : "custom";
    const bool lfsAvail = checkLichtfeldAvailability(s ? s : lastSettings, doctor, nullptr, nullptr);
    sp.trainingEngine = (engineIdx == 0 && lfsAvail) ? "lichtfeld" : "nerfstudio";
    sp.lfsStrategy = (lfsStrategyIdx == 0) ? "mrnf" : "mcmc";
    sp.maxGaussians = maxGaussians;
    sp.method = kMethods[methodIdx];
    if (presetIdx < (int)presets.size()) sp.fallbackMethod = presets[(size_t)presetIdx].fallbackMethod;
    sp.iterations = iterations;
    sp.downscaleFactor = kDownscales[downscaleIdx];
    if (presetIdx < (int)presets.size()) {
        if (sp.trainingEngine == "lichtfeld") {
            sp.downscaleFactor = (presetIdx == 0) ? 2 : 1;
        } else {
            sp.downscaleFactor = presets[(size_t)presetIdx].downscaleFactor;
        }
    }
    sp.shDegree = shDegree;
    sp.randomSeed = seed;
    sp.useScaleRegularization = scaleReg;
    if (presetIdx == 3) {
        if (useCullAlpha) sp.cullAlphaThresh = cullAlpha;
        if (useDensify)   sp.densifyGradThresh = densifyGrad;
        if (useCullScale) sp.cullScaleThresh = cullScale;
    }
    sp.stopAfter = preprocessOnly ? "camera_reconstruction" : "";
    sp.maskEnabled = maskEnabled && doctor.masking && !maskGroups().empty();
    sp.maskPeople = maskPeople;
    sp.maskVehicles = maskVehicles;
    sp.maskAnimals = maskAnimals;
    sp.objectLabels = objectLabels && doctor.masking;
    sp.gpxDir = gpxDirBuf;
    sp.maskSky = maskSky;
    sp.maskDilatePx = maskDilate;
    return sp;
}

void Recon360Panel::enqueue(Recon360PanelHost& host) {
    if (batchMode) { enqueueBatch(host); return; }
    std::error_code ec;
    fs::create_directories(fs::u8path(parentBuf), ec);
    const Recon360JobSpec sp = buildSpec(probedPath, probe, (fs::u8path(parentBuf) / fs::u8path(projectBuf)).u8string(),
                                         plyBuf, projectionConfirmed, false, 0, host.settings);
    queueNeededPacks(host);             // optional engines first: the job queue runs in order
    job = host.jobs->enqueueRecon360(sp, *host.settings, autoLoad);
    jobStart = jobClockSec();
    jobEnd = 0;
    {
        std::lock_guard<std::mutex> lk(job->reconLive->mu);
        job->reconLive->startedAt = jobStart;
    }
    step = 4;
    logInfo("[pf360] queued " + sp.jobId + " -> " + sp.outputDir);
}

// ---------------------------------------------------------------------------
// batch: every video under a folder, same settings, queued one after another
// ---------------------------------------------------------------------------
namespace {
constexpr size_t kBatchMaxVideos = 1000;
} // namespace

void Recon360Panel::startBatchScan(const Recon360Settings& s) {
    if (bscan) bscan->cancel = true;        // a previous scan stops at its next video
    bscan = std::make_shared<BatchScan>();
    batch.clear();
    batchSynced = false;
    batchConfirm = false;
    auto st = bscan;
    const fs::path root = fs::u8path(batchRootBuf);
    const bool recursive = batchRecursive;
    bscanFut = std::async(std::launch::async, [st, root, recursive, s]() {
        std::vector<BatchItem> found;
        std::error_code ec;
        if (!fs::is_directory(root, ec)) {
            std::lock_guard<std::mutex> lk(st->mu);
            st->error = "Folder not found.";
            st->listed = st->done = true;
            return;
        }
        bool truncated = false;
        for (const auto& p : recon360FindVideos(root.u8string(), recursive, kBatchMaxVideos, truncated, &st->cancel)) {
            BatchItem it;
            it.path = p;
            it.rel = fs::u8path(p).lexically_relative(root).u8string();
            found.push_back(std::move(it));
        }
        {
            std::lock_guard<std::mutex> lk(st->mu);
            st->items = found;
            st->listed = true;
            if (truncated)
                st->error = "Stopped listing at " + std::to_string(kBatchMaxVideos) + " videos; pick a narrower folder.";
        }
        // Probe one by one (each spawns ffprobe through the worker; parallel probes would fight for disk).
        for (size_t i = 0; i < found.size() && !st->cancel; ++i) {
            Recon360Probe p = recon360ProbeVideo(s, found[i].path, 0, -1);
            std::lock_guard<std::mutex> lk(st->mu);
            st->items[i].probe = std::move(p);
            st->items[i].probed = true;
        }
        std::lock_guard<std::mutex> lk(st->mu);
        st->done = true;
    });
}

void Recon360Panel::syncBatch() {
    if (!bscan) return;
    std::lock_guard<std::mutex> lk(bscan->mu);
    if (!bscan->listed) return;
    if (!batchSynced) { batch = bscan->items; batchSynced = true; }
    for (size_t i = 0; i < batch.size() && i < bscan->items.size(); ++i) {
        if (batch[i].probed || !bscan->items[i].probed) continue;
        batch[i].probe = bscan->items[i].probe;
        batch[i].probed = true;
        batch[i].selected = batch[i].probe.ok && batch[i].probe.supported;   // default: every usable 360 video
    }
}

int Recon360Panel::batchSelectedCount() const {
    int n = 0;
    for (const auto& b : batch) n += (b.selected && b.probe.ok && b.probe.supported) ? 1 : 0;
    return n;
}

bool Recon360Panel::batchNeedsConfirm() const {
    for (const auto& b : batch)
        if (b.selected && b.probe.ok && b.probe.requiresConfirmation) return true;
    return false;
}

std::string Recon360Panel::combinedProject() const {
    // The folder the videos were picked from names the place ("TVtower", "GMDC").
    fs::path root = fs::u8path(batchRootBuf);
    if (!root.has_filename()) root = root.parent_path();
    std::string n = stemSafe(root.filename().u8string() + ".x");
    return n.empty() ? std::string("combined") : n;
}

int Recon360Panel::batchRunCount() const {
    int run = 0;
    for (const auto& b : batch) run += b.willRun ? 1 : 0;
    return (batchCombine && run > 0) ? 1 : run;
}

void Recon360Panel::planBatch() {
    std::error_code ec;
    const fs::path parent = fs::u8path(parentBuf);
    if (batchCombine) {
        const std::string name = combinedProject();
        std::string plan;
        bool run = false;
        switch (recon360WorkspaceState((parent / fs::u8path(name)).u8string(), name + "_splat.ply")) {
            case Recon360WorkspaceState::Done:
                plan = "skip - already reconstructed (delete its folder to redo)"; break;
            case Recon360WorkspaceState::Resume:
                plan = "combined - resume, finished stages are reused"; run = true; break;
            case Recon360WorkspaceState::Foreign:
                plan = "skip - folder exists and is not a 360 workspace"; break;
            default:
                plan = "combined into one splat"; run = true; break;
        }
        for (auto& b : batch) {
            const bool use = b.selected && b.probe.ok && b.probe.supported;
            b.willRun = use && run;
            b.plan = use ? plan : std::string();
            b.project = use ? name : std::string();
        }
        return;
    }
    std::set<std::string> used;
    for (auto& b : batch) {
        b.willRun = false;
        b.plan.clear();
        if (!(b.selected && b.probe.ok && b.probe.supported)) continue;
        // Workspace name: file stem; on a clash (same name in two subfolders) prefix the folder, then number.
        std::string name = stemSafe(b.path);
        if (used.count(name)) {
            const fs::path p = fs::u8path(b.path);
            const std::string withFolder = stemSafe(p.parent_path().filename().u8string() + "_" + p.filename().u8string());
            name = withFolder;
            for (int k = 2; used.count(name); ++k) name = withFolder + "_" + std::to_string(k);
        }
        used.insert(name);
        b.project = name;
        switch (recon360WorkspaceState((parent / fs::u8path(name)).u8string(), name + "_splat.ply")) {
            case Recon360WorkspaceState::Done:
                b.plan = "skip - already reconstructed (delete its folder to redo)"; break;
            case Recon360WorkspaceState::Resume:
                b.plan = "resume - finished stages are reused"; b.willRun = true; break;
            case Recon360WorkspaceState::Foreign:
                b.plan = "skip - folder exists and is not a 360 workspace"; break;
            default:
                b.plan = "new"; b.willRun = true; break;
        }
    }
}

void Recon360Panel::batchToFirstVideo(Recon360PanelHost& host) {
    // The Processing step's preview / crop / mask preview use the first selected video as the example.
    for (const auto& b : batch) {
        if (!(b.selected && b.probe.ok && b.probe.supported)) continue;
        snprintf(videoBuf, sizeof(videoBuf), "%s", b.path.c_str());
        probedPath = b.path;
        probe = b.probe;
        projectionConfirmed = batchConfirm;
        startSec = 0;
        endSec = (float)b.probe.durationSeconds;
        frameRgb.clear();
        frameErr.clear();
        maskRgb.clear();
        maskKey.clear();
        showMaskOverlay = false;
        shutdownGL();
        if (!frameFut.valid()) {
            const Recon360Settings s = *host.settings;
            const std::string v = b.path;
            const double t = b.probe.durationSeconds * 0.5;
            frameFut = std::async(std::launch::async, [s, v, t]() {
                FrameResult r;
                r.ok = recon360ExtractFrame(s, v, t, 768, r.rgb, r.w, r.h, r.err);
                return r;
            });
        }
        if (!parentBuf[0]) {
            const fs::path parent = fs::u8path(batchRootBuf) / "PointForge360";
            snprintf(parentBuf, sizeof(parentBuf), "%s", parent.u8string().c_str());
        }
        applyPreset(presetIdx < 3 ? presetIdx : 1);
        return;
    }
}

void Recon360Panel::enqueueBatch(Recon360PanelHost& host) {
    planBatch();
    std::error_code ec;
    fs::create_directories(fs::u8path(parentBuf), ec);
    batchJobs.clear();
    batchJobNames.clear();
    queueNeededPacks(host);             // optional engines first: the job queue runs in order
    if (batchCombine) {
        std::vector<const BatchItem*> use;
        double totalSec = 0;
        for (const auto& b : batch)
            if (b.willRun) { use.push_back(&b); totalSec += b.probe.durationSeconds; }
        if (use.empty()) return;
        const std::string name = combinedProject();
        Recon360JobSpec sp = buildSpec(use[0]->path, use[0]->probe, (fs::u8path(parentBuf) / fs::u8path(name)).u8string(),
                                       name + "_splat.ply", batchConfirm, true, 1, host.settings);
        for (const auto* b : use) sp.videos.push_back(b->path);
        if (sp.videos.size() < 2) sp.videos.clear();
        // Frames: the preset's rate over ALL the footage; the preset's cap applies per video (each
        // clip needs a walk of its own), up to the worker's hard limit of 2000.
        const int pi = presetIdx < (int)presets.size() ? presetIdx : 1;
        if (framesAuto && pi < (int)presets.size()) {
            const Recon360Preset& p = presets[(size_t)pi];
            const double cap = std::min(2000.0, (double)p.maxFrames * (double)use.size());
            sp.targetFrames = (int)std::max<double>(p.minFrames, std::min(cap, std::round(p.framesPerSecond * totalSec)));
        }
        // Clips are joined only by matches between them: sequential matching needs loop detection.
        if (sp.matchingMethod == "sequential") sp.loopDetection = true;
        batchJobs.push_back(host.jobs->enqueueRecon360(sp, *host.settings, autoLoad));
        batchJobNames.push_back(name + " (" + std::to_string(use.size()) + " videos combined)");
        logInfo("[pf360] combined job " + sp.jobId + ": " + std::to_string(use.size()) + " videos -> " + sp.outputDir);
        batchStart = jobClockSec();
        step = 4;
        return;
    }
    int idx = 0;
    for (const auto& b : batch) {
        if (!b.willRun) continue;
        const Recon360JobSpec sp = buildSpec(b.path, b.probe, (fs::u8path(parentBuf) / fs::u8path(b.project)).u8string(),
                                             b.project + "_splat.ply", batchConfirm, true, ++idx, host.settings);
        // Results are not auto-opened (one toast each); open them from the batch table.
        batchJobs.push_back(host.jobs->enqueueRecon360(sp, *host.settings, false));
        batchJobNames.push_back(b.rel);
        logInfo("[pf360] batch queued " + sp.jobId + ": " + b.rel + " -> " + sp.outputDir);
    }
    batchStart = jobClockSec();
    step = 4;
}

void Recon360Panel::resumeJobs(Recon360PanelHost& host, const std::vector<Recon360JobSpec>& specs) {
    if (specs.empty() || !host.jobs) return;
    if (specs.size() == 1) {
        // One job: the regular run page.
        batchMode = false;
        job = host.jobs->enqueueRecon360(specs[0], *host.settings, false);
        jobStart = jobClockSec();
        jobEnd = 0;
        { std::lock_guard<std::mutex> lk(job->reconLive->mu); job->reconLive->startedAt = jobStart; }
        step = 4;
    } else {
        batchMode = true;
        batchJobs.clear();
        batchJobNames.clear();
        for (const auto& sp : specs) {
            batchJobs.push_back(host.jobs->enqueueRecon360(sp, *host.settings, false));
            batchJobNames.push_back(fs::u8path(sp.videoPath).filename().u8string() +
                                    (sp.videos.size() > 1 ? " + " + std::to_string(sp.videos.size() - 1) + " more" : ""));
        }
        batchStart = jobClockSec();
        step = 4;
    }
    for (const auto& sp : specs) logInfo("[pf360] resuming " + sp.jobId + " in " + sp.outputDir);
    unfinishedDirty = true;
}

void Recon360Panel::drawUnfinished(Recon360PanelHost& host) {
    if (unfinishedDirty) { unfinished = recon360ListUnfinished(); unfinishedDirty = false; }
    // Hide jobs that are queued or running right now.
    std::vector<const Recon360Unfinished*> rows;
    const auto active = host.jobs ? host.jobs->jobs() : std::vector<std::shared_ptr<ConvertJob>>{};
    for (const auto& u : unfinished) {
        bool busy = false;
        for (const auto& j : active)
            busy = busy || (j->recon && !j->finished() && j->recon->outputDir == u.spec.outputDir);
        if (!busy) rows.push_back(&u);
    }
    if (rows.empty()) return;
    char hdr[96];
    snprintf(hdr, sizeof(hdr), "Unfinished reconstructions (%d) - resume where they stopped###unfin", (int)rows.size());
    ImGui::SetNextItemOpen(true, ImGuiCond_Once);
    if (!ImGui::CollapsingHeader(hdr)) return;
    ImGui::TextDisabled("Every finished stage, COLMAP's features/matches and the latest training checkpoint are kept, "
                        "so Resume continues instead of starting over.");
    if (ImGui::BeginTable("##unfin", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY,
                          ImVec2(0, std::min(180.0f * host.uiScale, (rows.size() + 1) * ImGui::GetFrameHeightWithSpacing() + 4)))) {
        ImGui::TableSetupColumn("Video", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Stopped at", ImGuiTableColumnFlags_WidthStretch, 2.5f);
        ImGui::TableSetupColumn("When", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("##a", ImGuiTableColumnFlags_WidthFixed);
        for (size_t i = 0; i < rows.size(); ++i) {
            const Recon360Unfinished& u = *rows[i];
            ImGui::PushID((int)i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%s%s", fs::u8path(u.spec.videoPath).filename().u8string().c_str(),
                        u.spec.videos.size() > 1 ? (" + " + std::to_string(u.spec.videos.size() - 1) + " more").c_str() : "");
            ImGui::SetItemTooltip("%s\nWorkspace: %s", u.spec.videoPath.c_str(), u.spec.outputDir.c_str());
            ImGui::TableNextColumn();
            int idx = -1;
            for (int s = 0; s < Recon360Live::kStageCount; ++s) if (u.lastStage == Recon360Live::kStages[s]) idx = s;
            const char* what = u.lastStatus == "cancelled" ? "paused in" : u.lastStatus == "failed" ? "failed in"
                             : u.lastStatus == "running" ? "interrupted (app closed / crash) in" : "stopped after";
            ImGui::TextColored(u.lastStatus == "failed" ? kBad : kWarn, "%s %s", what,
                               idx >= 0 ? recon360StageLabel(idx) : "start");
            ImGui::TableNextColumn();
            if (u.updatedAt > 0) {
                std::time_t t = (std::time_t)u.updatedAt;
                std::tm tm{};
#ifdef _WIN32
                localtime_s(&tm, &t);
#else
                localtime_r(&t, &tm);
#endif
                char b[32];
                std::strftime(b, sizeof(b), "%Y-%m-%d %H:%M", &tm);
                ImGui::TextDisabled("%s", b);
            }
            ImGui::TableNextColumn();
            if (ImGui::SmallButton("Resume")) resumeJobs(host, {u.spec});
            ImGui::SameLine();
            if (ImGui::SmallButton("Folder")) recon360Reveal(u.spec.outputDir, false);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (rows.size() > 1 && ImGui::Button("Resume all")) {
        std::vector<Recon360JobSpec> specs;
        for (const auto* u : rows) specs.push_back(u->spec);
        resumeJobs(host, specs);
    }
    ImGui::Separator();
}

void Recon360Panel::drawBatchVideo(Recon360PanelHost& host) {
    syncBatch();
    ImGui::TextWrapped("Pick a folder: every MP4 / MOV / MKV in it is checked, and the 360 videos are reconstructed "
                       "one after another with the settings of the next pages.");
    ImGui::SetNextItemWidth(-110.0f * host.uiScale);
    ImGui::InputTextWithHint("##broot", "folder with 360 videos", batchRootBuf, sizeof(batchRootBuf));
    ImGui::SameLine();
    if (ImGui::Button("Browse Folder")) {
        std::string d = openFolderDialog();
        if (!d.empty()) {
            snprintf(batchRootBuf, sizeof(batchRootBuf), "%s", d.c_str());
            startBatchScan(*host.settings);
        }
    }
    if (ImGui::Checkbox("Include subfolders", &batchRecursive) && batchRootBuf[0]) startBatchScan(*host.settings);
    ImGui::SameLine();
    ImGui::BeginDisabled(!batchRootBuf[0]);
    if (ImGui::Button("Scan")) startBatchScan(*host.settings);
    ImGui::EndDisabled();
    if (!bscan) return;

    bool listed, done;
    std::string error;
    {
        std::lock_guard<std::mutex> lk(bscan->mu);
        listed = bscan->listed;
        done = bscan->done;
        error = bscan->error;
    }
    if (!error.empty()) wrapped(done && batch.empty() ? kBad : kWarn, error);
    if (!listed) { ImGui::TextDisabled("Looking for videos..."); return; }
    if (batch.empty()) { wrapped(kWarn, "No MP4 / MOV / MKV files found here."); return; }

    int probedN = 0;
    double totalSec = 0;
    for (const auto& b : batch) {
        probedN += b.probed ? 1 : 0;
        if (b.selected && b.probe.ok && b.probe.supported) totalSec += b.probe.durationSeconds;
    }
    if (!done) {
        char ov[64];
        snprintf(ov, sizeof(ov), "Checking videos %d / %d", probedN, (int)batch.size());
        ImGui::ProgressBar((float)probedN / (float)batch.size(), ImVec2(-1, 0), ov);
    }
    if (ImGui::SmallButton("Select all usable")) for (auto& b : batch) b.selected = b.probe.ok && b.probe.supported;
    ImGui::SameLine();
    if (ImGui::SmallButton("Select none")) for (auto& b : batch) b.selected = false;
    ImGui::SameLine();
    ImGui::TextDisabled("%d of %d selected, %s of video", batchSelectedCount(), (int)batch.size(),
                        fmtTime(totalSec).c_str());

    const float tableH = std::max(160.0f * host.uiScale, ImGui::GetContentRegionAvail().y - 70.0f * host.uiScale);
    if (ImGui::BeginTable("##batch", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp |
                                            ImGuiTableFlags_BordersInnerV, ImVec2(0, tableH))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("##s", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Video", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("Length", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Resolution", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Check", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < batch.size(); ++i) {
            BatchItem& b = batch[i];
            ImGui::PushID((int)i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const bool usable = b.probed && b.probe.ok && b.probe.supported;
            ImGui::BeginDisabled(!usable);
            bool sel = b.selected && usable;
            if (ImGui::Checkbox("##sel", &sel)) b.selected = sel;
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(b.rel.c_str());
            ImGui::TableNextColumn();
            if (b.probe.ok) ImGui::TextUnformatted(fmtTime(b.probe.durationSeconds).c_str());
            ImGui::TableNextColumn();
            if (b.probe.ok) ImGui::Text("%dx%d", b.probe.width, b.probe.height);
            ImGui::TableNextColumn();
            if (!b.probed) ImGui::TextDisabled("checking...");
            else if (!b.probe.ok) {
                ImGui::TextColored(kBad, "unreadable");
                ImGui::SetItemTooltip("%s", b.probe.error.c_str());
            } else if (!b.probe.supported) {
                ImGui::TextColored(kBad, "not a stitched 360 video");
                std::string why;
                for (const auto& r : b.probe.reasons) why += r + "\n";
                if (!why.empty()) ImGui::SetItemTooltip("%s", why.c_str());
            } else if (b.probe.requiresConfirmation) {
                ImGui::TextColored(kWarn, "2:1, no 360 metadata");
                ImGui::SetItemTooltip("Looks equirectangular but the file carries no spherical metadata. Confirm below.");
            } else {
                ImGui::TextColored(kGood, "360 equirectangular");
            }
            if (b.probed && !b.probe.warnings.empty()) {
                std::string w;
                for (const auto& x : b.probe.warnings) w += x + "\n";
                ImGui::SameLine();
                ImGui::TextColored(kWarn, "(!)");
                ImGui::SetItemTooltip("%s", w.c_str());
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (batchNeedsConfirm())
        ImGui::Checkbox("I confirm the selected videos without 360 metadata are stitched equirectangular (2:1)",
                        &batchConfirm);
    if (ImGui::Checkbox("Combine the selected videos into ONE splat (they show the same place)", &batchCombine) &&
        batchCombine && matchingIdx == 0)
        loopDetection = true;           // clips only join through loop-detection matches
    ImGui::SetItemTooltip("All selected videos become one reconstruction: their frames are solved together, so "
                          "the videos must overlap (walk past the same spots). Uses loop detection "
                          "(vocabulary tree pack) to find where the videos meet. Videos must share one resolution.");
    if (batchCombine) {
        int w = 0, h = 0;
        bool mixed = false;
        for (const auto& b : batch) {
            if (!(b.selected && b.probe.ok && b.probe.supported)) continue;
            if (!w) { w = b.probe.width; h = b.probe.height; }
            mixed = mixed || b.probe.width != w || b.probe.height != h;
        }
        if (mixed) wrapped(kBad, "The selected videos have different resolutions - they cannot be combined.");
    }
}

void Recon360Panel::drawBatchOutput(Recon360PanelHost& host) {
    ImGui::Text(batchCombine ? "Output folder (one workspace for all videos, named after the video folder):"
                             : "Output folder (one workspace per video, named after the file):");
    ImGui::SetNextItemWidth(-110.0f * host.uiScale);
    ImGui::InputText("##bparent", parentBuf, sizeof(parentBuf));
    ImGui::SameLine();
    if (ImGui::Button("Browse Folder")) {
        std::string d = openFolderDialog();
        if (!d.empty()) snprintf(parentBuf, sizeof(parentBuf), "%s", d.c_str());
    }
    planBatch();
    int run = 0, skip = 0, resume = 0;
    for (const auto& b : batch) {
        if (b.plan.empty()) continue;
        if (b.willRun) ++run; else ++skip;
        if (b.plan.rfind("resume", 0) == 0) ++resume;
    }
    if (batchCombine)
        ImGui::Text("%d videos -> 1 splat \"%s\"", run, combinedProject().c_str());
    else
        ImGui::Text("%d to run (%d resuming), %d skipped", run, resume, skip);
    ImGui::TextDisabled("Jobs run one at a time in the Jobs panel; a failed video does not stop the others. Results "
                        "are not opened automatically - open them from the batch table.");
    if (ImGui::BeginTable("##bplan", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0, std::max(140.0f * host.uiScale, ImGui::GetContentRegionAvail().y)))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Video", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("Workspace", ImGuiTableColumnFlags_WidthStretch, 1.5f);
        ImGui::TableSetupColumn("Plan", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableHeadersRow();
        for (const auto& b : batch) {
            if (b.plan.empty()) continue;
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::TextUnformatted(b.rel.c_str());
            ImGui::TableNextColumn(); ImGui::TextUnformatted(b.project.c_str());
            ImGui::TableNextColumn();
            ImGui::TextColored(b.willRun ? (b.plan == "new" ? kGood : kWarn) : kDim, "%s", b.plan.c_str());
        }
        ImGui::EndTable();
    }
}

void Recon360Panel::drawBatchRun(Recon360PanelHost& host) {
    int done = 0, ok = 0, failed = 0, canceled = 0;
    float sum = 0;
    double lastEnd = 0;          // when the last video finished (the timer stops there)
    for (const auto& j : batchJobs) {
        const auto st = j->state.load();
        if (j->finished()) { ++done; lastEnd = std::max(lastEnd, j->endedAt.load()); }
        if (st == ConvertJob::State::Succeeded) ++ok;
        if (st == ConvertJob::State::Failed) ++failed;
        if (st == ConvertJob::State::Canceled) ++canceled;
        sum += j->finished() ? 1.0f : std::max(0.0f, j->progress.load());
    }
    const int n = (int)batchJobs.size();
    const bool allDone = done == n;
    char ov[96];
    snprintf(ov, sizeof(ov), "%d / %d videos finished", done, n);
    ImGui::ProgressBar(n ? sum / n : 1.0f, ImVec2(-1, 0), ov);
    const double end = (allDone && lastEnd > 0) ? lastEnd : jobClockSec();
    ImGui::Text("Succeeded %d   Failed %d   Paused %d   %s %s", ok, failed, canceled,
                allDone ? "Total time" : "Elapsed", fmtTime(end - batchStart).c_str());
    if (ImGui::BeginTable("##brun", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0, std::max(160.0f * host.uiScale, ImGui::GetContentRegionAvail().y - 40.0f * host.uiScale)))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Video", ImGuiTableColumnFlags_WidthStretch, 2.0f);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Progress / message", ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn("##act", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < batchJobs.size(); ++i) {
            const auto& j = batchJobs[i];
            ImGui::PushID((int)i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(batchJobNames[i].c_str());
            ImGui::TableNextColumn();
            switch (j->state.load()) {
                case ConvertJob::State::Queued:    ImGui::TextColored(kDim, "queued"); break;
                case ConvertJob::State::Running:   ImGui::TextColored(ImVec4(0.4f, 0.8f, 1, 1), "running"); break;
                case ConvertJob::State::Succeeded: ImGui::TextColored(kGood, "done"); break;
                case ConvertJob::State::Failed:    ImGui::TextColored(kBad, "failed"); break;
                case ConvertJob::State::Canceled:  ImGui::TextColored(kWarn, "paused"); break;
            }
            ImGui::TableNextColumn();
            if (j->state.load() == ConvertJob::State::Running) {
                ImGui::ProgressBar(std::max(0.0f, j->progress.load()), ImVec2(-1, 0), j->message().c_str());
            } else {
                ImGui::TextWrapped("%s", j->message().c_str());
            }
            ImGui::TableNextColumn();
            const bool hasPly = j->state.load() == ConvertJob::State::Succeeded && j->output.size() > 4 &&
                                j->output.substr(j->output.size() - 4) == ".ply";
            if (hasPly && ImGui::SmallButton("Open") && host.openSplat) host.openSplat(j->output);
            if (j->recon) {
                if (hasPly) ImGui::SameLine();
                if (ImGui::SmallButton("Folder")) recon360Reveal(j->recon->outputDir, false);
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!allDone) {
        if (ImGui::Button("Pause all")) for (const auto& j : batchJobs) if (!j->finished()) JobQueue::cancel(j);
        ImGui::SetItemTooltip("The running video saves a restore point and stops; queued ones do not start. Resume "
                              "later here or from 'Unfinished reconstructions' - also after closing PointForge.");
        ImGui::SameLine();
        if (ImGui::Button("Run in background")) {
            open = false;
            if (host.showJobsPanel) host.showJobsPanel();
        }
    } else {
        if (failed + canceled > 0 && ImGui::Button("Resume paused / failed")) {
            // Same specs + workspaces: finished stages are reused via their hashes.
            for (size_t i = 0; i < batchJobs.size(); ++i) {
                const auto st = batchJobs[i]->state.load();
                if (st == ConvertJob::State::Failed || st == ConvertJob::State::Canceled)
                    batchJobs[i] = host.jobs->enqueueRecon360(*batchJobs[i]->recon, *host.settings, false);
            }
            batchStart = jobClockSec();
            return;
        }
        if (failed + canceled > 0) ImGui::SameLine();
        if (ImGui::Button("Open output folder")) recon360Reveal(parentBuf, false);
        ImGui::SameLine();
        if (ImGui::Button("New batch")) { step = 0; batchJobs.clear(); batchJobNames.clear(); }
        ImGui::SameLine();
        if (ImGui::Button("Close")) open = false;
    }
}

// ---------------------------------------------------------------------------
// preview texture
// ---------------------------------------------------------------------------
void Recon360Panel::uploadPreview() {
    if (!frameDirty || frameRgb.empty()) return;
    frameDirty = false;
    const bool overlay = showMaskOverlay && maskRgb.size() == frameRgb.size();
    if (!frameTex) glGenTextures(1, &frameTex);
    glBindTexture(GL_TEXTURE_2D, frameTex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, frameW, frameH, 0, GL_RGB, GL_UNSIGNED_BYTE,
                 overlay ? maskRgb.data() : frameRgb.data());
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
}

void Recon360Panel::drawPreview(float width) {
    uploadPreview();
    const float h = width * 0.5f;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (frameTex) {
        ImGui::Image((ImTextureID)(intptr_t)frameTex, ImVec2(width, h));
    } else {
        ImGui::Dummy(ImVec2(width, h));
        dl->AddRectFilled(p0, ImVec2(p0.x + width, p0.y + h), IM_COL32(30, 30, 34, 255));
        const char* msg = frameFut.valid() ? "Loading preview frame..." :
                          (!frameErr.empty() ? frameErr.c_str() : "No preview");
        dl->AddText(ImVec2(p0.x + 10, p0.y + 10), IM_COL32(170, 170, 170, 255), msg);
    }
    // Crop shading (top/bottom remove elevation rings; left/right narrow the yaw span).
    const ImU32 shade = IM_COL32(200, 40, 40, 90);
    if (crop[0] > 0) dl->AddRectFilled(p0, ImVec2(p0.x + width, p0.y + h * crop[0]), shade);
    if (crop[1] > 0) dl->AddRectFilled(ImVec2(p0.x, p0.y + h * (1 - crop[1])), ImVec2(p0.x + width, p0.y + h), shade);
    if (crop[2] > 0) dl->AddRectFilled(ImVec2(p0.x + width * (1 - crop[2]), p0.y), ImVec2(p0.x + width, p0.y + h), shade);
    if (crop[3] > 0) dl->AddRectFilled(p0, ImVec2(p0.x + width * crop[3], p0.y + h), shade);
    // Perspective view centres.
    bool unsupported = false;
    auto dirs = recon360ViewDirections(viewsIdx == 1 ? 14 : 8, crop[0], crop[1], crop[2], crop[3], unsupported);
    for (size_t i = 0; i < dirs.size(); ++i) {
        const float x = p0.x + (dirs[i].first + 180.0f) / 360.0f * width;
        const float y = p0.y + (dirs[i].second + 90.0f) / 180.0f * h;
        dl->AddCircleFilled(ImVec2(x, y), 5.0f, IM_COL32(80, 200, 255, 230));
        char b[8];
        snprintf(b, sizeof(b), "%d", (int)i + 1);
        dl->AddText(ImVec2(x + 6, y - 7), IM_COL32(255, 255, 255, 230), b);
    }
    dl->AddRect(p0, ImVec2(p0.x + width, p0.y + h), IM_COL32(120, 120, 130, 255));
}

// ---------------------------------------------------------------------------
// engine packs: download the reconstruction engines (signed catalog on Hugging Face)
// ---------------------------------------------------------------------------
void Recon360Panel::refreshPackStatus() {
    const std::string root = engineRoot();
    packStatus.clear();
    packSel.clear();
    for (const auto& p : catalog.packs) {
        const EnginePackStatus st = engineStatus(root, p);
        packStatus.push_back(st);
        // Preselect what a fresh PC needs; never preselect over a manual (developer) setup.
        const bool need = st.state == EnginePackStatus::State::Missing ||
                          st.state == EnginePackStatus::State::UpdateAvailable;
        packSel.push_back(p.required && need ? 1 : 0);
    }
}

void Recon360Panel::pollCatalog() {
    if (ready(catalogFut)) {
        CatalogResult r = catalogFut.get();
        catalogOk = r.ok;
        catalogErr = r.err;
        if (r.ok) catalog = std::move(r.cat);
        refreshPackStatus();
    }
}

void Recon360Panel::pollEngineJob(Recon360PanelHost& host) {
    if (!engineJob || !engineJob->finished()) return;
    const bool ok = engineJob->state.load() == ConvertJob::State::Succeeded;
    if (!ok) catalogErr = engineJob->message();
    engineJob.reset();
    refreshPackStatus();
    doctor = Recon360Doctor{};
    startDoctor(host, false);           // re-check with the new engines
}

void Recon360Panel::drawLichtfeldDownloadButton(Recon360PanelHost& host) {
    if (!host.settings) return;
    fetchCatalog(host);
    pollCatalog();
    pollEngineJob(host);
    const EnginePack* p = catalogOk ? catalog.find("lichtfeld") : nullptr;
    const bool downloading = engineJob && !engineJob->finished() &&
                             std::find(engineJob->enginePackIds.begin(), engineJob->enginePackIds.end(),
                                       std::string("lichtfeld")) != engineJob->enginePackIds.end();
    if (downloading) {
        ImGui::TextColored(kWarn, "Downloading LichtFeld engine... %d%%",
                           (int)(engineJob->progress.load() * 100.0f));
    } else if (p) {
        ImGui::BeginDisabled(!host.jobs || (engineJob && !engineJob->finished()));
        std::string label = "Download LichtFeld engine (" + fmtBytes(p->downloadBytes()) + ")";
        if (ImGui::Button(label.c_str()) && host.jobs) {
            engineJob = host.jobs->enqueueEnginePacks(catalog, {"lichtfeld"});
            if (host.showJobsPanel) host.showJobsPanel();
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s\n\nLicence: %s", p->description.c_str(), p->license.c_str());
    } else if (catalogFut.valid()) {
        ImGui::TextDisabled("Checking LichtFeld engine download...");
    } else {
        if (ImGui::Button("Download LichtFeld engine...")) {
            show();
        }
        ImGui::SetItemTooltip("Configure or download the LichtFeld engine pack in Preferences > 360 Reconstruction > Environment.");
    }
}

// Fetches the signed catalog in the background (once per session; Engines > Refresh retries), so
// optional packs can show their size and be queued ahead of a job.
void Recon360Panel::fetchCatalog(Recon360PanelHost& host) {
    if (catalogFut.valid() || catalogOk || catalogAutoTried || !engineHasSigningKey()) return;
    const std::string u = host.settings->engineCatalogUrl.empty() ? engineDefaultCatalogUrl()
                                                                  : host.settings->engineCatalogUrl;
    if (u.empty()) return;
    catalogAutoTried = true;
    catalogErr.clear();
    catalogFut = std::async(std::launch::async, [u]() {
        CatalogResult r;
        r.ok = engineFetchCatalog(u, engineRoot(), r.cat, r.err);
        return r;
    });
}

std::vector<std::string> Recon360Panel::neededPacks() const {
    std::vector<std::string> ids;
    if (solverIdx == 1 && !doctor.glomap) ids.push_back("glomap");
    if (loopDetection && matchingIdx == 0 && !doctor.vocabTree) ids.push_back("vocab-tree");
    return ids;
}

void Recon360Panel::queueNeededPacks(Recon360PanelHost& host) {
    if (!host.jobs || !catalogOk || (engineJob && !engineJob->finished())) return;
    std::vector<std::string> ids;
    for (const auto& id : neededPacks())
        if (catalog.find(id)) ids.push_back(id);
    if (ids.empty()) return;
    engineJob = host.jobs->enqueueEnginePacks(catalog, ids);
    std::string names;
    for (const auto& id : ids) names += (names.empty() ? "" : ", ") + id;
    logInfo("[pf360] queued engine download ahead of the job: " + names);
}

// One status line under an option that needs an optional engine pack. Returns true when the
// option will work for the next job (installed, or queued to download before it).
bool Recon360Panel::packOptionRow(Recon360PanelHost& host, const char* packId, bool installed, bool wanted) {
    ImGui::Indent();
    bool ok = installed;
    const EnginePack* p = catalogOk ? catalog.find(packId) : nullptr;
    const bool downloading = engineJob && !engineJob->finished() &&
                             std::find(engineJob->enginePackIds.begin(), engineJob->enginePackIds.end(),
                                       std::string(packId)) != engineJob->enginePackIds.end();
    if (installed) {
        ImGui::TextColored(kGood, "Installed");
    } else if (downloading) {
        ImGui::TextColored(kWarn, "Downloading... %d%%", (int)(engineJob->progress.load() * 100.0f));
        ok = true;
    } else if (p) {
        if (wanted)
            wrapped(kWarn, "Not installed yet: " + fmtBytes(p->downloadBytes()) +
                               " downloads automatically before the job starts.");
        else
            ImGui::TextDisabled("Optional download: %s", fmtBytes(p->downloadBytes()).c_str());
        ImGui::PushID(packId);
        ImGui::BeginDisabled(!host.jobs || (engineJob && !engineJob->finished()));
        if (ImGui::SmallButton("Download now") && host.jobs) {
            engineJob = host.jobs->enqueueEnginePacks(catalog, {std::string(packId)});
            if (host.showJobsPanel) host.showJobsPanel();
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("%s\n\nLicence: %s", p->description.c_str(), p->license.c_str());
        ImGui::PopID();
        ok = wanted;
    } else if (catalogFut.valid()) {
        ImGui::TextDisabled("Checking the download size...");
    } else {
        wrapped(wanted ? kWarn : kDim,
                std::string("Not installed, and no download is available right now") +
                    (catalogErr.empty() ? "" : " (" + catalogErr + ")") +
                    ". Install it under Environment > Engines (download)." +
                    (wanted ? " Without it the job falls back to the default." : ""));
    }
    ImGui::Unindent();
    return ok;
}

void Recon360Panel::drawEngines(Recon360PanelHost& host) {
    ImGui::SeparatorText("Engines (download)");
    if (!catalogUrlLoaded) {
        snprintf(catalogUrlBuf, sizeof(catalogUrlBuf), "%s", host.settings->engineCatalogUrl.c_str());
        catalogUrlLoaded = true;
    }
    pollCatalog();
    pollEngineJob(host);
    // A running install job
    if (engineJob) {
        ImGui::ProgressBar(engineJob->progress.load(), ImVec2(-1, 0));
        ImGui::TextWrapped("%s", engineJob->message().c_str());
        if (ImGui::Button("Pause download")) JobQueue::cancel(engineJob);
        ImGui::SetItemTooltip("Stops now. Downloaded parts are kept; Install again resumes where it stopped.");
        return;
    }

    const std::string url = host.settings->engineCatalogUrl.empty() ? engineDefaultCatalogUrl()
                                                                    : host.settings->engineCatalogUrl;
    if (!engineHasSigningKey()) {
        wrapped(kDim, "This build has no engine signing key, so it cannot download engines. Developers: run "
                      "scripts\\pf360\\engine_packs.py keygen and rebuild (docs/360-reconstruction.md, Engine packs).");
    } else if (url.empty()) {
        wrapped(kDim, "No engine download location configured. Set the catalog URL under 'Download source' below.");
    } else if (catalogFut.valid()) {
        ImGui::TextDisabled("Checking available engines...");
    } else if (!catalogOk) {
        ImGui::TextWrapped("Download the engines that turn 360 video into Gaussian splats (Python + PyTorch + "
                           "Nerfstudio, COLMAP, FFmpeg; about 5 GB download). An NVIDIA GPU is required for training.");
        if (ImGui::Button("Check available engines")) {
            const std::string u = url;
            catalogErr.clear();
            catalogFut = std::async(std::launch::async, [u]() {
                CatalogResult r;
                r.ok = engineFetchCatalog(u, engineRoot(), r.cat, r.err);
                return r;
            });
        }
    } else {
        uint64_t dl = 0;
        std::vector<std::string> ids;
        if (ImGui::BeginTable("##packs", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("##sel", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableSetupColumn("Engine");
            ImGui::TableSetupColumn("Status");
            ImGui::TableSetupColumn("Download", ImGuiTableColumnFlags_WidthFixed);
            ImGui::TableHeadersRow();
            for (size_t i = 0; i < catalog.packs.size() && i < packStatus.size(); ++i) {
                const EnginePack& p = catalog.packs[i];
                const EnginePackStatus& st = packStatus[i];
                ImGui::PushID((int)i);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                bool sel = packSel[i] != 0;
                if (ImGui::Checkbox("##s", &sel)) packSel[i] = sel ? 1 : 0;
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(p.title.c_str());
                ImGui::SetItemTooltip("%s\n\nVersion %s\nLicence: %s", p.description.c_str(), p.version.c_str(),
                                      p.license.c_str());
                ImGui::TableNextColumn();
                switch (st.state) {
                    case EnginePackStatus::State::Installed: ImGui::TextColored(kGood, "Installed"); break;
                    case EnginePackStatus::State::UpdateAvailable: ImGui::TextColored(kWarn, "Update available"); break;
                    case EnginePackStatus::State::SelfManaged:
                        ImGui::TextColored(kDim, "Present (manual setup)");
                        ImGui::SetItemTooltip("This folder was set up outside the installer. Installing the pack keeps "
                                              "it as a .backup-<date> folder next to the new one.");
                        break;
                    default: ImGui::TextColored(p.required ? kBad : kDim, p.required ? "Not installed" : "Optional"); break;
                }
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(fmtBytes(p.downloadBytes()).c_str());
                if (sel) { dl += p.downloadBytes(); ids.push_back(p.id); }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        const uint64_t need = engineRequiredBytes(catalog, ids);
        const uint64_t freeB = engineFreeBytes(engineRoot());
        ImGui::BeginDisabled(ids.empty());
        if (ImGui::Button(ids.empty() ? "Install selected" : ("Install selected (" + fmtBytes(dl) + " download)").c_str()))
            engineConfirmOpen = true;
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Refresh")) { catalogOk = false; catalogErr.clear(); }
        if (!ids.empty()) {
            ImGui::TextDisabled("Needs about %s free disk space (%s free).", fmtBytes(need).c_str(),
                                freeB ? fmtBytes(freeB).c_str() : "unknown");
        }

        if (engineConfirmOpen) { ImGui::OpenPopup("Install 360 engines?"); engineConfirmOpen = false; }
        if (ImGui::BeginPopupModal("Install 360 engines?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Download %s and install into:", fmtBytes(dl).c_str());
            ImGui::TextDisabled("%s", engineRoot().c_str());
            for (const auto& id : ids) {
                const EnginePack* p = catalog.find(id);
                ImGui::BulletText("%s - %s", p->title.c_str(), fmtBytes(p->downloadBytes()).c_str());
                ImGui::Indent();
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 520.0f * host.uiScale);
                ImGui::TextDisabled("Licence: %s", p->license.c_str());
                ImGui::PopTextWrapPos();
                ImGui::Unindent();
            }
            ImGui::Spacing();
            ImGui::PushTextWrapPos(560.0f * host.uiScale);
            ImGui::TextWrapped("The catalog is signed and every file is checked (size + SHA-256) before anything is "
                               "unpacked or run. Downloads resume if interrupted. Existing folders set up by hand are "
                               "kept as .backup copies, not deleted.");
            ImGui::PopTextWrapPos();
            const bool enough = !freeB || freeB >= need;
            if (!enough) wrapped(kBad, "Not enough disk space: " + fmtBytes(need) + " needed, " + fmtBytes(freeB) + " free.");
            ImGui::BeginDisabled(!enough);
            if (ImGui::Button("Download and install")) {
                if (host.jobs) {
                    engineJob = host.jobs->enqueueEnginePacks(catalog, ids);
                    if (host.showJobsPanel) host.showJobsPanel();
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }
    if (!catalogErr.empty()) wrapped(kBad, catalogErr);

    if (ImGui::TreeNode("Download source")) {
        ImGui::SetNextItemWidth(-1);
        if (ImGui::InputTextWithHint("##caturl", engineDefaultCatalogUrl().empty() ? "https://huggingface.co/.../catalog.json"
                                                                                    : engineDefaultCatalogUrl().c_str(),
                                     catalogUrlBuf, sizeof(catalogUrlBuf))) {
            host.settings->engineCatalogUrl = catalogUrlBuf;
            catalogOk = false;
            if (host.saveSettings) host.saveSettings();
        }
        ImGui::TextDisabled("Empty = built-in location. Any mirror works: the catalog's signature is checked against "
                            "the key built into PointForge.");
        ImGui::TreePop();
    }
}

// ---------------------------------------------------------------------------
// environment settings (wizard + Preferences)
// ---------------------------------------------------------------------------
void Recon360Panel::drawEnvironmentSettings(Recon360PanelHost& host) {
    pollAsync();
    drawEngines(host);
    ImGui::SeparatorText("Tool locations");
    constexpr int kFields = 7;
    std::string* fields[kFields] = {&host.settings->workerPython, &host.settings->nsPython, &host.settings->colmapExe,
                                    &host.settings->ffmpegExe, &host.settings->ffprobeExe,
                                    &host.settings->maskModelDir, &host.settings->lichtfeldExe};
    static const char* labels[kFields] = {"Worker Python", "Nerfstudio Python", "COLMAP", "FFmpeg", "FFprobe",
                                          "Masking model", "LichtFeld-Studio"};
    static const char* tips[kFields] = {
        "Interpreter that runs the pf360 worker (Python 3.8+, standard library only). Empty = py launcher / PATH.",
        "python.exe of the environment where Nerfstudio + CUDA PyTorch are installed. Empty = "
        "%LOCALAPPDATA%\\ViitorX\\PointForge\\engines\\pf360-env, then PATH.",
        "colmap.exe (3.11.x for Nerfstudio 1.1.5). Empty = PATH, then engines\\colmap-conda, engines\\colmap.",
        "ffmpeg.exe. Empty = PATH.", "ffprobe.exe. Empty = next to ffmpeg / PATH.",
        "Folder of the optional segmentation model (config.json + model.safetensors). Empty = "
        "%LOCALAPPDATA%\\ViitorX\\PointForge\\engines\\models\\upernet-convnext-base-ade20k, installed by "
        "scripts\\pf360\\setup_masking.ps1.",
        "LichtFeld-Studio.exe (standalone executable). Empty = engines\\lichtfeld\\LichtFeld-Studio.exe, "
        "PF360_LICHTFELD, or PATH."};
    if (!pathBufsLoaded) {
        for (int i = 0; i < kFields; ++i) snprintf(pathBufs[i], sizeof(pathBufs[i]), "%s", fields[i]->c_str());
        pathBufsLoaded = true;
    }
    bool changed = false;
    for (int i = 0; i < kFields; ++i) {
        ImGui::PushID(i);
        ImGui::SetNextItemWidth(-90.0f * host.uiScale);
        if (ImGui::InputTextWithHint(labels[i], "auto-detect", pathBufs[i], sizeof(pathBufs[i]))) {
            *fields[i] = pathBufs[i];
            changed = true;
        }
        ImGui::SetItemTooltip("%s", tips[i]);
        if (i == 5) {               // masking model: a folder (no ... button)
            ImGui::PopID();
            continue;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("...")) {
            std::string f = openFileDialog("Executables\0*.exe\0All Files\0*.*\0");
            if (!f.empty()) {
                snprintf(pathBufs[i], sizeof(pathBufs[i]), "%s", f.c_str());
                *fields[i] = f;
                changed = true;
            }
        }
        ImGui::PopID();
    }
    if (changed && host.saveSettings) host.saveSettings();
    const std::string py = recon360FindPython(*host.settings);
    const std::string lfs = recon360FindLichtfeld(*host.settings);
    ImGui::TextDisabled("Worker: %s", recon360WorkerRoot().empty() ? "NOT FOUND" : recon360WorkerRoot().c_str());
    ImGui::TextDisabled("Python: %s", py.empty() ? "NOT FOUND" : py.c_str());
    ImGui::TextDisabled("LichtFeld: %s", lfs.empty() ? "not found (engines/lichtfeld)" : lfs.c_str());
    if (doctorFut.valid()) {
        ImGui::TextDisabled(doctorDeep ? "Running full diagnostic (imports PyTorch, may take a minute)..."
                                       : "Running quick diagnostic...");
    } else {
        if (ImGui::Button("Quick check")) startDoctor(host, true);
        ImGui::SameLine();
        if (ImGui::Button("Full diagnostic")) startDoctor(host, false);
        ImGui::SetItemTooltip("Also imports PyTorch in the Nerfstudio env to verify CUDA and list training methods.");
    }
    if (!doctor.error.empty()) wrapped(kBad, "Diagnostic could not run: " + doctor.error);
    if (doctor.ran) {
        if (ImGui::BeginTable("##doctor", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            for (const auto& c : doctor.checks) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(c.name.c_str());
                ImGui::TableNextColumn();
                const ImVec4 col = c.status == "PASS" ? kGood : c.status == "FAIL" ? kBad : c.status == "WARN" ? kWarn : kDim;
                ImGui::TextColored(col, "%s", c.status.c_str());
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", c.detail.c_str());
                if (!c.fix.empty()) ImGui::SetItemTooltip("Fix: %s", c.fix.c_str());
            }
            ImGui::EndTable();
        }
        ImGui::TextColored(doctor.ready ? kGood : kBad, "Overall: %s", doctor.ready ? "READY" : "NOT READY");
        if (!doctor.ready)
            ImGui::TextWrapped("Hover a FAIL row for the fix. Missing engines: use 'Engines (download)' above. "
                               "Developers can instead run scripts\\pf360\\setup_environment.ps1.");
    }
}

// ---------------------------------------------------------------------------
// steps
// ---------------------------------------------------------------------------
void Recon360Panel::drawStepVideo(Recon360PanelHost& host) {
    ImGui::TextWrapped("Select a stitched equirectangular 360-degree video (MP4 / MOV / MKV). You can also drop a "
                       "video file onto the PointForge window.");
    ImGui::SetNextItemWidth(-110.0f * host.uiScale);
    ImGui::InputTextWithHint("##video", "path to 360 video", videoBuf, sizeof(videoBuf));
    ImGui::SameLine();
    if (ImGui::Button("Browse Video")) {
        std::string f = openFileDialog("360 Video\0*.mp4;*.mov;*.mkv\0All Files\0*.*\0");
        if (!f.empty()) snprintf(videoBuf, sizeof(videoBuf), "%s", f.c_str());
    }
    ImGui::SetNextItemWidth(-110.0f * host.uiScale);
    ImGui::InputTextWithHint("##gpxdir", "GPX folder (optional: auto checks beside MP4 / ../GPX)", gpxDirBuf, sizeof(gpxDirBuf));
    ImGui::SameLine();
    if (ImGui::Button("GPX Folder")) {
        std::string d = openFolderDialog();
        if (!d.empty()) snprintf(gpxDirBuf, sizeof(gpxDirBuf), "%s", d.c_str());
    }
    if (videoBuf[0] && probedPath != videoBuf && !probeFut.valid()) startProbe(host);

    if (probeFut.valid()) {
        ImGui::TextDisabled("Inspecting video (metadata, projection, sampled quality screen)...");
        return;
    }
    if (probedPath.empty()) return;
    if (!probe.ok) {
        wrapped(kBad, "Cannot use this file: " + (probe.error.empty() ? std::string("unknown error") : probe.error));
        return;
    }
    ImGui::Separator();
    const float avail = ImGui::GetContentRegionAvail().x;
    if (ImGui::BeginTable("##vinfo", 2, ImGuiTableFlags_SizingFixedFit)) {
        auto row = [](const char* k, const std::string& v) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::TextDisabled("%s", k);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(v.c_str());
        };
        char b[128];
        row("File", probe.fileName);
        snprintf(b, sizeof(b), "%d x %d", probe.width, probe.height); row("Resolution", b);
        row("Duration", fmtTime(probe.durationSeconds));
        snprintf(b, sizeof(b), "%.3f", probe.fps); row("FPS", probe.fps > 0 ? b : "unknown");
        row("Codec", probe.codec + " / " + probe.pixelFormat);
        row("Frames in file", probe.frameCount >= 0 ? fmtCount((uint64_t)probe.frameCount) : "unknown");
        row("File size", fmtBytes(probe.fileSizeBytes));
        row("Audio", probe.hasAudio ? "yes (ignored)" : "no");
        row("Projection", probe.projection + " (" + probe.projectionConfidence + ")");
        ImGui::EndTable();
    }
    for (const auto& r : probe.reasons) wrapped(probe.supported ? kDim : kBad, r);
    if (!probe.supported) {
        wrapped(kBad, "This input is not supported in this version: only stitched, monoscopic equirectangular video "
                      "can be reconstructed. Dual-fisheye / raw camera files must be stitched in the camera "
                      "vendor's software first.");
        return;
    }
    if (probe.requiresConfirmation)
        ImGui::Checkbox("I confirm this is a stitched equirectangular (2:1) 360 video", &projectionConfirmed);
    for (const auto& w : probe.warnings) wrapped(kWarn, "Warning: " + w);

    // representative frame
    if (frameRgb.empty() && !frameFut.valid() && frameErr.empty()) {
        const Recon360Settings s = *host.settings;
        const std::string v = probedPath;
        const double t = probe.durationSeconds * 0.5;
        frameFut = std::async(std::launch::async, [s, v, t]() {
            FrameResult r;
            r.ok = recon360ExtractFrame(s, v, t, 768, r.rgb, r.w, r.h, r.err);
            return r;
        });
    }
    drawPreview(std::min(avail, 640.0f * host.uiScale));

    ImGui::Spacing();
    if (ImGui::CollapsingHeader("Capture guidance")) {
        ImGui::TextWrapped(
            "- Walk through the space: a camera that only rotates in place gives no depth (parallax).\n"
            "- Move steadily at walking pace; avoid fast turns and motion blur.\n"
            "- Keep the camera at a consistent height; avoid lighting changes.\n"
            "- Static scenes only: people or cars that move create ghosts and floaters (dynamic/4D "
            "reconstruction is not supported in this version).\n"
            "- The operator / tripod / selfie stick is usually at the bottom of the panorama: use the bottom "
            "crop on the next page. A crop cannot remove everything.");
    }
}

void Recon360Panel::drawStepProcessing(Recon360PanelHost& host) {
    const float dur = (float)probe.durationSeconds;
    if (batchMode) {
        ImGui::SeparatorText("Batch");
        wrapped(kDim, "These settings apply to all " + std::to_string(batchSelectedCount()) +
                          " selected videos. Each video is processed over its full length. The preview and the "
                          "numbers below use the first one as an example: " + fs::u8path(probedPath).filename().u8string());
    } else {
        ImGui::SeparatorText("Time range");
        ImGui::SetNextItemWidth(260.0f * host.uiScale);
        if (ImGui::DragFloatRange2("Start / end (s)", &startSec, &endSec, 0.1f, 0.0f, dur, "%.1f", "%.1f",
                                   ImGuiSliderFlags_AlwaysClamp)) {
            if (endSec - startSec < 1.0f) endSec = std::min(dur, startSec + 1.0f);
            if (framesAuto && presetIdx < (int)presets.size())
                targetFrames = recon360FramesForWindow(presets[(size_t)presetIdx], endSec - startSec);
        }
    }
    ImGui::SeparatorText("Frame sampling");
    ImGui::Checkbox("Follow quality preset", &framesAuto);
    if (batchMode)
        helpMarker(framesAuto ? "Batch: each video gets its own frame count from the preset's frames-per-second rule."
                              : "Batch: every video uses this same frame count.");
    helpMarker("Presets pick ~N frames per second of the selected range (Preview 1, Balanced/High 3), clamped. "
               "More frames are not always better: redundant frames add processing time without adding new "
               "camera positions.");
    ImGui::BeginDisabled(framesAuto);
    ImGui::SetNextItemWidth(200.0f * host.uiScale);
    ImGui::SliderInt("Target frames", &targetFrames, 2, 2000, "%d", ImGuiSliderFlags_AlwaysClamp);
    ImGui::EndDisabled();
    const double window = std::max(0.001f, endSec - startSec);
    ImGui::TextDisabled("= one frame every %.2f s (%.2f frames/s)", window / std::max(1, targetFrames),
                        targetFrames / window);
    if (probe.fps > 0 && targetFrames > window * probe.fps)
        wrapped(kWarn, "More frames requested than the range contains; all available frames will be used.");

    ImGui::SeparatorText("Perspective views");
    ImGui::RadioButton("8 views per frame", &viewsIdx, 0);
    ImGui::SameLine();
    ImGui::RadioButton("14 views per frame (more overlap)", &viewsIdx, 1);
    ImGui::TextDisabled("All views of one frame share the same camera position; Nerfstudio + COLMAP solve them as "
                        "a rig of rotated cameras.");
    ImGui::SeparatorText("Crop (removes view directions, Nerfstudio semantics)");
    ImGui::SetNextItemWidth(150.0f * host.uiScale);
    ImGui::SliderFloat("Top", &crop[0], 0.0f, 0.45f, "%.2f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f * host.uiScale);
    ImGui::SliderFloat("Bottom", &crop[1], 0.0f, 0.45f, "%.2f");
    helpMarker("Fraction of the vertical 180 degrees. Bottom crop is the usual way to drop the operator, tripod "
               "or selfie stick. Large crops remove whole rings of views.");
    ImGui::SetNextItemWidth(150.0f * host.uiScale);
    ImGui::SliderFloat("Left", &crop[2], 0.0f, 0.45f, "%.2f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.0f * host.uiScale);
    ImGui::SliderFloat("Right", &crop[3], 0.0f, 0.45f, "%.2f");
    helpMarker("Fraction of the horizontal 360 degrees: narrows the yaw span that views are generated in.");
    if (ImGui::SmallButton("Reset crop")) crop[0] = crop[1] = crop[2] = crop[3] = 0;

    const int ipe = viewsIdx == 1 ? 14 : 8;
    const int vpf = recon360ViewsPerFrame(ipe, crop[0], crop[1], crop[2], crop[3]);
    drawPreview(std::min(ImGui::GetContentRegionAvail().x, 560.0f * host.uiScale));
    if (vpf < 0) {
        wrapped(kBad, "This top + bottom crop combination removes a whole ring of views, which Nerfstudio's "
                      "projection cannot handle. Reduce the top or bottom crop.");
    } else if (vpf == 0) {
        wrapped(kBad, "The crop removes every view.");
    } else {
        ImGui::Text("%d frames x %d views = %s perspective images (%d x %d px each)", targetFrames, vpf,
                    fmtCount((uint64_t)targetFrames * (uint64_t)vpf).c_str(),
                    recon360PerspectiveSize(probe.width, probe.height, ipe),
                    recon360PerspectiveSize(probe.width, probe.height, ipe));
    }
    ImGui::SeparatorText("Feature matching (COLMAP)");
    ImGui::SetNextItemWidth(160.0f * host.uiScale);
    ImGui::Combo("Matching", &matchingIdx, kMatching, 3);
    helpMarker("sequential: matches neighbouring images in capture order (Nerfstudio's default for video, fast).\n"
               "exhaustive: every pair (robust, slow beyond ~500 images).\n"
               "vocab_tree: scalable retrieval (Nerfstudio downloads a vocabulary file on first use).");
    drawCameraSolve(host);
    drawMasking(host);
}

// Camera solve: which solver finds the camera positions, and the speed / robustness knobs.
// Every choice explains its effect with a concrete example, so users know what they trade.
void Recon360Panel::drawCameraSolve(Recon360PanelHost& host) {
    ImGui::SeparatorText("Camera solve (speed vs. robustness)");
    if (!doctor.ran && !doctorFut.valid() && doctor.error.empty()) startDoctor(host, false);
    pollCatalog();
    pollEngineJob(host);
    if (solverIdx == 1 || loopDetection) fetchCatalog(host);   // sizes for the packs they need
    const float wrapW = std::min(ImGui::GetContentRegionAvail().x, 640.0f * host.uiScale);
    auto explain = [&](const char* text) {
        ImGui::Indent();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrapW);
        ImGui::TextDisabled("%s", text);
        ImGui::PopTextWrapPos();
        ImGui::Unindent();
    };

    // 1. Solver
    ImGui::TextUnformatted("Camera solver");
    ImGui::RadioButton("COLMAP incremental (default)", &solverIdx, 0);
    explain("Adds the views one at a time and re-optimises as it goes. Proven on PointForge's test clips. On long "
            "walks it is slow and can split the path into many separate pieces. Example: a 3-minute walk with "
            "2,000 frames x 14 views (28,000 images) kept this solver busy for many hours, mostly re-optimising.");
    ImGui::RadioButton("GLOMAP global (faster, optional download)", &solverIdx, 1);
    explain("Solves all cameras together in one pass (rotations first, then positions, then one refinement). "
            "Usually several times faster on long walks, and it does not grow the path piece by piece. "
            "Example: 60 frames of a real walk (840 views): GLOMAP 2 min 40 s, one piece with 810 views; "
            "COLMAP 5 min 40 s, 13 pieces, the largest 323 views. Trade-offs: needs good matches across the "
            "whole video, and it is newer in PointForge. If GLOMAP fails, the job automatically falls back to "
            "COLMAP incremental.");
    if (solverIdx == 1 || !doctor.glomap) packOptionRow(host, "glomap", doctor.glomap, solverIdx == 1);

    // 2. Loop detection
    ImGui::Spacing();
    ImGui::BeginDisabled(matchingIdx != 0);
    ImGui::Checkbox("Loop detection (fewer, larger pieces)", &loopDetection);
    ImGui::EndDisabled();
    if (matchingIdx != 0) ImGui::SetItemTooltip("Only for sequential matching.");
    explain("Sequential matching only compares neighbouring frames. With loop detection every 10th image is also "
            "compared with its 50 most similar images anywhere in the video. Example: you walk round a building "
            "and come back to the entrance, or a dark corridor breaks the chain - the two sides now get matched, "
            "so the camera path stays in one piece instead of several that cannot be joined. Measured on 840 views "
            "of a real walk: twice as many matched image pairs (3,595 -> 7,037); matching took about twice as long "
            "and the solve too (GLOMAP 2 min 40 s -> 7 min 41 s; COLMAP incremental became much slower still). "
            "Worth it when the path revisits places or keeps breaking into pieces; on a short one-way walk "
            "it mostly costs time.");
    if (matchingIdx == 0 && (loopDetection || !doctor.vocabTree))
        packOptionRow(host, "vocab-tree", doctor.vocabTree, loopDetection);

    // 3. Global refinement interval (COLMAP incremental + the extension rounds)
    ImGui::Spacing();
    static const char* kRefine[] = {"Thorough (COLMAP default)", "Balanced (recommended)", "Fast"};
    ImGui::SetNextItemWidth(220.0f * host.uiScale);
    ImGui::Combo("Re-optimise the whole model", &refineIdx, kRefine, 3);
    switch (refineIdx) {
        case 0:
            explain("After every 500 new views COLMAP re-optimises every camera and point. Most accurate, slowest. "
                    "Example: at 20,000 views one full re-optimisation took 7-20 minutes, and registering the "
                    "next 500 views only ~20 seconds - so ~95% of the time is spent re-optimising.");
            break;
        case 2:
            explain("Re-optimises only after the model grows by 20%. Fewest pauses; small errors can build up a "
                    "little more between them on long straight walks. Example: from 10,000 views the next full "
                    "re-optimisation comes at 12,000.");
            break;
        default:
            explain("Re-optimises after 10% growth (COLMAP's own rule) instead of every 500 views. Small models "
                    "behave exactly like Thorough; big ones re-optimise 3-4x less often. Example: from 20,000 views "
                    "the next one comes at 22,000 instead of 20,500.");
            break;
    }
    if (solverIdx == 1) explain("(With GLOMAP this applies only when the job has to fall back to COLMAP or grows "
                                "the model with extension rounds.)");

    // 4. GPU bundle adjustment
    ImGui::Spacing();
    ImGui::Checkbox("Use the GPU for re-optimisation (experimental)", &gpuBA);
    explain("Asks COLMAP to run bundle adjustment on the NVIDIA GPU. This COLMAP build has no GPU solver for "
            "large problems, so big re-optimisations still run on the CPU (the log says 'Falling back to "
            "CPU-based sparse solvers'). Example: on an 840-view test it was slower, 7 min 21 s instead of "
            "5 min 40 s on the CPU. Leave it off unless you are testing. No download."); 
}

std::string Recon360Panel::maskGroups() const {
    std::string g;
    auto add = [&](bool on, const char* name) { if (on) { if (!g.empty()) g += ","; g += name; } };
    add(maskPeople, "people");
    add(maskVehicles, "vehicles");
    add(maskAnimals, "animals");
    add(maskSky, "sky");
    return g;
}

void Recon360Panel::drawMasking(Recon360PanelHost& host) {
    ImGui::SeparatorText("Masking (optional)");
    if (!doctor.ran && !doctorFut.valid() && doctor.error.empty()) startDoctor(host, false);
    if (doctorFut.valid() && !doctor.ran) {
        ImGui::TextDisabled("Checking whether the masking add-on is installed...");
        return;
    }
    if (!doctor.masking) {
        wrapped(kDim, "Masking is not installed. It removes people, vehicles, animals or sky from the "
                      "reconstruction (moving objects otherwise leave ghosts and floaters). Install it with "
                      "scripts\\pf360\\setup_masking.ps1 (~0.5 GB: UperNet-ConvNeXt segmentation model, MIT "
                      "licence), then run the Full diagnostic again.");
        maskEnabled = false;
        objectLabels = false;
        ImGui::BeginDisabled();
        ImGui::Checkbox("Object labels (needs segmentation model)", &objectLabels);
        ImGui::EndDisabled();
        return;
    }
    ImGui::Checkbox("Object labels (needs segmentation model)", &objectLabels);
    helpMarker("Post-training stage: runs ADE20K semantic segmentation on perspective views and lifts per-splat labels to <ply>.labels.bin for the Scene Classes panel.");
    ImGui::Checkbox("Mask out moving / unwanted content", &maskEnabled);
    helpMarker("Every perspective view is segmented on the GPU (ADE20K classes). Masked pixels are ignored by "
               "COLMAP feature extraction and excluded from Gaussian training, so people walking past or passing "
               "traffic do not turn into ghosts.");
    ImGui::BeginDisabled(!maskEnabled);
    ImGui::Checkbox("People", &maskPeople);
    ImGui::SetItemTooltip("Includes what they ride (bicycles, motorbikes).");
    ImGui::SameLine();
    ImGui::Checkbox("Vehicles", &maskVehicles);
    ImGui::SetItemTooltip("Cars, buses, trucks, vans, bikes, boats. Also removes PARKED vehicles.");
    ImGui::SameLine();
    ImGui::Checkbox("Animals", &maskAnimals);
    ImGui::SameLine();
    ImGui::Checkbox("Sky", &maskSky);
    ImGui::SetItemTooltip("Sky is infinitely far and adds floaters. Masking it leaves the sky empty in the splat.");
    ImGui::SetNextItemWidth(160.0f * host.uiScale);
    ImGui::SliderInt("Grow mask (px)", &maskDilate, 0, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
    helpMarker("Expands every masked region so edges (motion blur, shadows close to people) are excluded too.");
    const std::string groups = maskGroups();
    if (maskEnabled && groups.empty()) wrapped(kWarn, "Select at least one category, or turn masking off.");
    const std::string key = groups + "|" + std::to_string(maskDilate);
    if (maskFut.valid()) {
        ImGui::TextDisabled("Segmenting the preview frame (first run loads the model)...");
    } else {
        ImGui::BeginDisabled(frameRgb.empty() || groups.empty());
        if (ImGui::Button("Preview masks on this frame")) {
            const Recon360Settings s = *host.settings;
            const std::vector<unsigned char> rgb = frameRgb;
            const int w = frameW, h = frameH, dil = maskDilate;
            maskErr.clear();
            maskFut = std::async(std::launch::async, [s, rgb, w, h, groups, dil, key]() {
                MaskResult r;
                r.key = key;
                r.ok = recon360MaskPreview(s, rgb, w, h, groups, dil, r.rgb, r.masked, r.err);
                return r;
            });
        }
        ImGui::EndDisabled();
        if (!maskRgb.empty()) {
            ImGui::SameLine();
            if (ImGui::Checkbox("Show overlay", &showMaskOverlay)) frameDirty = true;
            if (maskKey == key)
                ImGui::TextDisabled("%.1f%% of the panorama is masked (red).", maskFraction * 100.0f);
            else
                ImGui::TextDisabled("Settings changed since the preview - preview again.");
        }
    }
    if (!maskErr.empty()) wrapped(kBad, "Mask preview failed: " + maskErr);
    ImGui::EndDisabled();
}

void Recon360Panel::drawStepQuality(Recon360PanelHost& host) {
    if (presets.empty() && presetErr.empty()) presets = recon360LoadPresets(presetErr);
    if (!presetErr.empty()) { wrapped(kBad, presetErr); return; }
    // GPU / environment summary (quick check runs automatically once).
    if (!doctor.ran && !doctorFut.valid() && doctor.error.empty()) startDoctor(host, false);
    if (doctorFut.valid()) ImGui::TextDisabled("Checking GPU and reconstruction environment...");
    else if (doctor.ran) {
        if (!doctor.gpuName.empty())
            ImGui::Text("GPU: %s  |  %d MB total, %d MB free", doctor.gpuName.c_str(), doctor.gpuTotalMB, doctor.gpuFreeMB);
        else
            wrapped(kWarn, "No NVIDIA GPU detected (nvidia-smi). Gaussian training needs a CUDA GPU.");
        ImGui::TextColored(doctor.cuda ? kGood : kBad, "CUDA in Nerfstudio env: %s", doctor.cuda ? "available" : "NOT available");
        if (!doctor.methods.empty()) {
            std::string m;
            for (const auto& s : doctor.methods) m += (m.empty() ? "" : ", ") + s;
            ImGui::TextDisabled("Installed training methods: %s", m.c_str());
        }
        if (!doctor.ready) {
            wrapped(kBad, "The reconstruction environment is not ready - open Environment below to download the "
                          "engines.");
        }
    } else if (!doctor.error.empty()) wrapped(kBad, doctor.error);

    // --- Training engine selector (drawn above/independent of presets) ---
    ImGui::SeparatorText("Training engine");
    std::string lfsExe, lfsDisabledTip;
    const bool lfsAvail = checkLichtfeldAvailability(host.settings, doctor, &lfsExe, &lfsDisabledTip);
    if (!lfsAvail && engineIdx == 0) {
        engineIdx = 1;  // fall back gracefully to Nerfstudio
        if (presetIdx < 3) applyPreset(presetIdx);
    }

    const char* kEngines[] = {"LichtFeld (recommended)", "Nerfstudio"};
    ImGui::BeginDisabled(!lfsAvail);
    ImGui::SetNextItemWidth(220.0f * host.uiScale);
    if (ImGui::Combo("Training engine", &engineIdx, kEngines, 2)) {
        if (host.settings) host.settings->trainingEngine = (engineIdx == 0) ? "lichtfeld" : "nerfstudio";
        if (host.saveSettings) host.saveSettings();
        if (presetIdx < 3) applyPreset(presetIdx);
    }
    ImGui::EndDisabled();
    if (!lfsAvail && !lfsDisabledTip.empty()) ImGui::SetItemTooltip("%s", lfsDisabledTip.c_str());
    if (!lfsAvail && lfsExe.empty()) {
        drawLichtfeldDownloadButton(host);
    }

    // Impact text using measured A/B numbers
    if (engineIdx == 0) {
        ImGui::TextWrapped("LichtFeld: about 3x faster training in our 10 s test (Nerfstudio run was CPU-contended). "
                           "Numbers measured at full resolution: MRNF +1.20 dB PSNR (LPIPS 0.217); "
                           "MCMC is fastest with highest PSNR (+1.53 dB) but softer detail (LPIPS 0.246 vs MRNF 0.217). "
                           "NVIDIA driver >= 570 and compute capability >= 7.5 needed.");
    } else {
        ImGui::TextWrapped("Nerfstudio: previous engine, kept as fallback. Quality ~-1.2 dB PSNR vs LichtFeld on 10 s test (measured at full resolution).");
    }

    // LichtFeld strategy selector (for all presets when LichtFeld is chosen)
    if (engineIdx == 0) {
        const char* kStrategies[] = {"Quality (MRNF)", "Fast (MCMC)"};
        ImGui::SetNextItemWidth(220.0f * host.uiScale);
        if (ImGui::Combo("Strategy", &lfsStrategyIdx, kStrategies, 2)) {
            if (host.settings) host.settings->lfsStrategy = (lfsStrategyIdx == 0) ? "mrnf" : "mcmc";
            if (host.saveSettings) host.saveSettings();
        }
        helpMarker("MRNF: 259 s, +1.20 dB PSNR (3119 MiB VRAM). MCMC: 183 s, +1.53 dB PSNR (2529 MiB VRAM) on 10 s clip.");
    }
    ImGui::Spacing();

    // --- Quality preset selector ---
    ImGui::SeparatorText("Quality preset");
    const char* names[4] = {"Preview", "Balanced", "High Quality", "Custom"};
    for (int i = 0; i < 4; ++i) {
        if (i) ImGui::SameLine();
        if (ImGui::RadioButton(names[i], presetIdx == i)) applyPreset(i);
    }
    if (presetIdx < (int)presets.size()) {
        const Recon360Preset& p = presets[(size_t)presetIdx];
        std::string desc = p.description;
        if (engineIdx == 0) {
            size_t pos;
            while ((pos = desc.find("Standard Splatfacto")) != std::string::npos)
                desc.replace(pos, 19, "LichtFeld (" + std::string(lfsStrategyIdx == 0 ? "MRNF" : "MCMC") + ")");
            while ((pos = desc.find("Splatfacto-Big")) != std::string::npos)
                desc.replace(pos, 14, "LichtFeld (" + std::string(lfsStrategyIdx == 0 ? "MRNF" : "MCMC") + ")");
            while ((pos = desc.find("Splatfacto")) != std::string::npos)
                desc.replace(pos, 10, "LichtFeld (" + std::string(lfsStrategyIdx == 0 ? "MRNF" : "MCMC") + ")");
            if (presetIdx == 0) {
                while ((pos = desc.find("quarter-resolution")) != std::string::npos)
                    desc.replace(pos, 18, "half-resolution");
            } else if (presetIdx == 1) {
                while ((pos = desc.find("half-resolution")) != std::string::npos)
                    desc.replace(pos, 15, "full-resolution");
            }
        }
        ImGui::TextWrapped("%s", desc.c_str());
        if (engineIdx == 1) {
            ImGui::BulletText("Model: %s%s", p.method.c_str(),
                              p.fallbackMethod.empty() ? "" : (" (falls back to " + p.fallbackMethod + " if not installed)").c_str());
        } else {
            ImGui::BulletText("Engine: LichtFeld (%s)", lfsStrategyIdx == 0 ? "Quality / MRNF" : "Fast / MCMC");
        }
        const int effDownscale = (engineIdx == 0) ? (presetIdx == 0 ? 2 : 1) : p.downscaleFactor;
        ImGui::BulletText("Training images: 1/%d resolution, %d iterations", effDownscale, p.iterations);
        ImGui::BulletText("Sampling: ~%.0f frames/s (%d-%d frames), %d views per frame", p.framesPerSecond,
                          p.minFrames, p.maxFrames, p.imagesPerEquirect);
        ImGui::BulletText("Cost: %s", p.costNote.c_str());
        ImGui::TextDisabled("No time estimate is shown: duration depends on GPU, image count and scene.");
    } else {
        // --- Custom preset controls ---
        if (engineIdx == 0) {
            ImGui::SetNextItemWidth(220.0f * host.uiScale);
            if (ImGui::InputInt("Max Gaussians", &maxGaussians, 100000, 500000)) {
                maxGaussians = std::clamp(maxGaussians, 100000, 50000000);
                if (host.settings) host.settings->maxGaussians = maxGaussians;
                if (host.saveSettings) host.saveSettings();
            }
            helpMarker("Maximum number of Gaussians (--max-cap). File size ~236 bytes x count. Default: 2,000,000.");
        }

        // Shared controls for BOTH engines:
        ImGui::SetNextItemWidth(180.0f * host.uiScale);
        ImGui::InputInt("Iterations", &iterations, 1000, 5000);
        iterations = std::clamp(iterations, 500, 200000);
        helpMarker("Training iterations. LichtFeld: --iter. Nerfstudio: --max-num-iterations (densification stops at 15000).");

        const char* ds[] = {"1 (full)", "2 (half)", "4 (quarter)", "8 (eighth)"};
        ImGui::SetNextItemWidth(180.0f * host.uiScale);
        ImGui::Combo("Image downscale", &downscaleIdx, ds, 4);
        helpMarker("Training resolution downscale factor. LichtFeld: -r. Nerfstudio: --downscale-factor. Higher = less VRAM, softer result.");

        // Nerfstudio-only controls:
        if (engineIdx == 1) {
            ImGui::SetNextItemWidth(180.0f * host.uiScale);
            ImGui::Combo("Model", &methodIdx, kMethods, 2);
            helpMarker("splatfacto: standard. splatfacto-big: lower cull-alpha (0.005) and densify (0.0005) thresholds "
                       "-> more Gaussians, more VRAM.");
            if (doctor.ran && !doctor.methods.empty() &&
                std::find(doctor.methods.begin(), doctor.methods.end(), kMethods[methodIdx]) == doctor.methods.end())
                wrapped(kBad, std::string(kMethods[methodIdx]) + " is not registered in the installed Nerfstudio.");

            ImGui::SetNextItemWidth(180.0f * host.uiScale);
            ImGui::SliderInt("SH degree", &shDegree, 0, 3);
            helpMarker("--pipeline.model.sh-degree: view-dependent colour detail (0 = flat colour, 3 = full).");
            ImGui::SetNextItemWidth(180.0f * host.uiScale);
            ImGui::InputInt("Random seed", &seed);
            seed = std::clamp(seed, 0, 2147483647);
            ImGui::Checkbox("Scale regularization", &scaleReg);
            helpMarker("--pipeline.model.use-scale-regularization: penalises needle-like Gaussians (max_gauss_ratio 10).");
            ImGui::Checkbox("##ca", &useCullAlpha); ImGui::SameLine();
            ImGui::BeginDisabled(!useCullAlpha);
            ImGui::SetNextItemWidth(180.0f * host.uiScale);
            ImGui::InputFloat("Alpha pruning threshold", &cullAlpha, 0.001f, 0.01f, "%.4f");
            ImGui::EndDisabled();
            cullAlpha = std::clamp(cullAlpha, 0.0001f, 0.5f);
            helpMarker("--pipeline.model.cull-alpha-thresh: Gaussians below this opacity are removed (default 0.1, Big 0.005).");
            ImGui::Checkbox("##dg", &useDensify); ImGui::SameLine();
            ImGui::BeginDisabled(!useDensify);
            ImGui::SetNextItemWidth(180.0f * host.uiScale);
            ImGui::InputFloat("Densify gradient threshold", &densifyGrad, 0.0001f, 0.001f, "%.5f");
            ImGui::EndDisabled();
            densifyGrad = std::clamp(densifyGrad, 0.00001f, 0.01f);
            helpMarker("--pipeline.model.densify-grad-thresh: lower = more splitting/cloning = more Gaussians "
                       "(default 0.0008, Big 0.0005).");
            ImGui::Checkbox("##cs", &useCullScale); ImGui::SameLine();
            ImGui::BeginDisabled(!useCullScale);
            ImGui::SetNextItemWidth(180.0f * host.uiScale);
            ImGui::InputFloat("Max Gaussian scale", &cullScale, 0.05f, 0.1f, "%.3f");
            ImGui::EndDisabled();
            cullScale = std::clamp(cullScale, 0.01f, 5.0f);
            helpMarker("--pipeline.model.cull-scale-thresh: Gaussians larger than this (scene units) are culled (default 0.5).");
            ImGui::TextDisabled("Not exposed: a maximum Gaussian budget - Nerfstudio 1.1.x Splatfacto has no such setting.");
        }
    }
    ImGui::Spacing();
    ImGui::Checkbox("Stop after camera reconstruction (no training)", &preprocessOnly);
    helpMarker("Runs frame extraction, panorama projection and COLMAP only, so you can inspect the sparse "
               "point cloud and camera registration before spending GPU hours on training.");
    if (doctor.ran && doctor.gpuFreeMB > 0) {
        const int need = (int)((methodIdx == 1 ? 6000 : 4000) * (downscaleIdx == 0 ? 1.6 : downscaleIdx == 1 ? 1.0 : 0.6));
        if (doctor.gpuFreeMB < need)
            wrapped(kWarn, "Free VRAM (" + std::to_string(doctor.gpuFreeMB) + " MB) is below a rough guide of ~" +
                           std::to_string(need) + " MB for these settings. Reduce resolution, frames, use standard "
                           "Splatfacto, or close GPU-heavy applications. (VRAM alone does not guarantee a fit.)");
    }
    // Open by default while the engines are missing, so the download is one click away.
    if ((doctor.ran && !doctor.ready) || !doctor.error.empty()) ImGui::SetNextItemOpen(true, ImGuiCond_Once);
    if (ImGui::CollapsingHeader("Environment")) drawEnvironmentSettings(host);
}

void Recon360Panel::drawStepOutput(Recon360PanelHost& host) {
    ImGui::SetNextItemWidth(260.0f * host.uiScale);
    ImGui::InputText("Project name", projectBuf, sizeof(projectBuf));
    ImGui::SetNextItemWidth(-110.0f * host.uiScale);
    ImGui::InputText("##parent", parentBuf, sizeof(parentBuf));
    ImGui::SameLine();
    if (ImGui::Button("Browse Folder")) {
        std::string d = openFolderDialog();
        if (!d.empty()) snprintf(parentBuf, sizeof(parentBuf), "%s", d.c_str());
    }
    ImGui::SetNextItemWidth(260.0f * host.uiScale);
    ImGui::InputText("Final PLY file name", plyBuf, sizeof(plyBuf));
    ImGui::Checkbox("Open in PointForge when finished", &autoLoad);
    ImGui::TextDisabled("Intermediate data (frames, COLMAP model, checkpoints) is always kept in the project folder "
                        "so retries can reuse finished stages. Delete the folder yourself when done.");
    const fs::path dir = fs::u8path(parentBuf) / fs::u8path(projectBuf);
    ImGui::Text("Workspace: %s", dir.u8string().c_str());
    std::string msg;
    bool resume = false;
    if (outputProblem(msg, resume)) wrapped(kBad, msg);
    else if (resume) wrapped(kWarn, "This folder is an existing 360 workspace: stages whose inputs and settings are "
                                    "unchanged will be reused (verified by content hashes).");
}

void Recon360Panel::drawStepRun(Recon360PanelHost& host) {
    if (!job) { step = 0; return; }
    const bool finished = job->finished();
    if (finished && jobEnd == 0) jobEnd = job->endedAt.load() > 0 ? job->endedAt.load() : jobClockSec();
    Recon360Live& L = *job->reconLive;
    std::lock_guard<std::mutex> lk(L.mu);
    const int cur = L.currentStage;
    ImGui::Text("Current stage: %s", cur >= 0 ? recon360StageLabel(cur) : "Queued / starting worker");
    ImGui::Text("Elapsed: %s", fmtTime((finished ? jobEnd : jobClockSec()) - jobStart).c_str());
    const float w = ImGui::GetContentRegionAvail().x;
    if (!finished && L.stagePercent < 0)
        ImGui::ProgressBar(-1.0f * (float)ImGui::GetTime(), ImVec2(w, 0), "working (progress not reported)");
    else {
        char ov[64];
        snprintf(ov, sizeof(ov), "%.0f%% of stage", std::max(0.0f, L.stagePercent));
        ImGui::ProgressBar(finished ? 1.0f : L.stagePercent / 100.0f, ImVec2(w, 0), finished ? "" : ov);
    }
    if (!L.stageMessage.empty()) ImGui::TextDisabled("%s", L.stageMessage.c_str());
    ImGui::Spacing();
    if (ImGui::BeginTable("##stages", 2, ImGuiTableFlags_SizingFixedFit)) {
        for (int i = 0; i < Recon360Live::kStageCount; ++i) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(recon360StageLabel(i));
            ImGui::TableNextColumn();
            switch (L.stage[i]) {
                case Recon360Live::StageState::Waiting: ImGui::TextColored(kDim, "WAITING"); break;
                case Recon360Live::StageState::Running: ImGui::TextColored(ImVec4(0.4f, 0.8f, 1, 1), "RUNNING"); break;
                case Recon360Live::StageState::Done:    ImGui::TextColored(kGood, "COMPLETED"); break;
                case Recon360Live::StageState::Skipped: ImGui::TextColored(kGood, "REUSED (cached)"); break;
                case Recon360Live::StageState::Off:     ImGui::TextColored(kDim, "OFF"); break;
                case Recon360Live::StageState::Failed:  ImGui::TextColored(kBad, "FAILED"); break;
            }
        }
        ImGui::EndTable();
    }
    if (doctor.ran && !doctor.gpuName.empty())
        ImGui::TextDisabled("GPU: %s (%d MB)", doctor.gpuName.c_str(), doctor.gpuTotalMB);
    for (const auto& wmsg : L.warnings) wrapped(kWarn, "Warning: " + wmsg);
    ImGui::SeparatorText("Log");
    if (ImGui::BeginChild("##r360log", ImVec2(0, 180.0f * host.uiScale), ImGuiChildFlags_Borders)) {
        for (const auto& l : L.log) ImGui::TextUnformatted(l.c_str());
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    if (!finished) {
        if (job->cancelFlag.load()) {
            ImGui::BeginDisabled();
            ImGui::Button("Pausing - saving restore point...");
            ImGui::EndDisabled();
        } else if (ImGui::Button("Pause")) {
            JobQueue::cancel(job);
        }
        ImGui::SetItemTooltip("Stops after saving a restore point (training writes a checkpoint first, which can take up "
                              "to a minute or two). Resume later from this wizard - also after closing PointForge.");
        ImGui::SameLine();
        if (ImGui::Button("Run in background")) {
            open = false;
            if (host.showJobsPanel) host.showJobsPanel();
        }
        if (job->state.load() == ConvertJob::State::Queued)
            ImGui::TextDisabled("Queued behind another job (one heavy job runs at a time).");
    } else {
        step = 5;
    }
}

void Recon360Panel::drawStepDone(Recon360PanelHost& host) {
    if (!job) { step = 0; return; }
    const ConvertJob::State st = job->state.load();
    Recon360Live& L = *job->reconLive;
    std::string ply, ws, report;
    uint64_t count = 0, bytes = 0;
    std::vector<std::string> warnings;
    {
        std::lock_guard<std::mutex> lk(L.mu);
        ply = L.outputPly; ws = L.workspace; report = L.reportJson; count = L.gaussianCount; bytes = L.plyBytes;
        warnings = L.warnings;
    }
    std::string method, iters, sparse;
    try {
        if (!report.empty()) {
            auto j = nlohmann::json::parse(report);
            method = j["training"].value("method", "");
            if (j["training"]["iterations"].is_number()) iters = std::to_string(j["training"]["iterations"].get<int>());
            if (j["processing"]["sparsePointCloud"].is_string()) sparse = j["processing"]["sparsePointCloud"].get<std::string>();
        }
    } catch (...) {}
    if (st == ConvertJob::State::Succeeded && !ply.empty()) {
        ImGui::TextColored(kGood, "Reconstruction complete");
        ImGui::Text("Output: %s", fs::u8path(ply).filename().u8string().c_str());
        ImGui::Text("Gaussians: %s", count ? fmtCount(count).c_str() : "unavailable");
        ImGui::Text("PLY size: %s", bytes ? fmtBytes(bytes).c_str() : "unavailable");
        ImGui::Text("Method: %s, %s iterations", method.empty() ? "unavailable" : method.c_str(),
                    iters.empty() ? "unavailable" : iters.c_str());
    } else if (st == ConvertJob::State::Succeeded) {
        ImGui::TextColored(kGood, "Stopped after camera reconstruction, as requested.");
    } else if (st == ConvertJob::State::Canceled) {
        ImGui::TextColored(kWarn, "Paused. Everything done so far is kept; Resume continues from the restore point.");
    } else {
        ImGui::TextColored(kBad, "Reconstruction failed");
        ImGui::TextWrapped("%s", job->message().c_str());
    }
    ImGui::Text("Total time: %s", fmtTime((jobEnd > 0 ? jobEnd : jobClockSec()) - jobStart).c_str());
    if (!ws.empty()) ImGui::TextDisabled("Workspace: %s", ws.c_str());
    for (const auto& w : warnings) wrapped(kWarn, "Warning: " + w);
    ImGui::Spacing();
    if (!ply.empty() && st == ConvertJob::State::Succeeded) {
        if (ImGui::Button("Open in PointForge") && host.openSplat) host.openSplat(ply);
        ImGui::SameLine();
    }
    if (!ws.empty()) {
        if (ImGui::Button("Open Output Folder")) recon360Reveal(ws, false);
        ImGui::SameLine();
        if (ImGui::Button("View Reconstruction Report"))
            recon360Reveal((fs::u8path(ws) / "reconstruction_report.txt").u8string(), false);
        ImGui::SameLine();
        if (ImGui::Button("Logs")) recon360Reveal((fs::u8path(ws) / "logs").u8string(), false);
    }
    if (!sparse.empty() && host.convertPointCloud) {
        if (ImGui::Button("Inspect sparse point cloud")) host.convertPointCloud(sparse);
        ImGui::SetItemTooltip("Opens COLMAP's sparse_pc.ply in the regular Convert dialog (point-cloud path).");
        ImGui::SameLine();
    }
    if (st == ConvertJob::State::Failed || st == ConvertJob::State::Canceled) {
        if (ImGui::Button(st == ConvertJob::State::Canceled ? "Resume" : "Retry (resume)")) {
            // Same settings + workspace: finished stages are reused via their hashes.
            job = host.jobs->enqueueRecon360(*job->recon, *host.settings, job->loadWhenDone);
            jobStart = jobClockSec();
            jobEnd = 0;
            step = 4;
            return;
        }
        ImGui::SameLine();
    }
    if (ImGui::Button("New reconstruction")) { step = 0; job.reset(); }
    ImGui::SameLine();
    if (ImGui::Button("Close")) open = false;
}

void Recon360Panel::draw(Recon360PanelHost& host) {
    pollAsync();
    lastSettings = host.settings;
    if (!settingsSynced && host.settings) {
        const std::string& prefEngine = host.settings->trainingEngine;
        engineIdx = (prefEngine == "nerfstudio") ? 1 : 0;
        lfsStrategyIdx = (host.settings->lfsStrategy == "mcmc") ? 1 : 0;
        maxGaussians = host.settings->maxGaussians > 0 ? host.settings->maxGaussians : 2000000;
        settingsSynced = true;
        if (presetIdx < 3) applyPreset(presetIdx);
    }
    if (!open) return;
    const float S = host.uiScale;
    ImGui::SetNextWindowSize(ImVec2(760 * S, 720 * S), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("360 Reconstruction Studio", &open, ImGuiWindowFlags_NoDocking)) {
        ImGui::End();
        return;
    }
    static const char* steps[6] = {"1 Video", "2 Processing", "3 Quality", "4 Output", "5 Run", "6 Done"};
    for (int i = 0; i < 6; ++i) {
        if (i) { ImGui::SameLine(); ImGui::TextDisabled(">"); ImGui::SameLine(); }
        if (i == step) ImGui::TextColored(ImVec4(0.4f, 0.8f, 1, 1), "%s", steps[i]);
        else ImGui::TextDisabled("%s", steps[i]);
    }
    ImGui::Separator();
    if (presets.empty() && presetErr.empty()) presets = recon360LoadPresets(presetErr);

    if (step == 0) {
        int mode = batchMode ? 1 : 0;
        ImGui::RadioButton("Single video", &mode, 0);
        ImGui::SameLine();
        ImGui::RadioButton("Batch: all videos in a folder", &mode, 1);
        batchMode = mode == 1;
        ImGui::Separator();
        drawUnfinished(host);
    }
    const float footer = ImGui::GetFrameHeightWithSpacing() + 8 * S;
    if (ImGui::BeginChild("##r360body", ImVec2(0, -footer))) {
        switch (step) {
            case 0: batchMode ? drawBatchVideo(host) : drawStepVideo(host); break;
            case 1: drawStepProcessing(host); break;
            case 2: drawStepQuality(host); break;
            case 3: batchMode ? drawBatchOutput(host) : drawStepOutput(host); break;
            case 4: batchMode ? drawBatchRun(host) : drawStepRun(host); break;
            default: batchMode ? drawBatchRun(host) : drawStepDone(host); break;
        }
    }
    ImGui::EndChild();

    if (step <= 3) {
        ImGui::Separator();
        if (step > 0 && ImGui::Button("Back")) --step;
        ImGui::SameLine();
        bool canNext = false;
        std::string why;
        if (step == 0 && batchMode) {
            bool scanned = false;
            if (bscan) { std::lock_guard<std::mutex> lk(bscan->mu); scanned = bscan->done; }
            canNext = scanned && batchSelectedCount() > 0 && (!batchNeedsConfirm() || batchConfirm);
            if (batchCombine) {
                int w = 0, h = 0;
                bool mixed = false;
                for (const auto& b : batch) {
                    if (!(b.selected && b.probe.ok && b.probe.supported)) continue;
                    if (!w) { w = b.probe.width; h = b.probe.height; }
                    mixed = mixed || b.probe.width != w || b.probe.height != h;
                }
                if (batchSelectedCount() < 2) { canNext = false; why = "Select at least two videos to combine."; }
                if (mixed) { canNext = false; why = "Combined videos must share one resolution."; }
            }
            if (!scanned) why = "Wait until every video has been checked.";
        } else if (step == 0) {
            canNext = probe.ok && probe.supported && (!probe.requiresConfirmation || projectionConfirmed) &&
                      probedPath == videoBuf && !probeFut.valid();
        } else if (step == 3 && batchMode) {
            const int run = batchRunCount();
            std::error_code ec;
            const fs::path parent = fs::u8path(parentBuf);
            const bool parentOk = parentBuf[0] && (fs::is_directory(parent, ec) || fs::is_directory(parent.parent_path(), ec));
            canNext = run > 0 && parentOk;
            why = !parentOk ? "Output folder does not exist." : run == 0 ? "Nothing to run." : "";
        } else if (step == 1) {
            const int vpf = recon360ViewsPerFrame(viewsIdx == 1 ? 14 : 8, crop[0], crop[1], crop[2], crop[3]);
            canNext = vpf > 0 && targetFrames >= 2 && endSec > startSec;
        } else if (step == 2) {
            canNext = presetErr.empty() && !presets.empty();
            if (doctor.ran && !doctor.ready) why = "Environment not ready - the job will fail at the first missing tool.";
        } else if (step == 3) {
            bool resume = false;
            canNext = !outputProblem(why, resume);
        }
        ImGui::SetCursorPosX(ImGui::GetWindowContentRegionMax().x - 190 * S);
        ImGui::BeginDisabled(!canNext);
        if (step < 3) {
            if (ImGui::Button("Next", ImVec2(90 * S, 0))) {
                if (step == 0 && batchMode) batchToFirstVideo(host);
                ++step;
            }
        } else if (batchMode) {
            const int run = batchRunCount();
            const std::string label = "Start " + std::to_string(run) + (run == 1 ? " reconstruction" : " reconstructions");
            if (ImGui::Button(label.c_str(), ImVec2(180 * S, 0))) enqueue(host);
        } else {
            if (ImGui::Button("Start Reconstruction", ImVec2(180 * S, 0))) enqueue(host);
        }
        ImGui::EndDisabled();
        if (!why.empty()) ImGui::SetItemTooltip("%s", why.c_str());
    }
    ImGui::End();
}

} // namespace pf
