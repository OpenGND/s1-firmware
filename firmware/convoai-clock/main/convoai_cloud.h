/**
 * @file convoai_cloud.h
 * @brief OpenGND SKU-01 Cloud WebSocket Orchestrator and Xiaozhi Push Bridge
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef CONVOAI_CLOUD_H
#define CONVOAI_CLOUD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CONVOAI_UI_IDLE = 0,
    CONVOAI_UI_CONNECTING = 1,
    CONVOAI_UI_LIVE = 2,
    CONVOAI_UI_INTERCOM = 3,
} convoai_ui_state_t;

typedef enum {
    CONVOAI_TRANSPORT_NONE = 0,
    CONVOAI_TRANSPORT_EDGE_WS = 2,
    CONVOAI_TRANSPORT_HIL_SIM = 3,
} convoai_transport_t;

typedef struct {
    convoai_ui_state_t  ui_state;
    convoai_transport_t transport;
    bool                ws_push_connected;
    bool                station_connected;
    int                 session_http_status;
    bool                agora_connected;
    bool                agora_remote_joined;
    uint32_t            call_elapsed_s;
    char                session_id[68];
    char                channel_name[68];
    bool                talk_unavailable;
    char                status_note[128];
    char                live_caption[256];
    char                intercom_title[64];
    char                intercom_body[1024];
    int                 intercom_scroll;
    int                 intercom_total_lines;
    bool                hil_locked;
} convoai_runtime_snapshot_t;

typedef void (*convoai_cloud_dirty_cb_t)(void);

void convoai_cloud_init(convoai_cloud_dirty_cb_t on_dirty);
void convoai_cloud_notify_network_ready(bool sta_connected);
void convoai_cloud_reconnect_push_ws(void);

bool convoai_cloud_network_ready(void);
bool convoai_cloud_call_active(void);
void convoai_cloud_start_session(void);
void convoai_cloud_stop_session(void);
void convoai_cloud_dismiss_intercom(void);
void convoai_cloud_scroll_intercom(int delta);
void convoai_cloud_set_intercom_total_lines(int total_lines);

void convoai_cloud_push_local_intercom(const char *title, const char *body, bool play_chime);

/** Deterministic HIL pixel-verification states */
void convoai_cloud_hil_enter_live(void);
void convoai_cloud_hil_enter_intercom(const char *title, const char *body);
void convoai_cloud_hil_enter_idle(void);

void convoai_cloud_tick_1hz(void);
void convoai_cloud_get_snapshot(convoai_runtime_snapshot_t *out_snap);
const char *convoai_ui_state_str(convoai_ui_state_t st);
const char *convoai_transport_str(convoai_transport_t tr);

#ifdef __cplusplus
}
#endif

#endif /* CONVOAI_CLOUD_H */
