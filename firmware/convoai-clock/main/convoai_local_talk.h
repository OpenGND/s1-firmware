/** USB and LAN voice turns through Desktop. SPDX-License-Identifier: Apache-2.0 */
#ifndef CONVOAI_LOCAL_TALK_H
#define CONVOAI_LOCAL_TALK_H

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"

typedef enum {
    LOCAL_TALK_NO_TRANSPORT = 0,
    LOCAL_TALK_USB,
    LOCAL_TALK_LAN,
    LOCAL_TALK_TRANSPORT_COUNT,
} convoai_local_talk_transport_t;

typedef enum {
    LOCAL_TALK_IDLE = 0,
    LOCAL_TALK_LISTENING,
    LOCAL_TALK_WAITING,
    LOCAL_TALK_SPEAKING,
} convoai_local_talk_phase_t;

typedef enum {
    LOCAL_TALK_NO_ERROR = 0,
    LOCAL_TALK_USB_MISSING,
    LOCAL_TALK_LAN_LOST,
    LOCAL_TALK_DESKTOP_MISSING,
    LOCAL_TALK_MODEL_UNAVAILABLE,
    LOCAL_TALK_AUDIO_UNAVAILABLE,
    LOCAL_TALK_NO_VOICE,
    LOCAL_TALK_REPLY_FAILED,
} convoai_talk_error_t;

enum { CONVOAI_TASK_ROWS = 3, CONVOAI_TASK_LINE_BYTES = 112 };

void convoai_local_talk_tasks_snapshot(char rows[CONVOAI_TASK_ROWS][CONVOAI_TASK_LINE_BYTES]);
void convoai_local_talk_init(void (*dirty)(void));
void convoai_local_talk_tick(void);
void convoai_local_talk_lan_key_changed(void);
void convoai_local_talk_start(void);
void convoai_local_talk_toggle(void);
void convoai_local_talk_cancel(void);
convoai_local_talk_phase_t convoai_local_talk_view(convoai_talk_error_t *error);
convoai_local_talk_transport_t convoai_local_talk_transport(void);
void convoai_local_talk_add_lan_status(cJSON *response);
bool convoai_local_talk_dispatch_json(const cJSON *json, convoai_local_talk_transport_t transport,
                                     char *reply, size_t reply_size);
/** The caller must provide a trusted USB serial action, never a network request. */
bool convoai_local_talk_dispatch(const char *base64, char *reply, size_t reply_size);

#endif
