// The ffmpeg command line for one live stream (#1275).  Pure: nothing is executed here.  The arguments carry the secret (the output address
// holds the key; WHIP's -authorization holds the token): log them only through redactArgv (stream_redact.h).
#pragma once

#include <set>
#include <string>
#include <vector>

#include "record/record_types.h"
#include "record/stream_config.h"

namespace vj::rec {

// The audio encoder this stream needs: "aac" for FLV and MPEG-TS, "libopus" for WHIP (the muxer takes Opus only).  "" when `encoders`
// (ffmpeg's list) lacks it.
std::string streamAudioEncoder(StreamProto proto, const std::set<std::string>& encoders);
// Why `encoder` cannot carry a stream over `proto`, "" when it can: H.264 over everything, HEVC over SRT only (an RTMP ingest takes H.264;
// ffmpeg's WHIP muxer refuses anything but H.264 and Opus), nothing else (no image, intra or lossless codecs).
std::string streamEncoderProblem(StreamProto proto, const std::string& encoder);
// The video encoder family's own low-latency options, as given after -c:v (rate control, no scene cut, no look-ahead ...).
std::vector<std::string> lowLatencyEncoderArgs(const std::string& encoder);

// Why this ffmpeg cannot send `proto`, one plain sentence, "" when it can (`outProtocols` and `muxers` from probeStreamCaps).  RTMP needs
// the rtmp protocol and the flv muxer, RTMPS rtmps (ffmpeg's TLS) and flv, SRT srt (ffmpeg built with libsrt) and mpegts, WHIP the whip muxer.
std::string streamProtoUnavailable(StreamProto proto, const std::set<std::string>& outProtocols, const std::set<std::string>& muxers);

// The picture is scaled up by the largest whole number that keeps it within s.maxLines (1 = not scaled).
unsigned streamScale(const StreamSettings& s, const Format& f);
// The group of pictures: 2 s at the stream's frame rate.
int streamGop(const StreamSettings& s);

// `encoder` is the concrete ffmpeg encoder (not an "auto-*" name), `audioEncoder` as streamAudioEncoder gave it.  The input is the same
// Matroska pipe a recording uses.  `vaapiDevice`: the render node a VAAPI encoder opens ("" = the default).
// `constantBitRate`: VideoToolbox only, FfmpegInfo::constantBitRate said this encoder takes -constant_bit_rate 1.  VideoToolbox gets no
// -maxrate / -bufsize: they make it set a data rate limit it then undershoots (about 20 % below the request when measured); its own constant
// mode (macOS 13+) or its average bit rate holds the rate better.  Every other family has -b:v = -maxrate and a 2 s buffer.
std::vector<std::string> buildStreamArgs(const StreamSettings& s, const Format& f, const std::string& encoder, const std::string& audioEncoder,
                                         const StreamTarget& target, const std::string& vaapiDevice = std::string(),
                                         bool constantBitRate = false);

}  // namespace vj::rec
