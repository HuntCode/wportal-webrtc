/*
 * WPortal - WebRTC Native Core C-ABI Bridge Implementation
 *
 * Built against 100% unpatched upstream Chromium/WebRTC (M132 / branch-heads/6834+):
 *   - Virtual full-duplex AudioDeviceModule driving webrtc::AudioTransport directly
 *     (no OS audio device access, no internal ADM dependencies)
 *   - Zero-copy H.264 passthrough via standard VideoFrameBuffer::Type::kNative +
 *     EncoderInfo::supports_native_handle = true
 *   - VP8 / VP9 software decode adapters on all platforms
 *   - Per-engine isolated encoder callback hub and weak_ptr SDP observer proxies
 *
 * Copyright (c) 2026 WPortal Contributors. Licensed under BSD-3-Clause.
 */

#include "wp_webrtc_bridge.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "api/array_view.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/audio_options.h"
#include "api/create_peerconnection_factory.h"
#include "api/environment/environment.h"
#include "api/make_ref_counted.h"
#include "api/media_stream_interface.h"
#include "api/notifier.h"
#include "api/peer_connection_interface.h"
#include "api/video/color_space.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "api/video/video_frame_buffer.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_decoder.h"
#include "api/video_codecs/video_decoder_factory_template.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp8_adapter.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp9_adapter.h"
#include "api/video_codecs/video_encoder.h"
#include "api/video_codecs/video_encoder_factory.h"
#include "common_video/h264/h264_bitstream_parser.h"
#include "media/base/video_broadcaster.h"
#include "modules/audio_device/include/audio_device.h"
#include "modules/video_coding/include/video_codec_interface.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "rtc_base/logging.h"
#include "rtc_base/ssl_adapter.h"
#include "rtc_base/thread.h"
#include "rtc_base/time_utils.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#endif

#include <cstdio>

#ifndef WP_RTC_BRIDGE_VERSION
#define WP_RTC_BRIDGE_VERSION "wportal-webrtc-dev"
#endif

namespace {

bool isEnvFlagTruthy(const char* name) {
    const char* v = std::getenv(name);
    if (!v) return false;
    return std::strcmp(v, "1") == 0 || std::strcmp(v, "true") == 0 || std::strcmp(v, "TRUE") == 0;
}

bool isTraceEnabled() {
    static const bool enabled =
        isEnvFlagTruthy("WP_WEBRTC_TRACE") || isEnvFlagTruthy("WP_WEBRTC_DEBUG_LOG");
    return enabled;
}

// ============================================================================
// 1. WPVirtualAudioDeviceModule
//    Pure upstream webrtc::AudioDeviceModule that drives AudioTransport directly:
//    - Playout: ticks NeedMorePlayData every 10ms (48kHz stereo) so NetEq + Opus
//      decode runs and delivers PCM to AudioTrackSinkInterface::OnData.
//    - Recording: pushes 10ms PCM frames from wp_rtc_pusher_push_pcm_audio into
//      AudioTransport::RecordedDataIsAvailable -> Opus encode -> RTP.
// ============================================================================
class WPVirtualAudioDeviceModule : public webrtc::AudioDeviceModule {
public:
    WPVirtualAudioDeviceModule() = default;

    ~WPVirtualAudioDeviceModule() override {
        ShutdownPlayoutThread();
    }

    int32_t ActiveAudioLayer(AudioLayer* audioLayer) const override {
        if (audioLayer) *audioLayer = kDummyAudio;
        return 0;
    }

    int32_t RegisterAudioCallback(webrtc::AudioTransport* audioCallback) override {
        std::lock_guard<std::mutex> lk(transport_mutex_);
        audio_transport_ = audioCallback;
        return 0;
    }

    int32_t Init() override {
        initialized_.store(true);
        return 0;
    }

    int32_t Terminate() override {
        playing_.store(false);
        recording_.store(false);
        initialized_.store(false);
        return 0;
    }

    bool Initialized() const override { return initialized_.load(); }

    int16_t PlayoutDevices() override { return 1; }
    int16_t RecordingDevices() override { return 1; }

    int32_t PlayoutDeviceName(uint16_t,
                              char name[webrtc::kAdmMaxDeviceNameSize],
                              char guid[webrtc::kAdmMaxGuidSize]) override {
        if (name) {
            std::strncpy(name, "WPortal Virtual Playout", webrtc::kAdmMaxDeviceNameSize - 1);
            name[webrtc::kAdmMaxDeviceNameSize - 1] = '\0';
        }
        if (guid) guid[0] = '\0';
        return 0;
    }

    int32_t RecordingDeviceName(uint16_t,
                                char name[webrtc::kAdmMaxDeviceNameSize],
                                char guid[webrtc::kAdmMaxGuidSize]) override {
        if (name) {
            std::strncpy(name, "WPortal Virtual Recording", webrtc::kAdmMaxDeviceNameSize - 1);
            name[webrtc::kAdmMaxDeviceNameSize - 1] = '\0';
        }
        if (guid) guid[0] = '\0';
        return 0;
    }

    int32_t SetPlayoutDevice(uint16_t) override { return 0; }
    int32_t SetPlayoutDevice(WindowsDeviceType) override { return 0; }
    int32_t SetRecordingDevice(uint16_t) override { return 0; }
    int32_t SetRecordingDevice(WindowsDeviceType) override { return 0; }

    int32_t PlayoutIsAvailable(bool* available) override {
        if (available) *available = true;
        return 0;
    }
    int32_t InitPlayout() override {
        playout_initialized_.store(true);
        return 0;
    }
    bool PlayoutIsInitialized() const override { return playout_initialized_.load(); }

    int32_t RecordingIsAvailable(bool* available) override {
        if (available) *available = true;
        return 0;
    }
    int32_t InitRecording() override {
        recording_initialized_.store(true);
        return 0;
    }
    bool RecordingIsInitialized() const override { return recording_initialized_.load(); }

    int32_t StartPlayout() override {
        playing_.store(true);
        std::lock_guard<std::mutex> lk(thread_mutex_);
        if (!thread_running_.exchange(true)) {
            playout_thread_ = std::thread([this]() {
                constexpr size_t kSampleRate = 48000;
                constexpr size_t kChannels = 2;
                constexpr size_t kFramesIn10Ms = kSampleRate / 100;  // 480 frames
                constexpr size_t kBytesPerFrame = sizeof(int16_t) * kChannels;
                int16_t pcm_buf[kFramesIn10Ms * kChannels] = {};
                auto next_tick = std::chrono::steady_clock::now();

                while (thread_running_.load()) {
                    next_tick += std::chrono::milliseconds(10);
                    if (playing_.load()) {
                        std::lock_guard<std::mutex> tlk(transport_mutex_);
                        if (audio_transport_ && playing_.load()) {
                            size_t n_samples_out = 0;
                            int64_t elapsed_ms = -1;
                            int64_t ntp_ms = -1;
                            audio_transport_->NeedMorePlayData(
                                kFramesIn10Ms,
                                kBytesPerFrame,
                                kChannels,
                                static_cast<uint32_t>(kSampleRate),
                                pcm_buf,
                                n_samples_out,
                                &elapsed_ms,
                                &ntp_ms);
                        }
                    }
                    auto now = std::chrono::steady_clock::now();
                    if (next_tick > now) {
                        std::this_thread::sleep_until(next_tick);
                    } else if (now - next_tick > std::chrono::milliseconds(30)) {
                        next_tick = now;
                    }
                }
            });
        }
        return 0;
    }

    int32_t StopPlayout() override {
        // Non-blocking atomic toggle to prevent AB-BA deadlock when worker_thread
        // calls StopPlayout() while holding AudioState/AudioTransport locks.
        playing_.store(false);
        return 0;
    }

    bool Playing() const override { return playing_.load(); }

    int32_t StartRecording() override {
        recording_.store(true);
        return 0;
    }

    int32_t StopRecording() override {
        recording_.store(false);
        return 0;
    }

    bool Recording() const override { return recording_.load(); }

    void ShutdownPlayoutThread() {
        playing_.store(false);
        recording_.store(false);
        thread_running_.store(false);
        std::thread t;
        {
            std::lock_guard<std::mutex> lk(thread_mutex_);
            if (playout_thread_.joinable()) {
                t = std::move(playout_thread_);
            }
        }
        if (t.joinable()) {
            t.join();
        }
    }

    bool pushRecordedPcm10Ms(const void* pcm_data,
                             size_t samples_per_channel,
                             int sample_rate,
                             int channels,
                             int bytes_per_sample) {
        if (!recording_.load() || !pcm_data || samples_per_channel == 0 ||
            sample_rate <= 0 || channels <= 0 || bytes_per_sample <= 0) {
            return false;
        }
        std::lock_guard<std::mutex> lk(transport_mutex_);
        if (!audio_transport_ || !recording_.load()) {
            return false;
        }
        uint32_t new_mic_level = 0;
        const size_t bytes_per_frame =
            static_cast<size_t>(bytes_per_sample) * static_cast<size_t>(channels);
        audio_transport_->RecordedDataIsAvailable(
            pcm_data,
            samples_per_channel,
            bytes_per_frame,
            static_cast<size_t>(channels),
            static_cast<uint32_t>(sample_rate),
            0,      // totalDelayMS
            0,      // clockDrift
            0,      // currentMicLevel
            false,  // keyPressed
            new_mic_level);
        return true;
    }

    int32_t InitSpeaker() override { return 0; }
    bool SpeakerIsInitialized() const override { return true; }
    int32_t InitMicrophone() override { return 0; }
    bool MicrophoneIsInitialized() const override { return true; }

    int32_t SpeakerVolumeIsAvailable(bool* available) override { if (available) *available = true; return 0; }
    int32_t SetSpeakerVolume(uint32_t) override { return 0; }
    int32_t SpeakerVolume(uint32_t* volume) const override { if (volume) *volume = 100; return 0; }
    int32_t MaxSpeakerVolume(uint32_t* maxVolume) const override { if (maxVolume) *maxVolume = 100; return 0; }
    int32_t MinSpeakerVolume(uint32_t* minVolume) const override { if (minVolume) *minVolume = 0; return 0; }

    int32_t MicrophoneVolumeIsAvailable(bool* available) override { if (available) *available = false; return 0; }
    int32_t SetMicrophoneVolume(uint32_t) override { return 0; }
    int32_t MicrophoneVolume(uint32_t* volume) const override { if (volume) *volume = 100; return 0; }
    int32_t MaxMicrophoneVolume(uint32_t* maxVolume) const override { if (maxVolume) *maxVolume = 100; return 0; }
    int32_t MinMicrophoneVolume(uint32_t* minVolume) const override { if (minVolume) *minVolume = 0; return 0; }

    int32_t SpeakerMuteIsAvailable(bool* available) override { if (available) *available = true; return 0; }
    int32_t SetSpeakerMute(bool) override { return 0; }
    int32_t SpeakerMute(bool* enabled) const override { if (enabled) *enabled = false; return 0; }

    int32_t MicrophoneMuteIsAvailable(bool* available) override { if (available) *available = true; return 0; }
    int32_t SetMicrophoneMute(bool) override { return 0; }
    int32_t MicrophoneMute(bool* enabled) const override { if (enabled) *enabled = false; return 0; }

    int32_t StereoPlayoutIsAvailable(bool* available) const override { if (available) *available = true; return 0; }
    int32_t SetStereoPlayout(bool) override { return 0; }
    int32_t StereoPlayout(bool* enabled) const override { if (enabled) *enabled = true; return 0; }
    int32_t StereoRecordingIsAvailable(bool* available) const override { if (available) *available = true; return 0; }
    int32_t SetStereoRecording(bool) override { return 0; }
    int32_t StereoRecording(bool* enabled) const override { if (enabled) *enabled = true; return 0; }

    int32_t PlayoutDelay(uint16_t* delayMS) const override { if (delayMS) *delayMS = 10; return 0; }
    bool BuiltInAECIsAvailable() const override { return false; }
    bool BuiltInAGCIsAvailable() const override { return false; }
    bool BuiltInNSIsAvailable() const override { return false; }
    int32_t EnableBuiltInAEC(bool) override { return 0; }
    int32_t EnableBuiltInAGC(bool) override { return 0; }
    int32_t EnableBuiltInNS(bool) override { return 0; }

#if defined(WEBRTC_IOS)
    int GetPlayoutAudioParameters(webrtc::AudioParameters* params) const override {
        if (params) params->reset(48000, 2, 480);
        return 0;
    }
    int GetRecordAudioParameters(webrtc::AudioParameters* params) const override {
        if (params) params->reset(48000, 2, 480);
        return 0;
    }
#endif

private:
    std::mutex transport_mutex_;
    webrtc::AudioTransport* audio_transport_ = nullptr;
    std::atomic<bool> initialized_{false};
    std::atomic<bool> playout_initialized_{false};
    std::atomic<bool> recording_initialized_{false};
    std::atomic<bool> playing_{false};
    std::atomic<bool> recording_{false};
    std::atomic<bool> thread_running_{false};
    std::mutex thread_mutex_;
    std::thread playout_thread_;
};

// ============================================================================
// 2. Per-Engine Encoder Callback Hub (replaces global static callbacks)
// ============================================================================
struct EncoderCallbackHub {
    std::mutex mutex;
    WPRtcCallbacks callbacks{};
    bool active = true;

    void set(const WPRtcCallbacks& cbs) {
        std::lock_guard<std::mutex> lk(mutex);
        callbacks = cbs;
        active = true;
    }

    void invalidate() {
        std::lock_guard<std::mutex> lk(mutex);
        active = false;
        callbacks = {};
    }

    void notifyRateControl(const std::string& session_id,
                           uint32_t bitrate_bps,
                           double fps) {
        std::lock_guard<std::mutex> lk(mutex);
        if (active && callbacks.on_encoder_rate_control && !session_id.empty()) {
            callbacks.on_encoder_rate_control(
                callbacks.user_data, session_id.c_str(), bitrate_bps, fps);
        }
    }

    void notifyKeyframeRequest(const std::string& session_id) {
        std::lock_guard<std::mutex> lk(mutex);
        if (active && callbacks.on_encoder_keyframe_request && !session_id.empty()) {
            callbacks.on_encoder_keyframe_request(
                callbacks.user_data, session_id.c_str());
        }
    }
};

// ============================================================================
// 3. Standard RFC 6184 H.264 SDP Format List (no dependency on rtc_use_h264)
// ============================================================================
webrtc::SdpVideoFormat makeH264SdpFormat(const char* profile_level_id,
                                         const char* packetization_mode) {
    return webrtc::SdpVideoFormat(
        "H264",
        {
            {"level-asymmetry-allowed", "1"},
            {"packetization-mode", packetization_mode},
            {"profile-level-id", profile_level_id},
        });
}

std::vector<webrtc::SdpVideoFormat> supportedH264Formats() {
    return {
        makeH264SdpFormat("42e01f", "1"),  // Constrained Baseline 3.1
        makeH264SdpFormat("42e01f", "0"),
        makeH264SdpFormat("42001f", "1"),  // Baseline 3.1
        makeH264SdpFormat("42001f", "0"),
        makeH264SdpFormat("4d001f", "1"),  // Main 3.1
        makeH264SdpFormat("4d001f", "0"),
        makeH264SdpFormat("64001f", "1"),  // High 3.1
        makeH264SdpFormat("64001f", "0"),
        makeH264SdpFormat("f4001f", "1"),  // Predictive High 4:4:4 3.1
        makeH264SdpFormat("f4001f", "0"),
    };
}

// ============================================================================
// 4. WPVideoEncodedFrameBuffer (Pure Upstream Type::kNative)
//    Zero-copy H.264 Annex-B carrier for both Receiver passthrough decode and
//    Pusher passthrough encode.
// ============================================================================
class WPVideoEncodedFrameBuffer : public webrtc::VideoFrameBuffer {
public:
    WPVideoEncodedFrameBuffer(const uint8_t* data,
                              size_t size,
                              int width,
                              int height,
                              bool is_keyframe,
                              webrtc::VideoRotation rotation = webrtc::kVideoRotation_0,
                              std::string session_id = {})
        : data_(data, data + size)
        , width_(width > 0 ? width : 1920)
        , height_(height > 0 ? height : 1080)
        , is_keyframe_(is_keyframe)
        , rotation_(rotation)
        , session_id_(std::move(session_id)) {}

    ~WPVideoEncodedFrameBuffer() override = default;

    Type type() const override { return Type::kNative; }
    int width() const override { return width_; }
    int height() const override { return height_; }

    rtc::scoped_refptr<webrtc::I420BufferInterface> ToI420() override {
        return nullptr;
    }

    rtc::scoped_refptr<webrtc::VideoFrameBuffer> CropAndScale(
        int /*offset_x*/,
        int /*offset_y*/,
        int /*crop_width*/,
        int /*crop_height*/,
        int /*scaled_width*/,
        int /*scaled_height*/) override {
        return rtc::scoped_refptr<webrtc::VideoFrameBuffer>(this);
    }

    rtc::scoped_refptr<webrtc::VideoFrameBuffer> GetMappedFrameBuffer(
        rtc::ArrayView<Type> /*types*/) override {
        return nullptr;
    }

    const uint8_t* data() const { return data_.data(); }
    int size() const { return static_cast<int>(data_.size()); }
    bool isKeyFrame() const { return is_keyframe_; }
    webrtc::VideoRotation rotation() const { return rotation_; }
    const std::string& sessionId() const { return session_id_; }

private:
    std::vector<uint8_t> data_;
    int width_;
    int height_;
    bool is_keyframe_;
    webrtc::VideoRotation rotation_;
    std::string session_id_;
};

// ============================================================================
// 5. H.264 Passthrough Decoder & Factory Adapter
// ============================================================================
class WPH264PassthroughDecoder : public webrtc::VideoDecoder {
public:
    WPH264PassthroughDecoder() = default;
    ~WPH264PassthroughDecoder() override = default;

    bool Configure(const Settings& settings) override {
        if (settings.codec_type() != webrtc::kVideoCodecH264) return false;
        const auto& res = settings.max_render_resolution();
        if (res.Valid()) {
            width_ = res.Width();
            height_ = res.Height();
        }
        if (isTraceEnabled()) {
            std::fprintf(stderr, "[wp_bridge] Decoder::Configure H264 %dx%d\n", width_, height_);
            std::fflush(stderr);
        }
        return true;
    }

    int32_t Release() override {
        callback_ = nullptr;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t RegisterDecodeCompleteCallback(webrtc::DecodedImageCallback* callback) override {
        callback_ = callback;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Decode(const webrtc::EncodedImage& input_image,
                   int64_t /*render_time_ms*/) override {
        if (!callback_ || !input_image.data() || input_image.size() == 0) {
            return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        }

        bitstream_parser_.ParseBitstream(
            rtc::MakeArrayView(input_image.data(), input_image.size()));
        auto qp = bitstream_parser_.GetLastSliceQp();
        std::optional<uint8_t> qp_u8;
        if (qp.has_value() && *qp >= 0 && *qp <= 255) {
            qp_u8 = static_cast<uint8_t>(*qp);
        }

        const int w = input_image._encodedWidth > 0
                          ? static_cast<int>(input_image._encodedWidth)
                          : width_;
        const int h = input_image._encodedHeight > 0
                          ? static_cast<int>(input_image._encodedHeight)
                          : height_;
        const bool is_key = (input_image._frameType == webrtc::VideoFrameType::kVideoFrameKey);

        auto buf = rtc::make_ref_counted<WPVideoEncodedFrameBuffer>(
            input_image.data(), input_image.size(), w, h, is_key, input_image.rotation());

        auto builder = webrtc::VideoFrame::Builder()
                           .set_video_frame_buffer(buf)
                           .set_rtp_timestamp(input_image.RtpTimestamp())
                           .set_rotation(input_image.rotation());
        if (input_image.ColorSpace()) {
            builder.set_color_space(*input_image.ColorSpace());
        }
        webrtc::VideoFrame encoded_frame = builder.build();
        if (isTraceEnabled() && decode_trace_count_++ < 3) {
            std::fprintf(stderr, "[wp_bridge] Decoder::Decode size=%zu %dx%d key=%d\n",
                         input_image.size(), w, h, is_key ? 1 : 0);
            std::fflush(stderr);
        }
        callback_->Decoded(encoded_frame, std::nullopt, qp_u8);
        return WEBRTC_VIDEO_CODEC_OK;
    }

    DecoderInfo GetDecoderInfo() const override {
        DecoderInfo info;
        info.implementation_name = "WPortalH264Passthrough";
        info.is_hardware_accelerated = true;
        return info;
    }

private:
    webrtc::DecodedImageCallback* callback_ = nullptr;
    webrtc::H264BitstreamParser bitstream_parser_;
    int width_ = 1920;
    int height_ = 1080;
    int decode_trace_count_ = 0;
};

struct WPH264DecoderTemplateAdapter {
    static std::vector<webrtc::SdpVideoFormat> SupportedFormats() {
        return supportedH264Formats();
    }

    static std::unique_ptr<webrtc::VideoDecoder> CreateDecoder(
        const webrtc::Environment& /*env*/,
        const webrtc::SdpVideoFormat& /*format*/) {
        return std::make_unique<WPH264PassthroughDecoder>();
    }
};

// ============================================================================
// 6. H.264 Passthrough Encoder & Per-Engine Factory
// ============================================================================
class WPH264PassthroughEncoder : public webrtc::VideoEncoder {
public:
    explicit WPH264PassthroughEncoder(std::shared_ptr<EncoderCallbackHub> hub)
        : hub_(std::move(hub)) {}

    ~WPH264PassthroughEncoder() override = default;

    int32_t InitEncode(const webrtc::VideoCodec* inst, const Settings&) override {
        if (!inst || inst->codecType != webrtc::kVideoCodecH264) {
            return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
        }
        codec_ = *inst;
        if (isTraceEnabled()) {
            std::fprintf(stderr, "[wp_bridge] Encoder::InitEncode H264 %ux%u startBitrate=%u\n",
                         inst->width, inst->height, inst->startBitrate);
            std::fflush(stderr);
        }
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t Release() override {
        callback_ = nullptr;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    int32_t RegisterEncodeCompleteCallback(webrtc::EncodedImageCallback* cb) override {
        callback_ = cb;
        return WEBRTC_VIDEO_CODEC_OK;
    }

    void SetRates(const RateControlParameters& parameters) override {
        if (parameters.framerate_fps < 1.0) return;
        if (hub_ && !session_id_.empty()) {
            hub_->notifyRateControl(
                session_id_, parameters.bitrate.get_sum_bps(), parameters.framerate_fps);
        }
    }

    int32_t Encode(const webrtc::VideoFrame& input_frame,
                   const std::vector<webrtc::VideoFrameType>* frame_types) override {
        if (!callback_) {
            return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
        }

        bool force_keyframe = false;
        if (frame_types && !frame_types->empty()) {
            force_keyframe = ((*frame_types)[0] == webrtc::VideoFrameType::kVideoFrameKey);
        }

        auto vbuf = input_frame.video_frame_buffer();
        if (!vbuf || vbuf->type() != webrtc::VideoFrameBuffer::Type::kNative) {
            return WEBRTC_VIDEO_CODEC_ENCODER_FAILURE;
        }

        auto* enc_buf = static_cast<WPVideoEncodedFrameBuffer*>(vbuf.get());
        if (!enc_buf->sessionId().empty()) {
            session_id_ = enc_buf->sessionId();
        }

        if (force_keyframe && hub_ && !session_id_.empty()) {
            hub_->notifyKeyframeRequest(session_id_);
        }

        webrtc::EncodedImage encoded_image;
        encoded_image.SetEncodedData(
            webrtc::EncodedImageBuffer::Create(
                enc_buf->data(), static_cast<size_t>(enc_buf->size())));
        encoded_image._encodedWidth = static_cast<uint32_t>(enc_buf->width());
        encoded_image._encodedHeight = static_cast<uint32_t>(enc_buf->height());
        encoded_image.rotation_ = enc_buf->rotation();
        encoded_image.capture_time_ms_ = input_frame.render_time_ms();
        encoded_image.content_type_ = webrtc::VideoContentType::SCREENSHARE;

        const uint32_t rtp_ts = input_frame.rtp_timestamp() != 0
                                    ? input_frame.rtp_timestamp()
                                    : static_cast<uint32_t>((input_frame.timestamp_us() * 90) / 1000);
        encoded_image.SetRtpTimestamp(rtp_ts);

        const bool is_key = enc_buf->isKeyFrame() || force_keyframe;
        encoded_image.SetFrameType(is_key
                                       ? webrtc::VideoFrameType::kVideoFrameKey
                                       : webrtc::VideoFrameType::kVideoFrameDelta);

        bitstream_parser_.ParseBitstream(
            rtc::MakeArrayView(encoded_image.data(), encoded_image.size()));
        encoded_image.qp_ = bitstream_parser_.GetLastSliceQp().value_or(-1);
        encoded_image.SetSimulcastIndex(0);

        webrtc::CodecSpecificInfo codec_info;
        codec_info.codecType = webrtc::kVideoCodecH264;
        codec_info.codecSpecific.H264.packetization_mode =
            webrtc::H264PacketizationMode::NonInterleaved;
        codec_info.codecSpecific.H264.temporal_idx = webrtc::kNoTemporalIdx;
        codec_info.codecSpecific.H264.idr_frame = is_key;
        codec_info.codecSpecific.H264.base_layer_sync = false;

        const auto res = callback_->OnEncodedImage(encoded_image, &codec_info);
        if (isTraceEnabled() && encode_trace_count_++ < 3) {
            std::fprintf(stderr,
                         "[wp_bridge] Encoder::Encode size=%zu %ux%u key=%d qp=%d res=%d\n",
                         encoded_image.size(),
                         encoded_image._encodedWidth,
                         encoded_image._encodedHeight,
                         is_key ? 1 : 0,
                         encoded_image.qp_,
                         static_cast<int>(res.error));
            std::fflush(stderr);
        }
        return WEBRTC_VIDEO_CODEC_OK;
    }

    EncoderInfo GetEncoderInfo() const override {
        EncoderInfo info;
        info.supports_native_handle = true;
        info.implementation_name = "WPortalH264Passthrough";
        info.scaling_settings = VideoEncoder::ScalingSettings::kOff;
        info.is_hardware_accelerated = true;
        info.supports_simulcast = false;
        info.has_trusted_rate_controller = true;
        info.preferred_pixel_formats = {webrtc::VideoFrameBuffer::Type::kNative};
        return info;
    }

private:
    std::shared_ptr<EncoderCallbackHub> hub_;
    webrtc::EncodedImageCallback* callback_ = nullptr;
    webrtc::VideoCodec codec_{};
    webrtc::H264BitstreamParser bitstream_parser_;
    std::string session_id_;
    int encode_trace_count_ = 0;
};

class WPH264EncoderFactory : public webrtc::VideoEncoderFactory {
public:
    explicit WPH264EncoderFactory(std::shared_ptr<EncoderCallbackHub> hub)
        : hub_(std::move(hub)) {}

    std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const override {
        return supportedH264Formats();
    }

    std::unique_ptr<webrtc::VideoEncoder> Create(
        const webrtc::Environment& /*env*/,
        const webrtc::SdpVideoFormat& /*format*/) override {
        return std::make_unique<WPH264PassthroughEncoder>(hub_);
    }

private:
    std::shared_ptr<EncoderCallbackHub> hub_;
};

// ============================================================================
// 7. Pusher Video Capturer & Public VideoTrackSourceInterface Wrapper
// ============================================================================
class WPPusherVideoCapturer : public rtc::VideoSourceInterface<webrtc::VideoFrame> {
public:
    explicit WPPusherVideoCapturer(std::string session_id)
        : session_id_(std::move(session_id)) {}
    ~WPPusherVideoCapturer() override = default;

    void AddOrUpdateSink(rtc::VideoSinkInterface<webrtc::VideoFrame>* sink,
                         const rtc::VideoSinkWants& wants) override {
        broadcaster_.AddOrUpdateSink(sink, wants);
    }

    void RemoveSink(rtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override {
        broadcaster_.RemoveSink(sink);
    }

    void pushEncodedFrame(const uint8_t* data,
                          int size,
                          int width,
                          int height,
                          int rotation_degrees,
                          bool is_keyframe,
                          int64_t pts_ms) {
        if (!data || size <= 0) return;
        webrtc::VideoRotation rotation = webrtc::kVideoRotation_0;
        switch (rotation_degrees) {
            case 90:  rotation = webrtc::kVideoRotation_90; break;
            case 180: rotation = webrtc::kVideoRotation_180; break;
            case 270: rotation = webrtc::kVideoRotation_270; break;
            default: break;
        }
        auto buf = rtc::make_ref_counted<WPVideoEncodedFrameBuffer>(
            data, static_cast<size_t>(size), width, height, is_keyframe, rotation, session_id_);
        int64_t ts_us = 0;
        {
            std::lock_guard<std::mutex> lk(ts_mutex_);
            const int64_t now_us = rtc::TimeMicros();
            ts_us = now_us;
            if (pts_ms > 0) {
                const int64_t raw_us = pts_ms * 1000;
                if (!has_pts_offset_) {
                    pts_offset_us_ = now_us - raw_us;
                    has_pts_offset_ = true;
                }
                ts_us = raw_us + pts_offset_us_;
            }
            if (ts_us <= last_ts_us_) {
                ts_us = last_ts_us_ + 1000;
            }
            last_ts_us_ = ts_us;
        }
        webrtc::VideoFrame frame = webrtc::VideoFrame::Builder()
                                       .set_video_frame_buffer(buf)
                                       .set_timestamp_us(ts_us)
                                       .set_rotation(rotation)
                                       .build();
        if (isTraceEnabled() && push_trace_count_++ < 3) {
            std::fprintf(stderr,
                         "[wp_bridge] Capturer::pushEncodedFrame size=%d %dx%d key=%d wanted=%d\n",
                         size, width, height, is_keyframe ? 1 : 0,
                         broadcaster_.frame_wanted() ? 1 : 0);
            std::fflush(stderr);
        }
        broadcaster_.OnFrame(frame);
    }

private:
    std::string session_id_;
    rtc::VideoBroadcaster broadcaster_;
    std::mutex ts_mutex_;
    bool has_pts_offset_ = false;
    int64_t pts_offset_us_ = 0;
    int64_t last_ts_us_ = 0;
    int push_trace_count_ = 0;
};

class WPPusherTrackSource : public webrtc::Notifier<webrtc::VideoTrackSourceInterface> {
public:
    explicit WPPusherTrackSource(std::unique_ptr<WPPusherVideoCapturer> capturer)
        : capturer_(std::move(capturer)) {}

    SourceState state() const override { return kLive; }
    bool remote() const override { return false; }
    bool is_screencast() const override { return true; }
    std::optional<bool> needs_denoising() const override { return false; }
    bool GetStats(Stats*) override { return false; }
    bool SupportsEncodedOutput() const override { return false; }
    void GenerateKeyFrame() override {}
    void AddEncodedSink(rtc::VideoSinkInterface<webrtc::RecordableEncodedFrame>*) override {}
    void RemoveEncodedSink(rtc::VideoSinkInterface<webrtc::RecordableEncodedFrame>*) override {}

    void AddOrUpdateSink(rtc::VideoSinkInterface<webrtc::VideoFrame>* sink,
                         const rtc::VideoSinkWants& wants) override {
        capturer_->AddOrUpdateSink(sink, wants);
    }

    void RemoveSink(rtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override {
        capturer_->RemoveSink(sink);
    }

    WPPusherVideoCapturer* capturer() const { return capturer_.get(); }

private:
    std::unique_ptr<WPPusherVideoCapturer> capturer_;
};

// ============================================================================
// 8. Per-Client PeerSession & Lifetime-Safe Observer Proxies
// ============================================================================
class PeerSession : public std::enable_shared_from_this<PeerSession>,
                    public webrtc::PeerConnectionObserver,
                    public rtc::VideoSinkInterface<webrtc::VideoFrame>,
                    public webrtc::AudioTrackSinkInterface,
                    public webrtc::DataChannelObserver {
public:
    class CreateSdpObserverProxy : public webrtc::CreateSessionDescriptionObserver {
    public:
        static rtc::scoped_refptr<CreateSdpObserverProxy> Create(
            std::weak_ptr<PeerSession> session) {
            return rtc::make_ref_counted<CreateSdpObserverProxy>(std::move(session));
        }

        explicit CreateSdpObserverProxy(std::weak_ptr<PeerSession> session)
            : session_(std::move(session)) {}

        void OnSuccess(webrtc::SessionDescriptionInterface* desc) override {
            if (auto s = session_.lock()) {
                s->onLocalDescriptionCreated(desc);
            } else {
                delete desc;
            }
        }

        void OnFailure(webrtc::RTCError err) override {
            std::fprintf(stderr, "[wp_webrtc_bridge] CreateSessionDescription failed: %s\n", err.message());
            std::fflush(stderr);
        }

    private:
        std::weak_ptr<PeerSession> session_;
    };

    class SetRemoteDescObserverProxy : public webrtc::SetSessionDescriptionObserver {
    public:
        static rtc::scoped_refptr<SetRemoteDescObserverProxy> Create(
            std::weak_ptr<PeerSession> session) {
            return rtc::make_ref_counted<SetRemoteDescObserverProxy>(std::move(session));
        }

        explicit SetRemoteDescObserverProxy(std::weak_ptr<PeerSession> session)
            : session_(std::move(session)) {}

        void OnSuccess() override {
            if (auto s = session_.lock()) {
                s->onRemoteDescriptionApplied();
            }
        }

        void OnFailure(webrtc::RTCError err) override {
            std::fprintf(stderr, "[wp_webrtc_bridge] SetRemoteDescription failed: %s\n", err.message());
            std::fflush(stderr);
        }

    private:
        std::weak_ptr<PeerSession> session_;
    };

    class SetLocalDescObserverProxy : public webrtc::SetSessionDescriptionObserver {
    public:
        static rtc::scoped_refptr<SetLocalDescObserverProxy> Create(
            std::weak_ptr<PeerSession> session,
            std::string sdp_type,
            std::string sdp) {
            return rtc::make_ref_counted<SetLocalDescObserverProxy>(
                std::move(session), std::move(sdp_type), std::move(sdp));
        }

        SetLocalDescObserverProxy(std::weak_ptr<PeerSession> session,
                                  std::string sdp_type,
                                  std::string sdp)
            : session_(std::move(session))
            , sdp_type_(std::move(sdp_type))
            , sdp_(std::move(sdp)) {}

        void OnSuccess() override {
            if (auto s = session_.lock()) {
                s->onLocalDescriptionApplied(sdp_type_, sdp_);
            }
        }

        void OnFailure(webrtc::RTCError err) override {
            std::fprintf(stderr, "[wp_webrtc_bridge] SetLocalDescription failed: %s\n", err.message());
            std::fflush(stderr);
        }

    private:
        std::weak_ptr<PeerSession> session_;
        std::string sdp_type_;
        std::string sdp_;
    };

    PeerSession(const std::string& session_id,
                const WPRtcCallbacks& callbacks,
                rtc::scoped_refptr<WPVirtualAudioDeviceModule> adm)
        : session_id_(session_id)
        , callbacks_(callbacks)
        , adm_(std::move(adm)) {}

    ~PeerSession() override {
        close();
    }

    bool initAndAcceptOffer(webrtc::PeerConnectionFactoryInterface* factory,
                            const std::vector<webrtc::PeerConnectionInterface::IceServer>& ice_servers,
                            bool force_relay,
                            const std::string& sdp_type,
                            const std::string& sdp_str) {
        webrtc::PeerConnectionInterface::RTCConfiguration config;
        config.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
        config.continual_gathering_policy = webrtc::PeerConnectionInterface::GATHER_CONTINUALLY;
        config.ice_check_min_interval = 100;
        config.ice_connection_receiving_timeout = 15000;
        config.ice_backup_candidate_pair_ping_interval = 2000;
        config.enable_ice_renomination = true;
        config.stable_writable_connection_ping_interval_ms = 3000;
        config.audio_jitter_buffer_max_packets = 100;
        config.type = force_relay ? webrtc::PeerConnectionInterface::kRelay
                                  : webrtc::PeerConnectionInterface::kAll;
        config.servers = ice_servers;

        webrtc::PeerConnectionDependencies deps(this);
        auto res = factory->CreatePeerConnectionOrError(config, std::move(deps));
        if (!res.ok()) {
            return false;
        }
        pc_ = std::move(res.value());

        webrtc::RtpTransceiverInit recv_init;
        recv_init.direction = webrtc::RtpTransceiverDirection::kRecvOnly;
        pc_->AddTransceiver(cricket::MEDIA_TYPE_AUDIO, recv_init);
        pc_->AddTransceiver(cricket::MEDIA_TYPE_VIDEO, recv_init);

        auto type_opt = webrtc::SdpTypeFromString(sdp_type);
        if (!type_opt) type_opt = webrtc::SdpType::kOffer;

        webrtc::SdpParseError err;
        std::unique_ptr<webrtc::SessionDescriptionInterface> remote_desc =
            webrtc::CreateSessionDescription(*type_opt, sdp_str, &err);
        if (!remote_desc) {
            return false;
        }

        pc_->SetRemoteDescription(
            SetRemoteDescObserverProxy::Create(weak_from_this()).get(), remote_desc.release());

        webrtc::PeerConnectionInterface::RTCOfferAnswerOptions opts;
        pc_->CreateAnswer(CreateSdpObserverProxy::Create(weak_from_this()).get(), opts);
        return true;
    }

    bool initAndCreateOffer(webrtc::PeerConnectionFactoryInterface* factory,
                            const std::vector<webrtc::PeerConnectionInterface::IceServer>& ice_servers,
                            bool force_relay) {
        is_pusher_ = true;

        webrtc::PeerConnectionInterface::RTCConfiguration config;
        config.sdp_semantics = webrtc::SdpSemantics::kUnifiedPlan;
        config.continual_gathering_policy = webrtc::PeerConnectionInterface::GATHER_CONTINUALLY;
        config.ice_check_min_interval = 100;
        config.ice_connection_receiving_timeout = 15000;
        config.ice_backup_candidate_pair_ping_interval = 2000;
        config.enable_ice_renomination = true;
        config.stable_writable_connection_ping_interval_ms = 3000;
        config.ice_candidate_pool_size = 1;
        config.type = force_relay ? webrtc::PeerConnectionInterface::kRelay
                                  : webrtc::PeerConnectionInterface::kAll;
        config.servers = ice_servers;

        webrtc::PeerConnectionDependencies deps(this);
        auto res = factory->CreatePeerConnectionOrError(config, std::move(deps));
        if (!res.ok()) {
            return false;
        }
        pc_ = std::move(res.value());

        auto capturer = std::make_unique<WPPusherVideoCapturer>(session_id_);
        video_capturer_ = capturer.get();
        video_track_source_ = rtc::make_ref_counted<WPPusherTrackSource>(std::move(capturer));
        video_track_ = factory->CreateVideoTrack(video_track_source_, "videotrack");
        pc_->AddTrack(video_track_, {"videotrack"});

        cricket::AudioOptions audio_opts;
        audio_opts.echo_cancellation = false;
        audio_opts.auto_gain_control = false;
        audio_opts.noise_suppression = false;
        audio_opts.highpass_filter = false;
        audio_source_ = factory->CreateAudioSource(audio_opts);
        audio_track_ = factory->CreateAudioTrack("audiotrack", audio_source_.get());
        pc_->AddTrack(audio_track_, {"audiotrack"});

        webrtc::DataChannelInit dc_init;
        dc_init.ordered = true;
        auto dc_res = pc_->CreateDataChannelOrError("wportal_dc", &dc_init);
        if (dc_res.ok()) {
            std::lock_guard<std::mutex> lock(dc_mutex_);
            data_channel_ = dc_res.MoveValue();
            if (data_channel_) {
                data_channel_->RegisterObserver(this);
            }
        }

        webrtc::PeerConnectionInterface::RTCOfferAnswerOptions opts;
        pc_->CreateOffer(CreateSdpObserverProxy::Create(weak_from_this()).get(), opts);
        return true;
    }

    bool acceptAnswer(const std::string& sdp_type, const std::string& sdp_str) {
        if (!pc_ || closed_.load()) return false;
        auto type_opt = webrtc::SdpTypeFromString(sdp_type);
        if (!type_opt) type_opt = webrtc::SdpType::kAnswer;

        webrtc::SdpParseError err;
        std::unique_ptr<webrtc::SessionDescriptionInterface> remote_desc =
            webrtc::CreateSessionDescription(*type_opt, sdp_str, &err);
        if (!remote_desc) {
            return false;
        }
        pc_->SetRemoteDescription(
            SetRemoteDescObserverProxy::Create(weak_from_this()).get(), remote_desc.release());
        return true;
    }

    bool pushH264Frame(const uint8_t* data,
                       int size,
                       int width,
                       int height,
                       int rotation_degrees,
                       bool reverse_control_supported,
                       bool is_keyframe,
                       int64_t pts_ms) {
        if (!pc_ || closed_.load() || !ice_connected_.load() || !video_capturer_) return false;
        const int capability = reverse_control_supported ? 1 : 0;
        if (announced_reverse_control_supported_.load() != capability) {
            std::string msg = std::string("{\"type\":\"stream_capabilities\",\"reverseControl\":") +
                              (reverse_control_supported ? "true}" : "false}");
            if (sendData(reinterpret_cast<const uint8_t*>(msg.data()),
                         static_cast<int>(msg.size()), false)) {
                announced_reverse_control_supported_.store(capability);
            }
        }
        if (announced_video_rotation_degrees_.load() != rotation_degrees) {
            std::string msg = "{\"type\":\"video_rotation\",\"degrees\":" +
                              std::to_string(rotation_degrees) + "}";
            if (sendData(reinterpret_cast<const uint8_t*>(msg.data()),
                         static_cast<int>(msg.size()), false)) {
                announced_video_rotation_degrees_.store(rotation_degrees);
            }
        }
        video_capturer_->pushEncodedFrame(
            data, size, width, height, rotation_degrees, is_keyframe, pts_ms);
        return true;
    }

    bool pushPcmAudio(const uint8_t* pcm_data,
                      int size_bytes,
                      int sample_rate,
                      int channels,
                      int bits_per_sample) {
        if (!pc_ || closed_.load() || !ice_connected_.load() || !adm_ ||
            !pcm_data || size_bytes <= 0) {
            return false;
        }
        const int bytes_per_sample = bits_per_sample / 8;
        if (bytes_per_sample <= 0 || sample_rate <= 0 || channels <= 0) return false;

        const int samples_per_10ms = sample_rate / 100;
        const int ten_ms_bytes = samples_per_10ms * channels * bytes_per_sample;
        if (samples_per_10ms <= 0 || ten_ms_bytes <= 0) return false;

        std::lock_guard<std::mutex> lk(audio_buf_mutex_);
        audio_accumulator_.insert(audio_accumulator_.end(), pcm_data, pcm_data + size_bytes);

        size_t offset = 0;
        while (audio_accumulator_.size() - offset >= static_cast<size_t>(ten_ms_bytes)) {
            adm_->pushRecordedPcm10Ms(
                audio_accumulator_.data() + offset,
                static_cast<size_t>(samples_per_10ms),
                sample_rate,
                channels,
                bytes_per_sample);
            offset += static_cast<size_t>(ten_ms_bytes);
        }
        if (offset > 0) {
            audio_accumulator_.erase(
                audio_accumulator_.begin(),
                audio_accumulator_.begin() + static_cast<std::ptrdiff_t>(offset));
        }
        return true;
    }

    bool addIceCandidate(const std::string& sdp_mid,
                         int sdp_mline_index,
                         const std::string& candidate_str) {
        if (closed_.load()) return false;
        {
            std::lock_guard<std::mutex> lk(ice_cand_mutex_);
            if (!pc_ || !remote_desc_set_) {
                pending_remote_candidates_.push_back({sdp_mid, sdp_mline_index, candidate_str});
                return true;
            }
        }
        webrtc::SdpParseError err;
        std::unique_ptr<webrtc::IceCandidateInterface> cand(
            webrtc::CreateIceCandidate(sdp_mid, sdp_mline_index, candidate_str, &err));
        if (!cand) return false;
        return pc_->AddIceCandidate(cand.get());
    }

    void onRemoteDescriptionApplied() {
        if (closed_.load()) return;
        std::vector<PendingIceCandidate> to_flush;
        {
            std::lock_guard<std::mutex> lk(ice_cand_mutex_);
            remote_desc_set_ = true;
            to_flush.swap(pending_remote_candidates_);
        }
        if (!pc_) return;
        for (const auto& item : to_flush) {
            webrtc::SdpParseError err;
            std::unique_ptr<webrtc::IceCandidateInterface> cand(
                webrtc::CreateIceCandidate(item.sdp_mid, item.sdp_mline_index, item.candidate, &err));
            if (cand) {
                pc_->AddIceCandidate(cand.get());
            }
        }
    }

    bool requestKeyFrame() {
        if (!pc_ || closed_.load()) return false;
        auto receivers = pc_->GetReceivers();
        for (const auto& receiver : receivers) {
            if (receiver->media_type() == cricket::MediaType::MEDIA_TYPE_VIDEO) {
                auto track = receiver->track();
                if (track && track->kind() == webrtc::MediaStreamTrackInterface::kVideoKind) {
                    auto* video_track = static_cast<webrtc::VideoTrackInterface*>(track.get());
                    if (auto* source = video_track->GetSource()) {
                        source->GenerateKeyFrame();
                    }
                }
            }
        }
        return true;
    }

    bool setVideoRotation(int rotation_degrees) {
        if (rotation_degrees != 0 && rotation_degrees != 90 &&
            rotation_degrees != 180 && rotation_degrees != 270) {
            return false;
        }
        forced_video_rotation_degrees_.store(rotation_degrees);
        return true;
    }

    bool sendData(const uint8_t* data, int size, bool is_binary) {
        std::lock_guard<std::mutex> lock(dc_mutex_);
        if (!data_channel_ || data_channel_->state() != webrtc::DataChannelInterface::kOpen) {
            return false;
        }
        rtc::CopyOnWriteBuffer buf(data, static_cast<size_t>(size));
        webrtc::DataBuffer db(buf, is_binary);
        return data_channel_->Send(db);
    }

    void close() {
        if (closed_.exchange(true)) return;
        {
            std::lock_guard<std::mutex> lock(dc_mutex_);
            if (data_channel_) {
                data_channel_->UnregisterObserver();
                data_channel_->Close();
                data_channel_ = nullptr;
            }
        }
        {
            std::lock_guard<std::mutex> lock(remote_tracks_mutex_);
            for (auto& vt : remote_video_tracks_) {
                if (vt) vt->RemoveSink(this);
            }
            remote_video_tracks_.clear();
            for (auto& at : remote_audio_tracks_) {
                if (at) at->RemoveSink(this);
            }
            remote_audio_tracks_.clear();
        }
        if (pc_) {
            pc_->Close();
            pc_ = nullptr;
        }
        video_track_ = nullptr;
        video_track_source_ = nullptr;
        video_capturer_ = nullptr;
        audio_track_ = nullptr;
        audio_source_ = nullptr;
    }

    void onLocalDescriptionCreated(webrtc::SessionDescriptionInterface* desc) {
        if (closed_.load() || !pc_ || !desc) {
            delete desc;
            return;
        }
        std::string sdp;
        desc->ToString(&sdp);
        std::string type = webrtc::SdpTypeToString(desc->GetType());
        pc_->SetLocalDescription(
            SetLocalDescObserverProxy::Create(weak_from_this(), std::move(type), std::move(sdp)).get(),
            desc);
    }

    void onLocalDescriptionApplied(const std::string& type, const std::string& sdp) {
        if (closed_.load()) return;
        if (callbacks_.on_local_sdp) {
            callbacks_.on_local_sdp(
                callbacks_.user_data, session_id_.c_str(), type.c_str(), sdp.c_str());
        }
    }

    // PeerConnectionObserver
    void OnSignalingChange(webrtc::PeerConnectionInterface::SignalingState) override {}

    void OnDataChannel(rtc::scoped_refptr<webrtc::DataChannelInterface> dc) override {
        if (closed_.load()) return;
        std::lock_guard<std::mutex> lock(dc_mutex_);
        if (data_channel_) {
            data_channel_->UnregisterObserver();
        }
        data_channel_ = std::move(dc);
        if (data_channel_) {
            data_channel_->RegisterObserver(this);
        }
    }

    void OnIceGatheringChange(webrtc::PeerConnectionInterface::IceGatheringState) override {}

    void OnIceCandidate(const webrtc::IceCandidateInterface* candidate) override {
        if (closed_.load() || !candidate) return;
        std::string sdp;
        if (!candidate->ToString(&sdp)) return;
        if (callbacks_.on_ice_candidate) {
            callbacks_.on_ice_candidate(callbacks_.user_data,
                                        session_id_.c_str(),
                                        candidate->sdp_mid().c_str(),
                                        candidate->sdp_mline_index(),
                                        sdp.c_str());
        }
    }

    void OnIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState new_state) override {
        if (closed_.load() || !callbacks_.on_connection_state) return;
        int st = -1;
        switch (new_state) {
            case webrtc::PeerConnectionInterface::kIceConnectionChecking:
                st = 0;
                break;
            case webrtc::PeerConnectionInterface::kIceConnectionConnected:
            case webrtc::PeerConnectionInterface::kIceConnectionCompleted:
                ice_connected_.store(true);
                if (is_pusher_ && pc_) {
                    webrtc::BitrateSettings bitrate;
                    bitrate.min_bitrate_bps = 1'000'000;    // 1 Mbps
                    bitrate.start_bitrate_bps = 6'000'000;  // 6 Mbps
                    bitrate.max_bitrate_bps = 15'000'000;   // 15 Mbps
                    pc_->SetBitrate(bitrate);
                    if (callbacks_.on_encoder_keyframe_request) {
                        callbacks_.on_encoder_keyframe_request(
                            callbacks_.user_data, session_id_.c_str());
                    }
                }
                st = 1;
                break;
            case webrtc::PeerConnectionInterface::kIceConnectionDisconnected:
            case webrtc::PeerConnectionInterface::kIceConnectionClosed:
                ice_connected_.store(false);
                st = 2;
                break;
            case webrtc::PeerConnectionInterface::kIceConnectionFailed:
                ice_connected_.store(false);
                st = 3;
                break;
            default:
                break;
        }
        if (st >= 0) {
            callbacks_.on_connection_state(callbacks_.user_data, session_id_.c_str(), st);
        }
    }

    void OnAddTrack(rtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver,
                    const std::vector<rtc::scoped_refptr<webrtc::MediaStreamInterface>>&) override {
        if (closed_.load() || !receiver) return;
        auto track = receiver->track();
        if (!track) return;
        if (isTraceEnabled()) {
            std::fprintf(stderr, "[wp_bridge] PeerSession::OnAddTrack kind=%s\n", track->kind().c_str());
            std::fflush(stderr);
        }
        if (track->kind() == webrtc::MediaStreamTrackInterface::kVideoKind) {
            rtc::scoped_refptr<webrtc::VideoTrackInterface> video_track(
                static_cast<webrtc::VideoTrackInterface*>(track.get()));
            video_track->AddOrUpdateSink(this, rtc::VideoSinkWants());
            std::lock_guard<std::mutex> lock(remote_tracks_mutex_);
            remote_video_tracks_.push_back(std::move(video_track));
        } else if (track->kind() == webrtc::MediaStreamTrackInterface::kAudioKind) {
            rtc::scoped_refptr<webrtc::AudioTrackInterface> audio_track(
                static_cast<webrtc::AudioTrackInterface*>(track.get()));
            audio_track->AddSink(this);
            std::lock_guard<std::mutex> lock(remote_tracks_mutex_);
            remote_audio_tracks_.push_back(std::move(audio_track));
        }
    }

    // VideoSinkInterface<webrtc::VideoFrame>
    void OnFrame(const webrtc::VideoFrame& frame) override {
        if (closed_.load()) return;
        auto vbuf = frame.video_frame_buffer();
        if (!vbuf) return;

        const int64_t pts_us =
            frame.timestamp_us() > 0 ? frame.timestamp_us() : (frame.render_time_ms() * 1000);

        if (vbuf->type() == webrtc::VideoFrameBuffer::Type::kNative) {
            auto* enc = static_cast<WPVideoEncodedFrameBuffer*>(vbuf.get());
            if (callbacks_.on_encoded_h264_frame && enc->data() && enc->size() > 0) {
                callbacks_.on_encoded_h264_frame(
                    callbacks_.user_data,
                    session_id_.c_str(),
                    enc->data(),
                    enc->size(),
                    pts_us,
                    enc->isKeyFrame());
            }
        } else {
            rtc::scoped_refptr<webrtc::I420BufferInterface> i420 = vbuf->ToI420();
            webrtc::VideoRotation rotation = frame.rotation();
            if (rotation == webrtc::kVideoRotation_0) {
                switch (forced_video_rotation_degrees_.load()) {
                    case 90:  rotation = webrtc::kVideoRotation_90; break;
                    case 180: rotation = webrtc::kVideoRotation_180; break;
                    case 270: rotation = webrtc::kVideoRotation_270; break;
                    default: break;
                }
            }
            if (i420 && rotation != webrtc::kVideoRotation_0) {
                i420 = webrtc::I420Buffer::Rotate(*i420, rotation);
            }
            if (i420 && callbacks_.on_decoded_i420_frame) {
                callbacks_.on_decoded_i420_frame(
                    callbacks_.user_data,
                    session_id_.c_str(),
                    i420->DataY(), i420->StrideY(),
                    i420->DataU(), i420->StrideU(),
                    i420->DataV(), i420->StrideV(),
                    i420->width(), i420->height(),
                    pts_us);
            }
        }
    }

    // AudioTrackSinkInterface
    void OnData(const void* audio_data,
                int bits_per_sample,
                int sample_rate,
                size_t number_of_channels,
                size_t number_of_frames) override {
        if (closed_.load() || !audio_data || !callbacks_.on_pcm_audio_frame) return;
        callbacks_.on_pcm_audio_frame(
            callbacks_.user_data,
            session_id_.c_str(),
            static_cast<const int16_t*>(audio_data),
            bits_per_sample,
            sample_rate,
            static_cast<int>(number_of_channels),
            static_cast<int>(number_of_frames));
    }

    // DataChannelObserver
    void OnStateChange() override {}

    void OnMessage(const webrtc::DataBuffer& buffer) override {
        if (closed_.load() || !callbacks_.on_data_channel_message) return;
        callbacks_.on_data_channel_message(
            callbacks_.user_data,
            session_id_.c_str(),
            buffer.data.data(),
            static_cast<int>(buffer.data.size()),
            buffer.binary);
    }

private:
    std::string session_id_;
    WPRtcCallbacks callbacks_;
    rtc::scoped_refptr<WPVirtualAudioDeviceModule> adm_;
    std::atomic<bool> closed_{false};
    std::atomic<bool> ice_connected_{false};
    std::atomic<int> forced_video_rotation_degrees_{0};
    std::atomic<int> announced_video_rotation_degrees_{-1};
    std::atomic<int> announced_reverse_control_supported_{-1};
    bool is_pusher_ = false;
    rtc::scoped_refptr<webrtc::PeerConnectionInterface> pc_;
    WPPusherVideoCapturer* video_capturer_ = nullptr;
    rtc::scoped_refptr<WPPusherTrackSource> video_track_source_;
    rtc::scoped_refptr<webrtc::VideoTrackInterface> video_track_;
    rtc::scoped_refptr<webrtc::AudioSourceInterface> audio_source_;
    rtc::scoped_refptr<webrtc::AudioTrackInterface> audio_track_;
    std::mutex audio_buf_mutex_;
    std::vector<uint8_t> audio_accumulator_;
    struct PendingIceCandidate {
        std::string sdp_mid;
        int sdp_mline_index;
        std::string candidate;
    };
    std::mutex ice_cand_mutex_;
    bool remote_desc_set_ = false;
    std::vector<PendingIceCandidate> pending_remote_candidates_;
    std::mutex dc_mutex_;
    rtc::scoped_refptr<webrtc::DataChannelInterface> data_channel_;
    std::mutex remote_tracks_mutex_;
    std::vector<rtc::scoped_refptr<webrtc::VideoTrackInterface>> remote_video_tracks_;
    std::vector<rtc::scoped_refptr<webrtc::AudioTrackInterface>> remote_audio_tracks_;
};

}  // namespace

struct WPRtcEngineOpaque {
    WPRtcCallbacks callbacks{};
    std::shared_ptr<EncoderCallbackHub> encoder_hub;
    std::unique_ptr<rtc::Thread> network_thread;
    std::unique_ptr<rtc::Thread> worker_thread;
    std::unique_ptr<rtc::Thread> signaling_thread;
    rtc::scoped_refptr<WPVirtualAudioDeviceModule> adm;
    rtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory;

    std::mutex mutex;
    bool force_relay = false;
    std::vector<webrtc::PeerConnectionInterface::IceServer> ice_servers;
    std::unordered_map<std::string, std::shared_ptr<PeerSession>> sessions;
};

extern "C" {

WP_RTC_BRIDGE_API const char* wp_rtc_bridge_version(void) {
    return WP_RTC_BRIDGE_VERSION;
}

WP_RTC_BRIDGE_API WPRtcEngineHandle wp_rtc_engine_create(const WPRtcCallbacks* callbacks) {
    static std::once_flag s_runtime_init_once;
    std::call_once(s_runtime_init_once, []() {
#if defined(_WIN32)
        WSADATA wsa_data{};
        WSAStartup(MAKEWORD(2, 2), &wsa_data);
#endif
        rtc::InitializeSSL();
    });

    if (isEnvFlagTruthy("WP_WEBRTC_DEBUG_LOG")) {
        rtc::LogMessage::LogToDebug(rtc::LS_INFO);
        rtc::LogMessage::SetLogToStderr(true);
    }

    auto* eng = new WPRtcEngineOpaque();
    eng->force_relay = isEnvFlagTruthy("WP_WEBRTC_FORCE_RELAY");
    eng->encoder_hub = std::make_shared<EncoderCallbackHub>();
    if (callbacks) {
        eng->callbacks = *callbacks;
        eng->encoder_hub->set(*callbacks);
    }

    eng->network_thread = rtc::Thread::CreateWithSocketServer();
    eng->network_thread->SetName("wp_rtc_net", nullptr);
    eng->network_thread->Start();

    eng->worker_thread = rtc::Thread::Create();
    eng->worker_thread->SetName("wp_rtc_worker", nullptr);
    eng->worker_thread->Start();

    eng->signaling_thread = rtc::Thread::Create();
    eng->signaling_thread->SetName("wp_rtc_sig", nullptr);
    eng->signaling_thread->Start();

    eng->adm = rtc::make_ref_counted<WPVirtualAudioDeviceModule>();

    eng->factory = webrtc::CreatePeerConnectionFactory(
        eng->network_thread.get(),
        eng->worker_thread.get(),
        eng->signaling_thread.get(),
        eng->adm,
        webrtc::CreateBuiltinAudioEncoderFactory(),
        webrtc::CreateBuiltinAudioDecoderFactory(),
        std::make_unique<WPH264EncoderFactory>(eng->encoder_hub),
        std::make_unique<webrtc::VideoDecoderFactoryTemplate<
            WPH264DecoderTemplateAdapter,
            webrtc::LibvpxVp8DecoderTemplateAdapter,
            webrtc::LibvpxVp9DecoderTemplateAdapter>>(),
        nullptr,
        nullptr);

    if (!eng->factory) {
        eng->adm->ShutdownPlayoutThread();
        eng->adm = nullptr;
        if (eng->signaling_thread) eng->signaling_thread->Stop();
        if (eng->worker_thread) eng->worker_thread->Stop();
        if (eng->network_thread) eng->network_thread->Stop();
        delete eng;
        return nullptr;
    }

    return eng;
}

WP_RTC_BRIDGE_API void wp_rtc_engine_destroy(WPRtcEngineHandle engine) {
    if (!engine) return;
    if (engine->encoder_hub) {
        engine->encoder_hub->invalidate();
    }
    std::vector<std::shared_ptr<PeerSession>> to_close;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        for (auto& kv : engine->sessions) {
            if (kv.second) to_close.push_back(std::move(kv.second));
        }
        engine->sessions.clear();
    }
    for (auto& sess : to_close) {
        sess->close();
    }
    to_close.clear();
    if (engine->adm) {
        engine->adm->ShutdownPlayoutThread();
    }
    engine->factory = nullptr;
    engine->adm = nullptr;
    if (engine->signaling_thread) engine->signaling_thread->Stop();
    if (engine->worker_thread) engine->worker_thread->Stop();
    if (engine->network_thread) engine->network_thread->Stop();
    delete engine;
}

WP_RTC_BRIDGE_API void wp_rtc_engine_clear_ice_servers(WPRtcEngineHandle engine) {
    if (!engine) return;
    std::lock_guard<std::mutex> lock(engine->mutex);
    engine->ice_servers.clear();
}

WP_RTC_BRIDGE_API void wp_rtc_engine_add_ice_server(WPRtcEngineHandle engine,
                                                    const WPRtcIceServer* server) {
    if (!engine || !server || !server->uri) return;
    std::lock_guard<std::mutex> lock(engine->mutex);
    webrtc::PeerConnectionInterface::IceServer s;
    s.urls.push_back(server->uri);
    if (server->username) s.username = server->username;
    if (server->password) s.password = server->password;
    engine->ice_servers.push_back(std::move(s));
}

WP_RTC_BRIDGE_API void wp_rtc_engine_set_force_relay(WPRtcEngineHandle engine,
                                                     bool force_relay) {
    if (!engine) return;
    std::lock_guard<std::mutex> lock(engine->mutex);
    engine->force_relay = force_relay;
}

WP_RTC_BRIDGE_API bool wp_rtc_session_accept_offer(WPRtcEngineHandle engine,
                                                   const char* session_id,
                                                   const char* sdp_type,
                                                   const char* sdp) {
    if (!engine || !session_id || !sdp) return false;
    std::shared_ptr<PeerSession> old_sess;
    std::vector<webrtc::PeerConnectionInterface::IceServer> ice_copy;
    bool force_relay_copy = false;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it != engine->sessions.end()) {
            old_sess = std::move(it->second);
            engine->sessions.erase(it);
        }
        ice_copy = engine->ice_servers;
        force_relay_copy = engine->force_relay;
    }
    if (old_sess) {
        old_sess->close();
        old_sess.reset();
    }

    auto sess = std::make_shared<PeerSession>(session_id, engine->callbacks, engine->adm);
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        engine->sessions[session_id] = sess;
    }
    if (!sess->initAndAcceptOffer(engine->factory.get(),
                                  ice_copy,
                                  force_relay_copy,
                                  sdp_type ? sdp_type : "offer",
                                  sdp)) {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it != engine->sessions.end() && it->second == sess) {
            engine->sessions.erase(it);
        }
        return false;
    }
    return true;
}

WP_RTC_BRIDGE_API bool wp_rtc_pusher_create_offer(WPRtcEngineHandle engine,
                                                  const char* session_id) {
    if (!engine || !session_id) return false;
    std::shared_ptr<PeerSession> old_sess;
    std::vector<webrtc::PeerConnectionInterface::IceServer> ice_copy;
    bool force_relay_copy = false;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it != engine->sessions.end()) {
            old_sess = std::move(it->second);
            engine->sessions.erase(it);
        }
        ice_copy = engine->ice_servers;
        force_relay_copy = engine->force_relay;
    }
    if (old_sess) {
        old_sess->close();
        old_sess.reset();
    }

    auto sess = std::make_shared<PeerSession>(session_id, engine->callbacks, engine->adm);
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        engine->sessions[session_id] = sess;
    }
    if (!sess->initAndCreateOffer(engine->factory.get(), ice_copy, force_relay_copy)) {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it != engine->sessions.end() && it->second == sess) {
            engine->sessions.erase(it);
        }
        return false;
    }
    return true;
}

WP_RTC_BRIDGE_API bool wp_rtc_pusher_accept_answer(WPRtcEngineHandle engine,
                                                   const char* session_id,
                                                   const char* sdp_type,
                                                   const char* sdp) {
    if (!engine || !session_id || !sdp) return false;
    std::shared_ptr<PeerSession> sess;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it == engine->sessions.end() || !it->second) return false;
        sess = it->second;
    }
    return sess->acceptAnswer(sdp_type ? sdp_type : "answer", sdp);
}

WP_RTC_BRIDGE_API bool wp_rtc_pusher_push_h264_frame(WPRtcEngineHandle engine,
                                                     const char* session_id,
                                                     const uint8_t* data,
                                                     int size,
                                                     int width,
                                                     int height,
                                                     int rotation_degrees,
                                                     bool reverse_control_supported,
                                                     bool is_keyframe,
                                                     int64_t pts_ms) {
    if (!engine || !session_id || !data || size <= 0) return false;
    std::shared_ptr<PeerSession> sess;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it == engine->sessions.end() || !it->second) return false;
        sess = it->second;
    }
    return sess->pushH264Frame(
        data, size, width, height, rotation_degrees, reverse_control_supported,
        is_keyframe, pts_ms);
}

WP_RTC_BRIDGE_API bool wp_rtc_pusher_push_pcm_audio(WPRtcEngineHandle engine,
                                                    const char* session_id,
                                                    const uint8_t* pcm_data,
                                                    int size_bytes,
                                                    int sample_rate,
                                                    int channels,
                                                    int bits_per_sample) {
    if (!engine || !session_id || !pcm_data || size_bytes <= 0) return false;
    std::shared_ptr<PeerSession> sess;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it == engine->sessions.end() || !it->second) return false;
        sess = it->second;
    }
    return sess->pushPcmAudio(pcm_data, size_bytes, sample_rate, channels, bits_per_sample);
}

WP_RTC_BRIDGE_API bool wp_rtc_session_add_ice_candidate(WPRtcEngineHandle engine,
                                                        const char* session_id,
                                                        const char* sdp_mid,
                                                        int sdp_mline_index,
                                                        const char* candidate) {
    if (!engine || !session_id || !candidate) return false;
    std::shared_ptr<PeerSession> sess;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it == engine->sessions.end() || !it->second) return false;
        sess = it->second;
    }
    return sess->addIceCandidate(sdp_mid ? sdp_mid : "0", sdp_mline_index, candidate);
}

WP_RTC_BRIDGE_API bool wp_rtc_session_request_keyframe(WPRtcEngineHandle engine,
                                                       const char* session_id) {
    if (!engine || !session_id) return false;
    std::shared_ptr<PeerSession> sess;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it == engine->sessions.end() || !it->second) return false;
        sess = it->second;
    }
    return sess->requestKeyFrame();
}

WP_RTC_BRIDGE_API bool wp_rtc_session_set_video_rotation(WPRtcEngineHandle engine,
                                                         const char* session_id,
                                                         int rotation_degrees) {
    if (!engine || !session_id) return false;
    std::shared_ptr<PeerSession> sess;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it == engine->sessions.end() || !it->second) return false;
        sess = it->second;
    }
    return sess->setVideoRotation(rotation_degrees);
}

WP_RTC_BRIDGE_API bool wp_rtc_session_send_data(WPRtcEngineHandle engine,
                                                const char* session_id,
                                                const uint8_t* data,
                                                int size,
                                                bool is_binary) {
    if (!engine || !session_id || !data || size <= 0) return false;
    std::shared_ptr<PeerSession> sess;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it == engine->sessions.end() || !it->second) return false;
        sess = it->second;
    }
    return sess->sendData(data, size, is_binary);
}

WP_RTC_BRIDGE_API void wp_rtc_session_close(WPRtcEngineHandle engine,
                                            const char* session_id) {
    if (!engine || !session_id) return;
    std::shared_ptr<PeerSession> sess;
    {
        std::lock_guard<std::mutex> lock(engine->mutex);
        auto it = engine->sessions.find(session_id);
        if (it != engine->sessions.end()) {
            sess = std::move(it->second);
            engine->sessions.erase(it);
        }
    }
    if (sess) {
        sess->close();
    }
}

}  // extern "C"
