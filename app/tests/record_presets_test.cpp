// Recording presets, output naming and ffmpeg arguments (#1261).  Pure logic: no process is spawned.
#include <cstddef>
#include <cstdio>
#include <clocale>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "record/ffmpeg_args.h"
#include "record/record_presets.h"
#include "record_test_dir.h"

#ifndef VJ_TEST_FIXTURES
#error VJ_TEST_FIXTURES must name the fixtures directory
#endif

using namespace vj::rec;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

using Args = std::vector<std::string>;

static std::string tempDir(const char* leaf)
{
    return vj::rectest::makeTestDir("vj_record_presets", leaf).string();
}

static Args readLines(const std::string& path)
{
    Args out;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) out.push_back(line);
    return out;
}

static const Preset& builtin(const char* name)
{
    for (const Preset& p : builtinPresets())
        if (p.name == name) return p;
    std::printf("FAIL no built-in named %s\n", name);
    std::exit(1);
}

static Format jag(unsigned w = 326, unsigned h = 240)
{
    Format f;
    f.width = w;
    f.height = h;
    f.fps = 60.05445;
    f.sampleRate = 48000;
    f.displayAspect = 1.333333f;
    return f;
}

static bool sameArgs(const Args& got, const Args& want, const char* what)
{
    if (got == want) return true;
    std::printf("FAIL %s: argument lists differ\n  got :", what);
    for (const auto& a : got) std::printf(" [%s]", a.c_str());
    std::printf("\n  want:");
    for (const auto& a : want) std::printf(" [%s]", a.c_str());
    std::printf("\n");
    return false;
}

static void builtinsAreSixAndReadonly()
{
    const char* names[] = {"Share (H.264 MP4)", "High quality (HEVC MP4)", "Lossless (FFV1 + FLAC, MKV)",
                           "Editing (ProRes 422 HQ, MOV)", "Small (AV1 + Opus, MKV)", "Image sequence (PNG + FLAC)"};
    const auto& b = builtinPresets();
    CHECK(b.size() == 6);
    for (size_t i = 0; i < b.size() && i < 6; ++i) {
        CHECK(b[i].name == names[i]);
        CHECK(b[i].builtin);
    }
    CHECK(builtin("Share (H.264 MP4)").container == "mp4");
    CHECK(builtin("Share (H.264 MP4)").videoEncoder == "auto-h264");
    CHECK(builtin("Share (H.264 MP4)").quality == 20);
    CHECK(builtin("Share (H.264 MP4)").minLines == 1080);
    // The live encode must not compete with the emulation: the two H.264 / HEVC presets ask for the fast speed.
    CHECK(builtin("Share (H.264 MP4)").speed == "veryfast");
    CHECK(builtin("High quality (HEVC MP4)").speed == "veryfast");
    CHECK(builtin("Lossless (FFV1 + FLAC, MKV)").speed.empty());
    CHECK(builtin("Editing (ProRes 422 HQ, MOV)").speed.empty());
    CHECK(builtin("High quality (HEVC MP4)").videoEncoder == "auto-hevc");
    CHECK(builtin("High quality (HEVC MP4)").audioKbps == 256);
    CHECK(builtin("Lossless (FFV1 + FLAC, MKV)").audioCodec == "flac");
    CHECK(builtin("Lossless (FFV1 + FLAC, MKV)").pixFmt == "bgr0");
    CHECK(builtin("Editing (ProRes 422 HQ, MOV)").pixFmt == "yuv422p10le");
    CHECK(builtin("Editing (ProRes 422 HQ, MOV)").audioCodec == "pcm_s16le");
    CHECK(builtin("Small (AV1 + Opus, MKV)").quality == 30);
    CHECK(builtin("Small (AV1 + Opus, MKV)").audioKbps == 128);
    CHECK(builtin("Image sequence (PNG + FLAC)").container == "images");

    std::string dir = tempDir("builtins");
    PresetStore store(dir + "/p.ini");
    CHECK(store.all().size() == 6);
    Preset p = builtin("Share (H.264 MP4)");
    std::string err;
    CHECK(!store.save(p, err));
    CHECK(!err.empty());
    CHECK(!store.remove("Share (H.264 MP4)"));
    CHECK(!store.remove("No such preset"));
    CHECK(store.find("Share (H.264 MP4)") != nullptr);
    CHECK(store.find("nope") == nullptr);
}

static void duplicateEditRoundtrip()
{
    std::string dir = tempDir("roundtrip");
    std::string file = dir + "/recording-presets.ini";
    {
        PresetStore store(file);
        CHECK(store.duplicate("Share (H.264 MP4)") == "Share (H.264 MP4) copy");
        const Preset* c = store.find("Share (H.264 MP4) copy");
        CHECK(c != nullptr);
        if (!c) return;
        CHECK(!c->builtin);
        Preset edited = *c;
        edited.quality = 16;
        edited.fps = 59.94;
        edited.extraArgs = "-metadata title=\"a b\"";
        edited.scaleSmooth = true;
        std::string err;
        CHECK(store.save(edited, err));
        CHECK(err.empty());
    }
    {
        PresetStore store(file);
        const Preset* c = store.find("Share (H.264 MP4) copy");
        CHECK(c != nullptr);
        if (!c) return;
        CHECK(c->quality == 16);
        CHECK(!c->builtin);
        CHECK(c->container == "mp4");
        CHECK(c->videoEncoder == "auto-h264");
        CHECK(c->minLines == 1080);
        CHECK(c->fps > 59.9399 && c->fps < 59.9401);
        CHECK(c->extraArgs == "-metadata title=\"a b\"");
        CHECK(c->scaleSmooth);
        CHECK(c->audioKbps == 192);
        CHECK(store.all().size() == 7);
        CHECK(store.all().front().builtin);
        CHECK(!store.all().back().builtin);
        CHECK(store.duplicate("Share (H.264 MP4)") == "Share (H.264 MP4) copy 2");
        CHECK(store.duplicate("nope").empty());
        CHECK(store.remove("Share (H.264 MP4) copy"));
        CHECK(store.find("Share (H.264 MP4) copy") == nullptr);
    }
    {
        PresetStore store(file);
        CHECK(store.find("Share (H.264 MP4) copy") == nullptr);
        CHECK(store.find("Share (H.264 MP4) copy 2") != nullptr);
        Preset odd = builtin("Share (H.264 MP4)");
        odd.name = "v1.2 \xC3\xA9 preset";   // dots and UTF-8 in a name
        std::string err;
        CHECK(store.save(odd, err));
        PresetStore again(file);
        CHECK(again.find(odd.name) != nullptr);
        Preset bad = odd;
        bad.name = "a=b";
        CHECK(!store.save(bad, err));
        bad.name = "";
        CHECK(!store.save(bad, err));
    }
}

static bool has(const Args& a, const std::string& s)
{
    for (const auto& x : a)
        if (x == s) return true;
    return false;
}

static void argsGolden()
{
    const std::string fx = std::string(VJ_TEST_FIXTURES) + "/record/";
    CHECK(sameArgs(buildFfmpegArgs(builtin("Lossless (FFV1 + FLAC, MKV)"), jag(), "ffv1", "out.mkv"),
                   readLines(fx + "args_lossless.txt"), "lossless"));
    const Preset& share = builtin("Share (H.264 MP4)");
    CHECK(sameArgs(buildFfmpegArgs(share, jag(), "libx264", "out.mp4"), readLines(fx + "args_share_x264.txt"), "x264"));
    CHECK(sameArgs(buildFfmpegArgs(share, jag(), "h264_videotoolbox", "out.mp4"),
                   readLines(fx + "args_share_videotoolbox.txt"), "videotoolbox"));
    CHECK(sameArgs(buildFfmpegArgs(share, jag(), "h264_vaapi", "out.mp4"), readLines(fx + "args_share_vaapi.txt"),
                   "vaapi"));
    CHECK(sameArgs(buildFfmpegArgs(builtin("Image sequence (PNG + FLAC)"), jag(), "png", "outdir"),
                   readLines(fx + "args_images.txt"), "images"));
    CHECK(sameArgs(buildFfmpegArgs(share, jag(327, 241), "libx264", "out.mp4"), readLines(fx + "args_share_x264_odd.txt"),
                   "x264 odd"));
    CHECK(sameArgs(buildFfmpegArgs(builtin("High quality (HEVC MP4)"), jag(), "libx265", "out.mp4"),
                   readLines(fx + "args_hevc_x265.txt"), "x265"));
    CHECK(sameArgs(buildFfmpegArgs(builtin("Editing (ProRes 422 HQ, MOV)"), jag(), "prores_ks", "out.mov"),
                   readLines(fx + "args_prores_mov.txt"), "prores mov"));
}

static void argsRules()
{
    // Bitrate replaces every quality argument; explicit speed adds -preset; a smooth scale is bilinear.
    Preset p = builtin("Share (H.264 MP4)");
    p.bitrateKbps = 8000;
    p.speed = "slow";
    p.scaleSmooth = true;
    p.scaleMultiple = 3;
    p.fps = 50;
    Args a = buildFfmpegArgs(p, jag(), "libx264", "o.mp4");
    CHECK(has(a, "-b:v") && has(a, "8000k"));
    CHECK(!has(a, "-crf"));
    CHECK(has(a, "-preset") && has(a, "slow"));
    CHECK(has(a, "scale=iw*3:ih*3:flags=bilinear,scale=out_color_matrix=bt709:out_range=tv,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"));
    CHECK(has(a, "50.000000"));
    // Per-encoder quality arguments.
    Preset q = builtin("Share (H.264 MP4)");
    Args n = buildFfmpegArgs(q, jag(), "h264_nvenc", "o.mp4");
    CHECK(has(n, "-rc") && has(n, "vbr") && has(n, "-cq"));
    Args vp = buildFfmpegArgs(q, jag(), "libvpx-vp9", "o.webm");
    CHECK(has(vp, "-crf") && has(vp, "-b:v") && has(vp, "0"));
    Args qs = buildFfmpegArgs(q, jag(), "hevc_qsv", "o.mp4");
    CHECK(has(qs, "-global_quality"));
    Args am = buildFfmpegArgs(q, jag(), "h264_amf", "o.mp4");
    CHECK(has(am, "-qp_i") && has(am, "-qp_p") && has(am, "cqp"));
    // libopenh264 has no -crf and no -preset: the quality becomes a bitrate (halves every 6 steps, 500k..100000k).
    Args oh = buildFfmpegArgs(q, jag(), "libopenh264", "o.mp4");
    CHECK(has(oh, "-c:v") && has(oh, "libopenh264") && has(oh, "-b:v") && !has(oh, "-crf") && !has(oh, "-preset"));
    // h264_mf: the same bitrate formula, and no -preset either.
    Args mf = buildFfmpegArgs(q, jag(), "h264_mf", "o.mp4");
    CHECK(has(mf, "-b:v") && !has(mf, "-crf") && !has(mf, "-preset"));
    auto kbpsOf = [](const Args& v) {
        for (size_t i = 0; i + 1 < v.size(); ++i)
            if (v[i] == "-b:v") return std::atoi(v[i + 1].c_str());
        return -1;
    };
    const int k20 = kbpsOf(oh);
    CHECK(k20 > 500 && k20 < 100000);
    Preset q26 = q;
    q26.quality = 26;
    const int k26 = kbpsOf(buildFfmpegArgs(q26, jag(), "libopenh264", "o.mp4"));
    CHECK(k26 < k20 && std::abs(k20 - 2 * k26) < k20 / 20);   // 6 CRF steps: half, give or take rounding of the 1.4x step
    Preset q62 = q;
    q62.quality = 62;
    CHECK(kbpsOf(buildFfmpegArgs(q62, jag(), "libopenh264", "o.mp4")) == 500);   // the floor
    Preset q0 = q;
    q0.quality = 0;
    q0.scaleMultiple = 8;
    CHECK(kbpsOf(buildFfmpegArgs(q0, jag(), "libopenh264", "o.mp4")) == 100000);   // the ceiling
    Preset qb = q;
    qb.bitrateKbps = 4000;
    CHECK(kbpsOf(buildFfmpegArgs(qb, jag(), "libopenh264", "o.mp4")) == 4000);     // an explicit bitrate wins
    CHECK(kbpsOf(buildFfmpegArgs(qb, jag(), "h264_mf", "o.mp4")) == 4000);
    CHECK(kbpsOf(mf) == k20);                                                      // the same quality, the same bitrate
    q.quality = 70;   // 100 - 140 clamps to 1
    Args vt = buildFfmpegArgs(q, jag(), "hevc_videotoolbox", "o.mp4");
    CHECK(has(vt, "-q:v") && has(vt, "1"));
    Args pr = buildFfmpegArgs(builtin("Editing (ProRes 422 HQ, MOV)"), jag(), "prores_ks", "o.mov");
    CHECK(has(pr, "-profile:v") && has(pr, "3") && has(pr, "pcm_s16le") && !has(pr, "-b:a"));
    // ProRes in VideoToolbox: the same profile, and no -q:v (it fails with "Error setting bitrate property").
    Args prv = buildFfmpegArgs(builtin("Editing (ProRes 422 HQ, MOV)"), jag(), "prores_videotoolbox", "o.mov");
    CHECK(has(prv, "prores_videotoolbox") && has(prv, "-profile:v") && has(prv, "3") && !has(prv, "-q:v") && !has(prv, "-preset"));
    CHECK(has(pr, "-movflags") && has(pr, "+empty_moov+default_base_moof") && has(pr, "-frag_duration") && has(pr, "1000000"));
    CHECK(!has(pr, "+frag_keyframe+empty_moov+default_base_moof"));   // all-intra: a fragment per frame
    Args mk = buildFfmpegArgs(builtin("Small (AV1 + Opus, MKV)"), jag(), "libsvtav1", "o.mkv");
    CHECK(has(mk, "libopus") && has(mk, "128k") && !has(mk, "-movflags") && !has(mk, "-frag_duration"));
    CHECK(has(buildFfmpegArgs(q, jag(), "libx264", "o.mp4"), "+frag_keyframe+empty_moov+default_base_moof"));
    // 4:2:2 with an odd dimension pads; an even multiple of an odd source does not.
    Preset odd = builtin("Share (H.264 MP4)");
    odd.scaleMultiple = 2;
    odd.minLines = 0;
    CHECK(!has(buildFfmpegArgs(odd, jag(327, 241), "libx264", "o.mp4"), "pad=ceil(iw/2)*2:ceil(ih/2)*2"));
    CHECK(has(buildFfmpegArgs(builtin("Share (H.264 MP4)"), jag(327, 241), "libx264", "o.mp4"),
              "scale=iw*5:ih*5:flags=neighbor,pad=ceil(iw/2)*2:ceil(ih/2)*2,scale=out_color_matrix=bt709:out_range=tv,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"));
    // A source already tall enough is not scaled up; the colour conversion is all the chain holds.
    Args tall = buildFfmpegArgs(builtin("Share (H.264 MP4)"), jag(1920, 1080), "libx264", "o.mp4");
    CHECK(has(tall, "-vf") && has(tall, "scale=out_color_matrix=bt709:out_range=tv,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv"));
}

// HEVC in MP4 / MOV is tagged hvc1 (QuickTime and the browsers do not open hev1); other containers and codecs are not.
static void hevcTag()
{
    Preset p = builtin("High quality (HEVC MP4)");
    for (const char* enc : {"libx265", "hevc_videotoolbox", "hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_vaapi"}) {
        Args a = buildFfmpegArgs(p, jag(), enc, "o.mp4");
        bool tagged = false;
        for (size_t i = 0; i + 1 < a.size(); ++i) tagged = tagged || (a[i] == "-tag:v" && a[i + 1] == "hvc1");
        CHECK(tagged);
    }
    Preset mov = p;
    mov.container = "mov";
    CHECK(has(buildFfmpegArgs(mov, jag(), "libx265", "o.mov"), "hvc1"));
    Preset mkv = p;
    mkv.container = "mkv";
    CHECK(!has(buildFfmpegArgs(mkv, jag(), "libx265", "o.mkv"), "-tag:v"));
    CHECK(!has(buildFfmpegArgs(builtin("Share (H.264 MP4)"), jag(), "libx264", "o.mp4"), "-tag:v"));
    CHECK(!has(buildFfmpegArgs(builtin("Share (H.264 MP4)"), jag(), "h264_videotoolbox", "o.mp4"), "hvc1"));
}

// YUV outputs are converted by BT.709 limited range and tagged so; RGB outputs are not touched.
static void bt709Tags()
{
    const char* const tags[] = {"-colorspace", "-color_primaries", "-color_trc", "-color_range"};
    for (const char* enc : {"libx264", "h264_videotoolbox", "h264_nvenc", "h264_vaapi"}) {
        Args a = buildFfmpegArgs(builtin("Share (H.264 MP4)"), jag(), enc, "o.mp4");
        for (const char* t : tags) CHECK(has(a, t));
        CHECK(has(a, "bt709") && has(a, "tv"));
        std::string vf;
        for (size_t i = 0; i + 1 < a.size(); ++i)
            if (a[i] == "-vf") vf = a[i + 1];
        CHECK(vf.find("scale=out_color_matrix=bt709:out_range=tv,setparams=colorspace=bt709:color_primaries=bt709:color_trc=bt709:range=tv") != std::string::npos);
        // The conversion comes before the hardware upload.
        if (std::string(enc) == "h264_vaapi") CHECK(vf.find("range=tv,format=nv12,hwupload") != std::string::npos);
    }
    Args pr = buildFfmpegArgs(builtin("Editing (ProRes 422 HQ, MOV)"), jag(), "prores_ks", "o.mov");
    CHECK(has(pr, "-colorspace") && has(pr, "yuv422p10le"));
    // RGB: the lossless FFV1 and the image sequence carry no matrix, range or tags.
    for (const Args& a : {buildFfmpegArgs(builtin("Lossless (FFV1 + FLAC, MKV)"), jag(), "ffv1", "o.mkv"),
                          buildFfmpegArgs(builtin("Image sequence (PNG + FLAC)"), jag(), "png", "outdir")}) {
        for (const char* t : tags) CHECK(!has(a, t));
        CHECK(!has(a, "-vf"));
    }
    Preset rgb = builtin("Share (H.264 MP4)");
    rgb.pixFmt = "rgb24";
    CHECK(!has(buildFfmpegArgs(rgb, jag(), "libx264", "o.mp4"), "-colorspace"));
}

// -preset is passed only where the encoder takes the word: x264 / x265 and QSV as they are, NVENC as its own p1..p7, none for the
// encoders without the option (an unknown option or value makes ffmpeg refuse to start).
static void speedPerFamily()
{
    const Preset& share = builtin("Share (H.264 MP4)");
    auto presetOf = [&](const char* enc, const Preset& p = builtin("Share (H.264 MP4)")) {
        Args a = buildFfmpegArgs(p, jag(), enc, "o.mp4");
        for (size_t i = 0; i + 1 < a.size(); ++i)
            if (a[i] == "-preset") return a[i + 1];
        return std::string("(none)");
    };
    CHECK(presetOf("libx264") == "veryfast");
    CHECK(presetOf("libx265", builtin("High quality (HEVC MP4)")) == "veryfast");
    CHECK(presetOf("h264_qsv") == "veryfast");
    CHECK(presetOf("h264_nvenc") == "p2");
    CHECK(presetOf("libopenh264") == "(none)");
    CHECK(presetOf("h264_mf") == "(none)");
    CHECK(presetOf("h264_videotoolbox") == "(none)");
    CHECK(presetOf("hevc_videotoolbox", builtin("High quality (HEVC MP4)")) == "(none)");
    CHECK(presetOf("h264_vaapi") == "(none)");
    CHECK(presetOf("h264_amf") == "(none)");
    Preset slow = share;
    slow.speed = "slow";
    CHECK(presetOf("libx264", slow) == "slow");
    CHECK(presetOf("h264_nvenc", slow) == "slow");   // valid NVENC words are not touched
    slow.speed = "p5";
    CHECK(presetOf("h264_nvenc", slow) == "p5");
}

static void percentAndLocale()
{
    // '%' in the folder part is doubled for image2; audio.flac is a plain file name.
    Args a = buildFfmpegArgs(builtin("Image sequence (PNG + FLAC)"), jag(), "png", "d/Zool 100% 1970");
    CHECK(has(a, "d/Zool 100%% 1970/frame_%06d.png"));
    CHECK(has(a, "d/Zool 100% 1970/audio.flac"));

    std::string saved = std::setlocale(LC_NUMERIC, nullptr) ? std::setlocale(LC_NUMERIC, nullptr) : "C";
    if (!std::setlocale(LC_NUMERIC, "de_DE.UTF-8")) {
        std::printf("note: de_DE.UTF-8 locale not installed; skipping the comma-decimal check\n");
        return;
    }
    char probe[16];
    std::snprintf(probe, sizeof probe, "%.1f", 1.5);
    CHECK(std::string(probe) == "1,5");   // the locale really is comma-decimal
    Args v = buildFfmpegArgs(builtin("Share (H.264 MP4)"), jag(), "libx264", "o.mp4");
    CHECK(has(v, "60.054450"));
    CHECK(has(v, "1.333333"));
    std::string dir = tempDir("locale");
    {
        PresetStore s(dir + "/p.ini");
        Preset p = builtin("Share (H.264 MP4)");
        p.name = "loc";
        p.fps = 59.94;
        std::string err;
        CHECK(s.save(p, err));
    }
    PresetStore again(dir + "/p.ini");
    const Preset* r = again.find("loc");
    CHECK(r != nullptr && r->fps > 59.9399 && r->fps < 59.9401);
    std::setlocale(LC_NUMERIC, saved.c_str());
}

static void extraArgsQuoted()
{
    Preset p = builtin("Lossless (FFV1 + FLAC, MKV)");
    p.extraArgs = "-metadata title=\"a b\"  -shortest";
    Args a = buildFfmpegArgs(p, jag(), "ffv1", "out.mkv");
    CHECK(a.size() >= 5);
    if (a.size() < 5) return;
    CHECK(a[a.size() - 1] == "out.mkv");
    CHECK(a[a.size() - 2] == "-shortest");
    CHECK(a[a.size() - 3] == "title=a b");
    CHECK(a[a.size() - 4] == "-metadata");
}

static void recordFileArgument()
{
    std::string err, f = "out/";
    CHECK(!applyContainerExtension(f, builtin("Share (H.264 MP4)"), err));
    CHECK(err == "--record: out/ names a folder; give a file name");
    f = "C:\\clips\\";
    err.clear();
    CHECK(!applyContainerExtension(f, builtin("Lossless (FFV1 + FLAC, MKV)"), err));
    CHECK(err == "--record: C:\\clips\\ names a folder; give a file name");
    f = "seq/";   // an image sequence takes a folder
    err.clear();
    CHECK(applyContainerExtension(f, builtin("Image sequence (PNG + FLAC)"), err) && f == "seq/");
    f = "dir.d/clip";   // a dot in a folder name is not an extension
    err.clear();
    CHECK(applyContainerExtension(f, builtin("Share (H.264 MP4)"), err) && f == "dir.d/clip.mp4");
}

static void safeFileStemCases()
{
    CHECK(safeFileStem("Alien vs. Predator: Gold?") == "Alien vs. Predator Gold");
    CHECK(safeFileStem("...") == "Virtual Jaguar");
    CHECK(safeFileStem("") == "Virtual Jaguar");
    CHECK(safeFileStem("a/b\\c") == "abc");
    CHECK(safeFileStem("  . Game \t\n. ") == "Game");
    CHECK(safeFileStem("a*b?\"c<d>e|f") == "abcdef");
    std::string many;
    for (int i = 0; i < 300; ++i) many += "\xC3\xA9";   // e-acute, 2 bytes each
    std::string s = safeFileStem(many);
    CHECK(s.size() <= 120);
    CHECK(s.size() == 120);
    bool utf8 = true;
    for (size_t i = 0; i < s.size(); i += 2)
        if ((unsigned char)s[i] != 0xC3 || i + 1 >= s.size() || (unsigned char)s[i + 1] != 0xA9) utf8 = false;
    CHECK(utf8);
    // A cap that falls inside a 3-byte character backs up to its start.
    std::string cjk;
    for (int i = 0; i < 100; ++i) cjk += "\xE3\x81\x82";
    CHECK(safeFileStem(cjk).size() == 120);
    CHECK(safeFileStem("x" + cjk).size() == 118);
}

static void outputPathUnique()
{
#ifdef _WIN32
    _putenv_s("TZ", "UTC");
    _tzset();
#else
    setenv("TZ", "UTC", 1);
    tzset();
#endif
    std::string dir = tempDir("outpath");
    Preset mp4 = builtin("Share (H.264 MP4)");
    std::string first = outputPath(dir, "Alien vs. Predator: Gold?", mp4, std::time_t(0));
    CHECK(first == dir + "/Alien vs. Predator Gold 1970-01-01 00.00.00.mp4");
    { std::ofstream(first) << "x"; }
    std::string second = outputPath(dir, "Alien vs. Predator: Gold?", mp4, std::time_t(0));
    CHECK(second == dir + "/Alien vs. Predator Gold 1970-01-01 00.00.00 (2).mp4");
    { std::ofstream(second) << "x"; }
    CHECK(outputPath(dir + "/", "Alien vs. Predator: Gold?", mp4, std::time_t(0)) ==
          dir + "/Alien vs. Predator Gold 1970-01-01 00.00.00 (3).mp4");
    // An image sequence is a folder: no extension, and an existing folder gets the suffix too.
    Preset img = builtin("Image sequence (PNG + FLAC)");
    std::string f1 = outputPath(dir, "G", img, std::time_t(86400 + 3661));
    CHECK(f1 == dir + "/G 1970-01-02 01.01.01");
    fs::create_directories(f1);
    CHECK(outputPath(dir, "G", img, std::time_t(86400 + 3661)) == dir + "/G 1970-01-02 01.01.01 (2)");
    Preset mkv = builtin("Lossless (FFV1 + FLAC, MKV)");
    CHECK(outputPath(dir, "", mkv, std::time_t(0)) == dir + "/Virtual Jaguar 1970-01-01 00.00.00.mkv");
}

int main()
{
    builtinsAreSixAndReadonly();
    duplicateEditRoundtrip();
    argsGolden();
    argsRules();
    extraArgsQuoted();
    hevcTag();
    bt709Tags();
    speedPerFamily();
    percentAndLocale();
    recordFileArgument();
    safeFileStemCases();
    outputPathUnique();
    if (g_failures) {
        std::printf("FAIL %d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("record_presets: all checks passed\n");
    return 0;
}
