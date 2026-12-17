// The neutral preset layer, the OS capability checks and the backend choice (#1271).  Pure logic: no process, no OS encoder, so it runs
// on every platform (the capability table it judges is avfCaps(), data).
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "record/backend_select.h"
#include "record/ffmpeg_args.h"
#include "record/nv12.h"
#include "record/preset_neutral.h"
#include "record/record_flow.h"
#include "record/record_presets.h"

using namespace vj::rec;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

static const Preset& builtin(const char* name)
{
    for (const Preset& p : builtinPresets())
        if (p.name == name) return p;
    std::printf("FAIL no built-in named %s\n", name);
    std::exit(1);
}

static bool mentions(const std::vector<std::string>& v, const char* word)
{
    for (const std::string& s : v)
        if (s.find(word) != std::string::npos) return true;
    return false;
}

static Format jag(unsigned w, unsigned h)
{
    Format f;
    f.width = w;
    f.height = h;
    f.fps = 60.05445;
    f.sampleRate = 48044;
    f.displayAspect = 1.333333f;
    return f;
}

static std::string valueAfter(const std::vector<std::string>& a, const char* flag)
{
    for (size_t i = 0; i + 1 < a.size(); ++i)
        if (a[i] == flag) return a[i + 1];
    return std::string();
}

static void builtinsDescribed()
{
    const NeutralPreset share = describePreset(builtin("Share (H.264 MP4)"));
    CHECK(share.codec == CodecFamily::H264 && share.hw == HwPref::Auto && share.audio == AudioFamily::AAC && share.container == "mp4");
    CHECK(!share.hasExtraArgs && !share.lossless4444);
    const NeutralPreset hq = describePreset(builtin("High quality (HEVC MP4)"));
    CHECK(hq.codec == CodecFamily::HEVC && hq.hw == HwPref::Auto && hq.audioKbps == 256);
    const NeutralPreset lossless = describePreset(builtin("Lossless (FFV1 + FLAC, MKV)"));
    CHECK(lossless.codec == CodecFamily::FFV1 && lossless.audio == AudioFamily::FLAC && lossless.hw == HwPref::Software);
    const NeutralPreset pro = describePreset(builtin("Editing (ProRes 422 HQ, MOV)"));
    CHECK(pro.codec == CodecFamily::ProRes && pro.audio == AudioFamily::PCM && !pro.lossless4444 && pro.container == "mov");
    const NeutralPreset small = describePreset(builtin("Small (AV1 + Opus, MKV)"));
    CHECK(small.codec == CodecFamily::AV1 && small.audio == AudioFamily::Opus);
    const NeutralPreset img = describePreset(builtin("Image sequence (PNG + FLAC)"));
    CHECK(img.codec == CodecFamily::Image && img.container == "images");

    // An old user file names ffmpeg encoders directly: each reads as what it is.
    struct { const char* enc; CodecFamily c; HwPref h; } enc[] = {
        {"libx264", CodecFamily::H264, HwPref::Software},       {"h264_videotoolbox", CodecFamily::H264, HwPref::Hardware},
        {"h264_nvenc", CodecFamily::H264, HwPref::Hardware},    {"h264_mf", CodecFamily::H264, HwPref::Auto},
        {"libx265", CodecFamily::HEVC, HwPref::Software},       {"hevc_qsv", CodecFamily::HEVC, HwPref::Hardware},
        {"prores_ks", CodecFamily::ProRes, HwPref::Software},   {"prores_videotoolbox", CodecFamily::ProRes, HwPref::Hardware},
        {"libvpx-vp9", CodecFamily::VP9, HwPref::Software},     {"av1_nvenc", CodecFamily::AV1, HwPref::Hardware},
        {"mystery", CodecFamily::Unknown, HwPref::Auto},
    };
    for (const auto& e : enc) {
        Preset p = builtin("Share (H.264 MP4)");
        p.videoEncoder = e.enc;
        const NeutralPreset n = describePreset(p);
        CHECK(n.codec == e.c);
        CHECK(n.hw == e.h);
        CHECK(n.rawEncoder == e.enc);
    }
    Preset p = builtin("Editing (ProRes 422 HQ, MOV)");
    p.pixFmt = "yuv444p10le";
    CHECK(describePreset(p).lossless4444);
    p.extraArgs = "  ";
    CHECK(!describePreset(p).hasExtraArgs);
    p.extraArgs = "-vf hue=s=0";
    CHECK(describePreset(p).hasExtraArgs);
}

// The Mac App Store edition has no ffmpeg to send the user to: no sentence says so there.
static void noFfmpegAlternative()
{
    setFfmpegAlternative(false);
    const std::vector<std::string> e = osPresetErrors(builtin("Lossless (FFV1 + FLAC, MKV)"), avfCaps());
    CHECK(!e.empty());
    for (const std::string& m : e) CHECK(m.find("ffmpeg") == std::string::npos);
    CHECK(mentions(e, "MKV"));
    Preset p = builtin("Share (H.264 MP4)");
    p.extraArgs = "-x";
    CHECK(osPresetErrors(p, avfCaps()).empty());   // ignored, with a note: a preset shared with an edition that has ffmpeg still records
    CHECK(osPresetNotes(p, avfCaps()).size() == 1);
    setFfmpegAlternative(true);
    CHECK(mentions(osPresetErrors(builtin("Lossless (FFV1 + FLAC, MKV)"), avfCaps()), "ffmpeg"));
}

// Which built-in presets the OS backend writes, and what it says about the rest.
static void osCapabilityChecks()
{
    const OsCaps& caps = avfCaps();
    CHECK(osPresetErrors(builtin("Share (H.264 MP4)"), caps).empty());
    CHECK(osPresetErrors(builtin("High quality (HEVC MP4)"), caps).empty());
    CHECK(osPresetErrors(builtin("Editing (ProRes 422 HQ, MOV)"), caps).empty());

    const std::vector<std::string> lossless = osPresetErrors(builtin("Lossless (FFV1 + FLAC, MKV)"), caps);
    CHECK(mentions(lossless, "FFV1"));
    CHECK(mentions(lossless, "MKV"));
    CHECK(mentions(lossless, "FLAC"));
    CHECK(mentions(lossless, "ffmpeg"));   // every sentence says what to do
    for (const std::string& s : lossless) CHECK(s.find("ffmpeg") != std::string::npos || s.find("Pick") != std::string::npos);
    const std::vector<std::string> small = osPresetErrors(builtin("Small (AV1 + Opus, MKV)"), caps);
    CHECK(mentions(small, "AV1") && mentions(small, "Opus") && mentions(small, "MKV"));
    const std::vector<std::string> img = osPresetErrors(builtin("Image sequence (PNG + FLAC)"), caps);
    CHECK(img.size() == 1 && mentions(img, "image sequences"));

    // VP9 / WebM and Opus, the other combination the issue names.
    Preset web = builtin("Share (H.264 MP4)");
    web.container = "webm";
    web.videoEncoder = "libvpx-vp9";
    web.audioCodec = "libopus";
    const std::vector<std::string> w = osPresetErrors(web, caps);
    CHECK(mentions(w, "WEBM") && mentions(w, "VP9") && mentions(w, "Opus"));

    // ProRes belongs in MOV, AAC in both; PCM and ALAC only in MOV.
    Preset p = builtin("Editing (ProRes 422 HQ, MOV)");
    p.container = "mp4";
    CHECK(mentions(osPresetErrors(p, caps), "ProRes goes in a MOV"));
    CHECK(mentions(osPresetErrors(p, caps), "PCM audio goes in a MOV"));
    p = builtin("Share (H.264 MP4)");
    p.audioCodec = "pcm_s16le";
    CHECK(mentions(osPresetErrors(p, caps), "PCM audio goes in a MOV"));
    p.container = "mov";
    CHECK(osPresetErrors(p, caps).empty());
    p.audioCodec = "alac";
    CHECK(osPresetErrors(p, caps).empty());

    // ffmpeg-only expert fields: the speed word and the pixel format are ignored; a frame rate of its own, smooth scaling, extra
    // arguments and an encoder the OS does not know are named.
    p = builtin("Share (H.264 MP4)");
    p.speed = "placebo";
    p.pixFmt = "yuv444p";
    CHECK(osPresetErrors(p, caps).empty());
    p.fps = 30;
    CHECK(mentions(osPresetErrors(p, caps), "frame rate"));
    p.fps = 0;
    p.scaleSmooth = true;
    CHECK(mentions(osPresetErrors(p, caps), "Smooth scaling"));
    p.scaleSmooth = false;
    p.extraArgs = "-vf negate";
    CHECK(osPresetErrors(p, caps).empty());
    CHECK(mentions(osPresetNotes(p, caps), "extra ffmpeg arguments"));
    p.extraArgs = "  ";
    CHECK(osPresetNotes(p, caps).empty());
    p.extraArgs.clear();
    p.videoEncoder = "libx264";   // a named software encoder is a hardware preference, not an error
    CHECK(osPresetErrors(p, caps).empty());
    p.videoEncoder = "mystery_enc";
    CHECK(mentions(osPresetErrors(p, caps), "mystery_enc"));
    p.videoEncoder = "";
    CHECK(!osPresetErrors(p, caps).empty());

    // A platform with no OS encoder writes nothing: every container is refused, in words.
    const OsCaps none = {"The OS encoder", {}, false, false, false};
    CHECK(mentions(osPresetErrors(builtin("Share (H.264 MP4)"), none), "cannot write MP4"));
}

// The ffmpeg rules are untouched: every built-in is fine under them, and the (backend-aware) label agrees.
static void ffmpegRulesUnchanged()
{
    for (const Preset& p : builtinPresets()) {
        CHECK(presetErrors(p).empty());
        CHECK(presetErrors(p, BackendKind::Ffmpeg).empty());
        CHECK(presetChoiceLabel(p, "", BackendKind::Ffmpeg) == presetChoiceLabel(p, ""));
        CHECK(presetBlockReason(p, BackendKind::Ffmpeg).empty());
    }
    Preset p = builtin("Share (H.264 MP4)");
    p.speed = "bogus";
    CHECK(!presetErrors(p, BackendKind::Ffmpeg).empty());   // ffmpeg judges the speed word ...
    CHECK(presetErrors(p, BackendKind::Os).empty() == osBackendCompiled());   // ... and the OS backend does not (where there is one)
}

// presetErrors / labels for the OS backend where this build has one.
static void osLabels()
{
    if (!osBackendCompiled()) {   // no OS backend here: the sentence says so for every preset
        for (const Preset& p : builtinPresets()) CHECK(!presetErrors(p, BackendKind::Os).empty());
        return;
    }
    CHECK(presetChoiceLabel(builtin("Share (H.264 MP4)"), "", BackendKind::Os) == "Share (H.264 MP4)  (built in)");
    CHECK(presetChoiceLabel(builtin("Lossless (FFV1 + FLAC, MKV)"), "", BackendKind::Os) == "Lossless (FFV1 + FLAC, MKV)  (needs ffmpeg)");
    Preset userLossless = builtin("Lossless (FFV1 + FLAC, MKV)");
    userLossless.builtin = false;   // a preset of the user's that the OS encoder cannot write is the user's to fix
    CHECK(presetChoiceLabel(userLossless, "", BackendKind::Os) == "Lossless (FFV1 + FLAC, MKV)  (needs fixing)");
    CHECK(presetChoiceLabel(builtin("Lossless (FFV1 + FLAC, MKV)"), "", BackendKind::Ffmpeg) == "Lossless (FFV1 + FLAC, MKV)  (built in)");
    CHECK(presetBlockReason(builtin("Small (AV1 + Opus, MKV)"), BackendKind::Os).find("AV1") != std::string::npos ||
          presetBlockReason(builtin("Small (AV1 + Opus, MKV)"), BackendKind::Os).find("MKV") != std::string::npos);
    Preset p = builtin("Share (H.264 MP4)");
    p.speed = "bogus";   // ffmpeg's word: not the OS encoder's business
    CHECK(presetErrors(p, BackendKind::Os).empty());
}

// The neutral scale, size and bit rate are the numbers buildFfmpegArgs arrives at.
static void agreesWithFfmpegArguments()
{
    const unsigned heights[] = {240, 200, 480, 576, 1080};
    for (unsigned h : heights) {
        for (int mult : {0, 3}) {
            Preset p = builtin("Share (H.264 MP4)");
            p.scaleMultiple = mult;
            const Format f = jag(326, h);
            const std::vector<std::string> a = buildFfmpegArgs(p, f, "libx264", "/tmp/x.mp4");
            const NeutralPreset n = describePreset(p);
            const unsigned s = neutralScale(n, h);
            const std::string vf = valueAfter(a, "-vf");
            if (s > 1) CHECK(vf.find("scale=iw*" + std::to_string(s) + ":ih*" + std::to_string(s) + ":flags=neighbor") == 0);
            else CHECK(vf.find("flags=neighbor") == std::string::npos);
            // odd output sides are padded, exactly when ffmpeg pads
            unsigned ow, oh;
            neutralSize(n, 326, h, ow, oh);
            CHECK(ow % 2 == 0 && oh % 2 == 0);
            CHECK(ow >= 326 * s && ow <= 326 * s + 1 && oh >= h * s && oh <= h * s + 1);
            const bool odd = (326 * s) % 2 || (h * s) % 2;
            CHECK(odd == (vf.find("pad=ceil(iw/2)*2:ceil(ih/2)*2") != std::string::npos));
        }
    }
    Preset q = builtin("Share (H.264 MP4)");
    unsigned ow, oh;
    neutralSize(describePreset(q), 321, 241, ow, oh);   // 241 -> x5 = 1205 odd, 321 x5 = 1605 odd
    CHECK(ow == 1606 && oh == 1206);

    // quality -> bit rate: the same as the encoders that take only a rate
    for (int quality : {10, 18, 20, 23, 30, 40}) {
        for (double fps : {0.0, 30.0}) {
            Preset p = builtin("Share (H.264 MP4)");
            p.quality = quality;
            p.fps = fps;
            const Format f = jag(352, 240);
            const std::vector<std::string> a = buildFfmpegArgs(p, f, "libopenh264", "/tmp/x.mp4");
            const std::string want = valueAfter(a, "-b:v");
            const long long got = neutralBitrateKbps(describePreset(p), 352, 240, f.fps);
            CHECK(want == std::to_string(got) + "k");
        }
    }
    Preset r = builtin("Share (H.264 MP4)");
    r.bitrateKbps = 4000;   // the OS backend reads a given rate itself; the helper is only for a quality
    CHECK(describePreset(r).bitrateKbps == 4000);
}

static void pixelAspect()
{
    unsigned n = 0, d = 0;
    neutralPixelAspect(4.0 / 3.0, 1760, 1200, 1000, n, d);   // 4:3 on 1760 x 1200: SAR = 4/3 * 1200 / 1760 = 10:11
    CHECK(n == 10 && d == 11);
    neutralPixelAspect(1760.0 / 1200.0, 1760, 1200, 1000, n, d);
    CHECK(n == 1 && d == 1);
    neutralPixelAspect(0, 1760, 1200, 1000, n, d);
    CHECK(n == 1 && d == 1);
    neutralPixelAspect(4.0 / 3.0, 0, 1200, 1000, n, d);
    CHECK(n == 1 && d == 1);
    neutralPixelAspect(1.7777777, 352, 240, 100, n, d);   // never more than the limit
    CHECK(n >= 1 && n <= 100 && d >= 1 && d <= 100);
    const double sar = double(n) / d, want = 1.7777777 * 240 / 352;
    CHECK(std::abs(sar - want) / want < 0.002);
}

static void backendChoice()
{
    BackendFacts f;
    f.osAvailable = true;
    f.osName = "the macOS encoder";

    BackendChoice c = chooseBackend(f);   // auto, nothing known
    CHECK(!c.decided && c.error.empty());
    f.ffmpeg = FfmpegState::Usable;
    c = chooseBackend(f);
    CHECK(c.decided && c.kind == BackendKind::Ffmpeg && c.why == "Using ffmpeg: it was found.");
    f.ffmpeg = FfmpegState::Missing;
    c = chooseBackend(f);
    CHECK(c.decided && c.kind == BackendKind::Os && c.error.empty() && c.why == "Using the macOS encoder: ffmpeg was not found.");
    f.ffmpeg = FfmpegState::TooOld;
    c = chooseBackend(f);
    CHECK(c.kind == BackendKind::Os && c.why.find("too old") != std::string::npos);
    // auto with nothing to fall back on but a preset the OS cannot write: both facts in one error
    f.ffmpeg = FfmpegState::Missing;
    f.osPresetProblem = "The macOS encoder cannot encode FFV1 video.";
    c = chooseBackend(f);
    CHECK(c.kind == BackendKind::Os && c.error == "ffmpeg was not found. The macOS encoder cannot encode FFV1 video.");

    f.osPresetProblem.clear();
    f.setting = BackendSetting::Ffmpeg;   // forced: whatever is known
    f.ffmpeg = FfmpegState::Missing;
    c = chooseBackend(f);
    CHECK(c.decided && c.kind == BackendKind::Ffmpeg && c.error.empty());
    f.setting = BackendSetting::Os;
    f.ffmpeg = FfmpegState::Usable;
    c = chooseBackend(f);
    CHECK(c.decided && c.kind == BackendKind::Os && c.error.empty() && c.why.find("chosen in Settings") != std::string::npos);
    f.osAvailable = false;
    f.explicitRequest = true;   // --record-backend os on such a system: a plain error
    c = chooseBackend(f);
    CHECK(c.kind == BackendKind::Os && !c.error.empty());
    f.explicitRequest = false;  // a saved "os" (config.ini from a Mac) there: the automatic choice, with its reason
    f.ffmpeg = FfmpegState::Missing;
    c = chooseBackend(f);
    CHECK(c.decided && c.kind == BackendKind::Ffmpeg && c.error.empty() && c.why.find("no built-in encoder") != std::string::npos);
    f.setting = BackendSetting::Auto;   // Linux: ffmpeg or nothing
    f.ffmpeg = FfmpegState::Missing;
    c = chooseBackend(f);
    CHECK(c.decided && c.kind == BackendKind::Ffmpeg && c.error.empty());

    CHECK(parseBackendSetting("ffmpeg") == BackendSetting::Ffmpeg && parseBackendSetting("os") == BackendSetting::Os);
    CHECK(parseBackendSetting("auto") == BackendSetting::Auto && parseBackendSetting("") == BackendSetting::Auto &&
          parseBackendSetting("OS") == BackendSetting::Auto);
    CHECK(std::string(backendSettingName(BackendSetting::Os)) == "os" && std::string(backendSettingName(BackendSetting::Auto)) == "auto");
#if defined(__APPLE__) || defined(_WIN32)
    CHECK(osBackendCompiled() && !osCaps().containers.empty());
#else
    CHECK(!osBackendCompiled() && osCaps().containers.empty());
#endif
}

// What the Windows encoder writes (mfCaps(), data, so it is judged on every platform), and that its sentences name its own formats.
static void windowsCapabilityChecks()
{
    const OsCaps& caps = mfCaps();
    CHECK(osPresetErrors(builtin("Share (H.264 MP4)"), caps).empty());
    CHECK(osPresetErrors(builtin("High quality (HEVC MP4)"), caps).empty());
    const std::vector<std::string> prores = osPresetErrors(builtin("Editing (ProRes 422 HQ, MOV)"), caps);
    CHECK(mentions(prores, "The Windows encoder cannot write MOV files. Pick MP4"));
    CHECK(mentions(prores, "cannot encode ProRes video. Pick H.264 or HEVC"));
    CHECK(mentions(prores, "cannot encode PCM audio. Use aac,"));   // no "(or alac ...)": Windows writes AAC only
    for (const std::string& m : prores) CHECK(m.find("MOV container") == std::string::npos);   // Windows has no MOV to send the user to
    CHECK(!osPresetErrors(builtin("Lossless (FFV1 + FLAC, MKV)"), caps).empty());
    CHECK(!osPresetErrors(builtin("Image sequence (PNG + FLAC)"), caps).empty());
    Preset p = builtin("Share (H.264 MP4)");
    p.audioCodec = "alac";
    CHECK(mentions(osPresetErrors(p, caps), "cannot encode ALAC audio. Use aac,"));
    // The macOS sentences are what they were.
    Preset m = builtin("Editing (ProRes 422 HQ, MOV)");
    m.container = "mp4";
    CHECK(mentions(osPresetErrors(m, avfCaps()), "ProRes goes in a MOV file, not MP4: pick the MOV container"));
    CHECK(mentions(osPresetErrors(m, avfCaps()), "PCM audio goes in a MOV file, not MP4: use aac, or pick the MOV container"));
    CHECK(mentions(osPresetErrors(builtin("Lossless (FFV1 + FLAC, MKV)"), avfCaps()), "Pick H.264, HEVC or ProRes"));
    CHECK(mentions(osPresetErrors(builtin("Lossless (FFV1 + FLAC, MKV)"), avfCaps()), "Use aac (or alac or pcm_s16le in MOV)"));
}

// XRGB to NV12 (nv12.h): BT.709 limited range, the whole-step upscale, the padding, the chroma mean.
static void nv12Conversion()
{
    uint8_t y = 0, cb = 0, cr = 0;
    bt709Limited(0x00000000u, y, cb, cr);
    CHECK(y == 16 && cb == 128 && cr == 128);
    bt709Limited(0xFFFFFFFFu, y, cb, cr);   // the X byte is not a colour
    CHECK(y == 235 && cb == 128 && cr == 128);
    bt709Limited(0x00808080u, y, cb, cr);
    CHECK(y == 126 && cb == 128 && cr == 128);
    bt709Limited(0x00FF0000u, y, cb, cr);
    CHECK(y == 63 && cb == 102 && cr == 240);
    bt709Limited(0x0000FF00u, y, cb, cr);
    CHECK(y == 173 && cb == 42 && cr == 26);
    bt709Limited(0x000000FFu, y, cb, cr);
    CHECK(y == 32 && cb == 240 && cr == 118);

    // 3 x 1 (red, green, blue) at scale 2 into 6 x 2: every chroma sample sits on one game pixel.
    const uint32_t rgb[3] = {0x00FF0000u, 0x0000FF00u, 0x000000FFu};
    Nv12Scratch s;
    std::vector<uint8_t> out(8 * 3, 0xEE);   // pitch 8: two bytes a row that must stay untouched
    xrgbToNv12(rgb, 3, 1, 2, 6, 2, out.data(), 8, s);
    const uint8_t wantY[6] = {63, 63, 173, 173, 32, 32};
    for (int r = 0; r < 2; ++r)
        for (int x = 0; x < 6; ++x) CHECK(out[size_t(r) * 8 + x] == wantY[x]);
    const uint8_t wantUV[6] = {102, 240, 42, 26, 240, 118};
    for (int x = 0; x < 6; ++x) CHECK(out[16 + x] == wantUV[x]);
    for (int r = 0; r < 3; ++r) CHECK(out[size_t(r) * 8 + 6] == 0xEE && out[size_t(r) * 8 + 7] == 0xEE);

    // 3 x 3 white at scale 1 into 4 x 4: the padding is black, and a chroma sample that straddles the edge is the mean (grey either way).
    const std::vector<uint32_t> white(9, 0x00FFFFFFu);
    std::vector<uint8_t> o2(4 * 6, 0);
    xrgbToNv12(white.data(), 3, 3, 1, 4, 4, o2.data(), 4, s);
    for (int r = 0; r < 4; ++r)
        for (int x = 0; x < 4; ++x) CHECK(o2[size_t(r) * 4 + x] == ((r < 3 && x < 3) ? 235 : 16));
    for (int i = 16; i < 24; ++i) CHECK(o2[size_t(i)] == 128);

    // 2 x 2 (red, blue / blue, red) at scale 1: one chroma sample, the mean of the four.
    const uint32_t quad[4] = {0x00FF0000u, 0x000000FFu, 0x000000FFu, 0x00FF0000u};
    std::vector<uint8_t> o3(2 * 3, 0);
    xrgbToNv12(quad, 2, 2, 1, 2, 2, o3.data(), 2, s);
    CHECK(o3[0] == 63 && o3[1] == 32 && o3[2] == 32 && o3[3] == 63);
    CHECK(o3[4] == 171 && o3[5] == 179);   // (102 + 240 + 240 + 102 + 2) / 4, (240 + 118 + 118 + 240 + 2) / 4

    // 1 x 1 red at scale 3 into 4 x 4: the last column and row are padding, and the chroma there mixes red with black's grey.
    const uint32_t red = 0x00FF0000u;
    std::vector<uint8_t> o4(4 * 6, 0);
    xrgbToNv12(&red, 1, 1, 3, 4, 4, o4.data(), 4, s);
    CHECK(o4[0] == 63 && o4[2] == 63 && o4[3] == 16 && o4[12] == 16 && o4[10] == 63);
    CHECK(o4[16] == 102 && o4[17] == 240);            // all four pixels red
    CHECK(o4[18] == 115 && o4[19] == 184);            // two red, two padding: (102 * 2 + 128 * 2 + 2) / 4, (240 * 2 + 128 * 2 + 2) / 4
    CHECK(o4[22] == 122 && o4[23] == 156);            // one red, three padding
}

int main()
{
    builtinsDescribed();
    osCapabilityChecks();
    windowsCapabilityChecks();
    nv12Conversion();
    noFfmpegAlternative();
    ffmpegRulesUnchanged();
    osLabels();
    agreesWithFfmpegArguments();
    pixelAspect();
    backendChoice();
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_neutral: all checks passed\n");
    return 0;
}
