#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "opengnd_i18n.h"

void convoai_tasks_init(void (*dirty)(void));
bool convoai_tasks_open(void);
void convoai_tasks_enter(void);
bool convoai_tasks_image_waiting(void);
void convoai_tasks_preview(char rows[][112], size_t limit);
void convoai_tasks_back(void);
void convoai_tasks_gesture(int x0, int y0, int x1, int y1);
void convoai_tasks_scroll(int delta);
const char *convoai_tasks_draw(uint16_t *fb, ognd_lang_t lang);
const char *convoai_tasks_command(const char *action, const cJSON *json, char *reply, size_t reply_size);
