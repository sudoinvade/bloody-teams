/*
 * Narrow C ABI between Blood's `webrtc` package and Google's libwebrtc.
 *
 * Rules every function here follows:
 * - Handles are opaque. One `brtc_factory` owns the WebRTC threads and one
 *   `brtc_peer` owns one connection. A peer keeps its factory alive, so the
 *   two may be freed in either order.
 * - WebRTC calls back on its own threads. Nothing calls into Blood: events,
 *   messages and received audio are queued here and Blood polls for them.
 * - Functions return a count or `BRTC_OK`, or a negative `BRTC_ERR_*`. The text
 *   behind the last result of a peer is read with `blood_rtc_peer_text`.
 * - Buffers are borrowed for the duration of the call only.
 */
#ifndef BLOOD_RTC_H_
#define BLOOD_RTC_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BRTC_API __attribute__((visibility("default")))

#define BRTC_OK 0
#define BRTC_ERR_INVALID_ARG (-1)
#define BRTC_ERR_NOT_FOUND (-2)
#define BRTC_ERR_REFUSED (-3)       /* WebRTC said no: see blood_rtc_peer_text */
#define BRTC_ERR_TIMEOUT (-4)
#define BRTC_ERR_BUF_TOO_SMALL (-5) /* the item stays queued */
#define BRTC_ERR_NOT_OPEN (-6)
#define BRTC_ERR_WOULD_BLOCK (-7)

/* brtc_event.kind */
#define BRTC_EV_NONE 0u
#define BRTC_EV_CONNECTION_STATE 1u /* a = state */
#define BRTC_EV_GATHERING_STATE 2u  /* a = state */
#define BRTC_EV_SIGNALING_STATE 3u  /* a = state */
#define BRTC_EV_ICE_CANDIDATE 4u    /* a = m-line index, text1 = candidate, text2 = mid */
#define BRTC_EV_NEGOTIATION_NEEDED 5u
#define BRTC_EV_DATA_CHANNEL 6u     /* id, text1 = label: opened by the other side */
#define BRTC_EV_CHANNEL_STATE 7u    /* id, a = state */
#define BRTC_EV_MESSAGE 8u          /* id, a = 1 if binary, text1 = payload */
#define BRTC_EV_TRACK 9u            /* id, a = 0 audio / 1 video, text1 = track id, text2 = mid */
#define BRTC_EV_DROPPED 10u         /* a = messages lost because nobody polled */

typedef struct brtc_factory brtc_factory;
typedef struct brtc_peer brtc_peer;
typedef struct brtc_config brtc_config;

typedef struct {
  uint32_t kind;
  uint32_t id;
  uint32_t a;
  uint32_t text1_len;
  uint32_t text2_len;
} brtc_event;

typedef struct {
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t samples; /* total, all channels together */
  uint32_t dropped; /* 10 ms frames lost since the previous read */
} brtc_audio_info;

/* include_loopback = 1 also offers 127.0.0.1, for two programs on one offline machine.
 * system_sound = 1 plays remote tracks on the speakers and allows blood_rtc_microphone_add.
 * NULL on failure, with the reason in err. */
BRTC_API brtc_factory *blood_rtc_factory_new(uint32_t include_loopback, uint32_t system_sound,
                                             uint8_t *err, size_t err_cap, size_t *err_len);
BRTC_API void blood_rtc_factory_free(brtc_factory *factory);

/* Sound devices, with system_sound only. direction: 0 microphones, 1 speakers. */
BRTC_API int32_t blood_rtc_device_count(brtc_factory *factory, uint32_t direction);
/* Copies the name and returns its full length. */
BRTC_API int32_t blood_rtc_device_name(brtc_factory *factory, uint32_t direction, uint32_t index,
                                       uint8_t *out, size_t cap);
/* Also works during a call. */
BRTC_API int32_t blood_rtc_device_select(brtc_factory *factory, uint32_t direction, uint32_t index);

BRTC_API brtc_config *blood_rtc_config_new(uint32_t relay_only);
BRTC_API void blood_rtc_config_add_ice_server(brtc_config *config, const uint8_t *url, size_t url_len,
                                              const uint8_t *user, size_t user_len,
                                              const uint8_t *password, size_t password_len);
BRTC_API void blood_rtc_config_free(brtc_config *config);

/* NULL on failure, with the reason in err. */
BRTC_API brtc_peer *blood_rtc_peer_new(brtc_factory *factory, brtc_config *config, uint8_t *err,
                                       size_t err_cap, size_t *err_len);
BRTC_API void blood_rtc_peer_close(brtc_peer *peer);
BRTC_API void blood_rtc_peer_free(brtc_peer *peer);

/* Copies the last SDP, stats report or error message. Returns its full length. */
BRTC_API size_t blood_rtc_peer_text(brtc_peer *peer, uint8_t *out, size_t cap);

/* kind: 0 offer, 1 answer. The SDP is the peer's text afterwards. */
BRTC_API int32_t blood_rtc_peer_create_description(brtc_peer *peer, uint32_t kind);
/* side: 0 local, 1 remote. kind: 0 offer, 1 answer, 2 pranswer, 3 rollback. */
BRTC_API int32_t blood_rtc_peer_set_description(brtc_peer *peer, uint32_t side, uint32_t kind,
                                                const uint8_t *sdp, size_t sdp_len);
BRTC_API int32_t blood_rtc_peer_add_ice_candidate(brtc_peer *peer, uint32_t mline,
                                                  const uint8_t *mid, size_t mid_len,
                                                  const uint8_t *candidate, size_t candidate_len);
/* The RTCStatsReport as JSON is the peer's text afterwards. */
BRTC_API int32_t blood_rtc_peer_stats(brtc_peer *peer);

/* 1 = an event was written, 0 = none came in time. */
BRTC_API int32_t blood_rtc_peer_next_event(brtc_peer *peer, uint32_t timeout_ms, brtc_event *event,
                                           uint8_t *out, size_t cap);

/* max_retransmits < 0 means reliable. Returns the channel id. */
BRTC_API int32_t blood_rtc_channel_open(brtc_peer *peer, const uint8_t *label, size_t label_len,
                                        uint32_t ordered, int32_t max_retransmits);
BRTC_API int32_t blood_rtc_channel_send(brtc_peer *peer, uint32_t id, const uint8_t *data,
                                        size_t len, uint32_t binary);
BRTC_API int32_t blood_rtc_channel_close(brtc_peer *peer, uint32_t id);

/* Returns the track id. */
BRTC_API int32_t blood_rtc_audio_add(brtc_peer *peer, const uint8_t *label, size_t label_len,
                                     uint32_t sample_rate, uint32_t channels);
/* A track fed by the selected microphone. Returns the track id. */
BRTC_API int32_t blood_rtc_microphone_add(brtc_peer *peer, const uint8_t *label, size_t label_len,
                                          uint32_t echo_cancellation, uint32_t noise_suppression,
                                          uint32_t gain_control);
/* Queues interleaved samples, played out in real time. Returns how many fitted. */
BRTC_API int32_t blood_rtc_audio_write(brtc_peer *peer, uint32_t id, const int16_t *pcm, size_t len);
/* Samples still waiting to be sent. */
BRTC_API int32_t blood_rtc_audio_queued(brtc_peer *peer, uint32_t id);
BRTC_API int32_t blood_rtc_audio_enable(brtc_peer *peer, uint32_t id, uint32_t enabled);
/* Reads one 10 ms frame of a remote track. 1 = read, 0 = none came in time. */
BRTC_API int32_t blood_rtc_audio_read(brtc_peer *peer, uint32_t id, uint32_t timeout_ms,
                                      int16_t *out, size_t cap, brtc_audio_info *info);

#ifdef __cplusplus
}
#endif
#endif /* BLOOD_RTC_H_ */
