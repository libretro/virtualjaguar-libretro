// The Windows recording backend (#1271), verified with Media Foundation itself (no ffmpeg needed): the files it writes are opened with
// a source reader and their streams, codecs, sizes, pictures, picture counts and durations are checked; then the failure paths (a
// stalled encoder, an abort during a write, a hung start, a file in the way).
//
// A Windows without Media Foundation (some Server images) has nothing to test: the test says so and exits 77 (a skip).  HEVC is
// reported, not required: not every Windows has an HEVC encoder.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <initguid.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <objbase.h>
#include <propidl.h>

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "record/backend_mf.h"
#include "record/backend_select.h"
#include "record/nv12.h"
#include "record/path_utf8.h"
#include "record/record_presets.h"
#include "record_test_dir.h"

using namespace vj::rec;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

static long msSince(Clock::time_point t) { return (long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count(); }

static fs::path root;

static Preset presetNamed(const char* name)
{
    for (const Preset& p : builtinPresets())
        if (p.name == name) return p;
    std::printf("FAIL no preset %s\n", name);
    std::exit(1);
}

// A small, fast preset: the picture is not scaled unless the run says so.
static Preset plain(const char* encoder = "auto-h264")
{
    Preset p = presetNamed("Share (H.264 MP4)");
    p.name = "mf test";
    p.videoEncoder = encoder;
    p.minLines = 0;
    p.scaleMultiple = 0;
    return p;
}

// ---- the source reader, looked up as the backend looks up the writer --------------------------------------------------------------
typedef HRESULT(STDAPICALLTYPE* CreateReaderFn)(LPCWSTR, IMFAttributes*, IMFSourceReader**);
typedef HRESULT(STDAPICALLTYPE* CreateTypeFn)(IMFMediaType**);
typedef HRESULT(STDAPICALLTYPE* StartupFn)(ULONG, DWORD);

template <class F>
static F proc(const wchar_t* dll, const char* name)
{
    const HMODULE m = LoadLibraryExW(dll, nullptr, 0x00000800 /* LOAD_LIBRARY_SEARCH_SYSTEM32 */);
    return m ? reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(m, name))) : nullptr;
}

static const DWORD kFirstVideo = 0xFFFFFFFC;   // MF_SOURCE_READER_FIRST_VIDEO_STREAM
static const DWORD kFirstAudio = 0xFFFFFFFD;   // MF_SOURCE_READER_FIRST_AUDIO_STREAM
static const DWORD kMediaSource = 0xFFFFFFFF;  // MF_SOURCE_READER_MEDIASOURCE
static const GUID kHevc = {0x43564548, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

struct Readback {
    bool opened = false;
    GUID videoCodec = {}, audioCodec = {};
    unsigned width = 0, height = 0, parNum = 0, parDen = 0;
    unsigned audioRate = 0, audioChannels = 0;
    double seconds = 0;
    unsigned pictures = 0;
    int64_t firstPictureHns = -1, lastPictureHns = -1;
    uint64_t pcmFrames = 0;
    // the first picture, as the decoder gives it (NV12): one Y and one Cb Cr value from the middle of each quarter
    bool sampled = false;
    int y[4] = {0, 0, 0, 0}, cb[4] = {0, 0, 0, 0}, cr[4] = {0, 0, 0, 0};
    std::string error;
};

static Readback readBack(const fs::path& file)
{
    Readback r;
    static const CreateReaderFn createReader = proc<CreateReaderFn>(L"mfreadwrite.dll", "MFCreateSourceReaderFromURL");
    static const CreateTypeFn createType = proc<CreateTypeFn>(L"mfplat.dll", "MFCreateMediaType");
    if (!createReader || !createType) {
        r.error = "no source reader";
        return r;
    }
    IMFSourceReader* reader = nullptr;
    HRESULT hr = createReader(file.wstring().c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        char b[64];
        std::snprintf(b, sizeof b, "open failed 0x%08lX", (unsigned long)hr);
        r.error = b;
        return r;
    }
    r.opened = true;
    IMFMediaType* t = nullptr;
    if (SUCCEEDED(reader->GetNativeMediaType(kFirstVideo, 0, &t)) && t) {
        t->GetGUID(MF_MT_SUBTYPE, &r.videoCodec);
        UINT64 v = 0;
        if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_SIZE, &v))) {
            r.width = unsigned(v >> 32);
            r.height = unsigned(v & 0xFFFFFFFFu);
        }
        if (SUCCEEDED(t->GetUINT64(MF_MT_PIXEL_ASPECT_RATIO, &v))) {
            r.parNum = unsigned(v >> 32);
            r.parDen = unsigned(v & 0xFFFFFFFFu);
        }
        t->Release();
        t = nullptr;
    }
    if (SUCCEEDED(reader->GetNativeMediaType(kFirstAudio, 0, &t)) && t) {
        t->GetGUID(MF_MT_SUBTYPE, &r.audioCodec);
        UINT32 u = 0;
        if (SUCCEEDED(t->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &u))) r.audioRate = u;
        if (SUCCEEDED(t->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &u))) r.audioChannels = u;
        t->Release();
        t = nullptr;
    }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(reader->GetPresentationAttribute(kMediaSource, MF_PD_DURATION, &pv)) && pv.vt == VT_UI8) r.seconds = double(pv.uhVal.QuadPart) / 1e7;
    PropVariantClear(&pv);

    // Decoded pictures (NV12) and decoded audio (PCM).
    bool videoOut = false, audioOut = false;
    if (SUCCEEDED(createType(&t)) && t) {
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        videoOut = SUCCEEDED(reader->SetCurrentMediaType(kFirstVideo, nullptr, t));
        t->Release();
        t = nullptr;
    }
    if (SUCCEEDED(createType(&t)) && t) {
        t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        t->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        audioOut = SUCCEEDED(reader->SetCurrentMediaType(kFirstAudio, nullptr, t));
        t->Release();
        t = nullptr;
    }
    unsigned bufW = r.width, bufH = r.height;
    if (videoOut && SUCCEEDED(reader->GetCurrentMediaType(kFirstVideo, &t)) && t) {
        UINT64 v = 0;
        if (SUCCEEDED(t->GetUINT64(MF_MT_FRAME_SIZE, &v))) {
            bufW = unsigned(v >> 32);
            bufH = unsigned(v & 0xFFFFFFFFu);
        }
        t->Release();
        t = nullptr;
    }
    for (int guard = 0; videoOut && guard < 100000; ++guard) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample* s = nullptr;
        hr = reader->ReadSample(kFirstVideo, 0, nullptr, &flags, &ts, &s);
        if (FAILED(hr) || (flags & 0x2 /* MF_SOURCE_READERF_ENDOFSTREAM */)) {
            if (s) s->Release();
            break;
        }
        if (!s) continue;
        if (r.firstPictureHns < 0) r.firstPictureHns = ts;
        r.lastPictureHns = ts;
        if (!r.sampled) {
            IMFMediaBuffer* b = nullptr;
            BYTE* data = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(s->ConvertToContiguousBuffer(&b)) && b && SUCCEEDED(b->Lock(&data, nullptr, &len))) {
                if (len >= DWORD(size_t(bufW) * bufH * 3 / 2) && bufW >= r.width && bufH >= r.height) {
                    for (int q = 0; q < 4; ++q) {
                        const unsigned px = (q % 2 ? 3 : 1) * r.width / 4, py = (q / 2 ? 3 : 1) * r.height / 4;
                        r.y[q] = data[size_t(py) * bufW + px];
                        const BYTE* uv = data + size_t(bufW) * bufH + size_t(py / 2) * bufW + (px / 2) * 2;
                        r.cb[q] = uv[0];
                        r.cr[q] = uv[1];
                    }
                    r.sampled = true;
                }
                b->Unlock();
            }
            if (b) b->Release();
        }
        ++r.pictures;
        s->Release();
    }
    unsigned ch = r.audioChannels ? r.audioChannels : 2;
    for (int guard = 0; audioOut && guard < 1000000; ++guard) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample* s = nullptr;
        hr = reader->ReadSample(kFirstAudio, 0, nullptr, &flags, &ts, &s);
        if (FAILED(hr) || (flags & 0x2)) {
            if (s) s->Release();
            break;
        }
        if (!s) continue;
        DWORD len = 0;
        if (SUCCEEDED(s->GetTotalLength(&len))) r.pcmFrames += len / (2 * ch);
        s->Release();
    }
    reader->Release();
    return r;
}

// ---- a synthetic recording --------------------------------------------------------------------------------------------------------
struct Run {
    Preset preset = plain();
    unsigned w = 320, h = 240, frames = 120;
    double fps = 60.05445;
    unsigned rate = 48044;   // the core's NTSC rate, rounded as the app passes it
    unsigned audioPerFrame = 800;
    float dar = 4.0f / 3.0f;
    MfOptions options;
    int abortAfterMs = -1;   // abort() from another thread this long after the first write
};

struct Outcome {
    bool opened = false;
    std::string openError;
    unsigned written = 0;
    CloseResult result;
    long closeMs = 0, lastWriteMs = 0;
};

// Four flat quarters: red, green / blue, white.  Flat, so a lossy encoder keeps their middles.
static const uint32_t kQuarter[4] = {0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0x00FFFFFFu};

static Outcome record(const Run& run, const fs::path& file)
{
    Outcome o;
    std::unique_ptr<RecordBackend> b = makeMfBackend(run.options);
    Format f;
    f.width = run.w;
    f.height = run.h;
    f.fps = run.fps;
    f.sampleRate = run.rate;
    f.displayAspect = run.dar;
    std::thread aborter;
    if (run.abortAfterMs >= 0 && run.options.testOpenHangMs > 0) {
        aborter = std::thread([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(run.abortAfterMs));
            b->abort();
        });
    }
    o.opened = b->open(f, run.preset, pathToUtf8(file), o.openError);
    if (o.opened) {
        if (run.abortAfterMs >= 0 && !aborter.joinable()) {
            aborter = std::thread([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(run.abortAfterMs));
                b->abort();
            });
        }
        std::vector<uint32_t> px(size_t(run.w) * run.h);
        for (unsigned y = 0; y < run.h; ++y)
            for (unsigned x = 0; x < run.w; ++x) px[size_t(y) * run.w + x] = kQuarter[(y >= run.h / 2 ? 2 : 0) + (x >= run.w / 2 ? 1 : 0)];
        std::vector<int16_t> pcm(size_t(run.audioPerFrame) * 2);
        int64_t samples = 0;
        for (unsigned i = 0; i < run.frames; ++i) {
            for (unsigned k = 0; k < run.audioPerFrame; ++k) {
                const int16_t v = int16_t(8000.0 * std::sin(double(samples + k) * 2.0 * 3.14159265358979 * 440.0 / double(run.rate)));
                pcm[size_t(k) * 2] = v;
                pcm[size_t(k) * 2 + 1] = v;
            }
            AudioPacket a;
            a.ptsSamples = samples;
            a.stereo = pcm.data();
            a.frames = run.audioPerFrame;
            const Clock::time_point t0 = Clock::now();
            if (!b->writeAudio(a)) {
                o.lastWriteMs = msSince(t0);
                break;
            }
            samples += run.audioPerFrame;
            VideoPacket v;
            v.frame = i;
            v.ptsNs = int64_t(std::llround(double(i) * 1e9 / run.fps));
            v.pixels = px.data();
            const bool ok = b->writeVideo(v);
            o.lastWriteMs = msSince(t0);
            if (!ok) break;
            ++o.written;
        }
    }
    if (aborter.joinable()) aborter.join();
    const Clock::time_point t0 = Clock::now();
    o.result = b->close();
    o.closeMs = msSince(t0);
    return o;
}

static bool closeTo(int a, int b, int tol) { return std::abs(a - b) <= tol; }

static unsigned countWorkFiles(const fs::path& dir)
{
    unsigned n = 0;
    std::error_code ec;
    for (const fs::directory_entry& e : fs::directory_iterator(dir, ec))
        if (e.path().filename().wstring().find(L".vjpart") != std::wstring::npos) ++n;
    return n;
}

// H.264 + AAC, scaled 2x: everything about the file.
static void basicFile()
{
    Run run;
    run.preset.scaleMultiple = 2;
    const fs::path file = root / "basic.mp4";
    const Outcome o = record(run, file);
    std::printf("basic: opened=%d written=%u ok=%d detail='%s' error='%s%s' close=%ld ms\n", o.opened, o.written, o.result.ok, o.result.detail.c_str(),
                o.openError.c_str(), o.result.error.c_str(), o.closeMs);
    CHECK(o.opened && o.written == run.frames && o.result.ok);
    CHECK(o.result.detail.find("video=120 audio=96000 encoder=") == 0);
    CHECK(fs::exists(file) && countWorkFiles(root) == 0);
    const Readback r = readBack(file);
    std::printf("basic: read %ux%u par %u:%u, %u pictures (%.4f .. %.4f s), %.3f s, audio %u Hz x%u, %llu decoded frames %s\n", r.width, r.height,
                r.parNum, r.parDen, r.pictures, double(r.firstPictureHns) / 1e7, double(r.lastPictureHns) / 1e7, r.seconds, r.audioRate, r.audioChannels,
                (unsigned long long)r.pcmFrames, r.error.c_str());
    CHECK(r.opened);
    CHECK(IsEqualGUID(r.videoCodec, MFVideoFormat_H264));
    CHECK(IsEqualGUID(r.audioCodec, MFAudioFormat_AAC));
    CHECK(r.width == 640 && r.height == 480);
    CHECK(r.parNum == r.parDen);   // 640 x 480 shown as 4:3: square pixels
    CHECK(r.audioRate == 48000 && r.audioChannels == 2);
    CHECK(r.pictures == run.frames);
    const double want = double(run.frames) / run.fps;   // 1.998 s; the audio is 120 * 800 / 48044 = 1.998 s as well
    CHECK(std::fabs(r.seconds - want) < 0.15);
    CHECK(r.firstPictureHns >= 0 && r.firstPictureHns < 400000);   // the first picture is at (about) zero
    CHECK(std::fabs(double(r.lastPictureHns) / 1e7 - double(run.frames - 1) / run.fps) < 0.05);
    // 96000 samples at 48044 Hz are 95912 at 48000: the resampler kept the time (the AAC encoder adds a little at the ends).
    CHECK(r.pcmFrames > 95912 - 2048 && r.pcmFrames < 95912 + 4096);
    CHECK(r.sampled);
    if (r.sampled) {
        std::printf("basic: quarters Y %d %d %d %d  Cb %d %d %d %d  Cr %d %d %d %d\n", r.y[0], r.y[1], r.y[2], r.y[3], r.cb[0], r.cb[1], r.cb[2], r.cb[3],
                    r.cr[0], r.cr[1], r.cr[2], r.cr[3]);
        for (int q = 0; q < 4; ++q) {   // the same numbers nv12.h makes: BT.709, limited range, top row first
            uint8_t y = 0, cb = 0, cr = 0;
            bt709Limited(kQuarter[q], y, cb, cr);
            CHECK(closeTo(r.y[q], y, 10));
            CHECK(closeTo(r.cb[q], cb, 10));
            CHECK(closeTo(r.cr[q], cr, 10));
        }
    }
}

// An odd size is padded to even; a software-only preset; a file already at the path is replaced by the finished recording.
static void oddSizeSoftwareAndReplace()
{
    Run run;
    run.w = 325;
    run.h = 239;
    run.frames = 60;
    run.dar = 0;
    run.preset.videoEncoder = "libx264";   // a software encoder by name: hardware is not tried
    const fs::path file = root / "odd.mp4";
    {
        std::ofstream old(file, std::ios::binary);
        old << "an older recording";
    }
    const Outcome o = record(run, file);
    std::printf("odd: opened=%d written=%u ok=%d detail='%s' error='%s%s'\n", o.opened, o.written, o.result.ok, o.result.detail.c_str(), o.openError.c_str(),
                o.result.error.c_str());
    CHECK(o.opened && o.written == run.frames && o.result.ok);
    CHECK(o.result.detail.find("encoder=software") != std::string::npos);
    CHECK(countWorkFiles(root) == 0);
    std::error_code ec;
    CHECK(fs::file_size(file, ec) > 1000);   // the new recording, not the 18 bytes that were there
    const Readback r = readBack(file);
    std::printf("odd: read %ux%u, %u pictures, %.3f s %s\n", r.width, r.height, r.pictures, r.seconds, r.error.c_str());
    CHECK(r.opened && r.pictures == run.frames);
    CHECK(r.width >= 326 && r.width <= 336 && r.height >= 240 && r.height <= 256);   // 326 x 240 (a reader may report the coded size)
}

// HEVC: where this Windows has an encoder for it the file is HEVC; where it has none, open() says so in one sentence.
static void hevcWhereThereIsOne()
{
    Run run;
    run.preset = plain("auto-hevc");
    run.frames = 60;
    const fs::path file = root / "hevc.mp4";
    const Outcome o = record(run, file);
    std::printf("hevc: opened=%d written=%u ok=%d detail='%s' error='%s%s'\n", o.opened, o.written, o.result.ok, o.result.detail.c_str(), o.openError.c_str(),
                o.result.error.c_str());
    if (!o.opened) {
        std::printf("NOTE this Windows has no usable HEVC encoder; the HEVC file was not checked\n");
        CHECK(o.openError.find("The Windows encoder could not") == 0);
        CHECK(!fs::exists(file) && countWorkFiles(root) == 0);
        return;
    }
    CHECK(o.written == run.frames && o.result.ok);
    const Readback r = readBack(file);
    std::printf("hevc: read %ux%u, %u pictures (a count of 0 means this Windows has no HEVC decoder) %s\n", r.width, r.height, r.pictures, r.error.c_str());
    CHECK(r.opened && IsEqualGUID(r.videoCodec, kHevc));
    CHECK(r.pictures == 0 || r.pictures == run.frames);
}

// What open() refuses before any file is made.
static void refusals()
{
    Run run;
    run.preset = presetNamed("Lossless (FFV1 + FLAC, MKV)");
    Outcome o = record(run, root / "no.mkv");
    CHECK(!o.opened && o.openError.find("Cannot record with the preset") == 0 && !o.result.ok && o.result.error == o.openError);
    CHECK(!fs::exists(root / "no.mkv"));

    Run dir;
    std::error_code ec;
    fs::create_directory(root / "folder.mp4", ec);
    o = record(dir, root / "folder.mp4");
    CHECK(!o.opened && o.openError.find("it is a folder") != std::string::npos);
    CHECK(fs::is_directory(root / "folder.mp4"));

    Run missing;   // a folder that does not exist: the writer cannot create the file
    o = record(missing, root / "nowhere" / "x.mp4");
    std::printf("missing folder: '%s'\n", o.openError.c_str());
    CHECK(!o.opened && o.openError.find("The Windows encoder could not create the file") == 0);
    CHECK(countWorkFiles(root) == 0);
}

// An encoder that stops taking pictures: the write gives up after the stall timeout and close() does not wait for it.
static void stalledEncoder()
{
    Run run;
    run.options.stallTimeoutMs = 400;
    run.options.testStallAfterFrames = 10;
    const fs::path file = root / "stall.mp4";
    const Outcome o = record(run, file);
    std::printf("stall: written=%u last write %ld ms, close %ld ms, error='%s'\n", o.written, o.lastWriteMs, o.closeMs, o.result.error.c_str());
    CHECK(o.opened && o.written == 10);
    CHECK(o.lastWriteMs >= 350 && o.lastWriteMs < 3000);
    CHECK(!o.result.ok && o.result.error.find("The Windows encoder stopped responding") == 0);
    CHECK(o.closeMs < 6000);   // the grace for the write in flight, not the 30 s finish timeout
}

// abort() during a write that would wait ten seconds for the encoder: the write returns when abort() is called.
static void abortDuringWrite()
{
    Run run;
    run.options.testStallAfterFrames = 5;
    run.abortAfterMs = 1500;   // long after the five pictures that are taken
    const fs::path file = root / "abort.mp4";
    const Clock::time_point t0 = Clock::now();
    const Outcome o = record(run, file);
    std::printf("abort: written=%u in %ld ms, close %ld ms, error='%s'\n", o.written, msSince(t0), o.closeMs, o.result.error.c_str());
    CHECK(o.opened && o.written == 5);
    CHECK(o.lastWriteMs < 2000);
    CHECK(!o.result.ok && o.result.error.find("Recording was stopped because the encoder stopped responding") == 0);
    CHECK(o.closeMs < 6000);
}

// A start that hangs: open() gives up at its timeout, or sooner on abort(); the file the late start makes is removed.
static void hungStart()
{
    Run run;
    run.options.testOpenHangMs = 1500;
    run.options.openTimeoutMs = 300;
    Clock::time_point t0 = Clock::now();
    Outcome o = record(run, root / "hung.mp4");
    CHECK(!o.opened && o.openError == "The Windows encoder did not start" && msSince(t0) < 1400);

    Run ab;
    ab.options.testOpenHangMs = 1500;
    ab.abortAfterMs = 100;
    t0 = Clock::now();
    o = record(ab, root / "hung2.mp4");
    CHECK(!o.opened && o.openError == "Recording was stopped before it started" && msSince(t0) < 1400);

    std::this_thread::sleep_for(std::chrono::milliseconds(4000));   // both late starts have answered and cleaned up by now
    CHECK(!fs::exists(root / "hung.mp4") && !fs::exists(root / "hung2.mp4"));
    CHECK(countWorkFiles(root) == 0);
}

// `check FILE FRAMES`: a recording the app made (record_os_e2e), read back.
static int checkFile(const char* file, unsigned frames)
{
    const Readback r = readBack(pathFromUtf8(file));
    std::printf("check: %ux%u, %u pictures, %.3f s, audio %u Hz x%u %s\n", r.width, r.height, r.pictures, r.seconds, r.audioRate, r.audioChannels,
                r.error.c_str());
    CHECK(r.opened);
    CHECK(IsEqualGUID(r.videoCodec, MFVideoFormat_H264));
    CHECK(IsEqualGUID(r.audioCodec, MFAudioFormat_AAC));
    CHECK(r.audioRate == 48000 && r.audioChannels == 2);
    CHECK(r.pictures == frames);
    CHECK(r.height >= 1080);   // the default preset scales up to at least 1080 lines
    return g_failures ? 1 : 0;
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!osBackendCompiled()) {
        std::printf("FAIL this build has no OS backend\n");
        return 1;
    }
    if (!mfAvailable()) {
        std::printf("SKIP this Windows has no Media Foundation: the Windows encoder was not tested\n");
        return 77;
    }
    CHECK(osBackendAvailable() && makeOsBackend() != nullptr);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const StartupFn startup = proc<StartupFn>(L"mfplat.dll", "MFStartup");
    CHECK(startup && SUCCEEDED(startup(MF_VERSION, 0)));
    if (argc > 1 && std::string(argv[1]) == "available") return 0;
    if (argc > 3 && std::string(argv[1]) == "check") return checkFile(argv[2], unsigned(std::atoi(argv[3])));
    root = vj::rectest::makeTestDir("vj_record_mf");

    basicFile();
    oddSizeSoftwareAndReplace();
    hevcWhereThereIsOne();
    refusals();
    stalledEncoder();
    abortDuringWrite();
    hungStart();

    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_mf: all checks passed\n");
    return 0;
}
