/*
 * WPortal - WebRTC Native Core C-ABI Bridge
 *
 * Pure C ABI shared library interface isolating upstream Chromium/WebRTC C++
 * internals, STL/CRT types, and embedded third-party libraries (BoringSSL,
 * libvpx, Opus, Abseil) behind a stable set of `wp_rtc_*` entry points.
 *
 * Copyright (c) 2026 WPortal Contributors. Licensed under BSD-3-Clause.
 */

#ifndef WPORTAL_WEBRTC_BRIDGE_H
#define WPORTAL_WEBRTC_BRIDGE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && !defined(WP_RTC_BRIDGE_STATIC)
  #if defined(WP_BUILDING_RTC_BRIDGE_DLL)
    #define WP_RTC_BRIDGE_API __declspec(dllexport)
  #else
    #define WP_RTC_BRIDGE_API __declspec(dllimport)
  #endif
#elif (defined(__GNUC__) || defined(__clang__)) && defined(WP_BUILDING_RTC_BRIDGE_DLL)
  #define WP_RTC_BRIDGE_API __attribute__((visibility("default")))
#else
  #define WP_RTC_BRIDGE_API
#endif

typedef struct WPRtcEngineOpaque* WPRtcEngineHandle;

typedef struct {
    const char* uri;
    const char* username;
    const char* password;
} WPRtcIceServer;

typedef struct {
    void* user_data;

    void (*on_local_sdp)(void* user_data,
                         const char* session_id,
                         const char* sdp_type,
                         const char* sdp);

    void (*on_ice_candidate)(void* user_data,
                             const char* session_id,
                             const char* sdp_mid,
                             int sdp_mline_index,
                             const char* candidate);

    void (*on_connection_state)(void* user_data,
                                const char* session_id,
                                int state); /* 0=connecting, 1=connected, 2=disconnected, 3=failed */

    void (*on_encoded_h264_frame)(void* user_data,
                                  const char* session_id,
                                  const uint8_t* data,
                                  int size,
                                  int64_t pts_us,
                                  bool is_keyframe);

    void (*on_decoded_i420_frame)(void* user_data,
                                  const char* session_id,
                                  const uint8_t* y_plane, int y_stride,
                                  const uint8_t* u_plane, int u_stride,
                                  const uint8_t* v_plane, int v_stride,
                                  int width, int height,
                                  int64_t pts_us);

    void (*on_pcm_audio_frame)(void* user_data,
                               const char* session_id,
                               const int16_t* pcm_data,
                               int bits_per_sample,
                               int sample_rate,
                               int channels,
                               int num_frames);

    void (*on_data_channel_message)(void* user_data,
                                    const char* session_id,
                                    const uint8_t* data,
                                    int size,
                                    bool is_binary);

    /* Pusher (Sender) encoder feedback callbacks from WebRTC GCC / RTCP PLI */
    void (*on_encoder_rate_control)(void* user_data,
                                    const char* session_id,
                                    uint32_t target_bitrate_bps,
                                    double target_fps);

    void (*on_encoder_keyframe_request)(void* user_data,
                                        const char* session_id);
} WPRtcCallbacks;

/* Diagnostics / runtime build version string */
WP_RTC_BRIDGE_API const char*       wp_rtc_bridge_version(void);

WP_RTC_BRIDGE_API WPRtcEngineHandle wp_rtc_engine_create(const WPRtcCallbacks* callbacks);
WP_RTC_BRIDGE_API void              wp_rtc_engine_destroy(WPRtcEngineHandle engine);

WP_RTC_BRIDGE_API void              wp_rtc_engine_clear_ice_servers(WPRtcEngineHandle engine);
WP_RTC_BRIDGE_API void              wp_rtc_engine_add_ice_server(WPRtcEngineHandle engine,
                                                                 const WPRtcIceServer* server);
WP_RTC_BRIDGE_API void              wp_rtc_engine_set_force_relay(WPRtcEngineHandle engine,
                                                                  bool force_relay);

/* Receiver (Sink) session APIs */
WP_RTC_BRIDGE_API bool              wp_rtc_session_accept_offer(WPRtcEngineHandle engine,
                                                                const char* session_id,
                                                                const char* sdp_type,
                                                                const char* sdp);

/* Pusher (Sender) session APIs - pure upstream kNative H.264 passthrough & virtual ADM audio */
WP_RTC_BRIDGE_API bool              wp_rtc_pusher_create_offer(WPRtcEngineHandle engine,
                                                               const char* session_id);

WP_RTC_BRIDGE_API bool              wp_rtc_pusher_accept_answer(WPRtcEngineHandle engine,
                                                                const char* session_id,
                                                                const char* sdp_type,
                                                                const char* sdp);

WP_RTC_BRIDGE_API bool              wp_rtc_pusher_push_h264_frame(WPRtcEngineHandle engine,
                                                                  const char* session_id,
                                                                  const uint8_t* data,
                                                                  int size,
                                                                  int width,
                                                                  int height,
                                                                  int rotation_degrees,
                                                                  bool reverse_control_supported,
                                                                  bool is_keyframe,
                                                                  int64_t pts_ms);

WP_RTC_BRIDGE_API bool              wp_rtc_pusher_push_pcm_audio(WPRtcEngineHandle engine,
                                                                 const char* session_id,
                                                                 const uint8_t* pcm_data,
                                                                 int size_bytes,
                                                                 int sample_rate,
                                                                 int channels,
                                                                 int bits_per_sample);

/* Common session APIs */
WP_RTC_BRIDGE_API bool              wp_rtc_session_add_ice_candidate(WPRtcEngineHandle engine,
                                                                     const char* session_id,
                                                                     const char* sdp_mid,
                                                                     int sdp_mline_index,
                                                                     const char* candidate);

WP_RTC_BRIDGE_API bool              wp_rtc_session_request_keyframe(WPRtcEngineHandle engine,
                                                                    const char* session_id);

WP_RTC_BRIDGE_API bool              wp_rtc_session_set_video_rotation(WPRtcEngineHandle engine,
                                                                       const char* session_id,
                                                                       int rotation_degrees);

WP_RTC_BRIDGE_API bool              wp_rtc_session_send_data(WPRtcEngineHandle engine,
                                                             const char* session_id,
                                                             const uint8_t* data,
                                                             int size,
                                                             bool is_binary);

WP_RTC_BRIDGE_API void              wp_rtc_session_close(WPRtcEngineHandle engine,
                                                         const char* session_id);

#ifdef __cplusplus
}
#endif

#endif /* WPORTAL_WEBRTC_BRIDGE_H */
