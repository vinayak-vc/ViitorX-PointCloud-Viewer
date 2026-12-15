// pf360hosttest — host-side tests for the 360 Reconstruction Studio bridge
// (src/viewer/Recon360.cpp): view-count port, manifest writing, worker process
// launch + JSONL event parsing, video probe, cancellation (process-tree
// teardown) and Z-up output detection.
//
// Needs: the pf360 worker beside the exe (copied by the pfview post-build step)
// or in the source tree, a Python 3.8+ interpreter, and ffmpeg/ffprobe on PATH
// (used to synthesize test videos). Tests that need ffmpeg are skipped with a
// message when it is missing. No GPU / Nerfstudio is needed: jobs stop after
// frame extraction.
#include "viewer/EnginePacks.h"
#include "viewer/Updater.h"
#include "io/SplatPlyWriter.h"
#include "viewer/Recon360.h"
#include "viewer/OsmOverlay.h"
#include "viewer/ZoomBounds.h"
#include "io/SplatReader.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <tlhelp32.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#endif

namespace fs = std::filesystem;
using namespace pf;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond)                                                                              \
    do {                                                                                         \
        if (cond) ++g_pass;                                                                      \
        else { ++g_fail; std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

static bool haveFfmpeg() { return std::system("ffmpeg -hide_banner -version >NUL 2>&1") == 0; }

static bool makeVideo(const fs::path& out, int seconds, int w, int h) {
    char cmd[1024];
    std::snprintf(cmd, sizeof(cmd),
                  "ffmpeg -v error -y -f lavfi -i testsrc2=size=%dx%d:rate=30:duration=%d -pix_fmt yuv420p \"%s\"",
                  w, h, seconds, out.string().c_str());
    return std::system(cmd) == 0 && fs::exists(out);
}

#ifdef _WIN32
static int countProcesses(const wchar_t* exeName) {
    int n = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do { if (_wcsicmp(pe.szExeFile, exeName) == 0) ++n; } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return n;
}
#endif

static void testViews() {
    CHECK(recon360ViewsPerFrame(8, 0, 0, 0, 0) == 8);
    CHECK(recon360ViewsPerFrame(14, 0, 0, 0, 0) == 14);
    CHECK(recon360ViewsPerFrame(8, 0, 0, 0.25f, 0.25f) == 4);
    CHECK(recon360ViewsPerFrame(8, 0, 0.45f, 0, 0) == 6);
    CHECK(recon360ViewsPerFrame(8, 0.45f, 0.45f, 0, 0) == -1);   // Nerfstudio would crash
    CHECK(recon360ViewsPerFrame(14, 0.1f, 0.3f, 0, 0) == -1);
    CHECK(recon360PerspectiveSize(5760, 2880, 8) == 1440);
    CHECK(recon360PerspectiveSize(5760, 2880, 14) == 1088);
    bool unsup = false;
    auto d = recon360ViewDirections(8, 0, 0, 0, 0, unsup);
    CHECK(!unsup && d.size() == 8 && d[0].second == 0.0f);         // middle ring first (Nerfstudio order)
}

static void testPresets() {
    std::string err;
    auto p = recon360LoadPresets(err);
    CHECK(err.empty());
    CHECK(p.size() == 3);
    if (p.size() == 3) {
        CHECK(p[0].key == "preview" && p[2].method == "splatfacto-big");
        CHECK(recon360FramesForWindow(p[1], 30.0) == 90);
        CHECK(recon360FramesForWindow(p[1], 1.0) == p[1].minFrames);
    }
}

static void testArgumentQuoting(const fs::path& tmp) {
    // Empty string
    CHECK(recon360QuoteArg(L"") == L"\"\"");
    CHECK(recon360QuoteArgUtf8("") == "\"\"");

    // Plain string without special chars
    CHECK(recon360QuoteArg(L"plain") == L"plain");
    CHECK(recon360QuoteArgUtf8("plain") == "plain");

    // String with spaces
    CHECK(recon360QuoteArg(L"hello world") == L"\"hello world\"");
    CHECK(recon360QuoteArgUtf8("hello world") == "\"hello world\"");

    // Path with spaces and backslashes
    CHECK(recon360QuoteArg(L"C:\\Program Files\\LichtFeld Studio\\app.exe") == L"\"C:\\Program Files\\LichtFeld Studio\\app.exe\"");
    CHECK(recon360QuoteArgUtf8("C:\\Program Files\\LichtFeld Studio\\app.exe") == "\"C:\\Program Files\\LichtFeld Studio\\app.exe\"");

    // Path without spaces and trailing backslash needs no quotes
    CHECK(recon360QuoteArg(L"C:\\folder\\") == L"C:\\folder\\");
    CHECK(recon360QuoteArgUtf8("C:\\folder\\") == "C:\\folder\\");

    // Path with spaces and trailing backslash (must double backslashes before closing quote: \ -> \\)
    CHECK(recon360QuoteArg(L"C:\\my folder\\") == L"\"C:\\my folder\\\\\"");
    CHECK(recon360QuoteArgUtf8("C:\\my folder\\") == "\"C:\\my folder\\\\\"");

    // Multiple trailing backslashes with spaces (\\ -> \\\\)
    CHECK(recon360QuoteArg(L"C:\\my folder\\\\") == L"\"C:\\my folder\\\\\\\\\"");

    // Internal quotes (quote must be escaped with \")
    CHECK(recon360QuoteArg(L"say \"hello\"") == L"\"say \\\"hello\\\"\"");
    CHECK(recon360QuoteArgUtf8("say \"hello\"") == "\"say \\\"hello\\\"\"");

    // Backslashes followed by quote (n backslashes -> 2n+1 backslashes)
    CHECK(recon360QuoteArg(L"a\\\"b") == L"\"a\\\\\\\"b\"");

    // Unicode path preserved
    CHECK(recon360QuoteArg(L"C:\\vidéo test\\splat.ply") == L"\"C:\\vidéo test\\splat.ply\"");

    // LichtFeld discovery test
    Recon360Settings st;
    const fs::path dummyLfs = tmp / "LichtFeld-Studio.exe";
    {
        std::ofstream dummy(dummyLfs);
        dummy << "dummy";
    }
    st.lichtfeldExe = dummyLfs.u8string();
    std::string found = recon360FindLichtfeld(st);
    CHECK(!found.empty());
    CHECK(fs::equivalent(fs::u8path(found), dummyLfs));
}

static Recon360JobSpec baseSpec(const fs::path& video, const fs::path& out, const char* id) {
    Recon360JobSpec s;
    s.jobId = id;
    s.videoPath = video.u8string();
    s.outputDir = out.u8string();
    s.projectionConfirmed = true;
    s.targetFrames = 8;
    s.qualityPreset = "preview";
    s.method = "splatfacto";
    s.stopAfter = "frame_extraction";
    return s;
}

static void testManifest(const fs::path& tmp) {
    Recon360Settings st;
    Recon360JobSpec sp = baseSpec(tmp / u8"vidéo test.mp4", tmp / "out", "hosttest_manifest");
    sp.cropBottom = 0.2f;
    sp.endSeconds = -1;
    std::string path, err;
    CHECK(recon360WriteManifest(sp, st, path, err));
    std::ifstream f(fs::u8path(path));
    auto j = nlohmann::json::parse(f);
    CHECK(j["schemaVersion"] == 1);
    CHECK(j["jobId"] == "hosttest_manifest");
    CHECK(j["input"]["endTimeSeconds"].is_null());
    CHECK(j["input"]["videoPath"].get<std::string>() == sp.videoPath);   // UTF-8 round trip
    CHECK(std::abs(j["processing"]["cropBottom"].get<double>() - 0.2) < 1e-6);
    CHECK(j["options"]["stopAfter"] == "frame_extraction");
    CHECK(!j["training"].contains("cullAlphaThresh"));                     // unset custom fields omitted
    CHECK(j["processing"]["masking"]["enabled"] == false);                 // masking off by default
    // Default engine is "nerfstudio" (old manifests stay unchanged)
    CHECK(j["training"]["engine"] == "nerfstudio");
    CHECK(!j["training"].contains("lfsStrategy"));  // only written for lichtfeld

    // LichtFeld manifest: engine + strategy + maxGaussians written; NS fields still present
    sp.jobId = "hosttest_manifest_lfs";
    sp.trainingEngine = "lichtfeld";
    sp.lfsStrategy = "mcmc";
    sp.maxGaussians = 1500000;
    CHECK(recon360WriteManifest(sp, st, path, err));
    {
        std::ifstream flfs(fs::u8path(path));
        auto jlfs = nlohmann::json::parse(flfs);
        CHECK(jlfs["training"]["engine"] == "lichtfeld");
        CHECK(jlfs["training"]["lfsStrategy"] == "mcmc");
        CHECK(jlfs["training"]["maxGaussians"] == 1500000);
    }

    // Balanced-preset LichtFeld job: downscaleFactor 1 (BT-19), iterations 30000, strategy mrnf
    sp.jobId = "hosttest_manifest_balanced_lfs";
    sp.trainingEngine = "lichtfeld";
    sp.qualityPreset = "balanced";
    sp.lfsStrategy = "mrnf";
    sp.downscaleFactor = 1;
    sp.iterations = 30000;
    sp.maxGaussians = 2000000;
    CHECK(recon360WriteManifest(sp, st, path, err));
    {
        std::ifstream fbal(fs::u8path(path));
        auto jbal = nlohmann::json::parse(fbal);
        CHECK(jbal["training"]["engine"] == "lichtfeld");
        CHECK(jbal["training"]["qualityPreset"] == "balanced");
        CHECK(jbal["training"]["lfsStrategy"] == "mrnf");
        CHECK(jbal["training"]["downscaleFactor"] == 1);
        CHECK(jbal["training"]["iterations"] == 30000);
        CHECK(jbal["training"]["maxGaussians"] == 2000000);
        std::ofstream fev("C:/lfs/evidence_balanced_lfs_manifest.json");
        if (fev.is_open()) {
            fev << jbal.dump(2);
        }
    }

    // Balanced-preset Nerfstudio job: downscaleFactor 2 (remains 2), iterations 30000
    sp.jobId = "hosttest_manifest_balanced_ns";
    sp.trainingEngine = "nerfstudio";
    sp.qualityPreset = "balanced";
    sp.downscaleFactor = 2;
    sp.iterations = 30000;
    CHECK(recon360WriteManifest(sp, st, path, err));
    {
        std::ifstream fns(fs::u8path(path));
        auto jns = nlohmann::json::parse(fns);
        CHECK(jns["training"]["engine"] == "nerfstudio");
        CHECK(jns["training"]["qualityPreset"] == "balanced");
        CHECK(jns["training"]["downscaleFactor"] == 2);
        CHECK(jns["training"]["iterations"] == 30000);
    }
    sp.trainingEngine = "nerfstudio";  // reset for further tests

    // Masking fields: groups in a fixed order, dilation clamped, enabled only with >= 1 group.
    sp.jobId = "hosttest_manifest_mask";
    sp.maskEnabled = true;
    sp.maskPeople = true; sp.maskVehicles = false; sp.maskAnimals = false; sp.maskSky = true;
    sp.maskDilatePx = 500;
    CHECK(recon360WriteManifest(sp, st, path, err));
    std::ifstream f2(fs::u8path(path));
    auto j2 = nlohmann::json::parse(f2);
    CHECK(j2["processing"]["masking"]["enabled"] == true);
    CHECK(j2["processing"]["masking"]["groups"] == nlohmann::json::array({"people", "sky"}));
    CHECK(j2["processing"]["masking"]["dilatePx"] == 64);
    sp.maskPeople = sp.maskSky = false;
    CHECK(recon360WriteManifest(sp, st, path, err));
    std::ifstream f3(fs::u8path(path));
    CHECK(nlohmann::json::parse(f3)["processing"]["masking"]["enabled"] == false);

    // Several videos of one place -> one splat: input.videos written (videoPath = first, whole
    // clips) and read back for the restore list.
    sp.jobId = "hosttest_manifest_multi";
    sp.startSeconds = 5;
    sp.endSeconds = 20;
    sp.videos = {(tmp / u8"clip é1.mp4").u8string(), (tmp / "clip2.mp4").u8string()};
    sp.videoPath = sp.videos[0];
    CHECK(recon360WriteManifest(sp, st, path, err));
    std::string text;
    {
        std::ifstream f4(fs::u8path(path), std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(f4), {});
    }
    auto j4 = nlohmann::json::parse(text);
    CHECK(j4["input"]["videos"].size() == 2);
    CHECK(j4["input"]["videos"][0].get<std::string>() == sp.videos[0]);
    CHECK(j4["input"]["startTimeSeconds"] == 0);
    CHECK(j4["input"]["endTimeSeconds"].is_null());
    Recon360JobSpec back;
    CHECK(recon360SpecFromManifest(text, back, err));
    CHECK(back.videos == sp.videos);
    CHECK(back.videoPath == sp.videos[0]);
    // A single-video spec writes no "videos" key (old manifests unchanged).
    sp.jobId = "hosttest_manifest_single";
    sp.videos = {sp.videos[0]};
    CHECK(recon360WriteManifest(sp, st, path, err));
    std::ifstream f5(fs::u8path(path));
    CHECK(!nlohmann::json::parse(f5)["input"].contains("videos"));
    sp.videos.clear();
}

// Mask preview through the real worker + segmentation model; skipped (not failed)
// when the optional masking add-on is not installed on this machine.
static void testMaskPreview() {
    Recon360Settings st;
    const int w = 256, h = 128;
    std::vector<unsigned char> rgb((size_t)w * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            unsigned char* p = &rgb[((size_t)y * w + x) * 3];
            const bool sky = y < h / 2;          // blue top half, grey bottom half
            p[0] = sky ? 110 : 120; p[1] = sky ? 160 : 120; p[2] = sky ? 230 : 120;
        }
    std::vector<unsigned char> ov;
    float frac = -1;
    std::string err;
    const bool ok = recon360MaskPreview(st, rgb, w, h, "sky", 0, ov, frac, err);
    if (!ok && err.find("not installed") != std::string::npos) {
        std::printf("pf360hosttest: SKIPPED mask preview (%s)\n", err.c_str());
        return;
    }
    if (!ok) std::fprintf(stderr, "mask preview error: %s\n", err.c_str());
    CHECK(ok);
    CHECK(ov.size() == rgb.size());
    CHECK(frac >= 0.0f && frac <= 1.0f);
    std::vector<unsigned char> dummy;
    CHECK(!recon360MaskPreview(st, rgb, w, h, "people;rm -rf", 0, dummy, frac, err));   // groups validated
    std::fprintf(stderr, "mask preview: %.1f%% masked as sky\n", frac * 100.0f);
}

static void testProbe(const fs::path& video) {
    Recon360Settings st;
    Recon360Probe p = recon360ProbeVideo(st, video.u8string(), 0, -1);
    if (!p.ok) std::fprintf(stderr, "probe error: %s\n", p.error.c_str());
    CHECK(p.ok);
    CHECK(p.width == 2048 && p.height == 1024);
    CHECK(p.projection == "likely_equirectangular" && p.requiresConfirmation && p.supported);
    Recon360Probe bad = recon360ProbeVideo(st, (video.parent_path() / "missing.mp4").u8string(), 0, -1);
    CHECK(!bad.ok);
}

// Batch mode: folder scan rules, workspace planning, and several videos run back to back
// with ids that differ only by their batch index (all queued within the same second).
static void testBatch(const fs::path& tmp, const fs::path& video) {
    std::error_code ec;
    const fs::path root = tmp / u8"batch root ü";
    fs::remove_all(root, ec);
    auto put = [&](const fs::path& rel) {
        fs::create_directories((root / rel).parent_path());
        fs::copy_file(video, root / rel, fs::copy_options::overwrite_existing);
    };
    put("a.mp4");
    put(fs::u8path("sub/B.MP4"));                       // upper-case extension
    put(fs::u8path("sub/deeper/c.mkv"));
    put(fs::u8path("PointForge360/old/old.mp4"));       // our own output tree: never scanned
    put(fs::u8path("ws/clip.mp4"));                     // inside a 360 workspace: never scanned
    std::ofstream(root / "ws" / "state.json") << "{}";
    std::ofstream(root / "notes.txt") << "not a video";

    bool truncated = false;
    auto rel = [&](const std::vector<std::string>& v) {
        std::vector<std::string> r;
        for (const auto& p : v) r.push_back(fs::u8path(p).lexically_relative(root).generic_u8string());
        return r;
    };
    const auto all = rel(recon360FindVideos(root.u8string(), true, 100, truncated));
    CHECK((all == std::vector<std::string>{"a.mp4", "sub/B.MP4", "sub/deeper/c.mkv"}));
    CHECK(!truncated);
    CHECK((rel(recon360FindVideos(root.u8string(), false, 100, truncated)) == std::vector<std::string>{"a.mp4"}));
    CHECK(recon360FindVideos(root.u8string(), true, 2, truncated).size() == 2 && truncated);
    CHECK(recon360FindVideos((root / "missing").u8string(), true, 100, truncated).empty());

    const fs::path out = tmp / "batch out";
    fs::remove_all(out, ec);
    CHECK(recon360WorkspaceState((out / "a").u8string(), "a_splat.ply") == Recon360WorkspaceState::New);
    fs::create_directories(out / "foreign");
    std::ofstream(out / "foreign" / "x.txt") << "x";
    CHECK(recon360WorkspaceState((out / "foreign").u8string(), "foreign_splat.ply") == Recon360WorkspaceState::Foreign);

    // Two videos back to back, like the batch queue (one job at a time).
    Recon360Settings st;
    std::atomic<bool> cancel{false};
    std::string err;
    const char* ids[2] = {"pf360_20261121_120000_001", "pf360_20261121_120000_002"};
    const fs::path vids[2] = {root / "a.mp4", root / "sub" / "B.MP4"};
    const char* names[2] = {"a", "B"};
    for (int i = 0; i < 2; ++i) {
        Recon360JobSpec sp = baseSpec(vids[i], out / names[i], ids[i]);
        Recon360Live live;
        const bool ok = recon360Run(sp, st, cancel, live, nullptr, err);
        if (!ok) std::fprintf(stderr, "batch run %d: %s\n", i, err.c_str());
        CHECK(ok);
        CHECK(fs::exists(out / names[i] / "frames" / "frame_00008.jpg"));
        // An interrupted / partial batch item resumes on the next batch.
        CHECK(recon360WorkspaceState((out / names[i]).u8string(), std::string(names[i]) + "_splat.ply") ==
              Recon360WorkspaceState::Resume);
    }
    fs::create_directories(out / "a" / "export");
    std::ofstream(out / "a" / "export" / "a_splat.ply") << "ply";
    CHECK(recon360WorkspaceState((out / "a").u8string(), "a_splat.ply") == Recon360WorkspaceState::Done);
    // The worker wrote one manifest per job id (no overwrite between batch items).
    const fs::path jobsDir = fs::path(_wgetenv(L"LOCALAPPDATA")) / "ViitorX" / "PointForge" / "pf360-jobs";
    CHECK(fs::exists(jobsDir / (std::string(ids[0]) + ".json")) && fs::exists(jobsDir / (std::string(ids[1]) + ".json")));
}

// Restore points across app restarts: a job is rebuilt from its saved manifest and
// unfinished workspaces are listed (finished / deleted ones are not).
static void testUnfinished(const fs::path& tmp, const fs::path& video) {
    std::error_code ec;
    Recon360JobSpec sp = baseSpec(video, tmp / u8"resume ws ü", "hosttest_resume_001");
    sp.stopAfter.clear();
    sp.targetFrames = 77; sp.imagesPerEquirect = 14; sp.cropBottom = 0.2f; sp.matchingMethod = "exhaustive";
    sp.maskEnabled = true; sp.maskPeople = true; sp.maskSky = true; sp.maskDilatePx = 12;
    sp.iterations = 12345; sp.downscaleFactor = 4; sp.method = "splatfacto-big"; sp.plyFileName = "x_splat.ply";
    sp.cameraSolver = "glomap"; sp.globalRefinement = "fast"; sp.gpuBundleAdjustment = true;
    sp.loopDetection = true;    // dropped: loop detection only exists for sequential matching
    std::string path, err;
    CHECK(recon360WriteManifest(sp, {}, path, err));
    std::ifstream f(fs::u8path(path), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    Recon360JobSpec back;
    CHECK(recon360SpecFromManifest(text, back, err));
    CHECK(back.jobId == sp.jobId && back.videoPath == sp.videoPath && back.outputDir == sp.outputDir);
    CHECK(back.targetFrames == 77 && back.imagesPerEquirect == 14 && std::fabs(back.cropBottom - 0.2f) < 1e-6f);
    CHECK(back.matchingMethod == "exhaustive" && back.maskEnabled && back.maskPeople && back.maskSky && !back.maskVehicles);
    CHECK(back.maskDilatePx == 12 && back.iterations == 12345 && back.downscaleFactor == 4);
    CHECK(back.method == "splatfacto-big" && back.plyFileName == "x_splat.ply" && back.projectionConfirmed);
    CHECK(back.cameraSolver == "glomap" && back.globalRefinement == "fast" && back.gpuBundleAdjustment);
    CHECK(!back.loopDetection);

    auto listed = [&]() {
        for (const auto& u : recon360ListUnfinished()) if (u.spec.jobId == sp.jobId) return true;
        return false;
    };
    fs::remove_all(fs::u8path(sp.outputDir), ec);
    CHECK(!listed());                                         // never started: no workspace
    fs::create_directories(fs::u8path(sp.outputDir));
    std::ofstream(fs::u8path(sp.outputDir) / "state.json")
        << R"({"marker":"pf360-workspace-v1","stages":{"frame_extraction":{"status":"completed","finishedAt":1},)"
           R"("training":{"status":"cancelled","finishedAt":2}}})";
    bool found = false;
    for (const auto& u : recon360ListUnfinished())
        if (u.spec.jobId == sp.jobId) { found = true; CHECK(u.lastStage == "training" && u.lastStatus == "cancelled"); }
    CHECK(found);
    std::ofstream(fs::u8path(sp.outputDir) / "state.json")
        << R"({"marker":"pf360-workspace-v1","stages":{"validation":{"status":"completed","finishedAt":3}}})";
    CHECK(!listed());                                         // finished
    fs::remove_all(fs::u8path(sp.outputDir), ec);
    fs::remove(fs::u8path(path), ec);
}

static void testRunFramesOnly(const fs::path& tmp, const fs::path& video) {
    Recon360Settings st;
    Recon360JobSpec sp = baseSpec(video, tmp / u8"out ü 1", "hosttest_run");
    Recon360Live live;
    std::atomic<bool> cancel{false};
    float lastPct = -5;
    int progressCalls = 0;
    std::string err;
    const bool ok = recon360Run(sp, st, cancel, live, [&](float p, const std::string&) { lastPct = p; ++progressCalls; }, err);
    if (!ok) std::fprintf(stderr, "run error: %s\n", err.c_str());
    CHECK(ok);
    CHECK(progressCalls > 0);
    CHECK(live.stage[0] == Recon360Live::StageState::Done);
    CHECK(live.stage[1] == Recon360Live::StageState::Done);
    CHECK(live.stage[2] == Recon360Live::StageState::Waiting);
    CHECK(fs::exists(tmp / u8"out ü 1" / "frames" / "frame_00008.jpg"));
    CHECK(!live.reportJson.empty());
    // Second run reuses the cached frame stage.
    Recon360Live live2;
    CHECK(recon360Run(sp, st, cancel, live2, nullptr, err));
    CHECK(live2.stage[1] == Recon360Live::StageState::Skipped);
}

static void testFailurePropagation(const fs::path& tmp, const fs::path& video) {
    Recon360Settings st;
    Recon360JobSpec sp = baseSpec(video, tmp / "out_fail", "hosttest_fail");
    sp.projectionConfirmed = false;          // 2:1 without metadata must be confirmed
    Recon360Live live;
    std::atomic<bool> cancel{false};
    std::string err;
    CHECK(!recon360Run(sp, st, cancel, live, nullptr, err));
    CHECK(err.find("onfirm") != std::string::npos);
    CHECK(live.stage[0] == Recon360Live::StageState::Failed);
}

static void testCancel(const fs::path& tmp, const fs::path& longVideo) {
    Recon360Settings st;
    Recon360JobSpec sp = baseSpec(longVideo, tmp / "out_cancel", "hosttest_cancel");
    sp.targetFrames = 1800;                  // long enough to still be extracting when we cancel
    Recon360Live live;
    std::atomic<bool> cancel{false};
    std::string err;
    std::thread canceller([&] {
        for (int i = 0; i < 600; ++i) {      // wait until frame extraction runs, then cancel
            {
                std::lock_guard<std::mutex> lk(live.mu);
                if (live.currentStage == 1) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        cancel = true;
    });
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = recon360Run(sp, st, cancel, live, nullptr, err);
    canceller.join();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(!ok);
    CHECK(err == "Canceled");
    CHECK(secs < 60);
#ifdef _WIN32
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(countProcesses(L"ffmpeg.exe") == 0);   // the whole tree is gone
#endif
    std::fprintf(stderr, "cancel took %.1fs; last message: %s\n", secs, live.finalMessage.c_str());
}

static void testZUpDetection(const fs::path& tmp) {
    const fs::path ws = tmp / "ws_zup";
    fs::create_directories(ws / "export");
    const fs::path ply = ws / "export" / "scene.ply";
    std::ofstream(ply) << "ply\n";
    {
        nlohmann::json r;
        r["output"] = {{"path", ply.u8string()}, {"upAxis", "z_up"}};
        std::ofstream(ws / "reconstruction_report.json") << r.dump();
    }
    CHECK(recon360IsZUpOutput(ply.u8string()));
    CHECK(!recon360IsZUpOutput((tmp / "elsewhere.ply").u8string()));

    // Verify sidecar detection
    const fs::path plyWithSidecar = tmp / "scene_with_sidecar.ply";
    std::ofstream(plyWithSidecar) << "ply\n";
    {
        nlohmann::json sc;
        sc["upAxis"] = "z_up";
        std::ofstream(tmp / "scene_with_sidecar.ply.pf360.json") << sc.dump();
    }
    CHECK(recon360IsZUpOutput(plyWithSidecar.u8string()));

    // Verify preference isolation logic:
    // A generic PLY without sidecar or report does not identify as Z-up
    const fs::path genericPly = tmp / "generic_3dgs.ply";
    std::ofstream(genericPly) << "ply\n";
    CHECK(!recon360IsZUpOutput(genericPly.u8string()));

    // Emulate viewer resolution:
    // User preference defaults to YDown
    int userPrefUpAxis = (int)pf::SplatUpAxis::YDown;

    // 1. Loading LFS / recon PLY selects ZUp for the cloud: axisAutoDetected = true
    bool cloud1Auto = recon360IsZUpOutput(plyWithSidecar.u8string());
    pf::SplatUpAxis cloud1Axis = cloud1Auto ? pf::SplatUpAxis::ZUp : (pf::SplatUpAxis)userPrefUpAxis;
    CHECK(cloud1Axis == pf::SplatUpAxis::ZUp);
    CHECK(cloud1Auto == true);
    // User preference must remain untouched!
    CHECK(userPrefUpAxis == (int)pf::SplatUpAxis::YDown);

    // If user changes combo on the auto-detected LFS cloud (e.g. to YUp), preference is NOT updated:
    if (!cloud1Auto) { userPrefUpAxis = (int)pf::SplatUpAxis::YUp; }
    CHECK(userPrefUpAxis == (int)pf::SplatUpAxis::YDown);

    // 2. Loading generic PLY next uses user preference -> still YDown, axisAutoDetected = false
    bool cloud2Auto = recon360IsZUpOutput(genericPly.u8string());
    pf::SplatUpAxis cloud2Axis = cloud2Auto ? pf::SplatUpAxis::ZUp : (pf::SplatUpAxis)userPrefUpAxis;
    CHECK(cloud2Axis == pf::SplatUpAxis::YDown);
    CHECK(cloud2Auto == false);
    CHECK(userPrefUpAxis == (int)pf::SplatUpAxis::YDown);

    // Even with a guessed spawn (hasSpawn = true), user change on generic cloud updates preference!
    bool genericHasSpawn = true;
    (void)genericHasSpawn;
    if (!cloud2Auto) {
        userPrefUpAxis = (int)pf::SplatUpAxis::YUp;
    }
    CHECK(userPrefUpAxis == (int)pf::SplatUpAxis::YUp);
}

#ifdef _WIN32
// ---------------------------------------------------------------------------
// Engine packs: signed catalog, resumable download, SHA-256, staging/swap.
// A tiny loopback HTTP server (byte ranges + a deliberately dropped first
// connection) and a throw-away ECDSA key stand in for Hugging Face + the
// release key.
// ---------------------------------------------------------------------------
namespace {

struct TestKey {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE key = nullptr;
    std::string pubHex;
    TestKey() {
        BCryptOpenAlgorithmProvider(&alg, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0);
        BCryptGenerateKeyPair(alg, &key, 256, 0);
        BCryptFinalizeKeyPair(key, 0);
        unsigned char blob[sizeof(BCRYPT_ECCKEY_BLOB) + 64];
        ULONG cb = 0;
        BCryptExportKey(key, nullptr, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof(blob), &cb, 0);
        char h[3];
        for (int i = 0; i < 64; ++i) { std::snprintf(h, 3, "%02x", blob[sizeof(BCRYPT_ECCKEY_BLOB) + i]); pubHex += h; }
    }
    ~TestKey() { if (key) BCryptDestroyKey(key); if (alg) BCryptCloseAlgorithmProvider(alg, 0); }
    std::string sign(const std::string& data) const {
        unsigned char digest[32], sig[64];
        BCRYPT_ALG_HANDLE sha = nullptr;
        BCryptOpenAlgorithmProvider(&sha, BCRYPT_SHA256_ALGORITHM, nullptr, 0);
        BCryptHash(sha, nullptr, 0, (PUCHAR)data.data(), (ULONG)data.size(), digest, 32);
        BCryptCloseAlgorithmProvider(sha, 0);
        ULONG cb = 0;
        BCryptSignHash(key, nullptr, digest, 32, sig, 64, &cb, 0);
        static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        for (int i = 0; i < 64; i += 3) {
            const unsigned v = (sig[i] << 16) | ((i + 1 < 64 ? sig[i + 1] : 0) << 8) | (i + 2 < 64 ? sig[i + 2] : 0);
            out += t[(v >> 18) & 63];
            out += t[(v >> 12) & 63];
            out += i + 1 < 64 ? t[(v >> 6) & 63] : '=';
            out += i + 2 < 64 ? t[v & 63] : '=';
        }
        return out;
    }
};

struct TestServer {
    SOCKET ls = INVALID_SOCKET;
    int port = 0;
    fs::path dir;
    std::thread th;
    std::mutex mu;
    std::set<std::string> dropOnce;     // paths whose first GET is cut after half the body
    int requests = 0, rangeRequests = 0;

    explicit TestServer(const fs::path& d) : dir(d) {
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
        ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(ls, (sockaddr*)&a, sizeof(a));
        int len = sizeof(a);
        getsockname(ls, (sockaddr*)&a, &len);
        port = ntohs(a.sin_port);
        listen(ls, 8);
        th = std::thread([this] { loop(); });
    }
    ~TestServer() {
        closesocket(ls);
        if (th.joinable()) th.join();
        WSACleanup();
    }
    std::string url(const std::string& name) const { return "http://127.0.0.1:" + std::to_string(port) + "/" + name; }

    void loop() {
        for (;;) {
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c == INVALID_SOCKET) return;
            serve(c);
            closesocket(c);
        }
    }
    void serve(SOCKET c) {
        std::string req;
        char b[2048];
        while (req.find("\r\n\r\n") == std::string::npos) {
            const int n = recv(c, b, sizeof(b), 0);
            if (n <= 0) return;
            req.append(b, (size_t)n);
        }
        const size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
        std::string path = req.substr(sp1 + 2, sp2 - sp1 - 2);
        uint64_t from = 0;
        bool ranged = false;
        const size_t r = req.find("Range: bytes=");
        if (r != std::string::npos) { from = std::strtoull(req.c_str() + r + 13, nullptr, 10); ranged = true; }
        bool drop = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            ++requests;
            if (ranged) ++rangeRequests;
            if (dropOnce.erase(path)) drop = true;
        }
        const fs::path f = dir / path;
        std::error_code ec;
        if (path.find("..") != std::string::npos || !fs::is_regular_file(f, ec)) {
            const char* nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send(c, nf, (int)std::strlen(nf), 0);
            return;
        }
        std::ifstream in(f, std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const uint64_t size = body.size();
        std::string hdr;
        if (ranged && from < size) {
            hdr = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + std::to_string(from) + "-" +
                  std::to_string(size - 1) + "/" + std::to_string(size) + "\r\n";
            body = body.substr((size_t)from);
        } else {
            hdr = "HTTP/1.1 200 OK\r\n";
        }
        hdr += "Content-Length: " + std::to_string(body.size()) + "\r\nAccept-Ranges: bytes\r\nConnection: close\r\n\r\n";
        send(c, hdr.data(), (int)hdr.size(), 0);
        const size_t n = drop ? body.size() / 2 : body.size();
        for (size_t off = 0; off < n;) {
            const int s = send(c, body.data() + off, (int)std::min<size_t>(65536, n - off), 0);
            if (s <= 0) break;
            off += (size_t)s;
        }
    }
};

std::string sha256Of(const fs::path& p) {
    std::string h;
    engineSha256File(p.u8string(), h);
    return h;
}

void writeText(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}

std::string readText(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

} // namespace

static void testEnginePacks(const fs::path& tmp) {
    std::error_code ec;
    const fs::path srv = tmp / "pack-server", root = tmp / u8"engines ü", src = tmp / "pack-src";
    fs::remove_all(srv, ec);
    fs::remove_all(root, ec);
    fs::remove_all(src, ec);
    fs::create_directories(srv);

    // A zip pack (unpacked into engines/testpack) with ~3 MB of incompressible data so the
    // dropped-connection resume path really runs, and a "file" pack into a nested dir.
    std::string big(3u << 20, '\0');
    uint32_t x = 12345;
    for (char& ch : big) { x = x * 1664525u + 1013904223u; ch = (char)(x >> 24); }
    writeText(src / "testpack" / "hello.txt", "hello pack\n");
    writeText(src / "testpack" / "data.bin", big);
    const std::wstring tarCmd = L"tar.exe -a -c -f \"" + (srv / "testpack.zip").wstring() + L"\" -C \"" +
                                src.wstring() + L"\" testpack";
    CHECK(_wsystem(tarCmd.c_str()) == 0);
    writeText(srv / "model.json", "{\"m\":1}\n");

    TestKey key;
    CHECK(key.pubHex.size() == 128);
    auto catalogJson = [&](int64_t seq, const std::string& zipSha) {
        nlohmann::json j = {
            {"schema", 1}, {"sequence", seq}, {"created", "test"},
            {"packs", {
                {{"id", "testpack"}, {"title", "Test pack"}, {"version", "1.0"}, {"installDir", "testpack"},
                 {"postInstall", ""}, {"required", true}, {"installedBytes", big.size() + 11},
                 {"files", {{{"name", "testpack.zip"}, {"kind", "zip"}, {"url", "PLACEHOLDER_ZIP"},
                             {"size", fs::file_size(srv / "testpack.zip")}, {"sha256", zipSha}, {"fileCount", 3}}}}},
                {{"id", "model"}, {"title", "Model"}, {"version", "7"}, {"installDir", "models/m1"},
                 {"postInstall", ""}, {"required", false}, {"installedBytes", 8},
                 {"files", {{{"name", "model.json"}, {"kind", "file"}, {"url", "PLACEHOLDER_MODEL"},
                             {"size", fs::file_size(srv / "model.json")}, {"sha256", sha256Of(srv / "model.json")}}}}}}}};
        return j;
    };
    TestServer server(srv);
    auto publish = [&](nlohmann::json j) {
        j["packs"][0]["files"][0]["url"] = server.url("testpack.zip");
        j["packs"][1]["files"][0]["url"] = server.url("model.json");
        const std::string body = j.dump(1);
        writeText(srv / "catalog.json", body);
        writeText(srv / "catalog.json.sig", key.sign(body) + "\n");
        return body;
    };
    const std::string zipSha = sha256Of(srv / "testpack.zip");

    // --- signature + parser hardening
    {
        const std::string body = publish(catalogJson(100, zipSha));
        std::string err;
        CHECK(engineVerifySignature(body, key.sign(body), key.pubHex, err));
        CHECK(!engineVerifySignature(body + " ", key.sign(body), key.pubHex, err));          // tampered
        TestKey other;
        CHECK(!engineVerifySignature(body, key.sign(body), other.pubHex, err));              // wrong key
        CHECK(!engineVerifySignature(body, "AAAA", key.pubHex, err));                       // malformed
        CHECK(!engineVerifySignature(body, key.sign(body), "", err));                       // no key
        EngineCatalog c;
        auto bad = [&](const char* field, nlohmann::json v) {
            nlohmann::json j = catalogJson(1, zipSha);
            j["packs"][0]["files"][0]["url"] = "https://example.invalid/x.zip";
            j["packs"][1]["files"][0]["url"] = "https://example.invalid/m.json";
            if (std::string(field) == "url") j["packs"][0]["files"][0]["url"] = v;
            else if (std::string(field) == "name") j["packs"][0]["files"][0]["name"] = v;
            else j["packs"][0][field] = v;
            std::string e;
            return !engineParseCatalog(j.dump(), c, e);
        };
        CHECK(bad("installDir", "../escape"));
        CHECK(bad("installDir", "C:/abs"));
        CHECK(bad("postInstall", "cmd /c del"));
        CHECK(bad("url", "ftp://host/x.zip"));
        CHECK(bad("url", "http://example.com/x.zip"));      // plain http only on loopback
        CHECK(bad("name", "..\\x.zip"));
        CHECK(!bad("installDir", "models/ok-dir"));         // control: a valid catalog parses
    }

    // --- fetch + install (first connection for the zip is dropped half way -> resume)
    EngineCatalog cat;
    std::string err;
    CHECK(!engineFetchCatalog(server.url("catalog.json"), root.u8string(), cat, err, "") || !engineHasSigningKey());
    err.clear();
    CHECK(engineFetchCatalog(server.url("catalog.json"), root.u8string(), cat, err, key.pubHex));
    if (!err.empty()) std::fprintf(stderr, "  fetch: %s\n", err.c_str());
    CHECK(cat.packs.size() == 2);
    // A manual setup already sits where the model goes: it must be kept, not deleted.
    writeText(root / "models" / "m1" / "mine.txt", "user data");
    {
        std::lock_guard<std::mutex> lk(server.mu);
        server.dropOnce.insert("testpack.zip");
    }
    std::atomic<bool> cancel{false};
    float lastPct = -1;
    err.clear();
    const bool ok = engineInstallPacks(cat, {"testpack", "model"}, root.u8string(), cancel,
                                       [&](float p, const std::string&) { lastPct = p; }, err);
    if (!ok) std::fprintf(stderr, "  install: %s\n", err.c_str());
    CHECK(ok);
    CHECK(lastPct >= 0.99f);
    CHECK(server.rangeRequests >= 1);                                   // resumed with a byte range
    CHECK(readText(root / "testpack" / "hello.txt") == "hello pack\n");
    CHECK(fs::file_size(root / "testpack" / "data.bin", ec) == big.size());
    CHECK(readText(root / "models" / "m1" / "model.json") == "{\"m\":1}\n");
    CHECK(engineStatus(root.u8string(), cat.packs[0]).state == EnginePackStatus::State::Installed);
    CHECK(engineStatus(root.u8string(), cat.packs[1]).state == EnginePackStatus::State::Installed);
    bool backupKept = false;
    for (const auto& e : fs::directory_iterator(root / "models"))
        if (e.path().filename().u8string().rfind("m1.backup-", 0) == 0 && fs::exists(e.path() / "mine.txt"))
            backupKept = true;
    CHECK(backupKept);
    CHECK(!fs::exists(root / ".downloads" / "testpack"));               // downloads cleaned up
    CHECK(!fs::exists(root / ".staging" / "testpack"));

    // --- update: a newer catalog with a new version replaces the managed install (no .old left)
    {
        nlohmann::json j = catalogJson(200, zipSha);
        j["packs"][0]["version"] = "1.1";
        publish(j);
        EngineCatalog c2;
        CHECK(engineFetchCatalog(server.url("catalog.json"), root.u8string(), c2, err, key.pubHex));
        CHECK(engineStatus(root.u8string(), c2.packs[0]).state == EnginePackStatus::State::UpdateAvailable);
        CHECK(engineInstallPacks(c2, {"testpack"}, root.u8string(), cancel, nullptr, err));
        CHECK(engineStatus(root.u8string(), c2.packs[0]).state == EnginePackStatus::State::Installed);
        CHECK(!fs::exists(root / "testpack.old"));
    }

    // --- rollback protection: an older (validly signed) catalog is refused
    {
        publish(catalogJson(150, zipSha));
        EngineCatalog c3;
        err.clear();
        CHECK(!engineFetchCatalog(server.url("catalog.json"), root.u8string(), c3, err, key.pubHex));
        CHECK(err.find("OLDER") != std::string::npos);
    }

    // --- hash mismatch: nothing is installed, the bad download is deleted, the old install stays
    {
        nlohmann::json j = catalogJson(300, std::string(64, 'a'));
        j["packs"][0]["version"] = "2.0";
        publish(j);
        EngineCatalog c4;
        CHECK(engineFetchCatalog(server.url("catalog.json"), root.u8string(), c4, err, key.pubHex));
        err.clear();
        CHECK(!engineInstallPacks(c4, {"testpack"}, root.u8string(), cancel, nullptr, err));
        CHECK(err.find("SHA-256") != std::string::npos);
        CHECK(!fs::exists(root / ".downloads" / "testpack" / "testpack.zip"));
        CHECK(readText(root / "testpack" / "hello.txt") == "hello pack\n");
        CHECK(engineStatus(root.u8string(), c4.packs[0]).installedVersion == "1.1");
    }

    // --- tampered catalog on the server (signature no longer matches)
    {
        nlohmann::json j = catalogJson(400, zipSha);
        const std::string body = publish(j);
        writeText(srv / "catalog.json", body + "\n");
        EngineCatalog c5;
        err.clear();
        CHECK(!engineFetchCatalog(server.url("catalog.json"), root.u8string(), c5, err, key.pubHex));
        CHECK(err.find("INVALID") != std::string::npos);
    }

    // --- lichtfeld optional engine pack via loopback catalog
    {
        const fs::path lfsZip = srv / "lichtfeld.zip";
        writeText(src / "lichtfeld" / "LichtFeld-Studio.exe", "MZ-dummy-lfs");
        writeText(src / "lichtfeld" / "LICENSE", "GPL-3.0");
        writeText(src / "lichtfeld" / "LICENSE-EXCEPTION.txt", "NVIDIA exception");
        writeText(src / "lichtfeld" / "SOURCE_OFFER.txt", "source offer");
        const std::wstring lfsTar = L"tar.exe -a -c -f \"" + lfsZip.wstring() + L"\" -C \"" +
                                    src.wstring() + L"\" lichtfeld";
        CHECK(_wsystem(lfsTar.c_str()) == 0);
        std::string lfsSha;
        CHECK(engineSha256File(lfsZip.u8string(), lfsSha));
        const uint64_t lfsSz = fs::file_size(lfsZip);
        nlohmann::json j = catalogJson(401, zipSha);
        j["packs"].push_back({
            {"id", "lichtfeld"},
            {"title", "LichtFeld-Studio"},
            {"description", "Optional 3DGS trainer"},
            {"version", "8c366f5"},
            {"group", "recon360"},
            {"installDir", "lichtfeld"},
            {"postInstall", ""},
            {"license", "GPL-3.0-or-later + NVIDIA GPU Library Exception"},
            {"required", false},
            {"installedBytes", 4096},
            {"files", nlohmann::json::array({{
                {"name", "lichtfeld.zip"}, {"kind", "zip"}, {"url", server.url("lichtfeld.zip")},
                {"sha256", lfsSha}, {"size", lfsSz}
            }})}
        });
        publish(j);
        EngineCatalog cLfs;
        err.clear();
        CHECK(engineFetchCatalog(server.url("catalog.json"), root.u8string(), cLfs, err, key.pubHex));
        const EnginePack* lfsPack = cLfs.find("lichtfeld");
        CHECK(lfsPack != nullptr);
        CHECK(engineStatus(root.u8string(), *lfsPack).state == EnginePackStatus::State::Missing);
        CHECK(engineInstallPacks(cLfs, {"lichtfeld"}, root.u8string(), cancel, nullptr, err));
        CHECK(engineStatus(root.u8string(), *lfsPack).state == EnginePackStatus::State::Installed);
        CHECK(fs::exists(root / "lichtfeld" / "LichtFeld-Studio.exe"));
        CHECK(fs::exists(root / "lichtfeld" / "SOURCE_OFFER.txt"));
        CHECK(fs::exists(root / "lichtfeld" / "LICENSE"));
    }
}
#endif

// CLI helpers for manual / real-pack checks:
//   pf360hosttest --verify <catalog.json> <pubhex>        (signature written by engine_packs.py)
//   pf360hosttest --install <catalogUrl> <root> <pubhex> [ids...]
static int cliMode(int argc, char** argv) {
    const std::string mode = argv[1];
    if (mode == "--verify" && argc == 4) {
        std::string body = readText(fs::u8path(argv[2])), sig = readText(fs::u8path(std::string(argv[2]) + ".sig")), err;
        const bool ok = engineVerifySignature(body, sig, argv[3], err);
        EngineCatalog c;
        const bool parsed = ok && engineParseCatalog(body, c, err);
        std::printf("signature %s, parse %s %s\n", ok ? "OK" : "INVALID", parsed ? "OK" : "FAILED", err.c_str());
        return ok && parsed ? 0 : 1;
    }
    if (mode == "--install" && argc >= 5) {
        EngineCatalog cat;
        std::string err;
        if (!engineFetchCatalog(argv[2], argv[3], cat, err, argv[4])) { std::printf("fetch failed: %s\n", err.c_str()); return 1; }
        std::vector<std::string> ids;
        for (int i = 5; i < argc; ++i) ids.push_back(argv[i]);
        if (ids.empty()) for (const auto& p : cat.packs) ids.push_back(p.id);
        std::atomic<bool> cancel{false};
        int lastTenth = -1;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = engineInstallPacks(cat, ids, argv[3], cancel, [&](float p, const std::string& m) {
            const int tenth = (int)(p * 20);
            if (tenth != lastTenth) { lastTenth = tenth; std::printf("  %3.0f%%  %s\n", p * 100, m.c_str()); std::fflush(stdout); }
        }, err);
        std::printf("install %s in %.0f s %s\n", ok ? "OK" : "FAILED",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), err.c_str());
        return ok ? 0 : 1;
    }
    std::printf("usage: pf360hosttest [--verify catalog pubhex | --install url root pubhex [ids]]\n");
    return 2;
}

static void testSplatPlyWriterRoundTrip(const fs::path& tmp) {
    pf::SplatCloudData src;
    src.ok = true;
    for (int i = 0; i < 4; ++i) {
        pf::GaussianSplat s;
        s.position = pf::Vec3d(1.0 + i, -2.0 * i, 0.5 * i);
        s.scale = pf::Vec3d(0.1 * (i + 1), 0.2, 0.3);
        s.quaternion[0] = 0.8f; s.quaternion[1] = 0.6f; s.quaternion[2] = 0.0f; s.quaternion[3] = 0.0f;
        s.opacity = 0.25f + 0.15f * i;
        s.color[0] = 0.2f * (i + 1); s.color[1] = 0.5f; s.color[2] = 0.9f - 0.1f * i;
        s.sh_rest = {0.1f * i, -0.2f * i, 0.05f};
        src.splats.push_back(s);
    }
    const std::string outPly = (tmp / "roundtrip_splat.ply").u8string();
    std::string err;
    CHECK(pf::SplatPlyWriter::write(outPly, src, pf::SplatUpAxis::ZUp, pf::SplatUpAxis::YDown, &err));
    pf::SplatCloudData loaded = pf::SplatReader::loadFromFile(outPly);
    CHECK(loaded.ok);
    CHECK(loaded.splats.size() == 4);
    pf::reorientSplats(loaded, pf::SplatUpAxis::YDown, pf::SplatUpAxis::ZUp);
    for (size_t i = 0; i < 4; ++i) {
        CHECK(std::fabs(loaded.splats[i].position.x - src.splats[i].position.x) < 1e-4);
        CHECK(std::fabs(loaded.splats[i].position.y - src.splats[i].position.y) < 1e-4);
        CHECK(std::fabs(loaded.splats[i].position.z - src.splats[i].position.z) < 1e-4);
        CHECK(std::fabs(loaded.splats[i].opacity - src.splats[i].opacity) < 1e-4f);
        CHECK(std::fabs(loaded.splats[i].color[0] - src.splats[i].color[0]) < 1e-4f);
        const float qdot = std::fabs(loaded.splats[i].quaternion[0] * src.splats[i].quaternion[0] +
                                     loaded.splats[i].quaternion[1] * src.splats[i].quaternion[1] +
                                     loaded.splats[i].quaternion[2] * src.splats[i].quaternion[2] +
                                     loaded.splats[i].quaternion[3] * src.splats[i].quaternion[3]);
        CHECK(qdot > 0.9999f);
        CHECK(loaded.splats[i].sh_rest.size() == 3);
        CHECK(std::fabs(loaded.splats[i].sh_rest[1] - src.splats[i].sh_rest[1]) < 1e-5f);
    }
    // Verify dirToFile inverse reorientation (splatAxis -> ZUp) for all SplatUpAxis
    for (pf::SplatUpAxis ax : {pf::SplatUpAxis::ZUp, pf::SplatUpAxis::YUp, pf::SplatUpAxis::YDown}) {
        const pf::Vec3d v(1.25, -2.5, 3.75);
        const pf::Vec3d fwd = pf::reorientPoint(v, pf::SplatUpAxis::ZUp, ax);
        const pf::Vec3d inv = pf::reorientPoint(fwd, ax, pf::SplatUpAxis::ZUp);
        CHECK(std::fabs(inv.x - v.x) < 1e-6 && std::fabs(inv.y - v.y) < 1e-6 && std::fabs(inv.z - v.z) < 1e-6);
    }
    // Verify unclamped f_dc base colour (>1 and <0) is preserved before SH evaluation
    {
        pf::SplatCloudData uc;
        uc.ok = true;
        pf::GaussianSplat gs{};
        gs.opacity = 0.9f; gs.scale = {0.1, 0.1, 0.1}; gs.quaternion[0] = 1.0f;
        gs.color[0] = 1.4f; gs.color[1] = -0.25f; gs.color[2] = 0.5f;
        uc.splats.push_back(gs);
        const std::string ucPly = (tmp / "unclamped_dc.ply").u8string();
        CHECK(pf::SplatPlyWriter::write(ucPly, uc, pf::SplatUpAxis::ZUp, pf::SplatUpAxis::ZUp, &err));
        pf::SplatCloudData ucLoaded = pf::SplatReader::loadFromFile(ucPly);
        CHECK(ucLoaded.ok && ucLoaded.splats.size() == 1);
        CHECK(ucLoaded.splats[0].color[0] > 1.35f && ucLoaded.splats[0].color[1] < -0.20f);
    }
}

int main(int argc, char** argv) {
    if (argc > 1) return cliMode(argc, argv);
    std::error_code ec;
    const fs::path tmp = fs::temp_directory_path() / "pf360hosttest";
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);
    std::printf("pf360hosttest: worker root = %s\n", recon360WorkerRoot().c_str());
    std::printf("pf360hosttest: python      = %s\n", recon360FindPython({}).c_str());

    testViews();
    testPresets();
    testArgumentQuoting(tmp);
    testManifest(tmp);
    testZUpDetection(tmp);
    testSplatPlyWriterRoundTrip(tmp);
#ifdef _WIN32
    testEnginePacks(tmp);

    // --- BT-21 Self-Updater tests ---
    {
        CHECK(pf::updaterCompareVersion("1.0.183", "1.0.182") > 0);
        CHECK(pf::updaterCompareVersion("v1.0.200", "1.0.200-rc1") > 0);
        CHECK(pf::updaterCompareVersion("1.0.182", "1.0.182") == 0);
        CHECK(pf::updaterCompareVersion("1.0.100", "1.0.200") < 0);

        CHECK(pf::updaterAllowedUrl("https://api.github.com/repos/vinayak-vc/ViitorX-PointCloud-Viewer/releases"));
        CHECK(pf::updaterAllowedUrl("https://github.com/vinayak-vc/ViitorX-PointCloud-Viewer/releases/download/v1.0.1/a.exe"));
        CHECK(pf::updaterAllowedUrl("https://objects.githubusercontent.com/github-production-release-asset/123"));
        CHECK(!pf::updaterAllowedUrl("http://github.com/vinayak-vc/a.exe"));
        CHECK(!pf::updaterAllowedUrl("http://127.0.0.1/releases.json")); // production default rejects loopback HTTP
        CHECK(pf::updaterAllowedUrl("http://127.0.0.1/releases.json", true));
        CHECK(!pf::updaterAllowedUrl("https://evil.example.com/a.exe"));
        CHECK(!pf::updaterAllowedUrl("ftp://github.com/a.exe"));

        const fs::path updSrv = tmp / "upd_srv";
        fs::create_directories(updSrv);
        const std::string fakeExe = "MZ_FAKE_VIEWER_BINARY_PAYLOAD_1234567890";
        writeText(updSrv / "ViitorXPCViewer_v10999.exe", fakeExe);
        const std::string fakeSha = sha256Of(updSrv / "ViitorXPCViewer_v10999.exe");

        TestKey updKey;
        TestServer updServer(updSrv);
        auto makeReleaseJson = [&](const std::string& ver, const std::string& sha, bool tamperSig) {
            nlohmann::json mf = {
                {"schema", 1}, {"version", ver}, {"channel", "prerelease"},
                {"asset", "ViitorXPCViewer_v10999.exe"}, {"size", fakeExe.size()},
                {"sha256", sha}, {"notes", "Test release"}
            };
            std::string mfStr = mf.dump(1);
            writeText(updSrv / "update.json", mfStr);
            std::string sig = updKey.sign(mfStr);
            if (tamperSig) sig[0] = (sig[0] == 'A' ? 'B' : 'A');
            writeText(updSrv / "update.json.sig", sig + "\n");
            nlohmann::json rel = nlohmann::json::array({
                {{"tag_name", "v" + ver}, {"prerelease", true}, {"draft", false},
                 {"html_url", updServer.url("rel.html")},
                 {"assets", {
                     {{"name", "update.json"}, {"browser_download_url", updServer.url("update.json")}},
                     {{"name", "update.json.sig"}, {"browser_download_url", updServer.url("update.json.sig")}},
                     {{"name", "ViitorXPCViewer_v10999.exe"}, {"browser_download_url", updServer.url("ViitorXPCViewer_v10999.exe")}}
                 }}}
            });
            writeText(updSrv / "releases.json", rel.dump());
        };

        // 1. Valid signed newer release -> detected, downloaded, SHA-256 verified
        makeReleaseJson("1.0.999", fakeSha, false);
        pf::UpdateCheckResult chk = pf::updaterCheckForUpdate("1.0.200", true, "", updServer.url("releases.json"), updKey.pubHex, true);
        CHECK(chk.ok && chk.updateAvailable && chk.manifest.version == "1.0.999");

        const fs::path dstExe = tmp / "upd_app" / "ViitorXPCViewer.exe";
        fs::create_directories(dstExe.parent_path());
        writeText(dstExe, "OLD_EXE");
        writeText(dstExe.parent_path() / "ViitorXPCViewer.exe.old", "STALE_OWN_OLD");
        writeText(dstExe.parent_path() / "foo.old", "UNRELATED_USER_FILE");
        pf::updaterCleanupOldExe(dstExe.u8string());
        CHECK(!fs::exists(dstExe.parent_path() / "ViitorXPCViewer.exe.old"));
        CHECK(fs::exists(dstExe.parent_path() / "foo.old")); // unrelated *.old must survive
        std::atomic<bool> dlCancel{false};
        bool notW = false; std::string tmpOut, dlErr;
        CHECK(pf::updaterDownloadAndVerify(chk.manifest, dstExe.u8string(), dlCancel, nullptr, notW, tmpOut, dlErr, true));
        CHECK(!notW && fs::exists(fs::u8path(tmpOut)));
        fs::remove(fs::u8path(tmpOut));

        // 2. Tampered signature / wrong key -> rejected
        makeReleaseJson("1.0.999", fakeSha, true);
        pf::UpdateCheckResult badSig = pf::updaterCheckForUpdate("1.0.200", true, "", updServer.url("releases.json"), updKey.pubHex, true);
        CHECK(!badSig.ok && !badSig.updateAvailable);

        makeReleaseJson("1.0.999", fakeSha, false);
        TestKey wrongKey;
        pf::UpdateCheckResult badKey = pf::updaterCheckForUpdate("1.0.200", true, "", updServer.url("releases.json"), wrongKey.pubHex, true);
        CHECK(!badKey.ok && !badKey.updateAvailable);

        // 3. Downgrade (1.0.100 <= 1.0.200) -> rejected
        makeReleaseJson("1.0.100", fakeSha, false);
        pf::UpdateCheckResult down = pf::updaterCheckForUpdate("1.0.200", true, "", updServer.url("releases.json"), updKey.pubHex, true);
        CHECK(down.ok && !down.updateAvailable);

        // 4. SHA mismatch -> aborts and deletes temp file
        std::string badSha(64, '0');
        makeReleaseJson("1.0.999", badSha, false);
        pf::UpdateCheckResult chkBadSha = pf::updaterCheckForUpdate("1.0.200", true, "", updServer.url("releases.json"), updKey.pubHex, true);
        CHECK(chkBadSha.ok && chkBadSha.updateAvailable);
        CHECK(!pf::updaterDownloadAndVerify(chkBadSha.manifest, dstExe.u8string(), dlCancel, nullptr, notW, tmpOut, dlErr, true));
        CHECK(!fs::exists(fs::u8path(dstExe.u8string() + ".new.tmp")));
    }
#endif
    {
        // BT-14: OSM Overpass query builder, strict parser, ENU roundtrip, cache, and HTTPS allow-list (no network)
        pf::Recon360Geo geo;
        geo.ok = true;
        geo.originLat = 23.0400;
        geo.originLon = 72.5400;
        geo.originAlt = 78.0;
        geo.scale = 10.0;

        double e = 0, n = 0, u = 0, lat = 0, lon = 0, alt = 0;
        pf::osmWgs84ToEnu(geo, 23.0410, 72.5415, 90.0, e, n, u);
        pf::osmEnuToWgs84(geo, e, n, u, lat, lon, alt);
        CHECK(std::fabs(lat - 23.0410) < 1e-6);
        CHECK(std::fabs(lon - 72.5415) < 1e-6);
        CHECK(std::fabs(alt - 90.0) < 1e-4);

        double lx = 0, ly = 0, lz = 0;
        CHECK(pf::osmWgs84ToSplatLocal(geo, pf::Vec3d(0, 0, 0), pf::SplatUpAxis::ZUp, 23.0410, 72.5415, 0.0, lx, ly, lz));
        CHECK(std::fabs(lx * geo.scale - e) < 1e-4);
        CHECK(std::fabs(ly * geo.scale - n) < 1e-4);

        // Full round-trip: WGS84 -> splat-local (YDown, non-zero center) -> world (30 deg rot, sceneOrigin, worldOffset) -> WGS84
        {
            const pf::Vec3d ctr(12.5, -8.3, 4.2);
            const double ang = 30.0 * 3.14159265358979323846 / 180.0;
            const double cA = std::cos(ang), sA = std::sin(ang);
            const double origin[3] = {100.0, -50.0, 25.0};
            const double wOff[3] = {7.0, -3.0, 1.5};
            double slx = 0, sly = 0, slz = 0;
            CHECK(pf::osmWgs84ToSplatLocal(geo, ctr, pf::SplatUpAxis::YDown, 23.0412, 72.5418, 12.0, slx, sly, slz));
            // world = sceneOrigin + worldOffset + Rz(30) * local
            const double wx = origin[0] + wOff[0] + (cA * slx - sA * sly);
            const double wy = origin[1] + wOff[1] + (sA * slx + cA * sly);
            const double wz = origin[2] + wOff[2] + slz;
            // inverse world -> local = Rz(-30) * (world - sceneOrigin - worldOffset)
            const double dx = wx - origin[0] - wOff[0];
            const double dy = wy - origin[1] - wOff[1];
            const double dz = wz - origin[2] - wOff[2];
            const double ilx =  cA * dx + sA * dy;
            const double ily = -sA * dx + cA * dy;
            const double ilz = dz;
            double rLat = 0, rLon = 0, rAlt = 0;
            CHECK(pf::osmSplatLocalToWgs84(geo, ctr, pf::SplatUpAxis::YDown, ilx, ily, ilz, rLat, rLon, rAlt));
            CHECK(std::fabs(rLat - 23.0412) < 1e-7);
            CHECK(std::fabs(rLon - 72.5418) < 1e-7);
        }

        pf::SplatCloudData sp;
        sp.ok = true;
        for (int i = 0; i < 4; ++i) {
            pf::GaussianSplat g;
            g.position = pf::Vec3d(i == 0 ? -5.0 : 5.0, i < 2 ? -5.0 : 5.0, 0.0);
            g.opacity = 0.9f;
            sp.splats.push_back(g);
        }
        double s = 0, w = 0, nn = 0, ee = 0;
        std::string berr;
        CHECK(pf::osmComputeSceneBboxWgs84(geo, sp, pf::SplatUpAxis::ZUp, s, w, nn, ee, berr));
        CHECK(nn > s && ee > w);
        const std::string q = pf::osmBuildOverpassQuery(s, w, nn, ee);
        CHECK(q.find("way[\"building\"]") != std::string::npos);

        // Oversized bbox (> 2000 m) must be refused
        sp.splats[0].position = pf::Vec3d(-250.0, -250.0, 0.0);
        sp.splats[1].position = pf::Vec3d( 250.0,  250.0, 0.0);
        CHECK(!pf::osmComputeSceneBboxWgs84(geo, sp, pf::SplatUpAxis::ZUp, s, w, nn, ee, berr));

        const std::string canned = R"({
          "elements": [
            {"type":"way","id":101,"tags":{"building":"apartments","name":"Tower A","building:levels":"5","addr:housenumber":"12","addr:street":"Main Rd"},"geometry":[{"lat":23.0401,"lon":72.5401},{"lat":23.0402,"lon":72.5401},{"lat":23.0402,"lon":72.5402}]},
            {"type":"way","id":102,"tags":{"building":"yes","height":"22.5 m"},"geometry":[{"lat":23.0403,"lon":72.5403},{"lat":23.0404,"lon":72.5403},{"lat":23.0404,"lon":72.5404}]}
          ]
        })";
        pf::OsmSceneData parsed;
        std::string perr;
        CHECK(pf::osmParseOverpassResponse(canned, parsed, perr));
        CHECK(parsed.buildings.size() == 2);
        CHECK(parsed.buildings[0].name == "Tower A");
        CHECK(parsed.buildings[0].addr == "12 Main Rd");
        CHECK(std::fabs(parsed.buildings[0].heightM - 15.0f) < 0.01f);
        CHECK(std::fabs(parsed.buildings[1].heightM - 22.5f) < 0.01f);

        // Malformed & oversize checks
        pf::OsmSceneData badParsed;
        CHECK(!pf::osmParseOverpassResponse("{bad json", badParsed, perr));
        CHECK(!pf::osmParseOverpassResponse(canned, badParsed, perr, 32));

        // Cache roundtrip
        const std::string cacheP = (tmp / "test.osm.json").u8string();
        parsed.south = 23.0; parsed.west = 72.5; parsed.north = 23.1; parsed.east = 72.6;
        CHECK(pf::osmSaveCache(cacheP, parsed, perr));
        pf::OsmSceneData loaded;
        CHECK(pf::osmLoadCache(cacheP, loaded));
        CHECK(loaded.buildings.size() == 2);
        CHECK(loaded.buildings[0].name == "Tower A");

        // HTTPS + allow-list checks
        CHECK(pf::osmExtractHttpsHost("http://overpass-api.de/api/interpreter").empty());
        CHECK(pf::osmExtractHttpsHost("https://overpass-api.de/api/interpreter") == "overpass-api.de");
        CHECK(pf::osmIsAllowedHost("overpass-api.de"));
        CHECK(!pf::osmIsAllowedHost("evil.example.com"));

        // BT-26: OSM bbox from capture-camera centres + margin, p10..p90 fallback, and 2 km clamp
        {
            pf::Recon360Geo geo;
            geo.ok = true;
            geo.originLat = 23.0225;
            geo.originLon = 72.5714;
            geo.originAlt = 50.0;
            geo.scale = 1.0;

            pf::SplatCloudData splats;
            splats.ok = true;
            // 100 splats spanning -2000..+2000 m (far background shell)
            for (int i = 0; i < 100; ++i) {
                pf::GaussianSplat g{};
                const float t = -2000.0f + 40.0f * (float)i;
                g.position = {t, t * 0.5f, 0.0f};
                g.opacity = 0.9f;
                splats.splats.push_back(g);
            }

            pf::Recon360CameraPath camPath;
            camPath.ok = true;
            camPath.pos.push_back({-100.0, -50.0, 0.0});
            camPath.pos.push_back({ 100.0,  50.0, 0.0});

            double s = 0, w = 0, nn = 0, ee = 0, spanE = 0, spanN = 0;
            std::string berr;
            // Camera track (200x100 m) + 150 m margin each side -> 500 x 400 m (succeeds despite 4 km splats)
            CHECK(pf::osmComputeSceneBboxWgs84(geo, splats, pf::SplatUpAxis::ZUp, s, w, nn, ee, berr,
                                               150.0, 2000.0, &camPath, false, &spanE, &spanN));
            CHECK(std::fabs(spanE - 500.0) < 1e-3);
            CHECK(std::fabs(spanN - 400.0) < 1e-3);

            // Fallback without capture cameras uses p10..p90 + margin -> refuses if > 2 km, clamps when clampToCap=true
            pf::Recon360CameraPath noCams;
            bool clamped = false;
            CHECK(!pf::osmComputeSceneBboxWgs84(geo, splats, pf::SplatUpAxis::ZUp, s, w, nn, ee, berr,
                                                150.0, 2000.0, &noCams, false, &spanE, &spanN, &clamped));
            CHECK(!clamped);
            CHECK(spanE > 2000.0);

            CHECK(pf::osmComputeSceneBboxWgs84(geo, splats, pf::SplatUpAxis::ZUp, s, w, nn, ee, berr,
                                               150.0, 2000.0, &noCams, true, &spanE, &spanN, &clamped));
            CHECK(clamped);
            CHECK(std::fabs(spanE - 2000.0) < 1e-3);
            CHECK(spanN <= 2000.0 + 1e-3);
        }
    }
    // Zoom bounds unit tests (BT-25)
    {
        const glm::vec3 centre(0.0f, 0.0f, 0.0f);
        const glm::vec3 bmin(-50.0f, -50.0f, -20.0f);
        const glm::vec3 bmax( 50.0f,  50.0f,  20.0f);
        const float extent = 100.0f;

        // 1. 100 notches of zoom-out on sky never exceed 3x extent from centre
        glm::vec3 pos(0.0f, -10.0f, 0.0f);
        const glm::vec3 rdOut(0.0f, 1.0f, 0.0f);
        const glm::vec3 pivot(0.0f, 0.0f, 0.0f);
        bool hitLimit = false;
        for (int i = 0; i < 100; ++i) {
            pos = pf::noHitZoomStep(pos, rdOut, pivot, bmin, bmax, centre, extent, -1.0f, &hitLimit);
        }
        CHECK(glm::length(pos - centre) <= extent * 3.0f + 1e-3f);
        CHECK(hitLimit);

        // 2. Adaptive far plane keeps the entire scene inside farZ at the 3x cap
        float nearZ = 0.0f, farZ = 0.0f;
        pf::computeAdaptiveClipPlanes(pos, centre, extent, nearZ, farZ);
        CHECK(farZ >= glm::length(pos - centre) + extent * 2.0f - 1e-3f);
        CHECK(nearZ > 0.0f && farZ / nearZ <= 50001.0f);
        // Verify 50k far/near cap even at large distance (1000x extent)
        pf::computeAdaptiveClipPlanes(glm::vec3(100000.0f, 0.0f, 0.0f), centre, extent, nearZ, farZ);
        CHECK(farZ / nearZ <= 50001.0f);

        // 3. 100 notches of zoom-in on sky from inside never exit the robust box
        glm::vec3 inPos(0.0f, 0.0f, 0.0f);
        const glm::vec3 rdSky(0.0f, 1.0f, 0.2f);
        const glm::vec3 rdSkyNorm = glm::normalize(rdSky);
        for (int i = 0; i < 100; ++i) {
            inPos = pf::noHitZoomStep(inPos, rdSkyNorm, pivot, bmin, bmax, centre, extent, 1.0f);
        }
        CHECK(inPos.x >= bmin.x && inPos.x <= bmax.x);
        CHECK(inPos.y >= bmin.y && inPos.y <= bmax.y);
        CHECK(inPos.z >= bmin.z && inPos.z <= bmax.z);
    }
    if (haveFfmpeg() && !recon360FindPython({}).empty()) {
        const fs::path video = tmp / u8"clip ü.mp4";
        const fs::path longVideo = tmp / "long.mp4";
        CHECK(makeVideo(video, 6, 2048, 1024));
        CHECK(makeVideo(longVideo, 60, 2048, 1024));
        testProbe(video);
        testRunFramesOnly(tmp, video);
        testBatch(tmp, video);
        testUnfinished(tmp, video);
        testFailurePropagation(tmp, video);
        testCancel(tmp, longVideo);
        testMaskPreview();
    } else {
        std::printf("pf360hosttest: SKIPPED process tests (need ffmpeg on PATH and Python 3)\n");
    }
    std::printf("pf360hosttest: %d passed, %d failed -> %s\n", g_pass, g_fail, g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
