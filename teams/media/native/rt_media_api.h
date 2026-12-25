// The C surface of the libwebrtc library. One list, used three times: the library fills a table with it,
// loader.c forwards every entry to that table, and teams.media declares the same names.
//
// Handles are ids in a table inside the library, never pointers: a stale or wrong one gives
// RT_BAD_HANDLE instead of a crash. Releasing a peer releases what was reached through it, and
// releasing a factory releases everything it made.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define RT_MEDIA_ABI 1

// Results of the functions that return int32_t. Values above 0 are webrtc::RTCErrorType.
#define RT_OK 0
#define RT_BAD_HANDLE (-1)
#define RT_TIMEOUT (-2)
#define RT_REFUSED (-3)
#define RT_CLOSED (-4)
#define RT_NO_LIBRARY (-5)

// RtEvent.kind of a peer; the first four are also the states peer_state() reads.
#define RT_PEER_SIGNALING 1
#define RT_PEER_CONNECTION 2
#define RT_PEER_ICE_CONNECTION 3
#define RT_PEER_ICE_GATHERING 4
#define RT_PEER_ICE_CANDIDATE 5
#define RT_PEER_ICE_CANDIDATE_ERROR 6
#define RT_PEER_DATA_CHANNEL 7
#define RT_PEER_TRACK 8
#define RT_PEER_REMOVE_TRACK 9
#define RT_PEER_NEGOTIATION_NEEDED 10
// RtEvent.kind of a data channel and of the log.
#define RT_CHANNEL_STATE 20
#define RT_CHANNEL_MESSAGE 21
#define RT_CHANNEL_BUFFERED 22
#define RT_LOG_LINE 30

// adm(): the operation. `arg` 1 means recording and 0 playout where both exist.
#define RT_ADM_ACQUIRE 0
#define RT_ADM_RELEASE 1
#define RT_ADM_REF_COUNT 2
#define RT_ADM_DEVICES 3
#define RT_ADM_SET_PLAYOUT 4
#define RT_ADM_SET_RECORDING 5
#define RT_ADM_STOP 6
#define RT_ADM_INIT 7
#define RT_ADM_START 8
#define RT_ADM_INITIALIZED 9
#define RT_ADM_RUNNING 10
#define RT_ADM_RECORDING_ENABLED 11
#define RT_ADM_ENABLE_RECORDING 12
#define RT_ADM_PLAYOUT_ENABLED 13
#define RT_ADM_ENABLE_PLAYOUT 14

#define RT_SDP_LOCAL 0
#define RT_SDP_REMOTE 1
#define RT_SDP_CURRENT_LOCAL 2
#define RT_SDP_CURRENT_REMOTE 3
#define RT_SDP_PENDING_LOCAL 4
#define RT_SDP_PENDING_REMOTE 5

#define RT_LIST_TRANSCEIVERS 0
#define RT_LIST_SENDERS 1
#define RT_LIST_RECEIVERS 2

#define RT_CHANNEL_GET_STATE 0
#define RT_CHANNEL_GET_ID 1
#define RT_CHANNEL_GET_LABEL 2
#define RT_CHANNEL_GET_PROTOCOL 3

#define RT_TRANSCEIVER_MEDIA 0
#define RT_TRANSCEIVER_DIRECTION 1
#define RT_TRANSCEIVER_CURRENT_DIRECTION 2
#define RT_TRANSCEIVER_STOPPED 3

#define RT_ID_SELF 0
#define RT_ID_STREAMS 1

#define RT_TRACK_KIND 0  // 0 audio, 1 video
#define RT_TRACK_ENABLED 1
#define RT_TRACK_STATE 2
#define RT_TRACK_SHOULD_RECEIVE 3
#define RT_TRACK_CONTENT_HINT 4

// RtFrameInfo.type of a captured desktop frame, which is no webrtc::VideoFrameBuffer.
#define RT_FRAME_BGRA 100

// Results of desktop_capture() besides RT_OK.
#define RT_CAPTURE_TEMPORARY 1
#define RT_CAPTURE_PERMANENT 2
#define RT_CAPTURE_NOTHING 3  // no result yet, try again
#define RT_CAPTURE_STOPPED 4  // the user closed the picker of the system, or stopped the share outside the program
#define RT_CAPTURE_FAILED 5   // the system has no picker, or ended the capture

typedef struct RtEvent {
  int32_t kind;
  int32_t value;
  uint64_t handle;  // a new object, owned by the peer it came from
  uint64_t blob;    // text or bytes, the reader releases it
} RtEvent;

typedef struct RtEncoding {
  char rid[16];
  char scalability_mode[16];
  double max_framerate;             // < 0: not set
  double scale_resolution_down_by;  // < 0: not set
  int64_t max_bitrate_bps;          // < 0: not set
  int32_t active;
  int32_t network_priority;
  uint32_t ssrc;
  int32_t has_ssrc;
} RtEncoding;

typedef struct RtRtpSource {
  uint32_t source_id;
  int32_t contributing;
  int32_t audio_level;  // -1: the packet carried none
  int32_t reserved;
  int64_t timestamp_ms;
} RtRtpSource;

typedef struct RtFrameInfo {
  uint32_t width;
  uint32_t height;
  int32_t rotation;  // degrees
  int32_t type;      // webrtc::VideoFrameBuffer::Type
  int64_t timestamp_us;
  int32_t left;
  int32_t top;
} RtFrameInfo;

typedef struct RtAudioInfo {
  uint32_t sample_rate;
  uint32_t num_channels;
  uint32_t samples_per_channel;
  uint32_t dropped_frames;
} RtAudioInfo;

typedef void (*RtCaptureHook)(uint32_t channel, float* samples, size_t len);

#define RT_STR(name) const uint8_t *name, size_t name##_len

// X(return type, name, (parameters), (arguments))
#define RT_MEDIA_FUNCTIONS(X)                                                                      \
  X(uint64_t, live_objects, (void), ())                                                            \
  X(int32_t, release, (uint64_t h), (h))                                                           \
  X(uint64_t, blob_len, (uint64_t h), (h))                                                         \
  X(uint64_t, blob_read, (uint64_t h, uint8_t * out, size_t cap), (h, out, cap))                   \
  X(int32_t, next_event, (uint64_t h, int32_t timeout_ms, RtEvent * event), (h, timeout_ms, event)) \
  X(uint64_t, log_open, (void), ())                                                                \
  X(uint64_t, factory_new, (int32_t zero_playout_delay), (zero_playout_delay))                     \
  X(int32_t, factory_capabilities, (uint64_t f, int32_t media, int32_t sender, uint64_t * out),    \
    (f, media, sender, out))                                                                       \
  X(int32_t, adm, (uint64_t f, int32_t op, int32_t arg), (f, op, arg))                             \
  X(int32_t, adm_device, (uint64_t f, int32_t recording, int32_t index, int32_t guid, uint64_t * out), \
    (f, recording, index, guid, out))                                                              \
  X(int32_t, adm_set_device_by_guid, (uint64_t f, int32_t recording, RT_STR(guid)),                \
    (f, recording, guid, guid_len))                                                                \
  X(int32_t, peer_new, (uint64_t f, int32_t gather_continually, int32_t relay_only, RT_STR(servers), \
    uint64_t * out), (f, gather_continually, relay_only, servers, servers_len, out))               \
  X(int32_t, peer_set_servers, (uint64_t p, RT_STR(servers), uint64_t * out),                      \
    (p, servers, servers_len, out))                                                                \
  X(int32_t, peer_create_sdp, (uint64_t p, int32_t answer, int32_t ice_restart, int32_t receive_audio, \
    int32_t receive_video, uint64_t * out),                                                        \
    (p, answer, ice_restart, receive_audio, receive_video, out))                                   \
  X(int32_t, peer_set_description, (uint64_t p, int32_t remote, int32_t type, RT_STR(sdp),         \
    uint64_t * out), (p, remote, type, sdp, sdp_len, out))                                         \
  X(int32_t, peer_description, (uint64_t p, int32_t which, int32_t * type, uint64_t * out),        \
    (p, which, type, out))                                                                         \
  X(int32_t, peer_add_ice_candidate, (uint64_t p, RT_STR(mid), int32_t line, RT_STR(candidate),    \
    uint64_t * out), (p, mid, mid_len, line, candidate, candidate_len, out))                       \
  X(int32_t, peer_state, (uint64_t p, int32_t which), (p, which))                                  \
  X(int32_t, peer_restart_ice, (uint64_t p), (p))                                                  \
  X(int32_t, peer_close, (uint64_t p), (p))                                                        \
  X(int32_t, peer_stats, (uint64_t p, uint64_t * out), (p, out))                                   \
  X(int32_t, peer_create_data_channel, (uint64_t p, RT_STR(label), RT_STR(protocol), int32_t ordered, \
    int32_t negotiated, int32_t id, int32_t max_retransmits, int32_t max_retransmit_time, uint64_t * out), \
    (p, label, label_len, protocol, protocol_len, ordered, negotiated, id, max_retransmits,        \
     max_retransmit_time, out))                                                                    \
  X(int32_t, peer_add_track, (uint64_t p, uint64_t track, RT_STR(stream_ids), uint64_t * out),     \
    (p, track, stream_ids, stream_ids_len, out))                                                   \
  X(int32_t, peer_remove_track, (uint64_t p, uint64_t sender, uint64_t * out), (p, sender, out))   \
  X(int32_t, peer_add_transceiver, (uint64_t p, uint64_t track, int32_t media, int32_t direction,  \
    RT_STR(stream_ids), const RtEncoding* encodings, size_t encodings_len, uint64_t* out),         \
    (p, track, media, direction, stream_ids, stream_ids_len, encodings, encodings_len, out))       \
  X(int32_t, peer_list, (uint64_t p, int32_t what, uint64_t * out, size_t cap), (p, what, out, cap)) \
  X(int32_t, channel_info, (uint64_t c, int32_t what, uint64_t * out), (c, what, out))             \
  X(uint64_t, channel_buffered, (uint64_t c), (c))                                                 \
  X(int32_t, channel_send, (uint64_t c, RT_STR(data), int32_t binary), (c, data, data_len, binary)) \
  X(int32_t, channel_close, (uint64_t c), (c))                                                     \
  X(int32_t, transceiver_get, (uint64_t t, int32_t what), (t, what))                               \
  X(int32_t, transceiver_mid, (uint64_t t, uint64_t * out), (t, out))                              \
  X(uint64_t, transceiver_part, (uint64_t t, int32_t receiver), (t, receiver))                     \
  X(int32_t, transceiver_set_direction, (uint64_t t, int32_t direction, uint64_t * out), (t, direction, out)) \
  X(int32_t, transceiver_stop, (uint64_t t, uint64_t * out), (t, out))                             \
  X(int32_t, transceiver_set_codecs, (uint64_t t, uint64_t f, const uint32_t* picks, size_t picks_len, \
    uint64_t* out), (t, f, picks, picks_len, out))                                                 \
  X(uint64_t, endpoint_track, (uint64_t h), (h))                                                   \
  X(int32_t, endpoint_id, (uint64_t h, int32_t what, uint64_t * out), (h, what, out))              \
  X(int32_t, sender_set_track, (uint64_t s, uint64_t track), (s, track))                           \
  X(int32_t, sender_encodings, (uint64_t s, RtEncoding * out, size_t cap, int32_t * degradation),  \
    (s, out, cap, degradation))                                                                    \
  X(int32_t, sender_set_encodings, (uint64_t s, const RtEncoding* encodings, size_t encodings_len, \
    int32_t degradation, uint64_t* out), (s, encodings, encodings_len, degradation, out))          \
  X(int32_t, sender_key_frame, (uint64_t s, RT_STR(rids), uint64_t * out), (s, rids, rids_len, out)) \
  X(int32_t, sender_set_backend, (uint64_t s, int32_t backend), (s, backend))                      \
  X(int32_t, receiver_sources, (uint64_t r, RtRtpSource * out, size_t cap), (r, out, cap))         \
  X(int32_t, receiver_set_minimum_delay, (uint64_t r, double seconds), (r, seconds))               \
  X(int32_t, track_get, (uint64_t t, int32_t what), (t, what))                                     \
  X(int32_t, track_set, (uint64_t t, int32_t what, int32_t value), (t, what, value))               \
  X(uint64_t, audio_source_new, (int32_t echo, int32_t noise, int32_t gain, uint32_t sample_rate,  \
    uint32_t channels, uint32_t queue_ms), (echo, noise, gain, sample_rate, channels, queue_ms))   \
  X(int32_t, audio_source_capture, (uint64_t s, const int16_t* data, size_t data_len,              \
    uint32_t sample_rate, uint32_t channels), (s, data, data_len, sample_rate, channels))          \
  X(int32_t, audio_source_wait, (uint64_t s, int32_t timeout_ms), (s, timeout_ms))                 \
  X(int32_t, audio_source_clear, (uint64_t s), (s))                                                \
  X(uint64_t, audio_track_new, (uint64_t f, RT_STR(label), uint64_t source), (f, label, label_len, source)) \
  X(uint64_t, device_audio_track_new, (uint64_t f, RT_STR(label), int32_t noise, int32_t gain),    \
    (f, label, label_len, noise, gain))                                                            \
  X(uint64_t, audio_stream_new, (uint64_t track, uint32_t sample_rate, uint32_t channels, uint32_t queue), \
    (track, sample_rate, channels, queue))                                                         \
  X(int32_t, audio_stream_read, (uint64_t s, int32_t timeout_ms, int16_t * out, size_t cap, RtAudioInfo * info), \
    (s, timeout_ms, out, cap, info))                                                               \
  X(uint64_t, video_source_new, (uint32_t width, uint32_t height, int32_t screencast, int32_t keepalive), \
    (width, height, screencast, keepalive))                                                        \
  X(int32_t, video_source_capture, (uint64_t s, uint64_t frame, int32_t rotation, int64_t timestamp_us), \
    (s, frame, rotation, timestamp_us))                                                            \
  X(uint64_t, video_track_new, (uint64_t f, RT_STR(label), uint64_t source), (f, label, label_len, source)) \
  X(uint64_t, video_stream_new, (uint64_t track, uint32_t queue), (track, queue))                  \
  X(int32_t, video_stream_next, (uint64_t s, int32_t timeout_ms, uint64_t * frame, RtFrameInfo * info), \
    (s, timeout_ms, frame, info))                                                                  \
  X(uint64_t, frame_from_i420, (uint32_t width, uint32_t height, const uint8_t* y, size_t y_len, uint32_t stride_y, \
    const uint8_t* u, size_t u_len, uint32_t stride_u, const uint8_t* v, size_t v_len, uint32_t stride_v), \
    (width, height, y, y_len, stride_y, u, u_len, stride_u, v, v_len, stride_v))                   \
  X(int32_t, frame_info, (uint64_t b, RtFrameInfo * info), (b, info))                              \
  X(uint64_t, frame_scale, (uint64_t b, uint32_t width, uint32_t height), (b, width, height))      \
  X(int32_t, frame_read_i420, (uint64_t b, uint8_t * y, size_t y_len, uint8_t * u, size_t u_len, uint8_t * v, size_t v_len), \
    (b, y, y_len, u, u_len, v, v_len))                                                             \
  X(int32_t, frame_read_bgra, (uint64_t b, uint8_t * out, size_t cap, uint32_t stride, int32_t rgba), \
    (b, out, cap, stride, rgba))                                                                   \
  X(uint64_t, apm_new, (int32_t echo, int32_t gain, int32_t high_pass, int32_t noise), (echo, gain, high_pass, noise)) \
  X(uint64_t, gain_apm_new, (int32_t adaptive, float initial_gain_db, float fixed_gain_db,         \
    float max_change_db_per_second, float max_noise_dbfs),                                         \
    (adaptive, initial_gain_db, fixed_gain_db, max_change_db_per_second, max_noise_dbfs))          \
  X(int32_t, apm_process, (uint64_t a, int32_t reverse, int16_t * data, size_t data_len, uint32_t sample_rate, uint32_t channels), \
    (a, reverse, data, data_len, sample_rate, channels))                                           \
  X(int32_t, apm_set_delay, (uint64_t a, int32_t delay_ms), (a, delay_ms))                         \
  X(int32_t, set_capture_hook, (RtCaptureHook hook), (hook))                                       \
  X(uint64_t, desktop_new, (int32_t window, int32_t cursor), (window, cursor))                     \
  X(int32_t, desktop_sources, (uint64_t d, uint64_t * out), (d, out))                              \
  X(int32_t, desktop_select, (uint64_t d, uint64_t source), (d, source))                           \
  X(int32_t, desktop_start, (uint64_t d, uint32_t max_fps), (d, max_fps))                          \
  X(int32_t, desktop_capture, (uint64_t d, uint64_t * frame, RtFrameInfo * info), (d, frame, info)) \
  X(int32_t, tune_windows_camera, (RT_STR(target), uint64_t * out), (target, target_len, out))

typedef struct RtMediaTable {
#define X(ret, name, params, args) ret(*name) params;
  RT_MEDIA_FUNCTIONS(X)
#undef X
} RtMediaTable;
