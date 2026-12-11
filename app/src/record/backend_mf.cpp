// The Windows recording backend (#1271); see backend_mf.h.  Every call comes from the Recorder's writer thread, except abort().
//
// How it maps the RecordBackend contract onto Media Foundation's sink writer:
//   a worker thread   owns the sink writer and makes every COM and Media Foundation call.  IMFSinkWriter::WriteSample and Finalize
//              block for as long as the encoder likes and nothing can interrupt them from outside, so the Recorder's thread never calls
//              them: it hands the worker one command at a time (open, a picture, audio, finish) and waits for the answer for at most a
//              timeout, or until abort().  A worker that never answers is left behind (it holds everything it needs through a shared
//              state) and cleans up after itself if the call ever returns.
//   open()     checks the preset (osPresetErrors, mfCaps()) and the path here, then the worker builds the writer: an H.264 or HEVC
//              stream fed NV12 and an AAC stream fed 16-bit PCM.  Hardware encoders are allowed unless the preset says software; a
//              hardware set-up that fails is tried again in software (a preference, never a requirement).
//   writeVideo the XRGB picture is copied; the worker scales it up in whole steps and converts it to NV12 itself (nv12.h: BT.709,
//              limited range, odd sides padded black to even), so no colour converter of the OS is involved, and writes it with the
//              Recorder's emulated-time stamp.
//   writeAudio the 16-bit stereo samples go in at the core's own rate (48044 Hz NTSC), stamped by their sample count / that rate; the
//              sink writer's resampler makes the 48000 Hz the AAC encoder takes, so a sample's time in the file is its time in the
//              emulation.
//   abort()    sets a flag and wakes the waiting write; no Media Foundation call is made from the aborting thread.  close(), on the
//              writer thread, gives a command still in flight a moment and then finishes the file if the encoder answers.
//   the file   is written under a work name beside the final one and takes the final name once it is finished, so a file already
//              there is replaced only by a complete recording (as ffmpeg -y would replace it, but never by half of one).
#include "record/backend_mf.h"

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// The GUIDs Media Foundation's headers declare are defined in this file (initguid.h), with the SDK's own values: nothing depends on
// which of them a toolchain's mfuuid library happens to carry.
#include <initguid.h>

#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "record/backend_select.h"
#include "record/nv12.h"
#include "record/path_utf8.h"
#include "record/preset_neutral.h"
#include "record/record_presets.h"

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800
#endif

namespace vj::rec {
namespace {

constexpr int kAbortFinishGraceMs = 3000;   // close() after an abort or a stall: how long a command in flight and the finish are given
constexpr unsigned kAacRate = 48000;

// GUIDs not taken from the headers (not every toolchain's headers declare them); the values are the SDK's.
const GUID kNullGuid = {0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};
const GUID kSubtypeHevc = {0x43564548 /* 'HEVC' */, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kCodecApiGopSize = {0x95f31b26, 0x95a4, 0x41aa, {0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1}};   // CODECAPI_AVEncMPVGOPSize

// ---- Media Foundation, loaded on first use ----------------------------------------------------------------------------------------
// Nothing here is imported at link time: an import of mfplat.dll would stop the whole app from starting on a Windows without it.
struct Mf {
    HRESULT(STDAPICALLTYPE* Startup)(ULONG, DWORD) = nullptr;
    HRESULT(STDAPICALLTYPE* Shutdown)() = nullptr;
    HRESULT(STDAPICALLTYPE* CreateMediaType)(IMFMediaType**) = nullptr;
    HRESULT(STDAPICALLTYPE* CreateSample)(IMFSample**) = nullptr;
    HRESULT(STDAPICALLTYPE* CreateMemoryBuffer)(DWORD, IMFMediaBuffer**) = nullptr;
    HRESULT(STDAPICALLTYPE* CreateAttributes)(IMFAttributes**, UINT32) = nullptr;
    HRESULT(STDAPICALLTYPE* CreateSinkWriterFromURL)(LPCWSTR, IMFByteStream*, IMFAttributes*, IMFSinkWriter**) = nullptr;
    bool ok = false;
};

template <class F>
bool bind(HMODULE m, const char* name, F& out)
{
    out = m ? reinterpret_cast<F>(reinterpret_cast<void*>(GetProcAddress(m, name))) : nullptr;
    return out != nullptr;
}

const Mf& mf()
{
    static const Mf loaded = [] {
        Mf m;
        const HMODULE plat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const HMODULE rw = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        bool ok = bind(plat, "MFStartup", m.Startup);
        ok = bind(plat, "MFShutdown", m.Shutdown) && ok;
        ok = bind(plat, "MFCreateMediaType", m.CreateMediaType) && ok;
        ok = bind(plat, "MFCreateSample", m.CreateSample) && ok;
        ok = bind(plat, "MFCreateMemoryBuffer", m.CreateMemoryBuffer) && ok;
        ok = bind(plat, "MFCreateAttributes", m.CreateAttributes) && ok;
        ok = bind(rw, "MFCreateSinkWriterFromURL", m.CreateSinkWriterFromURL) && ok;
        m.ok = ok;
        return m;   // the modules stay loaded for the life of the process
    }();
    return loaded;
}

template <class T>
struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() { reset(); }
    void reset()
    {
        if (p) p->Release();
        p = nullptr;
    }
    T** out()
    {
        reset();
        return &p;
    }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

std::string utf8(const wchar_t* w, int len)
{
    if (!w || len <= 0) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, len, &s[0], n, nullptr, nullptr);
    return s;
}

// A failed call as one line: Windows' own sentence where it has one (Media Foundation's are in mferror.dll), and the number.
std::string describeHr(HRESULT hr)
{
    char code[32];
    std::snprintf(code, sizeof code, "0x%08lX", static_cast<unsigned long>(hr));
    wchar_t buf[512];
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, DWORD(hr), 0, buf, 512, nullptr);
    if (n == 0) {
        static const HMODULE mferr = LoadLibraryExW(L"mferror.dll", nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mferr) n = FormatMessageW(FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_IGNORE_INSERTS, mferr, DWORD(hr), 0, buf, 512, nullptr);
    }
    std::string text = utf8(buf, int(n));
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ' || text.back() == '.')) text.pop_back();
    return text.empty() ? std::string("error ") + code : text + " (" + code + ")";
}

UINT64 pack(unsigned hi, unsigned lo) { return (UINT64(hi) << 32) | UINT64(lo); }

// Everything the worker needs to build the writer; made by open() on the Recorder's thread.
struct OpenParams {
    std::wstring workPath;
    unsigned inW = 0, inH = 0, scale = 1, outW = 0, outH = 0;
    unsigned fpsNum = 60, fpsDen = 1, parNum = 1, parDen = 1;
    bool hevc = false;
    bool allowHardware = true;
    unsigned videoBps = 0;
    unsigned gop = 120;
    unsigned rate = kAacRate;
    unsigned aacBytesPerSecond = 24000;
    int64_t frameHns = 166667;
};

// Shared by the backend and its worker; the worker's copy keeps it alive after the backend is gone.
struct Shared {
    std::mutex m;
    std::condition_variable cv;
    enum Kind { None, Open, Video, Audio, Finish };
    Kind kind = None;
    uint64_t posted = 0, done = 0;   // a command is in flight while they differ
    bool abandoned = false;          // nobody will wait for the worker again: it cleans up and leaves
    // the command (written before it is posted, read by the worker while it is in flight)
    OpenParams open;
    std::vector<uint32_t> pixels;
    int64_t ptsNs = 0;
    std::vector<int16_t> pcm;
    int64_t ptsSamples = 0;
    // the answer
    bool ok = false;
    std::string error, encoder;
};

struct Session {
    Com<IMFSinkWriter> writer;
    DWORD videoStream = 0, audioStream = 0;
    OpenParams p;
    Nv12Scratch scratch;
    uint64_t videoN = 0;
};

// The colour description both video types carry: BT.709 primaries, transfer and matrix, limited range.
void tagBt709(IMFMediaType* t)
{
    t->SetUINT32(MF_MT_VIDEO_PRIMARIES, 2);       // MFVideoPrimaries_BT709
    t->SetUINT32(MF_MT_TRANSFER_FUNCTION, 5);     // MFVideoTransFunc_709
    t->SetUINT32(MF_MT_YUV_MATRIX, 1);            // MFVideoTransferMatrix_BT709
    t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, 2);   // MFNominalRange_16_235
}

// Builds and starts a writer.  On failure `step` says what was being done and the caller removes whatever file was made.
HRESULT buildWriter(const OpenParams& p, bool hardware, Session& s, std::string& step, std::string& encoder)
{
    const Mf& m = mf();
    HRESULT hr = S_OK;
    Com<IMFAttributes> attrs;
    step = "set up the writer";
    if (FAILED(hr = m.CreateAttributes(attrs.out(), 2))) return hr;
    if (FAILED(hr = attrs->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware ? TRUE : FALSE))) return hr;
    step = "create the file";
    if (FAILED(hr = m.CreateSinkWriterFromURL(p.workPath.c_str(), nullptr, attrs.p, s.writer.out()))) return hr;

    // ---- video ----
    step = p.hevc ? "find an HEVC encoder" : "find an H.264 encoder";
    Com<IMFMediaType> vout;
    if (FAILED(hr = m.CreateMediaType(vout.out()))) return hr;
    vout->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vout->SetGUID(MF_MT_SUBTYPE, p.hevc ? kSubtypeHevc : MFVideoFormat_H264);
    vout->SetUINT32(MF_MT_AVG_BITRATE, p.videoBps);
    vout->SetUINT32(MF_MT_INTERLACE_MODE, 2);   // MFVideoInterlace_Progressive
    vout->SetUINT64(MF_MT_FRAME_SIZE, pack(p.outW, p.outH));
    vout->SetUINT64(MF_MT_FRAME_RATE, pack(p.fpsNum, p.fpsDen));
    vout->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, pack(p.parNum, p.parDen));
    vout->SetUINT32(MF_MT_MPEG2_PROFILE, p.hevc ? 1u /* eAVEncH265VProfile_Main_420_8 */ : 100u /* eAVEncH264VProfile_High */);
    tagBt709(vout.p);
    if (FAILED(hr = s.writer->AddStream(vout.p, &s.videoStream))) return hr;

    Com<IMFMediaType> vin;
    if (FAILED(hr = m.CreateMediaType(vin.out()))) return hr;
    vin->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    vin->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    vin->SetUINT32(MF_MT_INTERLACE_MODE, 2);
    vin->SetUINT64(MF_MT_FRAME_SIZE, pack(p.outW, p.outH));
    vin->SetUINT64(MF_MT_FRAME_RATE, pack(p.fpsNum, p.fpsDen));
    vin->SetUINT64(MF_MT_PIXEL_ASPECT_RATIO, pack(p.parNum, p.parDen));
    vin->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    tagBt709(vin.p);
    {
        // A key frame every two seconds, as the other backends write.  An encoder that does not take the setting still records.
        Com<IMFAttributes> enc;
        hr = E_FAIL;
        if (SUCCEEDED(m.CreateAttributes(enc.out(), 1)) && SUCCEEDED(enc->SetUINT32(kCodecApiGopSize, p.gop)))
            hr = s.writer->SetInputMediaType(s.videoStream, vin.p, enc.p);
        if (FAILED(hr)) hr = s.writer->SetInputMediaType(s.videoStream, vin.p, nullptr);
        if (FAILED(hr)) return hr;
    }

    // ---- audio ----
    step = "find an AAC encoder";
    Com<IMFMediaType> aout;
    if (FAILED(hr = m.CreateMediaType(aout.out()))) return hr;
    aout->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    aout->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    aout->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    aout->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, p.rate == 44100 ? 44100u : kAacRate);
    aout->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    aout->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, p.aacBytesPerSecond);
    if (FAILED(hr = s.writer->AddStream(aout.p, &s.audioStream))) return hr;

    step = "set up the audio at " + std::to_string(p.rate) + " Hz";
    Com<IMFMediaType> ain;
    if (FAILED(hr = m.CreateMediaType(ain.out()))) return hr;
    ain->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    ain->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    ain->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    ain->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, p.rate);
    ain->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    ain->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    ain->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, p.rate * 4);
    ain->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    if (FAILED(hr = s.writer->SetInputMediaType(s.audioStream, ain.p, nullptr))) return hr;

    step = "start the encoder";
    if (FAILED(hr = s.writer->BeginWriting())) return hr;

    // Which encoder the writer picked: a hardware one carries the address of its device.  A diagnostic for the result line only.
    encoder = "software";
    if (hardware) {
        encoder = "unknown";
        Com<IMFTransform> t;
        if (SUCCEEDED(s.writer->GetServiceForStream(s.videoStream, kNullGuid, IID_IMFTransform, reinterpret_cast<void**>(t.out()))) && t) {
            encoder = "software";
            Com<IMFAttributes> a;
            UINT32 len = 0;
            if (SUCCEEDED(t->GetAttributes(a.out())) && a && SUCCEEDED(a->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &len))) encoder = "hardware";
        }
    }
    return S_OK;
}

void removeFile(const std::wstring& path) { DeleteFileW(path.c_str()); }

bool doOpen(Session& s, const OpenParams& p, const MfOptions& opt, std::string& error, std::string& encoder)
{
    if (opt.testOpenHangMs > 0) std::this_thread::sleep_for(std::chrono::milliseconds(opt.testOpenHangMs));
    s.p = p;
    std::string step;
    HRESULT hr = E_FAIL;
    if (p.allowHardware) {
        hr = buildWriter(p, true, s, step, encoder);
        if (FAILED(hr)) {   // a hardware encoder that does not take this size or these settings: software does
            s.writer.reset();
            removeFile(p.workPath);
        }
    }
    if (FAILED(hr)) hr = buildWriter(p, false, s, step, encoder);
    if (FAILED(hr)) {
        s.writer.reset();
        removeFile(p.workPath);
        error = "could not " + step + ": " + describeHr(hr);
        return false;
    }
    return true;
}

bool doVideo(Session& s, const std::vector<uint32_t>& px, int64_t ptsNs, std::string& error)
{
    const Mf& m = mf();
    const OpenParams& p = s.p;
    const DWORD bytes = DWORD(size_t(p.outW) * p.outH * 3 / 2);
    Com<IMFMediaBuffer> buf;
    Com<IMFSample> sample;
    HRESULT hr = m.CreateMemoryBuffer(bytes, buf.out());
    BYTE* data = nullptr;
    if (SUCCEEDED(hr)) hr = buf->Lock(&data, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        xrgbToNv12(px.data(), p.inW, p.inH, p.scale, p.outW, p.outH, data, p.outW, s.scratch);
        buf->Unlock();
        hr = buf->SetCurrentLength(bytes);
    }
    if (SUCCEEDED(hr)) hr = m.CreateSample(sample.out());
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buf.p);
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(ptsNs / 100);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(p.frameHns);
    if (SUCCEEDED(hr)) hr = s.writer->WriteSample(s.videoStream, sample.p);
    if (FAILED(hr)) {
        error = "a picture was not taken: " + describeHr(hr);
        return false;
    }
    ++s.videoN;
    return true;
}

bool doAudio(Session& s, const std::vector<int16_t>& pcm, int64_t ptsSamples, std::string& error)
{
    const Mf& m = mf();
    const DWORD bytes = DWORD(pcm.size() * sizeof(int16_t));
    const int64_t frames = int64_t(pcm.size() / 2);
    Com<IMFMediaBuffer> buf;
    Com<IMFSample> sample;
    HRESULT hr = m.CreateMemoryBuffer(bytes, buf.out());
    BYTE* data = nullptr;
    if (SUCCEEDED(hr)) hr = buf->Lock(&data, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        std::memcpy(data, pcm.data(), bytes);
        buf->Unlock();
        hr = buf->SetCurrentLength(bytes);
    }
    if (SUCCEEDED(hr)) hr = m.CreateSample(sample.out());
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buf.p);
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(ptsSamples * 10000000 / int64_t(s.p.rate));
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(frames * 10000000 / int64_t(s.p.rate));
    if (SUCCEEDED(hr)) hr = s.writer->WriteSample(s.audioStream, sample.p);
    if (FAILED(hr)) {
        error = "audio was not taken: " + describeHr(hr);
        return false;
    }
    return true;
}

void workerMain(std::shared_ptr<Shared> sh, MfOptions opt)
{
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const Mf& m = mf();
    const bool up = m.ok && SUCCEEDED(m.Startup(MF_VERSION, 0 /* MFSTARTUP_FULL */));
    {
        Session s;
        uint64_t handled = 0;
        bool removeWork = false;   // left behind right after a successful open: nobody will finish that file
        for (;;) {
            Shared::Kind kind = Shared::None;
            {
                std::unique_lock<std::mutex> lk(sh->m);
                sh->cv.wait(lk, [&] { return sh->abandoned || sh->posted != handled; });
                if (sh->abandoned) break;
                kind = sh->kind;
                handled = sh->posted;
            }
            bool ok = false;
            std::string error, encoder;
            if (!up) {
                error = "Media Foundation did not start";
            } else if (kind == Shared::Open) {
                ok = doOpen(s, sh->open, opt, error, encoder);
            } else if (kind == Shared::Video) {
                if (opt.testStallAfterFrames >= 0 && s.videoN >= uint64_t(opt.testStallAfterFrames)) {
                    std::unique_lock<std::mutex> lk(sh->m);
                    sh->cv.wait(lk, [&] { return sh->abandoned; });
                    break;
                }
                ok = s.writer && doVideo(s, sh->pixels, sh->ptsNs, error);
            } else if (kind == Shared::Audio) {
                ok = s.writer && doAudio(s, sh->pcm, sh->ptsSamples, error);
            } else if (kind == Shared::Finish) {
                const HRESULT hr = s.writer ? s.writer->Finalize() : E_UNEXPECTED;
                ok = SUCCEEDED(hr);
                if (!ok) error = describeHr(hr);
                s.writer.reset();   // closes the file: the backend renames it next
            }
            std::lock_guard<std::mutex> lk(sh->m);
            if (sh->abandoned) {
                removeWork = kind == Shared::Open && ok;
                break;
            }
            sh->ok = ok;
            sh->error = std::move(error);
            if (kind == Shared::Open) sh->encoder = std::move(encoder);
            sh->done = handled;
            sh->cv.notify_all();
            if (kind == Shared::Finish || (kind == Shared::Open && !ok)) break;
        }
        s.writer.reset();
        if (removeWork) removeFile(s.p.workPath);
    }
    if (up) m.Shutdown();
    if (SUCCEEDED(co)) CoUninitialize();
}

class MfBackend : public RecordBackend {
public:
    explicit MfBackend(const MfOptions& o) : opt_(o), sh_(std::make_shared<Shared>()) {}

    ~MfBackend() override { abandon(); }   // a worker still waiting for a command leaves; one inside a call leaves when it returns

    const char* id() const override { return "os"; }

    bool open(const Format& f, const Preset& p, const std::string& path, std::string& err) override
    {
        path_ = path;
        if (aborted_.load()) return fail(err, "Recording was stopped before it started");
        if (!mfAvailable()) return fail(err, "This Windows has no Media Foundation, so its encoder cannot record. Set the recording backend to ffmpeg.");
        const std::vector<std::string> bad = osPresetErrors(p, mfCaps());
        if (!bad.empty()) return fail(err, "Cannot record with the preset \"" + p.name + "\": " + bad.front());
        const NeutralPreset n = describePreset(p);
        fmt_ = f;
        if (!(fmt_.fps > 0)) fmt_.fps = 60.0;
        OpenParams o;
        o.inW = f.width;
        o.inH = f.height;
        if (f.prescaled) {   // an overlay is on (#1272): the Recorder's writer made the picture output size already
            o.scale = 1;
            o.outW = f.width + (f.width & 1u);
            o.outH = f.height + (f.height & 1u);
        } else {
            o.scale = neutralScale(n, f.height);
            neutralSize(n, f.width, f.height, o.outW, o.outH);
        }
        if (o.inW == 0 || o.inH == 0 || o.outW < o.inW * o.scale || o.outH < o.inH * o.scale) return fail(err, "The Windows encoder was given a picture without a size");
        frameNs_ = std::llround(1e9 / fmt_.fps);
        o.frameHns = frameNs_ / 100;
        o.fpsNum = unsigned(std::llround(fmt_.fps * 1000.0));
        o.fpsDen = 1000;
        neutralPixelAspect(f.displayAspect, o.outW, o.outH, 1000, o.parNum, o.parDen);
        o.hevc = n.codec == CodecFamily::HEVC;
        o.allowHardware = n.hw != HwPref::Software;
        const long long kbps = n.bitrateKbps > 0 ? n.bitrateKbps : neutralBitrateKbps(n, f.width, f.height, fmt_.fps);
        o.videoBps = unsigned(std::min<long long>(kbps * 1000, 400000000LL));
        o.gop = unsigned(std::max<long long>(1, std::llround(fmt_.fps * 2.0)));
        rate_ = fmt_.sampleRate ? fmt_.sampleRate : kAacRate;
        o.rate = rate_;
        {   // the AAC encoder of Windows writes 96, 128, 160 or 192 kbps: the nearest to the preset's
            const int want = n.audioKbps > 0 ? n.audioKbps : 192;
            const int steps[] = {96, 128, 160, 192};
            int best = steps[0];
            for (int s : steps)
                if (std::abs(s - want) < std::abs(best - want)) best = s;
            o.aacBytesPerSecond = unsigned(best * 125);
        }

        // A plain file in the way is replaced, as ffmpeg -y replaces it, but only once the new recording is finished: the writer works on
        // a file of its own beside it (a name no other attempt uses).  A folder in the way is not ours to remove: that is an error.
        {
            std::error_code ec;
            const std::filesystem::path final = pathFromUtf8(path);
            const auto st = std::filesystem::symlink_status(final, ec);
            if (!ec && std::filesystem::exists(st)) {
                if (std::filesystem::is_directory(st)) return fail(err, "Cannot record to " + path + ": it is a folder, not a file");
                if (!std::filesystem::is_regular_file(st) && !std::filesystem::is_symlink(st))
                    return fail(err, "Cannot record to " + path + ": it is not a regular file");
            }
            static std::atomic<unsigned> attempt{0};
            const std::wstring leaf = L"." + final.stem().wstring() + L".vjpart" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                      std::to_wstring(attempt.fetch_add(1)) + final.extension().wstring();
            const std::filesystem::path work = final.parent_path() / leaf;
            workPath_ = pathToUtf8(work);
            o.workPath = work.wstring();
        }

        {
            std::lock_guard<std::mutex> lk(sh_->m);
            sh_->open = o;
        }
        std::thread(workerMain, sh_, opt_).detach();
        post(Shared::Open);
        const Wait w = await(Clock::now() + std::chrono::milliseconds(opt_.openTimeoutMs), true);
        if (w != Wait::Done) {
            abandon();   // the worker removes the file it made, if the start ever answers
            return fail(err, w == Wait::Aborted ? "Recording was stopped before it started" : "The Windows encoder did not start");
        }
        bool ok = false;
        std::string why;
        {
            std::lock_guard<std::mutex> lk(sh_->m);
            ok = sh_->ok;
            why = sh_->error;
            encoder_ = sh_->encoder;
        }
        if (!ok) return fail(err, "The Windows encoder " + (why.empty() ? std::string("could not start") : why));
        inW_ = f.width;
        inH_ = f.height;
        started_ = true;
        return true;
    }

    bool writeVideo(const VideoPacket& v) override
    {
        if (!started_ || failed_ || aborted_.load()) return false;
        {
            std::lock_guard<std::mutex> lk(sh_->m);   // (no command is in flight: the worker is not reading these)
            sh_->pixels.assign(v.pixels, v.pixels + size_t(inW_) * inH_);
            sh_->ptsNs = v.ptsNs;
        }
        if (!run(Shared::Video)) return false;
        ++video_n_;
        lastVideoNs_ = v.ptsNs;
        return true;
    }

    bool writeAudio(const AudioPacket& a) override
    {
        if (!started_ || failed_ || aborted_.load()) return false;
        if (a.frames == 0) return true;
        {
            std::lock_guard<std::mutex> lk(sh_->m);
            sh_->pcm.assign(a.stereo, a.stereo + a.frames * 2);
            sh_->ptsSamples = a.ptsSamples;
        }
        if (!run(Shared::Audio)) return false;
        audioFrames_ += a.frames;
        return true;
    }

    CloseResult close() override
    {
        CloseResult r;
        if (!started_) {
            r.ok = false;
            r.error = openError_.empty() ? "The Windows encoder was never started" : openError_;
            return r;
        }
        // A write the Recorder stopped waiting for (an abort, a stall) may still be inside the encoder: a healthy one answers in a moment.
        if (inFlight_) await(Clock::now() + std::chrono::milliseconds(kAbortFinishGraceMs), false);
        bool finished = false;
        std::string finishError;
        if (!inFlight_) {
            post(Shared::Finish);
            auto deadline = Clock::now() + std::chrono::milliseconds(opt_.finishTimeoutMs);
            bool graced = false;
            for (;;) {
                if (await(std::min(deadline, Clock::now() + std::chrono::milliseconds(20)), false) == Wait::Done) break;
                if (aborted_.load() && !graced) {   // abort() came: a healthy encoder still gets a moment, a stuck one does not hold the stop
                    deadline = std::min(deadline, Clock::now() + std::chrono::milliseconds(kAbortFinishGraceMs));
                    graced = true;
                }
                if (Clock::now() >= deadline) break;
            }
            if (!inFlight_) {
                std::lock_guard<std::mutex> lk(sh_->m);
                finished = sh_->ok;
                finishError = sh_->error;
            }
        }
        if (inFlight_) abandon();   // the encoder never answered: the worker is left behind with the writer

        if (aborted_.load()) {
            r.ok = false;
            r.error = "Recording was stopped because the encoder stopped responding" + partialNote();
            return r;
        }
        if (stalled_) {
            r.ok = false;
            r.error = "The Windows encoder stopped responding" + partialNote();
            return r;
        }
        if (failed_) {
            r.ok = false;
            r.error = "The Windows encoder failed: " + (failMsg_.empty() ? std::string("unknown error") : failMsg_) + partialNote();
            return r;
        }
        if (!finished) {
            r.ok = false;
            r.error = (finishError.empty() ? std::string("The Windows encoder did not finish; the file may be incomplete")
                                           : "The Windows encoder could not finish the file: " + finishError) + partialNote();
            return r;
        }
        // finished: the new recording takes the old one's place in one step
        if (!MoveFileExW(pathFromUtf8(workPath_).c_str(), pathFromUtf8(path_).c_str(), MOVEFILE_REPLACE_EXISTING)) {
            r.ok = false;
            r.error = "The recording is finished but could not be put at " + path_ + ": " + describeHr(HRESULT_FROM_WIN32(GetLastError())) +
                      "; it is at " + workPath_;
            return r;
        }
        r.detail = "video=" + std::to_string(video_n_) + " audio=" + std::to_string(audioFrames_) + " encoder=" + encoder_;
        return r;
    }

    void abort() override
    {
        aborted_.store(true);
        std::lock_guard<std::mutex> lk(sh_->m);   // the lock orders the flag before a wait that has just checked it
        sh_->cv.notify_all();
    }

private:
    using Clock = std::chrono::steady_clock;
    enum class Wait { Done, Aborted, TimedOut };

    bool fail(std::string& err, const std::string& text)
    {
        err = text;
        openError_ = text;
        return false;
    }

    void post(Shared::Kind kind)
    {
        std::lock_guard<std::mutex> lk(sh_->m);
        sh_->kind = kind;
        ++sh_->posted;
        inFlight_ = true;
        sh_->cv.notify_all();
    }

    // Waits for the command in flight.  Done clears inFlight_; the other two leave it set, and nothing more is posted until it clears.
    Wait await(Clock::time_point deadline, bool stopOnAbort)
    {
        std::unique_lock<std::mutex> lk(sh_->m);
        for (;;) {
            if (sh_->done == sh_->posted) {
                inFlight_ = false;
                return Wait::Done;
            }
            if (stopOnAbort && aborted_.load()) return Wait::Aborted;
            const auto now = Clock::now();
            if (now >= deadline) return Wait::TimedOut;
            sh_->cv.wait_for(lk, std::min<Clock::duration>(deadline - now, std::chrono::milliseconds(20)));
        }
    }

    // One write: posted, and waited for at most the stall timeout.
    bool run(Shared::Kind kind)
    {
        post(kind);
        const Wait w = await(Clock::now() + std::chrono::milliseconds(opt_.stallTimeoutMs), true);
        if (w == Wait::Aborted) {
            failed_ = true;
            return false;
        }
        if (w == Wait::TimedOut) {
            stalled_ = true;
            failed_ = true;
            return false;
        }
        std::lock_guard<std::mutex> lk(sh_->m);
        if (!sh_->ok) {
            failed_ = true;
            failMsg_ = sh_->error;
            return false;
        }
        return true;
    }

    void abandon()
    {
        std::lock_guard<std::mutex> lk(sh_->m);
        sh_->abandoned = true;
        sh_->cv.notify_all();
    }

    // After a recording that did not finish: whatever the writer made is the recording's partial output.  It takes the final name when
    // nothing else has it (as ffmpeg's does); when an older file is there, that file stays and the partial one keeps its work name.
    std::string partialNote()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (!workPath_.empty() && fs::exists(pathFromUtf8(workPath_), ec)) {
            if (!fs::exists(fs::symlink_status(pathFromUtf8(path_), ec))) {
                fs::rename(pathFromUtf8(workPath_), pathFromUtf8(path_), ec);
                if (!ec) return "; any partial output was left at " + path_;
            }
            return "; any partial output was left at " + workPath_;
        }
        return fs::exists(pathFromUtf8(path_), ec) ? "; an earlier file at " + path_ + " was not touched" : std::string();
    }

    const MfOptions opt_;
    const std::shared_ptr<Shared> sh_;
    std::string path_, workPath_, openError_, failMsg_, encoder_ = "unknown";
    Format fmt_;
    unsigned inW_ = 0, inH_ = 0, rate_ = kAacRate;
    int64_t frameNs_ = 0, lastVideoNs_ = 0;

    std::atomic<bool> aborted_{false};
    bool started_ = false, failed_ = false, stalled_ = false, inFlight_ = false;   // writer thread only
    uint64_t video_n_ = 0, audioFrames_ = 0;
};

}  // namespace

bool mfAvailable()
{
    static const bool available = [] {
        if (!mf().ok) return false;
        bool ok = false;
        std::thread([&ok] {   // a thread of its own: the caller's COM state is not touched
            const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (SUCCEEDED(mf().Startup(MF_VERSION, 0))) {
                ok = true;
                mf().Shutdown();
            }
            if (SUCCEEDED(co)) CoUninitialize();
        }).join();
        return ok;
    }();
    return available;
}

std::unique_ptr<RecordBackend> makeMfBackend(const MfOptions& options) { return std::unique_ptr<RecordBackend>(new MfBackend(options)); }

std::unique_ptr<RecordBackend> makeOsBackend() { return mfAvailable() ? makeMfBackend(MfOptions()) : nullptr; }

bool osBackendAvailable() { return mfAvailable(); }

}  // namespace vj::rec

#endif   // _WIN32
