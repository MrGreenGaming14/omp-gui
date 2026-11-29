#include "loa/surfaces/video.hpp"

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/use_future.hpp>
#include <wels/codec_api.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <format>
#include <future>
#include <mutex>

#include "loa/contracts/surface_channel.hpp"
#include "loa/runtime/exec.hpp"
#include "loa/runtime/log.hpp"
#include "loa/runtime/proc.hpp"

namespace loa::surfaces::video {

namespace log = runtime::log;

namespace {

constexpr std::string_view TARGET = "loa_surfaces::video";
constexpr std::string_view FFMPEG = "ffmpeg ";

std::unexpected<Error> video_error(std::string m) { return fail(Errc::io, "video: " + std::move(m)); }
cs::Encoding encoding(Codec c) noexcept { return c == Codec::H264 ? cs::Encoding::H264 : cs::Encoding::Hevc; }
EncoderInfo software_info() { return {"openh264", Codec::H264, Accel::Software}; }

// ---- Annex B ------------------------------------------------------------------------------

struct Nal {
    std::uint8_t shift, mask, aud, key_first, key_last, pic_first, pic_last;
    std::array<std::uint8_t, 3> params; // 0 = unused slot
    [[nodiscard]] std::uint8_t type_of(std::uint8_t header) const noexcept { return (header >> shift) & mask; }
};
constexpr Nal H264_NAL{0, 0x1f, 9, 5, 5, 1, 5, {7, 8, 0}};
constexpr Nal HEVC_NAL{1, 0x3f, 35, 16, 23, 0, 31, {32, 33, 34}};
const Nal& nal(Codec c) noexcept { return c == Codec::H264 ? H264_NAL : HEVC_NAL; }

// `(start code begin, payload begin)` of every start code.
std::vector<std::pair<std::size_t, std::size_t>> start_codes(std::span<const std::uint8_t> s) {
    std::vector<std::pair<std::size_t, std::size_t>> codes;
    for (std::size_t at = 0; at + 3 <= s.size(); ++at) {
        if (s[at] != 0 || s[at + 1] != 0 || s[at + 2] != 1) continue;
        codes.emplace_back(at > 0 && s[at - 1] == 0 ? at - 1 : at, at + 3);
        at += 2;
    }
    return codes;
}

std::vector<std::uint8_t> nal_types(Codec codec, std::span<const std::uint8_t> au) {
    const auto codes = start_codes(au);
    std::vector<std::uint8_t> types;
    for (std::size_t i = 0; i < codes.size(); ++i) {
        const std::size_t begin = codes[i].second, end = i + 1 < codes.size() ? codes[i + 1].first : au.size();
        if (begin < end && std::ranges::any_of(au.subspan(begin, end - begin), [](auto b) { return b != 0; }))
            types.push_back(nal(codec).type_of(au[begin]));
    }
    return types;
}

bool has_picture(Codec codec, std::span<const std::uint8_t> au) {
    const auto& n = nal(codec);
    return std::ranges::any_of(nal_types(codec, au), [&](auto t) { return t >= n.pic_first && t <= n.pic_last; });
}

bool has_parameter_sets(Codec codec, std::span<const std::uint8_t> au) {
    const auto types = nal_types(codec, au);
    return std::ranges::all_of(nal(codec).params, [&](auto t) { return t == 0 || std::ranges::contains(types, t); });
}

Result<void> check_size(std::uint32_t w, std::uint32_t h) {
    if (w == 0 || h == 0 || w % 2 || h % 2 || w > 8192 || h > 8192)
        return video_error(std::format("{}x{}: 4:2:0 video needs an even, nonzero size up to 8192", w, h));
    return {};
}

Result<void> check_picture(std::span<const std::uint8_t> rgba, std::uint32_t w, std::uint32_t h) {
    if (rgba.size() != std::size_t(w) * h * 4) return video_error(std::format("{} bytes for a {}x{} picture", rgba.size(), w, h));
    return {};
}

// ---- openh264 -----------------------------------------------------------------------------

void rgba_to_i420(std::span<const std::uint8_t> rgba, std::size_t w, std::size_t h, std::array<Bytes, 3>& p) {
    for (std::size_t i = 0; i < w * h; ++i) {
        const int r = rgba[i * 4], g = rgba[i * 4 + 1], b = rgba[i * 4 + 2];
        p[0][i] = std::uint8_t(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
    }
    const std::size_t cw = w / 2;
    for (std::size_t cy = 0; cy < h / 2; ++cy)
        for (std::size_t cx = 0; cx < cw; ++cx) {
            std::array<int, 3> sum{};
            for (std::size_t row : {2 * cy, 2 * cy + 1})
                for (std::size_t px = 0; px < 2; ++px)
                    for (std::size_t c = 0; c < 3; ++c) sum[c] += rgba[(row * w + 2 * cx + px) * 4 + c];
            const int r = (sum[0] + 2) >> 2, g = (sum[1] + 2) >> 2, b = (sum[2] + 2) >> 2;
            p[1][cy * cw + cx] = std::uint8_t(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
            p[2][cy * cw + cx] = std::uint8_t(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
        }
}

void configure(SEncParamExt& c, int w, int h) {
    c.iUsageType = CAMERA_VIDEO_REAL_TIME;
    c.iPicWidth = w;
    c.iPicHeight = h;
    c.iRCMode = RC_OFF_MODE; // constant QP
    c.iTargetBitrate = 1 << 30;
    c.iMaxBitrate = UNSPECIFIED_BIT_RATE;
    c.fMaxFrameRate = float(FPS);
    c.iTemporalLayerNum = c.iSpatialLayerNum = 1;
    c.uiIntraPeriod = KEYFRAME_INTERVAL;
    c.iNumRefFrame = 1;
    c.eSpsPpsIdStrategy = CONSTANT_ID;
    c.bPrefixNalAddingCtrl = c.bEnableFrameSkip = c.bEnableSceneChangeDetect = c.bEnableBackgroundDetection = false;
    c.bEnableAdaptiveQuant = c.bEnableDenoise = c.bEnableLongTermReference = false;
    c.iEntropyCodingModeFlag = 0;
    c.iMinQp = c.iMaxQp = QP;
    c.iMultipleThreadIdc = 1;
    const std::size_t mbs = std::size_t((w + 15) / 16) * ((h + 15) / 16);
    auto& l = c.sSpatialLayers[0];
    l.iVideoWidth = w;
    l.iVideoHeight = h;
    l.fFrameRate = float(FPS);
    l.iSpatialBitrate = c.iTargetBitrate;
    l.iMaxSpatialBitrate = UNSPECIFIED_BIT_RATE;
    l.uiProfileIdc = PRO_BASELINE;
    l.uiLevelIdc = mbs <= 1620 ? LEVEL_3_0 : mbs <= 3600 ? LEVEL_3_1 : mbs <= 5120 ? LEVEL_3_2 : mbs <= 8192 ? LEVEL_4_1 : mbs <= 22080 ? LEVEL_5_1 : LEVEL_5_2;
    l.iDLayerQp = QP;
    l.sSliceArgument.uiSliceMode = SM_SINGLE_SLICE;
}

class SoftwareH264 final : public Encoder {
  public:
    static Result<std::unique_ptr<Encoder>> make(std::uint32_t w, std::uint32_t h) {
        if (auto ok = check_size(w, h); !ok) return std::unexpected(ok.error());
        std::unique_ptr<SoftwareH264> e(new SoftwareH264(w, h));
        if (WelsCreateSVCEncoder(&e->enc_) != 0 || !e->enc_) {
            e->enc_ = nullptr;
            return video_error("openh264: creating the encoder failed");
        }
        int quiet = WELS_LOG_QUIET, format = videoFormatI420;
        e->enc_->SetOption(ENCODER_OPTION_TRACE_LEVEL, &quiet);
        SEncParamExt config;
        e->enc_->GetDefaultParams(&config);
        configure(config, int(w), int(h));
        if (const int rc = e->enc_->InitializeExt(&config); rc != cmResultSuccess)
            return video_error(std::format("openh264: initializing the encoder failed ({})", rc));
        e->enc_->SetOption(ENCODER_OPTION_DATAFORMAT, &format);
        return std::unique_ptr<Encoder>(std::move(e));
    }
    ~SoftwareH264() override {
        if (!enc_) return;
        enc_->Uninitialize();
        WelsDestroySVCEncoder(enc_);
    }
    Result<AccessUnit> encode(std::span<const std::uint8_t> rgba, bool keyframe) override {
        if (auto ok = check_picture(rgba, std::uint32_t(w_), std::uint32_t(h_)); !ok) return std::unexpected(ok.error());
        rgba_to_i420(rgba, w_, h_, planes_);
        SSourcePicture pic{};
        pic.iColorFormat = videoFormatI420;
        pic.iPicWidth = int(w_);
        pic.iPicHeight = int(h_);
        pic.iStride[0] = int(w_);
        pic.iStride[1] = pic.iStride[2] = int(w_ / 2);
        for (int i = 0; i < 3; ++i) pic.pData[i] = planes_[i].data();
        if (keyframe) enc_->ForceIntraFrame(true);
        SFrameBSInfo info{};
        if (const int rc = enc_->EncodeFrame(&pic, &info); rc != cmResultSuccess) return video_error(std::format("openh264: encoding failed ({})", rc));
        Bytes data;
        for (int l = 0; l < info.iLayerNum; ++l) {
            const auto& layer = info.sLayerInfo[l];
            std::size_t len = 0;
            for (int n = 0; n < layer.iNalCount; ++n) len += std::size_t(layer.pNalLengthInByte[n]);
            data.insert(data.end(), layer.pBsBuf, layer.pBsBuf + len);
        }
        const bool key = is_keyframe(Codec::H264, data);
        return AccessUnit{std::move(data), key};
    }

  private:
    SoftwareH264(std::size_t w, std::size_t h) : w_(w), h_(h), planes_{Bytes(w * h), Bytes(w * h / 4), Bytes(w * h / 4)} {}
    ISVCEncoder* enc_ = nullptr;
    std::size_t w_, h_;
    std::array<Bytes, 3> planes_;
};

// ---- ffmpeg -------------------------------------------------------------------------------

struct Known {
    std::string_view name;
    Codec codec;
    Accel accel;
};
constexpr std::array<Known, 8> KNOWN{{{"h264_vaapi", Codec::H264, Accel::Vaapi}, {"hevc_vaapi", Codec::Hevc, Accel::Vaapi},
                                      {"h264_nvenc", Codec::H264, Accel::Nvenc}, {"hevc_nvenc", Codec::Hevc, Accel::Nvenc},
                                      {"h264_qsv", Codec::H264, Accel::Qsv}, {"hevc_qsv", Codec::Hevc, Accel::Qsv},
                                      {"h264_v4l2m2m", Codec::H264, Accel::V4l2M2m}, {"hevc_v4l2m2m", Codec::Hevc, Accel::V4l2M2m}}};

std::vector<std::string> ffmpeg_args(const Known& k, std::uint32_t w, std::uint32_t h, const std::filesystem::path& device) {
    std::vector<std::string> a{"-hide_banner", "-loglevel", "error", "-nostdin", "-f", "rawvideo", "-pixel_format", "rgba",
                               "-video_size", std::format("{}x{}", w, h), "-framerate", std::to_string(FPS), "-i", "pipe:0"};
    const auto add = [&](std::initializer_list<std::string_view> more) { a.insert(a.end(), more.begin(), more.end()); };
    switch (k.accel) {
    case Accel::Vaapi: add({"-vaapi_device", device.string(), "-vf", "format=nv12,hwupload", "-async_depth", "1"}); break;
    case Accel::Qsv: add({"-vf", "format=nv12", "-async_depth", "1"}); break;
    case Accel::Nvenc: add({"-delay", "0", "-zerolatency", "1"}); break;
    case Accel::V4l2M2m: add({"-vf", "format=yuv420p"}); break;
    case Accel::Software: break;
    }
    add({"-fps_mode", "passthrough"});
    if (k.codec == Codec::H264 && k.accel == Accel::Vaapi) add({"-profile:v", "constrained_baseline"});
    if (k.codec == Codec::H264 && (k.accel == Accel::Nvenc || k.accel == Accel::Qsv)) add({"-profile:v", "baseline"});
    const std::string format = k.codec == Codec::H264 ? "h264" : "hevc";
    a.insert(a.end(), {"-an", "-c:v", std::string(k.name), "-g", std::to_string(KEYFRAME_INTERVAL), "-bf", "0", "-q:v", std::to_string(QP),
                       "-flags", "+low_delay", "-bsf:v", format + "_metadata=aud=insert", "-flush_packets", "1", "-f", format, "pipe:1"});
    return a;
}

// ffmpeg reading raw RGBA on stdin and writing an AUD-delimited elementary stream on stdout.
class FfmpegEncoder final : public Encoder {
  public:
    static Result<std::unique_ptr<Encoder>> spawn(const std::filesystem::path& binary, const Known& k, std::uint32_t w, std::uint32_t h) {
        if (auto ok = check_size(w, h); !ok) return std::unexpected(ok.error());
        std::unique_ptr<FfmpegEncoder> e(new FfmpegEncoder(binary, k, w, h));
        if (auto started = e->start(); !started) return std::unexpected(started.error());
        return std::unique_ptr<Encoder>(std::move(e));
    }
    ~FfmpegEncoder() override { stop(); }

    Result<AccessUnit> encode(std::span<const std::uint8_t> rgba, bool keyframe) override {
        if (auto ok = check_picture(rgba, w_, h_); !ok) return std::unexpected(ok.error());
        if (keyframe && frames_ != 0) { // restarting is the only way to force an IDR through ffmpeg
            stop();
            if (auto r = start(); !r) return std::unexpected(r.error());
        }
        std::string_view bytes(reinterpret_cast<const char*>(rgba.data()), rgba.size());
        while (!bytes.empty()) {
            auto n = proc_->write(bytes);
            if (!n) return video_error(std::format("{}: {}", known_.name, n.error().msg));
            bytes.remove_prefix(*n);
        }
        auto data = read_picture();
        if (!data) return std::unexpected(data.error());
        ++frames_;
        const bool key = is_keyframe(known_.codec, *data) && has_parameter_sets(known_.codec, *data);
        return AccessUnit{std::move(*data), key};
    }

  private:
    struct Output {
        std::mutex mutex;
        std::condition_variable ready;
        Bytes data;
        bool done = false;
    };

    FfmpegEncoder(std::filesystem::path binary, const Known& k, std::uint32_t w, std::uint32_t h) : binary_(std::move(binary)), known_(k), w_(w), h_(h) {}

    Result<void> start() {
        std::filesystem::path device;
        if (known_.accel == Accel::Vaapi) {
            std::error_code ec;
            for (std::filesystem::directory_iterator it("/dev/dri", ec), end; !ec && it != end; it.increment(ec))
                if (it->path().filename().string().starts_with("renderD")) device = it->path();
            if (device.empty()) return video_error("no VA-API render device in /dev/dri");
        }
        auto p = runtime::Process::spawn({.program = binary_, .args = ffmpeg_args(known_, w_, h_, device), .in = runtime::Stdio::pipe,
                                          .err = runtime::Stdio::null});
        if (!p) return video_error(std::format("starting {}: {}", known_.name, p.error().msg));
        proc_ = std::make_shared<runtime::Process>(std::move(*p));
        out_ = std::make_shared<Output>();
        pending_.clear();
        frames_ = 0;
        std::thread([proc = proc_, out = out_] {
            std::array<char, 65536> buf;
            for (;;) {
                auto n = proc->read_out(buf);
                std::lock_guard lock(out->mutex);
                if (!n || *n == 0) out->done = true;
                else out->data.insert(out->data.end(), buf.begin(), buf.begin() + std::ptrdiff_t(*n));
                out->ready.notify_one();
                if (out->done) return;
            }
        }).detach();
        return {};
    }
    void stop() {
        if (proc_) proc_->kill_tree();
        proc_.reset();
    }

    // The first complete access unit: up to the second AUD, or a picture followed by 4 ms of quiet.
    Result<Bytes> read_picture() {
        using Clock = std::chrono::steady_clock;
        constexpr auto QUIET = std::chrono::milliseconds(4);
        const auto deadline = Clock::now() + std::chrono::seconds(2);
        auto last_data = Clock::now();
        for (;;) {
            const auto& n = nal(known_.codec);
            int seen = 0;
            for (const auto& [code, at] : start_codes(pending_))
                if (at < pending_.size() && n.type_of(pending_[at]) == n.aud && ++seen == 2) {
                    Bytes unit(pending_.begin(), pending_.begin() + std::ptrdiff_t(code));
                    pending_.erase(pending_.begin(), pending_.begin() + std::ptrdiff_t(code));
                    return unit;
                }
            const bool picture = has_picture(known_.codec, pending_);
            const auto now = Clock::now();
            if (picture && now - last_data >= QUIET) return std::exchange(pending_, {});
            if (now >= deadline) return video_error(std::format("{}: timed out waiting for a coded picture", known_.name));
            const auto wait = std::max<Clock::duration>(picture ? QUIET - (now - last_data) : deadline - now, std::chrono::microseconds(100));
            std::unique_lock lock(out_->mutex);
            out_->ready.wait_for(lock, wait, [&] { return !out_->data.empty() || out_->done; });
            if (!out_->data.empty()) {
                pending_.insert(pending_.end(), out_->data.begin(), out_->data.end());
                out_->data.clear();
                last_data = Clock::now();
            } else if (out_->done) {
                return video_error(std::format("{}: ffmpeg exited before producing a picture", known_.name));
            }
        }
    }

    std::filesystem::path binary_;
    Known known_;
    std::uint32_t w_, h_;
    std::shared_ptr<runtime::Process> proc_;
    std::shared_ptr<Output> out_;
    Bytes pending_;
    std::uint64_t frames_ = 0;
};

// Encodes 2 pictures: the first must be a keyframe with parameter sets, the second a coded slice.
Result<void> try_encoder(const std::filesystem::path& binary, const Known& k) {
    constexpr std::uint32_t SIZE = 256;
    auto e = FfmpegEncoder::spawn(binary, k, SIZE, SIZE);
    if (!e) return std::unexpected(e.error());
    auto first = (*e)->encode(Bytes(SIZE * SIZE * 4, 64), false);
    if (!first) return std::unexpected(first.error());
    if (!first->keyframe || !has_parameter_sets(k.codec, first->data)) return video_error("first picture lacks a keyframe or parameter sets");
    auto second = (*e)->encode(Bytes(SIZE * SIZE * 4, 128), false);
    if (!second) return std::unexpected(second.error());
    if (!has_picture(k.codec, second->data)) return video_error("second picture has no coded slice");
    return {};
}

} // namespace

bool is_keyframe(Codec codec, std::span<const std::uint8_t> au) {
    const auto& n = nal(codec);
    return std::ranges::any_of(nal_types(codec, au), [&](auto t) { return t >= n.key_first && t <= n.key_last; });
}

std::optional<FfmpegConfig> FfmpegConfig::discover() {
    if (auto binary = runtime::exec::which("ffmpeg")) return FfmpegConfig{*binary};
    return std::nullopt;
}

cs::StreamInfo stream_info(const EncoderInfo& info) {
    std::string_view name = info.name;
    if (name.starts_with(FFMPEG)) name.remove_prefix(FFMPEG.size());
    return {encoding(info.codec), std::string(name), is_hardware(info.accel)};
}

LiveVideo LiveVideo::probe(std::optional<FfmpegConfig> ffmpeg) {
    std::array<std::optional<std::string>, KNOWN.size()> errors;
    if (ffmpeg) {
        std::vector<std::jthread> tried;
        for (std::size_t i = 0; i < KNOWN.size(); ++i)
            tried.emplace_back([&, i] {
                if (auto r = try_encoder(ffmpeg->binary, KNOWN[i]); !r) errors[i] = r.error().msg;
            });
    }
    std::vector<ProbeResult> found;
    if (ffmpeg)
        for (std::size_t i = 0; i < KNOWN.size(); ++i)
            found.push_back({{std::string(FFMPEG) + std::string(KNOWN[i].name), KNOWN[i].codec, KNOWN[i].accel}, errors[i]});
    found.push_back({software_info(), std::nullopt});
    return with_probed(std::move(ffmpeg), std::move(found));
}

LiveVideo LiveVideo::with_probed(std::optional<FfmpegConfig> ffmpeg, std::vector<ProbeResult> probed) {
    LiveVideo live;
    live.ffmpeg_ = std::move(ffmpeg);
    live.probed_ = std::move(probed);
    return live;
}

std::optional<EncoderInfo> LiveVideo::choose(std::span<const cs::Encoding> accepted) const {
    for (const auto e : accepted)
        for (const Codec codec : {Codec::H264, Codec::Hevc}) {
            if (encoding(codec) != e) continue;
            const auto it = std::ranges::find_if(probed_, [&](const ProbeResult& p) { return p.works() && is_hardware(p.info.accel) && p.info.codec == codec; });
            if (it != probed_.end()) return it->info;
        }
    if (std::ranges::contains(accepted, cs::Encoding::H264)) return software_info();
    return std::nullopt;
}

Result<std::unique_ptr<Encoder>> LiveVideo::open(const EncoderInfo& info, std::uint32_t w, std::uint32_t h) const {
    if (!info.name.starts_with(FFMPEG)) return SoftwareH264::make(w, h);
    const auto name = std::string_view(info.name).substr(FFMPEG.size());
    const auto known = std::ranges::find(KNOWN, name, &Known::name);
    if (known == KNOWN.end()) return video_error(std::format("unknown ffmpeg encoder {}", name));
    if (!ffmpeg_) return video_error(std::format("{} needs an ffmpeg binary", name));
    return FfmpegEncoder::spawn(ffmpeg_->binary, *known, w, h);
}

// ---- decoding -----------------------------------------------------------------------------

struct VideoDecoder::Impl {
    ISVCDecoder* dec = nullptr;
    Impl() {
        if (WelsCreateDecoder(&dec) != 0 || !dec) {
            dec = nullptr;
            return;
        }
        int quiet = WELS_LOG_QUIET;
        dec->SetOption(DECODER_OPTION_TRACE_LEVEL, &quiet);
        SDecodingParam param{};
        param.sVideoProperty.size = sizeof(param.sVideoProperty);
        param.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
        param.eEcActiveIdc = ERROR_CON_DISABLE;
        if (dec->Initialize(&param) != cmResultSuccess) {
            WelsDestroyDecoder(dec);
            dec = nullptr;
        }
    }
    ~Impl() {
        if (!dec) return;
        dec->Uninitialize();
        WelsDestroyDecoder(dec);
    }
};

VideoDecoder::VideoDecoder() : impl_(std::make_unique<Impl>()) {}
VideoDecoder::~VideoDecoder() = default;
VideoDecoder::VideoDecoder(VideoDecoder&&) noexcept = default;
VideoDecoder& VideoDecoder::operator=(VideoDecoder&&) noexcept = default;
void VideoDecoder::reset() { impl_ = std::make_unique<Impl>(); }

Result<bool> VideoDecoder::decode(const cs::Frame& frame, std::span<std::uint8_t> out) {
    const std::size_t w = frame.width, h = frame.height;
    if (frame.region != cs::Rect{0, 0, frame.width, frame.height} || out.size() != w * h * 4)
        return video_error("video frames must cover the whole picture");
    if (frame.encoding != cs::Encoding::H264) return video_error("only H.264 frames can be decoded");
    if (!impl_->dec) return video_error("openh264: creating the decoder failed");
    unsigned char* planes[3] = {};
    SBufferInfo info{};
    const auto rc = impl_->dec->DecodeFrameNoDelay(frame.data.data(), int(frame.data.size()), planes, &info);
    if (rc != dsErrorFree) return video_error(std::format("openh264: decoding failed ({:#x})", int(rc)));
    if (info.iBufferStatus != 1 || !planes[0]) return false;
    const auto& b = info.UsrData.sSystemBuffer;
    if (std::size_t(b.iWidth) != w || std::size_t(b.iHeight) != h) return video_error(std::format("picture is {}x{}, the frame {}x{}", b.iWidth, b.iHeight, w, h));
    const auto ys = std::size_t(b.iStride[0]), cstride = std::size_t(b.iStride[1]);
    const auto clamp = [](int v) { return std::uint8_t(std::clamp(v >> 8, 0, 255)); };
    for (std::size_t row = 0; row < h; ++row) {
        const unsigned char *y = planes[0] + row * ys, *u = planes[1] + (row / 2) * cstride, *v = planes[2] + (row / 2) * cstride;
        std::uint8_t* dst = out.data() + row * w * 4;
        for (std::size_t x = 0; x < w; ++x) {
            const int c = 298 * (int(y[x]) - 16), d = int(u[x / 2]) - 128, e = int(v[x / 2]) - 128;
            dst[x * 4] = clamp(c + 409 * e + 128);
            dst[x * 4 + 1] = clamp(c - 100 * d - 208 * e + 128);
            dst[x * 4 + 2] = clamp(c + 516 * d + 128);
            dst[x * 4 + 3] = 255;
        }
    }
    return true;
}

// ---- VideoSurface -------------------------------------------------------------------------

struct VideoSurface::Shared : std::enable_shared_from_this<Shared> {
    using Opened = std::optional<Result<std::unique_ptr<Encoder>>>;
    struct Warming { // a hardware encoder being opened off the frame thread
        EncoderInfo info;
        std::pair<std::uint32_t, std::uint32_t> size;
        std::shared_ptr<Opened> slot; // filled under `mutex`
    };

    std::shared_ptr<const LiveVideo> live;
    std::weak_ptr<cs::Surface> source;
    asio::any_io_executor executor;
    std::mutex mutex;
    std::optional<EncoderInfo> wanted;
    std::optional<cs::StreamInfo> stream;
    std::vector<cs::Encoding> accepted;
    std::optional<Warming> warming;
    std::atomic<bool> keyframe{true}, enabled{false}, stop{false};

    template <typename F>
    auto locked(F&& f) {
        std::lock_guard lock(mutex);
        return f();
    }

    void source_keyframe() {
        if (stop.load()) return;
        if (auto s = source.lock())
            asio::co_spawn(executor, [](std::shared_ptr<cs::Surface> s) -> contracts::Awaitable<void> {
                if (auto r = co_await s->request_keyframe(); !r) log::debug(TARGET, "asking the source for a keyframe: " + r.error().message());
            }(std::move(s)), asio::detached);
    }

    void warm(const EncoderInfo& info, std::pair<std::uint32_t, std::uint32_t> size) {
        std::lock_guard lock(mutex);
        if (warming && warming->info == info && warming->size == size) return;
        warming = Warming{info, size, std::make_shared<Opened>()};
        std::thread([self = shared_from_this(), slot = warming->slot, info, size] {
            auto e = self->live->open(info, size.first, size.second);
            if (e) // prime it: the first picture is the slow one
                if (auto coded = (*e)->encode(Bytes(std::size_t(size.first) * size.second * 4), true); !coded) e = std::unexpected(coded.error());
            {
                std::lock_guard l(self->mutex);
                *slot = std::move(e);
            }
            self->source_keyframe();
        }).detach();
    }

    Opened warmed(const EncoderInfo& info, std::pair<std::uint32_t, std::uint32_t> size) {
        std::lock_guard lock(mutex);
        if (!warming || warming->info != info || warming->size != size || !*warming->slot) return std::nullopt;
        auto out = std::move(*warming->slot);
        warming.reset();
        return out;
    }
};

namespace {

cs::StreamInfo source_stream(cs::Encoding e) { return {e, std::string(SOURCE), false}; }

class Worker {
  public:
    Worker(std::shared_ptr<VideoSurface::Shared> s, std::shared_ptr<cs::FrameSender> out) : s_(std::move(s)), out_(std::move(out)) {}

    void run(const std::shared_ptr<cs::FrameReceiver>& source) {
        while (!s_->stop.load()) {
            auto next = asio::co_spawn(s_->executor, [](std::shared_ptr<cs::FrameReceiver> rx) -> contracts::Awaitable<cs::Result<std::shared_ptr<const cs::Frame>>> {
                co_return co_await rx->recv();
            }(source), asio::use_future);
            while (next.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
                if (s_->stop.load()) return;
            cs::Result<std::shared_ptr<const cs::Frame>> first;
            try {
                first = next.get();
            } catch (...) {
                return; // the executor went away
            }
            if (!first || s_->stop.load()) return;
            std::vector<std::shared_ptr<const cs::Frame>> batch{std::move(*first)};
            while (auto f = source->try_recv()) batch.push_back(std::move(f));
            if (source->take_lagged() > 0) s_->source_keyframe();
            handle(batch);
        }
    }

  private:
    struct Live {
        EncoderInfo info;
        std::pair<std::uint32_t, std::uint32_t> size;
        std::unique_ptr<Encoder> encoder;
        Bytes last;
    };

    void handle(const std::vector<std::shared_ptr<const cs::Frame>>& batch) {
        const cs::Frame& last = *batch.back();
        if (out_->receiver_count() == 0) return live_.reset();
        auto wanted = s_->locked([&] { return s_->wanted; });
        if (!wanted || last.width % 2 || last.height % 2 || last.width == 0) {
            live_.reset();
            for (const auto& f : batch) pass_on(*f);
            return;
        }
        for (const auto& f : batch)
            if (auto applied = apply(*f); !applied) {
                log::debug(TARGET, "source frame: " + applied.error().msg);
                s_->source_keyframe();
            }
        encode(*wanted, last);
    }

    Result<void> apply(const cs::Frame& f) {
        if (std::min(f.region.width, f.region.height) == 0 || std::max(f.width, f.height) > 8192 || !region_fits(f.region, f.width, f.height))
            return video_error("frame region is outside its picture");
        if (f.width != canvas_.width || f.height != canvas_.height) canvas_ = RgbaImage::make(f.width, f.height);
        if (f.encoding != cs::Encoding::H264 && f.encoding != cs::Encoding::Hevc) return apply_still(canvas_.data, canvas_.width, canvas_.height, f);
        auto decoded = decoder_.decode(f, canvas_.data);
        if (!decoded) return std::unexpected(decoded.error());
        if (!*decoded) return video_error("access unit contains no picture");
        return {};
    }

    void send(cs::Frame f) {
        f.seq = ++seq_;
        out_->send(std::make_shared<const cs::Frame>(std::move(f)));
    }

    void pass_on(const cs::Frame& f) {
        s_->locked([&] { s_->stream = source_stream(f.encoding); });
        send(f);
    }

    void encode(const EncoderInfo& wanted, const cs::Frame& last) {
        const std::pair size{canvas_.width, canvas_.height};
        if (!(live_ && live_->info == wanted && live_->size == size)) {
            auto switched = switch_to(wanted, size);
            if (!switched) return fall_back(wanted, switched.error().msg, last);
            if (!*switched) {
                live_.reset();
                return pass_on(last);
            }
        }
        const bool key = s_->keyframe.exchange(false);
        if (!key && live_->last == canvas_.data) return;
        live_->last = canvas_.data;
        auto coded = live_->encoder->encode(canvas_.data, key);
        if (!coded) {
            const auto info = live_->info;
            live_.reset();
            return fall_back(info, coded.error().msg, last);
        }
        send({0, last.captured_us, last.input_seq, size.first, size.second, {0, 0, size.first, size.second}, encoding(live_->info.codec),
              coded->keyframe, std::move(coded->data)});
    }

    // False when frames must pass through (no encoder the viewer accepts yet).
    Result<bool> switch_to(const EncoderInfo& wanted, std::pair<std::uint32_t, std::uint32_t> size) {
        if (auto warmed = s_->warmed(wanted, size)) {
            if (!*warmed) return std::unexpected(warmed->error());
            return use(wanted, size, std::move(**warmed));
        }
        if (!is_hardware(wanted.accel)) {
            auto e = s_->live->open(wanted, size.first, size.second);
            if (!e) return std::unexpected(e.error());
            return use(wanted, size, std::move(*e));
        }
        s_->warm(wanted, size); // bridge with software until the hardware encoder is ready
        const auto bridge = software_info();
        if (live_ && live_->info == bridge && live_->size == size) return true;
        if (!s_->locked([&] { return std::ranges::contains(s_->accepted, cs::Encoding::H264); })) return false;
        auto e = s_->live->open(bridge, size.first, size.second);
        if (!e) return std::unexpected(e.error());
        return use(bridge, size, std::move(*e));
    }

    bool use(const EncoderInfo& info, std::pair<std::uint32_t, std::uint32_t> size, std::unique_ptr<Encoder> e) {
        s_->locked([&] { s_->stream = stream_info(info); });
        live_ = Live{info, size, std::move(e), {}};
        s_->keyframe = true;
        return true;
    }

    void fall_back(const EncoderInfo& failed, const std::string& error, const cs::Frame& last) {
        log::warn(TARGET, std::format("live video encoder failed: encoder={} error={}", failed.name, error));
        std::optional<EncoderInfo> next;
        if (is_hardware(failed.accel) && failed.codec == Codec::H264) next = software_info();
        s_->locked([&] { s_->wanted = next; });
        s_->keyframe = true;
        if (next) return encode(*next, last);
        s_->source_keyframe();
        pass_on(last);
    }

    std::shared_ptr<VideoSurface::Shared> s_;
    std::shared_ptr<cs::FrameSender> out_;
    VideoDecoder decoder_;
    RgbaImage canvas_;
    std::optional<Live> live_;
    std::uint64_t seq_ = 0;
};

} // namespace

cs::Result<std::shared_ptr<VideoSurface>> VideoSurface::make(std::shared_ptr<cs::Surface> inner, std::shared_ptr<const LiveVideo> live,
                                                             bool enabled, const asio::any_io_executor& executor) {
    auto source = inner->frames();
    if (!source) return std::unexpected(source.error());
    auto shared = std::make_shared<Shared>();
    shared->live = std::move(live);
    shared->source = inner;
    shared->executor = executor;
    shared->enabled = enabled;
    std::shared_ptr<VideoSurface> surface(new VideoSurface());
    surface->inner_ = std::move(inner);
    surface->shared_ = shared;
    surface->frames_ = std::make_shared<cs::FrameSender>(executor, 8);
    surface->worker_ = std::thread([w = Worker(shared, surface->frames_), rx = std::move(*source)]() mutable { w.run(rx); });
    return surface;
}

VideoSurface::~VideoSurface() {
    if (shared_) shared_->stop = true;
    if (!worker_.joinable()) return;
    if (worker_.get_id() == std::this_thread::get_id()) worker_.detach();
    else worker_.join();
}

contracts::Awaitable<cs::Result<std::optional<cs::StreamInfo>>> VideoSurface::set_video(bool enabled) {
    shared_->enabled = enabled;
    auto accepted = shared_->locked([&] { return shared_->accepted; });
    if (accepted.empty()) co_return stream();
    co_return co_await negotiate(std::move(accepted));
}

cs::Result<std::shared_ptr<cs::FrameReceiver>> VideoSurface::frames() {
    auto frames = frames_->subscribe();
    shared_->keyframe = true;
    shared_->source_keyframe();
    return frames;
}

contracts::Awaitable<cs::Result<void>> VideoSurface::request_keyframe() {
    shared_->keyframe = true;
    co_return co_await inner_->request_keyframe();
}

contracts::Awaitable<cs::Result<void>> VideoSurface::input(cs::InputEvent event) {
    if (const auto* r = std::get_if<cs::input::Resize>(&event.input); r && r->width % 2 == 0 && r->height % 2 == 0 && frames_->receiver_count() > 0)
        if (auto wanted = shared_->locked([&] { return shared_->wanted; }); wanted && is_hardware(wanted->accel))
            shared_->warm(*wanted, {r->width, r->height});
    co_return co_await inner_->input(std::move(event));
}

contracts::Awaitable<cs::Result<cs::Document>> VideoSurface::document() { co_return co_await inner_->document(); }
contracts::Awaitable<cs::Result<cs::Bytes>> VideoSurface::screenshot() { co_return co_await inner_->screenshot(); }

contracts::Awaitable<cs::Result<std::optional<cs::StreamInfo>>> VideoSurface::negotiate(std::vector<cs::Encoding> accepted) {
    std::optional<EncoderInfo> chosen;
    if (shared_->enabled) chosen = shared_->live->choose(accepted);
    cs::StreamInfo stream;
    if (chosen) {
        stream = stream_info(*chosen);
    } else {
        std::optional<cs::Encoding> enc;
        if (auto inner = inner_->stream()) enc = inner->encoding;
        if (!enc) enc = shared_->locked([&]() -> std::optional<cs::Encoding> {
            if (shared_->stream && shared_->stream->encoder == SOURCE) return shared_->stream->encoding;
            return std::nullopt;
        });
        stream = source_stream(enc.value_or(cs::Encoding::Rgba));
    }
    shared_->locked([&] {
        shared_->accepted = std::move(accepted);
        shared_->wanted = std::move(chosen);
        shared_->stream = stream;
    });
    if (auto r = co_await request_keyframe(); !r) co_return std::unexpected(r.error());
    co_return std::optional<cs::StreamInfo>(std::move(stream));
}

std::optional<cs::StreamInfo> VideoSurface::stream() const {
    std::lock_guard lock(shared_->mutex);
    return shared_->stream;
}

} // namespace loa::surfaces::video
