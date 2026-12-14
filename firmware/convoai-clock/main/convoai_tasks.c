#include "convoai_tasks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"
#include "opengnd_lcd_hil.h"
#include "opengnd_utf8_font.h"

enum {
    TASK_LIMIT = 6,
    ROW_TOP = 40,
    ROW_HEIGHT = 46,
    VISIBLE_ROWS = 4,
    IMAGE_LIMIT = 3,
    IMAGE_SIDE = 144,
    IMAGE_CHUNK_BYTES = 1200,
    SWIPE_THRESHOLD = 22,
    IMAGE_TIMEOUT_US = 15000000
};

typedef struct {
    char id[17];
    char title[65];
    char result[161];
    char next[73];
    int status;
    int images;
    time_t updated;
} task_t;

typedef enum { TASK_HOME, TASK_LIST, TASK_DETAIL, TASK_IMAGE } page_t;

static SemaphoreHandle_t s_mutex;
static void (*s_dirty)(void);
static task_t s_tasks[TASK_LIMIT];
static task_t s_selected;
static int s_count;
static int s_list_scroll;
static int s_detail_scroll;
static int s_detail_max;
static int s_image_index;
static uint32_t s_request;
static page_t s_page;
static uint16_t *s_image;
static size_t s_image_bytes;
static int s_width;
static int s_height;
static bool s_image_failed;
static int64_t s_image_progress_us;
static bool s_detail_pending;
static char s_detail_result[901];
static char s_detail_next[121];

static void lock(void) { xSemaphoreTake(s_mutex, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mutex); }

static int clamp(int value, int max)
{
    if (max < 0 || value < 0) return 0;
    return value > max ? max : value;
}

void convoai_tasks_init(void (*dirty)(void))
{
    s_mutex = xSemaphoreCreateMutex();
    s_dirty = dirty;
}

bool convoai_tasks_open(void)
{
    if (!s_mutex) return false;
    lock();
    bool open = s_page != TASK_HOME;
    unlock();
    return open;
}

static bool image_waiting_locked(void)
{
    return (s_page == TASK_IMAGE || (s_page == TASK_DETAIL && s_selected.images > 0)) && !s_image_failed &&
           (!s_width || s_image_bytes < (size_t)s_width * s_height * 2U);
}

bool convoai_tasks_image_waiting(void)
{
    if (!s_mutex) return false;
    lock();
    if (image_waiting_locked() && esp_timer_get_time() - s_image_progress_us >= IMAGE_TIMEOUT_US) {
        s_image_failed = true;
    }
    bool waiting = ((s_page == TASK_DETAIL || s_page == TASK_IMAGE) && s_detail_pending) || image_waiting_locked();
    unlock();
    return waiting;
}

void convoai_tasks_preview(char rows[][112], size_t limit)
{
    if (!s_mutex) return;
    lock();
    for (size_t i = 0; i < limit && i < (size_t)s_count; ++i) {
        snprintf(rows[i], sizeof(rows[i]), "%s", s_tasks[i].title);
    }
    unlock();
}

void convoai_tasks_enter(void)
{
    if (!s_mutex) return;
    lock();
    s_list_scroll = 0;
    s_page = TASK_LIST;
    unlock();
    s_dirty();
}

static void back_locked(void)
{
    if (s_page == TASK_IMAGE) s_page = TASK_DETAIL;
    else if (s_page == TASK_DETAIL) s_page = TASK_LIST;
    else s_page = TASK_HOME;
}

void convoai_tasks_back(void)
{
    lock();
    back_locked();
    unlock();
    s_dirty();
}

static void reset_image(int index)
{
    s_image_index = index;
    s_request++;
    if (!s_request) s_request++;
    s_image_bytes = 0;
    s_width = 0;
    s_height = 0;
    s_image_failed = false;
    s_image_progress_us = esp_timer_get_time();
}

static void scroll_locked(int delta)
{
    if (s_page == TASK_LIST) s_list_scroll = clamp(s_list_scroll + delta, s_count - VISIBLE_ROWS);
    if (s_page == TASK_DETAIL) s_detail_scroll = clamp(s_detail_scroll + delta, s_detail_max);
    if (s_page == TASK_IMAGE) {
        int next = clamp(s_image_index + delta, s_selected.images - 1);
        if (next != s_image_index) reset_image(next);
    }
}

void convoai_tasks_scroll(int delta)
{
    lock();
    scroll_locked(delta);
    unlock();
    s_dirty();
}

void convoai_tasks_gesture(int x0, int y0, int x1, int y1)
{
    lock();
    int dx = x1 - x0, dy = y1 - y0;
    if (s_page == TASK_IMAGE && abs(dx) >= SWIPE_THRESHOLD && abs(dx) > abs(dy)) {
        scroll_locked(dx < 0 ? 1 : -1);
    } else if (s_page != TASK_IMAGE && abs(dy) >= SWIPE_THRESHOLD && abs(dy) > abs(dx)) {
        int rows = abs(dy) / ROW_HEIGHT + 1;
        scroll_locked(dy < 0 ? rows : -rows);
    } else if (abs(dx) < SWIPE_THRESHOLD && abs(dy) < SWIPE_THRESHOLD) {
        if (y1 < ROW_TOP && x1 < 66) {
            back_locked();
        } else if (s_page == TASK_LIST && y1 >= ROW_TOP && y1 < ROW_TOP + VISIBLE_ROWS * ROW_HEIGHT) {
            int idx = s_list_scroll + (y1 - ROW_TOP) / ROW_HEIGHT;
            if (idx < s_count) {
                s_selected = s_tasks[idx];
                s_page = TASK_DETAIL;
                s_detail_scroll = 0;
                s_detail_max = 0;
                s_detail_pending = true;
                s_detail_result[0] = '\0';
                s_detail_next[0] = '\0';
                reset_image(0);
            }
        } else if (s_page == TASK_DETAIL && y1 >= 190 && s_selected.images > 0) {
            if (s_image_failed) reset_image(s_image_index);
            s_page = TASK_IMAGE;
        } else if (s_page == TASK_IMAGE && y1 >= 198) {
            scroll_locked(x1 < OGND_LCD_W / 2 ? -1 : 1);
        }
    }
    unlock();
    s_dirty();
}

static void line(uint16_t *fb, int x, int y, int width, uint16_t color, const char *text)
{
    opengnd_utf8_draw_line(fb, OGND_LCD_W, OGND_LCD_H, x, y, width, color, text);
}

static const char *status_text(ognd_lang_t lang, int status)
{
    if (status == 1) return ognd_i18n_pick5(lang, "Done", "已完成", "已完成", "完了", "완료");
    if (status == 2) return ognd_i18n_pick5(lang, "Needs approval", "待确认", "待確認", "要確認", "확인 필요");
    return ognd_i18n_pick5(lang, "In progress", "进行中", "進行中", "進行中", "진행 중");
}

const char *convoai_tasks_draw(uint16_t *fb, ognd_lang_t lang)
{
    lock();
    opengnd_lcd_hil_clear(OGND_COL_BG);
    opengnd_lcd_hil_fill_rect(0, 0, OGND_LCD_W, 35, OGND_COL_ELEVATED);
    line(fb, 10, 9, 46, OGND_COL_ORANGE, "<");
    const char *screen;
    if (s_page == TASK_LIST) {
        screen = "TASK_LIST";
        line(fb, 62, 9, 218, OGND_COL_TEXT, ognd_i18n_pick5(lang, "Tasks", "任务列表", "工作列表", "タスク", "작업"));
        if (!s_count) line(fb, 14, 58, 292, OGND_COL_MUTED,
            ognd_i18n_pick5(lang, "No recent tasks", "暂无任务", "暫無工作", "タスクなし", "작업 없음"));
        for (int row = 0; row < VISIBLE_ROWS && s_list_scroll + row < s_count; ++row) {
            const task_t *task = &s_tasks[s_list_scroll + row];
            int y = ROW_TOP + row * ROW_HEIGHT;
            opengnd_lcd_hil_fill_rect(8, y, 304, ROW_HEIGHT - 4, OGND_COL_SURFACE);
            line(fb, 14, y + 3, 274, OGND_COL_TEXT, task->title);
            line(fb, 14, y + 21, 240, OGND_COL_MUTED, status_text(lang, task->status));
            if (task->images) {
                opengnd_lcd_hil_fill_rect(285, y + 22, 15, 12, OGND_COL_ORANGE);
                opengnd_lcd_hil_fill_rect(288, y + 24, 9, 5, OGND_COL_SURFACE);
            }
        }
    } else if (s_page == TASK_DETAIL) {
        screen = "TASK_DETAIL";
        line(fb, 62, 9, 246, OGND_COL_TEXT, s_selected.title);
        line(fb, 10, 40, 200, OGND_COL_ORANGE, status_text(lang, s_selected.status));
        struct tm time_parts;
        char stamp[24] = {0};
        if (s_selected.updated && localtime_r(&s_selected.updated, &time_parts)) {
            strftime(stamp, sizeof(stamp), "%m-%d %H:%M", &time_parts);
            line(fb, 204, 40, 106, OGND_COL_MUTED, stamp);
        }
        char text[1100];
        const char *result = ognd_i18n_pick5(lang, "Result", "结果", "結果", "結果", "결과");
        const char *next = ognd_i18n_pick5(lang, "Next step", "下一步", "下一步", "次の手順", "다음 단계");
        const char *result_text = s_detail_result[0] ? s_detail_result : s_selected.result;
        const char *next_text = s_detail_next[0] ? s_detail_next : s_selected.next;
        snprintf(text, sizeof(text), "%s\n%s", result, result_text[0] ? result_text : "-");
        if (next_text[0]) {
            size_t used = strlen(text);
            snprintf(text + used, sizeof(text) - used, "\n\n%s\n%s", next, next_text);
        }
        int lines = 0;
        int height = s_selected.images ? 123 : 173;
        opengnd_utf8_draw_box(fb, OGND_LCD_W, OGND_LCD_H, 10, 64, 300, height, OGND_COL_TEXT,
                             text, s_detail_scroll, OGND_UTF8_DEFAULT_LINE_GAP, &lines);
        s_detail_max = clamp(lines - height / (16 + OGND_UTF8_DEFAULT_LINE_GAP), lines);
        if (s_selected.images) {
            opengnd_lcd_hil_fill_rect(8, 190, 304, 42, OGND_COL_ELEVATED);
            if (s_width && s_height && s_image_bytes == (size_t)s_width * s_height * 2U) {
                const int side = 30;
                int w = s_width >= s_height ? side : side * s_width / s_height;
                int h = s_height >= s_width ? side : side * s_height / s_width;
                for (int y = 0; y < h; ++y) {
                    for (int x = 0; x < w; ++x) {
                        fb[(196 + y) * OGND_LCD_W + 14 + x] = s_image[y * s_height / h * s_width + x * s_width / w];
                    }
                }
            }
            line(fb, 64, 202, 220, OGND_COL_ORANGE,
                 ognd_i18n_pick5(lang, "View images", "查看图片", "查看圖片", "画像を見る", "이미지 보기"));
        }
    } else {
        screen = "TASK_IMAGE";
        char count[24];
        snprintf(count, sizeof(count), "%d / %d", s_image_index + 1, s_selected.images);
        line(fb, 62, 9, 218, OGND_COL_TEXT, count);
        if (s_image_failed || !s_width || s_image_bytes != (size_t)s_width * s_height * 2U) {
            line(fb, 14, 107, 292, OGND_COL_MUTED, s_image_failed
                ? ognd_i18n_pick5(lang, "Image unavailable", "图片暂不可用", "圖片暫不可用", "画像なし", "이미지 없음")
                : ognd_i18n_pick5(lang, "Loading image…", "正在加载图片", "正在載入圖片", "読み込み中", "불러오는 중"));
        } else {
            opengnd_lcd_hil_blit_rgb565_be((OGND_LCD_W - s_width) / 2, 38 + (156 - s_height) / 2,
                                         s_width, s_height, s_image);
        }
        if (s_image_index > 0) line(fb, 20, 209, 64, OGND_COL_ORANGE, "<");
        if (s_image_index + 1 < s_selected.images) line(fb, 280, 209, 30, OGND_COL_ORANGE, ">");
    }
    unlock();
    return screen;
}

static bool copy_text(char *out, size_t cap, const cJSON *object, const char *key)
{
    const char *text = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, key));
    if (!text || strlen(text) >= cap) return false;
    memcpy(out, text, strlen(text) + 1U);
    return true;
}

static bool read_rows(const cJSON *rows)
{
    if (!cJSON_IsArray(rows) || cJSON_GetArraySize(rows) > TASK_LIMIT) return false;
    task_t parsed[TASK_LIMIT] = {0};
    int count = cJSON_GetArraySize(rows);
    for (int i = 0; i < count; ++i) {
        const cJSON *row = cJSON_GetArrayItem(rows, i);
        task_t *task = &parsed[i];
        if (!copy_text(task->id, sizeof(task->id), row, "id") || strlen(task->id) != 16 || strspn(task->id, "0123456789abcdef") != 16
            || !copy_text(task->title, sizeof(task->title), row, "title")
            || !copy_text(task->result, sizeof(task->result), row, "result")
            || !copy_text(task->next, sizeof(task->next), row, "next")) return false;
        const cJSON *status = cJSON_GetObjectItemCaseSensitive(row, "status");
        const cJSON *images = cJSON_GetObjectItemCaseSensitive(row, "images");
        task->status = cJSON_IsNumber(status) ? clamp(status->valueint, 2) : 0;
        task->images = cJSON_IsNumber(images) ? clamp(images->valueint, IMAGE_LIMIT) : 0;
        double updated = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(row, "updated"));
        if (updated >= 0 && updated < 5000000000.0) task->updated = (time_t)updated;
    }
    memcpy(s_tasks, parsed, sizeof(s_tasks));
    s_count = count;
    s_list_scroll = clamp(s_list_scroll, s_count - VISIBLE_ROWS);
    return true;
}

const char *convoai_tasks_command(const char *action, const cJSON *json, char *reply, size_t reply_size)
{
    if (!s_mutex) return "tasks_unavailable";
    lock();
    const char *error = NULL;
    if (strcmp(action, "clock_task_list") == 0) {
        if (!read_rows(cJSON_GetObjectItemCaseSensitive(json, "rows"))) error = "invalid_tasks";
    } else if (strcmp(action, "clock_task_image_request") == 0) {
        if ((s_page == TASK_DETAIL || s_page == TASK_IMAGE) && s_detail_pending) {
            snprintf(reply, reply_size, "{\"ok\":true,\"request\":%lu,\"id\":\"%s\",\"detail\":true}",
                     (unsigned long)s_request, s_selected.id);
        } else if (image_waiting_locked()) {
            snprintf(reply, reply_size, "{\"ok\":true,\"request\":%lu,\"id\":\"%s\",\"image\":%d}",
                     (unsigned long)s_request, s_selected.id, s_image_index);
        } else {
            snprintf(reply, reply_size, "{\"ok\":true}");
        }
        unlock();
        return NULL;
    } else if ((s_page != TASK_IMAGE && s_page != TASK_DETAIL) ||
               cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(json, "request")) != s_request) {
        error = "stale_image_request";
    } else if (strcmp(action, "clock_task_detail") == 0) {
        if (!copy_text(s_detail_result, sizeof(s_detail_result), json, "result") ||
            !copy_text(s_detail_next, sizeof(s_detail_next), json, "next")) {
            error = "invalid_task_detail";
        }
        s_detail_pending = false;
    } else if (strcmp(action, "clock_task_image_begin") == 0) {
        double w = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(json, "width"));
        double h = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(json, "height"));
        if (w < 1 || w > IMAGE_SIDE || h < 1 || h > IMAGE_SIDE || !(w == w && h == h)) {
            error = "invalid_image_size";
        } else {
            if (!s_image) s_image = heap_caps_malloc(IMAGE_SIDE * IMAGE_SIDE * 2U, MALLOC_CAP_SPIRAM);
            if (!s_image) error = "image_memory";
            else {
                s_width = (int)w;
                s_height = (int)h;
                s_image_bytes = 0;
                s_image_progress_us = esp_timer_get_time();
            }
        }
    } else if (strcmp(action, "clock_task_image_chunk") == 0) {
        const char *encoded = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "data"));
        double offset = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(json, "offset"));
        unsigned char chunk[IMAGE_CHUNK_BYTES];
        size_t length = 0;
        if (!s_image || !s_width || !encoded || offset != s_image_bytes ||
            mbedtls_base64_decode(chunk, sizeof(chunk), &length, (const unsigned char *)encoded, strlen(encoded)) != 0 ||
            !length || s_image_bytes + length > (size_t)s_width * s_height * 2U) {
            error = "invalid_image_chunk";
        } else {
            memcpy((unsigned char *)s_image + s_image_bytes, chunk, length);
            s_image_bytes += length;
            s_image_progress_us = esp_timer_get_time();
        }
    } else if (strcmp(action, "clock_task_image_error") == 0) {
        s_image_failed = true;
    } else {
        error = "unsupported_action";
    }
    if (!error) snprintf(reply, reply_size, "{\"ok\":true}");
    unlock();
    if (!error && s_dirty) s_dirty();
    return error;
}
