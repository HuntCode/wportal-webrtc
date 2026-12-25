/*
 * Pure C loopback smoke test for wp_webrtc_bridge shared library.
 * Compiled by the host compiler (MSVC /MD, GCC, Apple Clang) to prove ABI
 * compatibility, SDP/ICE negotiation, zero-copy H.264 passthrough, virtual ADM
 * PCM audio transport, DataChannel delivery, and deadlock-free teardown.
 *
 * Uses a thread-safe signaling queue pumped from main() so Peer A's
 * signaling_thread never synchronously blocks on Peer B's signaling_thread.
 */

#include "wp_webrtc_bridge.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION wp_mutex_t;
static void wp_mutex_init(wp_mutex_t* m) { InitializeCriticalSection(m); }
static void wp_mutex_lock(wp_mutex_t* m) { EnterCriticalSection(m); }
static void wp_mutex_unlock(wp_mutex_t* m) { LeaveCriticalSection(m); }
static void wp_mutex_destroy(wp_mutex_t* m) { DeleteCriticalSection(m); }
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <pthread.h>
#include <unistd.h>
typedef pthread_mutex_t wp_mutex_t;
static void wp_mutex_init(wp_mutex_t* m) { pthread_mutex_init(m, NULL); }
static void wp_mutex_lock(wp_mutex_t* m) { pthread_mutex_lock(m); }
static void wp_mutex_unlock(wp_mutex_t* m) { pthread_mutex_unlock(m); }
static void wp_mutex_destroy(wp_mutex_t* m) { pthread_mutex_destroy(m); }
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }
#endif

static char* dup_str(const char* s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char* copy = (char*)malloc(n);
    if (copy) memcpy(copy, s, n);
    return copy;
}

typedef enum {
    SIG_OFFER = 1,
    SIG_ANSWER = 2,
    SIG_ICE = 3
} SigKind;

typedef struct {
    SigKind kind;
    int to_receiver; /* 1 -> deliver to receiver, 0 -> deliver to pusher */
    char* sid;
    char* a; /* sdp_type or sdp_mid */
    char* b; /* sdp or candidate */
    int mline;
} SigMsg;

#define MAX_SIG_MSGS 256

typedef struct {
    wp_mutex_t mu;
    SigMsg items[MAX_SIG_MSGS];
    int head;
    int tail;
} SigQueue;

static SigQueue g_sig_q;

static void sig_queue_push(SigKind kind, int to_receiver, const char* sid,
                           const char* a, const char* b, int mline) {
    wp_mutex_lock(&g_sig_q.mu);
    int next = (g_sig_q.tail + 1) % MAX_SIG_MSGS;
    if (next != g_sig_q.head) {
        SigMsg* m = &g_sig_q.items[g_sig_q.tail];
        m->kind = kind;
        m->to_receiver = to_receiver;
        m->sid = dup_str(sid);
        m->a = dup_str(a);
        m->b = dup_str(b);
        m->mline = mline;
        g_sig_q.tail = next;
    }
    wp_mutex_unlock(&g_sig_q.mu);
}

static int sig_queue_pop(SigMsg* out) {
    int ok = 0;
    wp_mutex_lock(&g_sig_q.mu);
    if (g_sig_q.head != g_sig_q.tail) {
        *out = g_sig_q.items[g_sig_q.head];
        g_sig_q.head = (g_sig_q.head + 1) % MAX_SIG_MSGS;
        ok = 1;
    }
    wp_mutex_unlock(&g_sig_q.mu);
    return ok;
}

static void pump_signaling(WPRtcEngineHandle pusher, WPRtcEngineHandle receiver) {
    SigMsg msg;
    while (sig_queue_pop(&msg)) {
        if (msg.kind == SIG_OFFER) {
            printf("[main] deliver offer -> receiver (len=%zu)\n", msg.b ? strlen(msg.b) : 0);
            fflush(stdout);
            wp_rtc_session_accept_offer(receiver, msg.sid, msg.a, msg.b);
        } else if (msg.kind == SIG_ANSWER) {
            printf("[main] deliver answer -> pusher (len=%zu)\n", msg.b ? strlen(msg.b) : 0);
            fflush(stdout);
            wp_rtc_pusher_accept_answer(pusher, msg.sid, msg.a, msg.b);
        } else if (msg.kind == SIG_ICE) {
            WPRtcEngineHandle dst = msg.to_receiver ? receiver : pusher;
            wp_rtc_session_add_ice_candidate(dst, msg.sid, msg.a, msg.mline, msg.b);
        }
        free(msg.sid);
        free(msg.a);
        free(msg.b);
    }
}

typedef struct {
    const char* name;
    int is_pusher;
    volatile int connected;
    volatile int h264_frames;
    volatile int pcm_frames;
    volatile int dc_messages;
    volatile int ping_received;
} PeerCtx;

static void on_local_sdp(void* ud, const char* sid, const char* sdp_type, const char* sdp) {
    PeerCtx* ctx = (PeerCtx*)ud;
    printf("[%s] local SDP (%s), len=%zu\n", ctx->name, sdp_type, strlen(sdp));
    fflush(stdout);
    if (strcmp(sdp_type, "offer") == 0) {
        sig_queue_push(SIG_OFFER, 1, sid, sdp_type, sdp, 0);
    } else if (strcmp(sdp_type, "answer") == 0) {
        sig_queue_push(SIG_ANSWER, 0, sid, sdp_type, sdp, 0);
    }
}

static void on_ice_candidate(void* ud, const char* sid, const char* mid, int mline, const char* cand) {
    PeerCtx* ctx = (PeerCtx*)ud;
    sig_queue_push(SIG_ICE, ctx->is_pusher ? 1 : 0, sid, mid, cand, mline);
}

static void on_connection_state(void* ud, const char* sid, int state) {
    PeerCtx* ctx = (PeerCtx*)ud;
    (void)sid;
    printf("[%s] connection state -> %d\n", ctx->name, state);
    fflush(stdout);
    if (state == 1) {
        ctx->connected = 1;
    }
}

static void on_encoded_h264(void* ud, const char* sid, const uint8_t* data, int size, int64_t pts_us, bool is_key) {
    PeerCtx* ctx = (PeerCtx*)ud;
    (void)sid;
    (void)data;
    (void)pts_us;
    if (size > 0) {
        ctx->h264_frames++;
        if (ctx->h264_frames == 1) {
            printf("[%s] received first H.264 frame: size=%d key=%d\n", ctx->name, size, is_key ? 1 : 0);
            fflush(stdout);
        }
    }
}

static void on_pcm_audio(void* ud, const char* sid, const int16_t* pcm, int bits, int rate, int ch, int frames) {
    PeerCtx* ctx = (PeerCtx*)ud;
    (void)sid;
    (void)pcm;
    if (ctx->connected && frames > 0) {
        ctx->pcm_frames++;
        if (ctx->pcm_frames == 1) {
            printf("[%s] received first post-connect PCM audio frame: bits=%d rate=%d ch=%d frames=%d\n",
                   ctx->name, bits, rate, ch, frames);
            fflush(stdout);
        }
    }
}

static void on_dc_msg(void* ud, const char* sid, const uint8_t* data, int size, bool is_binary) {
    PeerCtx* ctx = (PeerCtx*)ud;
    (void)sid;
    (void)is_binary;
    ctx->dc_messages++;
    if (size == 12 && memcmp(data, "wportal-ping", 12) == 0) {
        ctx->ping_received = 1;
        printf("[%s] received DataChannel ping\n", ctx->name);
        fflush(stdout);
    }
}

/* Valid Annex-B H.264 SPS + PPS + IDR (Constrained Baseline 320x180, generated by libopenh264) */
static const uint8_t kSyntheticH264Idr[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x14, 0x8C, 0x68, 0x14, 0x19, 0x79, 0xF0, 0x10, 0x1E,
    0x11, 0x08, 0xD4, 0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80, 0x00, 0x00, 0x00, 0x01, 0x65,
    0xB8, 0x00, 0x04, 0x17, 0x88, 0xC5, 0x00, 0x01, 0x0F, 0x58, 0xE0, 0x00, 0x21, 0x21, 0x1C, 0x00,
    0x0D, 0xC4, 0x7B, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9, 0xC9,
    0xC9, 0xC9, 0xC9, 0xC9, 0xC9, 0xCD, 0x7B, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75,
    0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75,
    0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7,
    0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D,
    0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75,
    0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7,
    0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D,
    0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75,
    0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7,
    0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5D, 0x75, 0xD7, 0x5F, 0xC7, 0xFF, 0xE0,
    0xAC, 0x98, 0xA0, 0x00, 0x7F, 0x10, 0x00, 0x04, 0x02, 0x80, 0x00, 0x41, 0x25, 0x08, 0x20, 0x04,
    0x81, 0xC0, 0x04, 0x00, 0x86, 0x41, 0xC0, 0x04, 0x00, 0x86, 0x78, 0x81, 0x32, 0x20, 0x4C, 0xF6,
    0xAE, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6, 0xD6,
    0xD6, 0xD6, 0xD7
};

int main(void) {
    const char* ver = wp_rtc_bridge_version();
    if (!ver || strlen(ver) == 0) {
        fprintf(stderr, "[FAIL] wp_rtc_bridge_version() returned empty string\n");
        return 1;
    }
    printf("[INFO] wp_rtc_bridge_version: %s\n", ver);
    fflush(stdout);

    memset(&g_sig_q, 0, sizeof(g_sig_q));
    wp_mutex_init(&g_sig_q.mu);

    PeerCtx pusher_ctx;
    PeerCtx receiver_ctx;
    memset(&pusher_ctx, 0, sizeof(pusher_ctx));
    memset(&receiver_ctx, 0, sizeof(receiver_ctx));
    pusher_ctx.name = "pusher";
    pusher_ctx.is_pusher = 1;
    receiver_ctx.name = "receiver";
    receiver_ctx.is_pusher = 0;

    WPRtcCallbacks pusher_cbs;
    WPRtcCallbacks receiver_cbs;
    memset(&pusher_cbs, 0, sizeof(pusher_cbs));
    memset(&receiver_cbs, 0, sizeof(receiver_cbs));

    pusher_cbs.user_data = &pusher_ctx;
    pusher_cbs.on_local_sdp = on_local_sdp;
    pusher_cbs.on_ice_candidate = on_ice_candidate;
    pusher_cbs.on_connection_state = on_connection_state;
    pusher_cbs.on_data_channel_message = on_dc_msg;

    receiver_cbs.user_data = &receiver_ctx;
    receiver_cbs.on_local_sdp = on_local_sdp;
    receiver_cbs.on_ice_candidate = on_ice_candidate;
    receiver_cbs.on_connection_state = on_connection_state;
    receiver_cbs.on_encoded_h264_frame = on_encoded_h264;
    receiver_cbs.on_pcm_audio_frame = on_pcm_audio;
    receiver_cbs.on_data_channel_message = on_dc_msg;

    WPRtcEngineHandle pusher = wp_rtc_engine_create(&pusher_cbs);
    WPRtcEngineHandle receiver = wp_rtc_engine_create(&receiver_cbs);
    if (!pusher || !receiver) {
        fprintf(stderr, "[FAIL] wp_rtc_engine_create failed\n");
        return 2;
    }

    if (!wp_rtc_pusher_create_offer(pusher, "loopback")) {
        fprintf(stderr, "[FAIL] wp_rtc_pusher_create_offer failed\n");
        return 3;
    }

    int waited_ms = 0;
    while (waited_ms < 15000 && (!pusher_ctx.connected || !receiver_ctx.connected)) {
        pump_signaling(pusher, receiver);
        sleep_ms(20);
        waited_ms += 20;
    }
    pump_signaling(pusher, receiver);

    if (!pusher_ctx.connected || !receiver_ctx.connected) {
        fprintf(stderr, "[FAIL] ICE loopback timed out (pusher=%d, receiver=%d)\n",
                pusher_ctx.connected, receiver_ctx.connected);
        return 4;
    }

    /* Send synthetic H.264 IDR frames, 10ms stereo 48kHz PCM audio, and DataChannel ping */
    int16_t pcm_10ms[480 * 2];
    for (int i = 0; i < 480 * 2; ++i) {
        pcm_10ms[i] = (int16_t)((i % 32) * 200);
    }

    int dc_sent = 0;
    for (int i = 0; i < 60; ++i) {
        pump_signaling(pusher, receiver);
        wp_rtc_pusher_push_h264_frame(
            pusher, "loopback",
            kSyntheticH264Idr, (int)sizeof(kSyntheticH264Idr),
            320, 180, 0, true, true, (int64_t)(1000 + i * 33));
        wp_rtc_pusher_push_pcm_audio(
            pusher, "loopback",
            (const uint8_t*)pcm_10ms, (int)sizeof(pcm_10ms),
            48000, 2, 16);
        if (!dc_sent) {
            if (wp_rtc_session_send_data(pusher, "loopback",
                                         (const uint8_t*)"wportal-ping", 12, false)) {
                dc_sent = 1;
            }
        }
        if (receiver_ctx.h264_frames > 0 && receiver_ctx.pcm_frames > 0 && receiver_ctx.ping_received) {
            break;
        }
        sleep_ms(50);
    }

    wp_rtc_session_close(pusher, "loopback");
    wp_rtc_session_close(receiver, "loopback");
    wp_rtc_engine_destroy(pusher);
    wp_rtc_engine_destroy(receiver);
    {
        SigMsg leftover;
        while (sig_queue_pop(&leftover)) {
            free(leftover.sid);
            free(leftover.a);
            free(leftover.b);
        }
    }
    wp_mutex_destroy(&g_sig_q.mu);

    printf("[SUMMARY] h264_frames=%d pcm_frames=%d dc_messages=%d ping=%d\n",
           receiver_ctx.h264_frames, receiver_ctx.pcm_frames,
           receiver_ctx.dc_messages, receiver_ctx.ping_received);
    fflush(stdout);

    if (receiver_ctx.h264_frames <= 0) {
        fprintf(stderr, "[FAIL] Receiver did not receive H.264 passthrough frames\n");
        return 5;
    }
    if (receiver_ctx.pcm_frames <= 0) {
        fprintf(stderr, "[FAIL] Receiver did not receive PCM audio frames\n");
        return 6;
    }
    if (!receiver_ctx.ping_received) {
        fprintf(stderr, "[FAIL] Receiver did not receive DataChannel ping\n");
        return 7;
    }

    printf("[PASS] wp_webrtc_bridge loopback smoke test succeeded!\n");
    return 0;
}
