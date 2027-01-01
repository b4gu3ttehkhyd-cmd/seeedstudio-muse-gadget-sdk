/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "muse_latest_reply.h"
#include "muse_theme_lvgl.h"

#include <stdio.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "muse_lang.h"
#include "muse_review.h"
#include "muse_chat.h"
#include "muse_clock.h"
#include "muse_schedule.h"
#include "muse_text.h"
#include "muse_state.h"
#include "muse_ui.h"
#include "muse_voice.h"
#include "muse_input.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_WATCHER_CAMERA
#include "boards/watcher_camera.h"
#endif

/* The Watcher's extra pages (history, notes, gallery) left of the latest
 * reply; other boards keep the single latest-reply tile. */
#if CONFIG_MUSE_BOARD_SENSECAP_WATCHER
#define WATCHER_PAGES 1
#else
#define WATCHER_PAGES 0
#endif

static lv_obj_t *s_tile, *s_scroll, *s_label, *s_new, *s_previous_label;
static char *s_display, *s_previous_display;
static bool s_transition;
static bool s_visible;
static uint32_t s_revision;
static uint32_t s_epoch;   /* the account the copy shown is from (muse_review_snapshot_t.epoch) */
static muse_latest_reply_font_t s_font_for;
static int s_scroll_w = 320, s_scroll_h = 280;
#if WATCHER_PAGES
static lv_obj_t *s_history_tile, *s_notes_tile, *s_gallery_tile, *s_class_tile;
static lv_obj_t *s_class_now, *s_class_detail, *s_class_next;
static int s_class_minute = -1;
static lv_obj_t *s_history_scroll, *s_history_label, *s_notes_scroll, *s_notes_label;
static lv_obj_t *s_gallery_image, *s_gallery_label;
static lv_obj_t *s_record_btn, *s_record_label, *s_pause_btn, *s_pause_label;
static bool s_recording_note;
static int s_notes_height = 466;
static char *s_history_buf, *s_notes_buf;
static uint32_t s_pages_revision;
static bool s_pages_shown;         /* history/notes composed at least once */
static int s_gallery_index;
static uint32_t s_gallery_revision;
static lv_image_dsc_t s_gallery_dsc;
static lv_point_t s_gallery_press;
#endif
static lv_obj_t *s_active_tile;
static atomic_int s_wheel_pending;   /* wheel turns queued for the LVGL task */
static atomic_int s_wheel_flip;      /* wheel page flips queued for the LVGL task */
#if LV_USE_SNAPSHOT
static atomic_int s_bench_action;
bool muse_latest_reply_bench(const char *command)
{
    int action = !strcmp(command, "ui=reply") ? 1
        : !strcmp(command, "ui.reply=down") ? 2
        : !strcmp(command, "ui.reply=new") ? 3
        : !strcmp(command, "ui.reply=test-long") ? 4
        : !strcmp(command, "ui.reply=end") ? 5 : 0;
    if (action) atomic_store(&s_bench_action, action);
    return action != 0;
}
#endif

/* Mark truncation in the display copy without growing its fixed buffer. */
static void prepare_display(char *text, bool shortened)
{
    muse_text_strip_markdown(text, 0);
    muse_text_to_caption(text, MUSE_REVIEW_CAP);
    if (!shortened) return;
    size_t end = strlen(text);
    if (end > MUSE_REVIEW_CAP - 4) {
        end = MUSE_REVIEW_CAP - 4; // three dots and the terminating NUL
        while (end && ((unsigned char)text[end] & 0xc0) == 0x80) end--;
    }
    memcpy(text + end, "...", 4);
}

/* Keep the main screen's caption font and let LVGL measure the full label. */
static void layout_reply(void)
{
    lv_obj_update_layout(s_scroll);
    lv_obj_scroll_to_y(s_scroll, 0, LV_ANIM_OFF);
}

static void load_reply(void)
{
    if (!s_display) {
        s_display = heap_caps_malloc(MUSE_REVIEW_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_display) {
            ESP_LOGW("latest_reply", "display snapshot allocation failed");
            /* Leave an existing view intact; retry on the next visit. */
            lv_label_set_text(s_label, muse_lang_menu("Latest reply unavailable"));
            layout_reply();
            return;
        }
    }
    muse_review_snapshot_t snapshot;
    memset(s_display, 0, MUSE_REVIEW_CAP);   /* nothing of an earlier copy stays past the new one */
    muse_review_snapshot(s_display, MUSE_REVIEW_CAP, &snapshot);
    s_revision = snapshot.revision;
    s_epoch = snapshot.epoch;
    if (snapshot.available) {
        prepare_display(s_display, snapshot.shortened);
        lv_obj_set_style_text_font(s_label, s_font_for(s_display), 0);
        lv_label_set_text_static(s_label, s_display);
    } else {
        const char *none = muse_lang_menu(snapshot.failed ? "Latest reply unavailable" : "No reply yet");
        lv_obj_set_style_text_font(s_label, s_font_for(none), 0);
        lv_label_set_text(s_label, none);
    }
    lv_obj_add_flag(s_new, LV_OBJ_FLAG_HIDDEN);
    layout_reply();
}

static void scroll_reply(void *object, int32_t value)
{
    lv_obj_scroll_to_y(object, value, LV_ANIM_OFF);
}

static void finish_transition(lv_anim_t *animation)
{
    (void)animation;
    if (s_previous_label) lv_obj_delete(s_previous_label);
    if (s_previous_display) heap_caps_free(s_previous_display);
    s_previous_label = NULL;
    s_previous_display = NULL;
    s_transition = false;
    lv_obj_update_layout(s_scroll);
    lv_obj_scroll_to_y(s_scroll, 0, LV_ANIM_OFF);
}

static void new_reply_cb(lv_event_t *event)
{
    (void)event;
    if (s_transition) return;
    char *incoming = heap_caps_malloc(MUSE_REVIEW_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!incoming) {
        ESP_LOGW("latest_reply", "new reply snapshot allocation failed");
        return; // keep the existing answer and offer a retry
    }
    muse_review_snapshot_t snapshot;
    muse_review_snapshot(incoming, MUSE_REVIEW_CAP, &snapshot);
    if (!snapshot.available) { heap_caps_free(incoming); return; }
    prepare_display(incoming, snapshot.shortened);

    int old_y = lv_obj_get_scroll_y(s_scroll);
    s_previous_label = s_label;
    s_previous_display = s_display;
    s_display = incoming;
    s_revision = snapshot.revision;
    s_epoch = snapshot.epoch;
    /* Put the new answer before the old one. Offset the viewport by the same
     * amount, so tapping doesn't jump the text under the reader's finger.
     * Scrolling to zero then brings the new answer into view naturally. */
    s_label = lv_label_create(s_scroll);
    lv_obj_set_width(s_label, s_scroll_w - 12);
    lv_label_set_long_mode(s_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_label, s_font_for(s_display), 0);
    muse_theme_set_style_text_color(s_label, lv_color_hex(0xd8d2ff), 0);
    lv_obj_set_style_text_line_space(s_label, 6, 0);
    lv_obj_set_style_text_align(s_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_remove_flag(s_label, LV_OBJ_FLAG_CLICKABLE);
    lv_label_set_text_static(s_label, s_display);
    lv_obj_update_layout(s_label);
    int shift = lv_obj_get_height(s_label) + 24;
    lv_obj_set_y(s_previous_label, shift);
    lv_obj_update_layout(s_scroll);
    lv_obj_scroll_to_y(s_scroll, old_y + shift, LV_ANIM_OFF);
    lv_obj_add_flag(s_new, LV_OBJ_FLAG_HIDDEN);
    s_transition = true;
    lv_anim_t animation;
    lv_anim_init(&animation);
    lv_anim_set_var(&animation, s_scroll);
    lv_anim_set_exec_cb(&animation, scroll_reply);
    lv_anim_set_values(&animation, lv_obj_get_scroll_y(s_scroll), 0);
    lv_anim_set_duration(&animation, 350);
    lv_anim_set_path_cb(&animation, lv_anim_path_ease_in_out);
    lv_anim_set_completed_cb(&animation, finish_transition);
    lv_anim_start(&animation);
}

#if WATCHER_PAGES
#define HISTORY_BUF_CAP (128 * 1024)
#define NOTES_BUF_CAP (9 * 1024)

/* While recording: Pause/Resume and Stop & send side by side. Idle:
 * one centred Record note button, pause hidden. */
static void notes_buttons_layout(void)
{
    int y = -s_notes_height * 18 / 466;
    if (s_recording_note) {
        if (s_pause_btn) {
            lv_obj_remove_flag(s_pause_btn, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_size(s_pause_btn, 130, 46);
            lv_obj_align(s_pause_btn, LV_ALIGN_BOTTOM_MID, -82, y);
        }
        if (s_record_btn) {
            lv_obj_set_size(s_record_btn, 150, 46);
            lv_obj_align(s_record_btn, LV_ALIGN_BOTTOM_MID, 68, y);
        }
    } else {
        if (s_pause_btn) lv_obj_add_flag(s_pause_btn, LV_OBJ_FLAG_HIDDEN);
        if (s_pause_label) lv_label_set_text(s_pause_label, "Pause");
        if (s_record_btn) {
            lv_obj_set_size(s_record_btn, 190, 46);
            lv_obj_align(s_record_btn, LV_ALIGN_BOTTOM_MID, 0, y);
        }
    }
}

static void record_note_cb(lv_event_t *event)
{
    (void)event;
    s_recording_note = !s_recording_note;
    /* Same voice-note path as holding the wheel: press starts room
     * recording, press again stops and sends; transcript lands in Notes. */
    if (s_recording_note) muse_voice_notes_record(true);   /* nothing sends until Stop; finish clears it */
    else muse_voice_notes_pause(false);   /* Stop while paused sends the whole record */
    muse_input_touch_talk(s_recording_note);
    if (s_record_label) lv_label_set_text(s_record_label, s_recording_note ? "Stop & send" : "Record note");
    notes_buttons_layout();
    muse_state_set_caption(s_recording_note ? "Recording note - tap Stop" : "Sending note");
}

static void pause_note_cb(lv_event_t *event)
{
    (void)event;
    if (!s_recording_note) return;
    bool paused = !muse_voice_notes_paused();
    muse_voice_notes_pause(paused);
    if (s_pause_label) lv_label_set_text(s_pause_label, paused ? "Resume" : "Pause");
    muse_state_set_caption(paused ? "Paused - tap Resume" : "Recording note - tap Stop");
}

static lv_obj_t *make_text_page(lv_obj_t *tileview, int col, const char *title,
                                lv_obj_t **scroll_out, lv_obj_t **label_out, int height)
{
    lv_obj_t *tile = lv_tileview_add_tile(tileview, col, 0, col == 0 ? LV_DIR_RIGHT : LV_DIR_HOR);
    muse_theme_set_style_bg_color(tile, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(tile, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *heading = lv_label_create(tile);
    lv_label_set_text(heading, muse_lang_menu(title));
    lv_obj_set_style_text_font(heading, muse_lang_label_font(lv_label_get_text(heading), &lv_font_unscii_16), 0);
    muse_theme_set_style_text_color(heading, lv_color_hex(0x8b84a8), 0);
    lv_obj_align(heading, LV_ALIGN_TOP_MID, 0, height * 55 / 466);

    lv_obj_t *scroll = lv_obj_create(tile);
    lv_obj_remove_style_all(scroll);
    lv_obj_set_size(scroll, s_scroll_w, s_scroll_h);
    lv_obj_align(scroll, LV_ALIGN_TOP_MID, 0, height * 106 / 466);
    lv_obj_set_scroll_dir(scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(scroll, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_remove_flag(scroll, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_set_style_pad_all(scroll, 4, 0);
    muse_theme_set_style_bg_color(scroll, lv_color_hex(0x8b84a8), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(scroll, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_width(scroll, 2, LV_PART_SCROLLBAR);

    lv_obj_t *label = lv_label_create(scroll);
    lv_obj_set_width(label, s_scroll_w - 12);
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    muse_theme_set_style_text_color(label, lv_color_hex(0xd8d2ff), 0);
    lv_obj_set_style_text_line_space(label, 6, 0);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_remove_flag(label, LV_OBJ_FLAG_CLICKABLE);
    *scroll_out = scroll;
    *label_out = label;
    return tile;
}

static void refresh_history(void)
{
    if (!s_history_buf) {
        s_history_buf = heap_caps_malloc(HISTORY_BUF_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_history_buf) return;
    }
    char *buf = s_history_buf;
    buf[0] = '\0';
    int count = muse_history_count();
    if (!count) {
        strlcpy(buf, "No chat yet.\n\nMain-chat messages appear here live over Wi-Fi. Nothing is stored on the Charm.", HISTORY_BUF_CAP);
    }
    static char *user, *reply;   /* PSRAM scratch, LVGL task only */
    if (!user) user = heap_caps_malloc(MUSE_HISTORY_USER_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!reply) reply = heap_caps_malloc(MUSE_HISTORY_REPLY_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!user || !reply) return;
    /* muse_history_get(0) is the newest turn; compose oldest first so the
     * page reads chronologically, with the latest exchange at the end. */
    for (int i = count - 1; i >= 0; i--) {
        if (!muse_history_get(i, user, MUSE_HISTORY_USER_CAP, reply, MUSE_HISTORY_REPLY_CAP)) break;
        if (user[0]) {
            strlcat(buf, "You: ", HISTORY_BUF_CAP);
            strlcat(buf, user, HISTORY_BUF_CAP);
            strlcat(buf, "\n", HISTORY_BUF_CAP);
        }
        if (reply[0]) {
            strlcat(buf, "Tofu: ", HISTORY_BUF_CAP);
            strlcat(buf, reply, HISTORY_BUF_CAP);
            strlcat(buf, "\n", HISTORY_BUF_CAP);
        }
        if (i > 0) strlcat(buf, "\n", HISTORY_BUF_CAP);
    }
    muse_text_strip_markdown(buf, 0);
    muse_text_to_caption(buf, HISTORY_BUF_CAP);
    int y = lv_obj_get_scroll_y(s_history_scroll);
    lv_obj_set_style_text_font(s_history_label, s_font_for(buf), 0);
    lv_label_set_text_static(s_history_label, buf);
    lv_obj_update_layout(s_history_scroll);
    /* Chronological order puts the latest at the end: open there, but do
     * not yank the page while it is being read. */
    if (!s_pages_shown || s_active_tile != s_history_tile)
        lv_obj_scroll_to_y(s_history_scroll, LV_COORD_MAX, LV_ANIM_OFF);
    else
        lv_obj_scroll_to_y(s_history_scroll, y, LV_ANIM_OFF);
}

static void refresh_notes(void)
{
    if (!s_notes_buf) {
        s_notes_buf = heap_caps_malloc(NOTES_BUF_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_notes_buf) return;
    }
    char *buf = s_notes_buf;
    buf[0] = '\0';
    int count = muse_notes_count();
    if (!count) {
        strlcpy(buf, "No voice notes yet.\n\nNotes you speak are listed here, newest first.", NOTES_BUF_CAP);
    }
    static char *note;   /* PSRAM scratch, LVGL task only */
    if (!note) note = heap_caps_malloc(MUSE_NOTE_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!note) return;
    for (int i = 0; i < count; i++) {
        if (!muse_notes_get(i, note, MUSE_NOTE_CAP)) break;
        strlcat(buf, "- ", NOTES_BUF_CAP);
        strlcat(buf, note, NOTES_BUF_CAP);
        strlcat(buf, "\n\n", NOTES_BUF_CAP);
    }
    muse_text_to_caption(buf, NOTES_BUF_CAP);
    int y = lv_obj_get_scroll_y(s_notes_scroll);
    lv_obj_set_style_text_font(s_notes_label, s_font_for(buf), 0);
    lv_label_set_text_static(s_notes_label, buf);
    lv_obj_update_layout(s_notes_scroll);
    lv_obj_scroll_to_y(s_notes_scroll, y, LV_ANIM_OFF);
}


/* NOW / NEXT class from the baked timetable (muse_schedule.h), Hong
 * Kong school time whatever timezone the Charm is in. Between
 * classes this is the glance: where am I, where do I go next. */
static void fmt_time(char *buf, size_t cap, int minute)
{
    snprintf(buf, cap, "%d:%02d", minute / 60, minute % 60);
}

static void refresh_class(void)
{
    if (!s_class_now) return;
    int64_t unix_ms;
    int16_t off;
    uint8_t flags;
    muse_clock_get(&unix_ms, &off, &flags);
    if (unix_ms == INT64_MIN) {
        lv_label_set_text(s_class_now, "Clock not set");
        lv_label_set_text(s_class_detail, "Connect once to sync time");
        lv_label_set_text(s_class_next, "");
        return;
    }
    time_t hk = (time_t)(unix_ms / 1000) + 8 * 3600;   /* Asia/Hong_Kong, no DST */
    struct tm tm;
    gmtime_r(&hk, &tm);
    int dow = tm.tm_wday;   /* 0 Sun .. 6 Sat; table is Mon=1..Fri=5 */
    int minute = tm.tm_hour * 60 + tm.tm_min;
    s_class_minute = minute;
    const muse_class_t *cur = NULL, *next = NULL;
    for (size_t i = 0; i < sizeof(MUSE_CLASSES) / sizeof(MUSE_CLASSES[0]); i++) {
        const muse_class_t *c = &MUSE_CLASSES[i];
        if (c->dow != dow) continue;
        if (minute >= c->start && minute < c->end) cur = c;
        else if (c->start > minute && !next) next = c;
    }
    /* Next school day's first class, for evenings and weekends. */
    const muse_class_t *next_day = NULL;
    int next_day_dow = 0;
    for (int add = 1; add <= 7 && !next_day; add++) {
        int d = (dow + add) % 7;
        if (d < 1 || d > 5) continue;
        for (size_t i = 0; i < sizeof(MUSE_CLASSES) / sizeof(MUSE_CLASSES[0]); i++) {
            if (MUSE_CLASSES[i].dow == d) { next_day = &MUSE_CLASSES[i]; next_day_dow = d; break; }
        }
    }
    static const char *DAYS[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    char buf[160], t1[8], t2[8];
    if (cur) {
        lv_label_set_text(s_class_now, cur->name);
        fmt_time(t1, sizeof(t1), cur->end);
        snprintf(buf, sizeof(buf), "%s  ·  %d min left (to %s)", cur->room, cur->end - minute, t1);
        lv_label_set_text(s_class_detail, buf);
    } else if (dow >= 1 && dow <= 5 && next && minute >= 755 && minute < 810) {
        lv_label_set_text(s_class_now, "Lunch");
        snprintf(buf, sizeof(buf), "%d min left", 810 - minute);
        lv_label_set_text(s_class_detail, buf);
    } else if (dow >= 1 && dow <= 5 && next && minute >= 480) {
        lv_label_set_text(s_class_now, "Break");
        fmt_time(t1, sizeof(t1), next->start);
        snprintf(buf, sizeof(buf), "next class at %s", t1);
        lv_label_set_text(s_class_detail, buf);
    } else if (dow >= 1 && dow <= 5 && next) {
        lv_label_set_text(s_class_now, "Before school");
        lv_label_set_text(s_class_detail, "");
    } else if (dow >= 1 && dow <= 5) {
        lv_label_set_text(s_class_now, "Done for today");
        lv_label_set_text(s_class_detail, "");
    } else {
        lv_label_set_text(s_class_now, "No school");
        lv_label_set_text(s_class_detail, "weekend");
    }
    if (next) {
        fmt_time(t1, sizeof(t1), next->start);
        fmt_time(t2, sizeof(t2), next->end);
        snprintf(buf, sizeof(buf), "NEXT\n%s\n%s  ·  %s-%s (in %d min)",
                 next->name, next->room, t1, t2, next->start - minute);
    } else if (next_day) {
        fmt_time(t1, sizeof(t1), next_day->start);
        snprintf(buf, sizeof(buf), "NEXT\n%s\n%s  ·  %s %s", next_day->name, next_day->room,
                 DAYS[next_day_dow], t1);
    } else {
        buf[0] = '\0';
    }
    lv_label_set_text(s_class_next, buf);
}

static lv_obj_t *make_class_page(lv_obj_t *tileview, int col, int height)
{
    lv_obj_t *tile = lv_tileview_add_tile(tileview, col, 0, LV_DIR_HOR);
    muse_theme_set_style_bg_color(tile, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(tile, LV_SCROLLBAR_MODE_OFF);
    lv_obj_t *heading = lv_label_create(tile);
    lv_label_set_text(heading, muse_lang_menu("CLASS"));
    lv_obj_set_style_text_font(heading, muse_lang_label_font(lv_label_get_text(heading), &lv_font_unscii_16), 0);
    muse_theme_set_style_text_color(heading, lv_color_hex(0x8b84a8), 0);
    lv_obj_align(heading, LV_ALIGN_TOP_MID, 0, height * 55 / 466);
    lv_obj_t *now_lbl = lv_label_create(tile);
    lv_label_set_text(now_lbl, "NOW");
    lv_obj_set_style_text_font(now_lbl, &lv_font_montserrat_16, 0);
    muse_theme_set_style_text_color(now_lbl, lv_color_hex(0xa77dff), 0);
    lv_obj_align(now_lbl, LV_ALIGN_TOP_MID, 0, height * 92 / 466);
    s_class_now = lv_label_create(tile);
    lv_obj_set_width(s_class_now, s_scroll_w);
    lv_label_set_long_mode(s_class_now, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_class_now, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_class_now, &lv_font_montserrat_28, 0);
    muse_theme_set_style_text_color(s_class_now, lv_color_hex(0xffffff), 0);
    lv_obj_align(s_class_now, LV_ALIGN_TOP_MID, 0, height * 118 / 466);
    s_class_detail = lv_label_create(tile);
    lv_obj_set_width(s_class_detail, s_scroll_w);
    lv_label_set_long_mode(s_class_detail, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_class_detail, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_class_detail, &lv_font_montserrat_20, 0);
    muse_theme_set_style_text_color(s_class_detail, lv_color_hex(0xd8d2ff), 0);
    lv_obj_align(s_class_detail, LV_ALIGN_TOP_MID, 0, height * 196 / 466);
    s_class_next = lv_label_create(tile);
    lv_obj_set_width(s_class_next, s_scroll_w);
    lv_label_set_long_mode(s_class_next, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_class_next, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(s_class_next, 6, 0);
    lv_obj_set_style_text_font(s_class_next, &lv_font_montserrat_20, 0);
    muse_theme_set_style_text_color(s_class_next, lv_color_hex(0x9fe8c1), 0);
    lv_obj_align(s_class_next, LV_ALIGN_TOP_MID, 0, height * 258 / 466);
    refresh_class();
    return tile;
}

#if CONFIG_MUSE_WATCHER_CAMERA
static void refresh_gallery(void)
{
    int count = watcher_gallery_count();
    s_gallery_revision = watcher_gallery_revision();
    if (!count) {
        lv_obj_add_flag(s_gallery_image, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_gallery_label, "No photos yet.\nTake one with the camera.");
        return;
    }
    if (s_gallery_index >= count) s_gallery_index = 0;
    const uint16_t *rgb = NULL;
    int w = 0, h = 0;
    if (!watcher_gallery_frame(s_gallery_index, &rgb, &w, &h)) {
        lv_obj_add_flag(s_gallery_image, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_gallery_label, "Photo unavailable");
        return;
    }
    s_gallery_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_gallery_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_gallery_dsc.header.w = w;
    s_gallery_dsc.header.h = h;
    s_gallery_dsc.header.stride = w * sizeof(uint16_t);
    s_gallery_dsc.data_size = (size_t)w * h * sizeof(uint16_t);
    s_gallery_dsc.data = (const uint8_t *)rgb;
    lv_image_set_src(s_gallery_image, &s_gallery_dsc);
    lv_obj_remove_flag(s_gallery_image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_center(s_gallery_image);
    lv_label_set_text_fmt(s_gallery_label, "%d / %d   tap for next", s_gallery_index + 1, count);
}

static void gallery_tap_cb(lv_event_t *event)
{
    lv_indev_t *input = lv_event_get_indev(event);
    if (lv_event_get_code(event) == LV_EVENT_PRESSED) {
        if (input) lv_indev_get_point(input, &s_gallery_press);
        return;
    }
    if (lv_event_get_code(event) != LV_EVENT_CLICKED || !input) return;
    lv_point_t point;
    lv_indev_get_point(input, &point);
    int dx = point.x - s_gallery_press.x, dy = point.y - s_gallery_press.y;
    if (dx * dx + dy * dy > 100) return;   /* a swipe to another page, not a tap */
    int count = watcher_gallery_count();
    if (count > 1) {
        s_gallery_index = (s_gallery_index + 1) % count;
        refresh_gallery();
    }
}

static void gallery_delete_cb(lv_event_t *event)
{
    (void)event;
    if (watcher_gallery_delete(s_gallery_index)) {
        s_gallery_index = 0;
        refresh_gallery();
        muse_state_set_caption("Photo deleted");
    }
}

static void gallery_send_cb(lv_event_t *event)
{
    (void)event;
    char *photo = watcher_gallery_base64(s_gallery_index);
    if (photo) {
        muse_voice_send_photo(photo);
        muse_state_set_caption("Sending photo to Tofu");
    } else {
        muse_state_set_caption("No photo to send");
    }
}

static lv_obj_t *make_gallery_page(lv_obj_t *tileview, int col, int height)
{
    lv_obj_t *tile = lv_tileview_add_tile(tileview, col, 0, LV_DIR_HOR);
    muse_theme_set_style_bg_color(tile, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(tile, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(tile, gallery_tap_cb, LV_EVENT_ALL, NULL);

    s_gallery_image = lv_image_create(tile);
    lv_obj_remove_flag(s_gallery_image, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_gallery_image, LV_OBJ_FLAG_HIDDEN);
    lv_obj_center(s_gallery_image);

    lv_obj_t *heading = lv_label_create(tile);
    lv_label_set_text(heading, muse_lang_menu("GALLERY"));
    lv_obj_set_style_text_font(heading, muse_lang_label_font(lv_label_get_text(heading), &lv_font_unscii_16), 0);
    muse_theme_set_style_text_color(heading, lv_color_hex(0x8b84a8), 0);
    lv_obj_align(heading, LV_ALIGN_TOP_MID, 0, height * 55 / 466);

    s_gallery_label = lv_label_create(tile);
    lv_obj_set_width(s_gallery_label, s_scroll_w);
    lv_label_set_long_mode(s_gallery_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_gallery_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_gallery_label, s_font_for("No photos yet."), 0);
    muse_theme_set_style_text_color(s_gallery_label, lv_color_hex(0xd8d2ff), 0);
    lv_obj_align(s_gallery_label, LV_ALIGN_BOTTOM_MID, 0, -height * 64 / 466);

    lv_obj_t *send_btn = lv_btn_create(tile);
    lv_obj_set_size(send_btn, 118, 40);
    lv_obj_align(send_btn, LV_ALIGN_BOTTOM_MID, -66, -height * 18 / 466);
    lv_obj_add_event_cb(send_btn, gallery_send_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *send_lbl = lv_label_create(send_btn);
    lv_label_set_text(send_lbl, "Send to Tofu");
    lv_obj_center(send_lbl);

    lv_obj_t *delete_btn = lv_btn_create(tile);
    lv_obj_set_size(delete_btn, 92, 40);
    lv_obj_align(delete_btn, LV_ALIGN_BOTTOM_MID, 72, -height * 18 / 466);
    lv_obj_add_event_cb(delete_btn, gallery_delete_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *delete_lbl = lv_label_create(delete_btn);
    lv_label_set_text(delete_lbl, "Delete");
    lv_obj_center(delete_lbl);
    return tile;
}
#endif /* CONFIG_MUSE_WATCHER_CAMERA */
#endif /* WATCHER_PAGES */

int muse_latest_reply_left_pages(void)
{
#if WATCHER_PAGES && CONFIG_MUSE_WATCHER_CAMERA
    return 5;   /* history, notes, gallery, latest reply, class */
#elif WATCHER_PAGES
    return 4;   /* history, notes, latest reply, class */
#else
    return 1;
#endif
}

bool muse_latest_reply_is_page(lv_obj_t *tile)
{
    if (!tile) return false;
    if (tile == s_tile) return true;
#if WATCHER_PAGES
    return tile == s_history_tile || tile == s_notes_tile || tile == s_gallery_tile || tile == s_class_tile;
#else
    return false;
#endif
}

int muse_latest_reply_dot(lv_obj_t *tile)
{
#if WATCHER_PAGES
    if (tile && tile == s_history_tile) return 0;
    if (tile && tile == s_notes_tile) return 1;
#if CONFIG_MUSE_WATCHER_CAMERA
    if (tile && tile == s_gallery_tile) return 2;
    if (tile && tile == s_tile) return 3;
    if (tile && tile == s_class_tile) return 4;
#else
    if (tile && tile == s_tile) return 2;
    if (tile && tile == s_class_tile) return 3;
#endif
    return -1;
#else
    return tile && tile == s_tile ? 0 : -1;
#endif
}

const char *muse_latest_reply_page_name(lv_obj_t *tile)
{
    if (!tile) return NULL;
#if WATCHER_PAGES
    if (tile == s_history_tile) return "chat";
    if (tile == s_notes_tile) return "notes";
    if (tile == s_gallery_tile) return "gallery";
    if (tile == s_class_tile) return "class";
#endif
    if (tile == s_tile) return "latest_reply";
    return NULL;
}

void muse_latest_reply_set_active(lv_obj_t *tile)
{
    s_active_tile = tile;
#if WATCHER_PAGES
    if (tile == s_history_tile) muse_chat_fetch_history();   /* populate from the VM, not only live */
    if (tile == s_class_tile) refresh_class();
#endif
    muse_latest_reply_set_visible(tile == s_tile);
#if WATCHER_PAGES
    if ((tile == s_history_tile || tile == s_notes_tile)
        && (!s_pages_shown || muse_history_revision() != s_pages_revision)) {
        refresh_history();
        refresh_notes();
        s_pages_revision = muse_history_revision();
        s_pages_shown = true;
    }
#if CONFIG_MUSE_WATCHER_CAMERA
    if (tile == s_gallery_tile && watcher_gallery_revision() != s_gallery_revision) {
        s_gallery_index = 0;   /* a new photo is the one to show */
        refresh_gallery();
    }
#endif
#endif
}

/* Flip to the neighbouring tile page (wheel on face/settings/gallery, or
 * at a text page's scroll edge). LVGL task only. Direction +1 = next page
 * right, -1 = previous page left. No wrap at the ends. */
static void wheel_flip_page(int direction)
{
    if (!s_active_tile) return;
    lv_obj_t *tv = lv_obj_get_parent(s_active_tile);
    if (!tv) return;
    int32_t w = lv_obj_get_width(s_active_tile);
    if (w <= 0) return;
    int32_t want_x = lv_obj_get_x(s_active_tile) + direction * w;
    for (uint32_t i = 0; i < lv_obj_get_child_count(tv); i++) {
        lv_obj_t *tile = lv_obj_get_child(tv, i);
        if (lv_obj_get_x(tile) == want_x && lv_obj_get_y(tile) == lv_obj_get_y(s_active_tile)) {
            lv_tileview_set_tile(tv, tile, LV_ANIM_ON);
            return;
        }
    }
}

bool muse_latest_reply_wheel_flip(int direction)
{
    if (!s_active_tile) return false;
    atomic_fetch_add(&s_wheel_flip, direction > 0 ? 1 : -1);
    return true;
}

bool muse_latest_reply_wheel_scroll(int direction)
{
    lv_obj_t *scroll = NULL;
    if (s_active_tile && s_active_tile == s_tile) scroll = s_scroll;
#if WATCHER_PAGES
    else if (s_active_tile && s_active_tile == s_history_tile) scroll = s_history_scroll;
    else if (s_active_tile && s_active_tile == s_notes_tile) scroll = s_notes_scroll;
#endif
    if (!scroll) return false;
    atomic_fetch_add(&s_wheel_pending, direction > 0 ? 1 : -1);
    return true;
}

bool muse_latest_reply_goto(const char *page)
{
    lv_obj_t *tile = NULL;
#if WATCHER_PAGES
    if (!strcmp(page, "chat") || !strcmp(page, "history")) tile = s_history_tile;
    else if (!strcmp(page, "notes")) tile = s_notes_tile;
    else if (!strcmp(page, "gallery")) tile = s_gallery_tile;
    else if (!strcmp(page, "class")) tile = s_class_tile;
    else
#endif
    if (!strcmp(page, "latest_reply") || !strcmp(page, "reply")) tile = s_tile;
    if (!tile) return false;
    lv_tileview_set_tile(lv_obj_get_parent(tile), tile, LV_ANIM_OFF);
    return true;
}

void muse_latest_reply_build(lv_obj_t *tileview, muse_latest_reply_font_t font_for)
{
    s_font_for = font_for;
    /* Sized from the panel: the 466 px layout as drawn, the Watcher's
     * 412 px round panel scaled to fit (its scroll area was off-screen). */
    int width = lv_display_get_horizontal_resolution(NULL);
    int height = lv_display_get_vertical_resolution(NULL);
    if (width <= 0) width = 466;
    if (height <= 0) height = 466;
    s_scroll_w = width >= 400 ? 320 : width - 72;
    s_scroll_h = height - 186;
    if (s_scroll_h < 120) s_scroll_h = 120;
    int col = 0;
#if WATCHER_PAGES
    /* Left of the face, nearest first when swiping right: latest reply,
     * gallery, notes, history. Columns run the other way. */
    s_history_tile = make_text_page(tileview, col++, "CHAT",
                                    &s_history_scroll, &s_history_label, height);
    s_notes_tile = make_text_page(tileview, col++, "NOTES",
                                  &s_notes_scroll, &s_notes_label, height);
    s_notes_height = height;
    s_pause_btn = lv_btn_create(s_notes_tile);
    muse_theme_set_style_bg_color(s_pause_btn, lv_color_hex(0x4a4468), 0);
    lv_obj_set_style_radius(s_pause_btn, 23, 0);
    lv_obj_add_event_cb(s_pause_btn, pause_note_cb, LV_EVENT_CLICKED, NULL);
    s_pause_label = lv_label_create(s_pause_btn);
    lv_label_set_text(s_pause_label, "Pause");
    lv_obj_center(s_pause_label);
    lv_obj_add_flag(s_pause_btn, LV_OBJ_FLAG_HIDDEN);
    s_record_btn = lv_btn_create(s_notes_tile);
    lv_obj_set_size(s_record_btn, 190, 46);
    lv_obj_align(s_record_btn, LV_ALIGN_BOTTOM_MID, 0, -height * 18 / 466);
    muse_theme_set_style_bg_color(s_record_btn, lv_color_hex(0xa77dff), 0);
    lv_obj_set_style_radius(s_record_btn, 23, 0);
    lv_obj_add_event_cb(s_record_btn, record_note_cb, LV_EVENT_CLICKED, NULL);
    s_record_label = lv_label_create(s_record_btn);
    lv_label_set_text(s_record_label, "Record note");
    lv_obj_center(s_record_label);
#if CONFIG_MUSE_WATCHER_CAMERA
    s_gallery_tile = make_gallery_page(tileview, col++, height);
#endif
#endif
    s_tile = lv_tileview_add_tile(tileview, col, 0, col == 0 ? LV_DIR_RIGHT : LV_DIR_HOR);
    muse_theme_set_style_bg_color(s_tile, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_tile, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(s_tile, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *title = lv_label_create(s_tile);
    lv_label_set_text(title, muse_lang_menu("LATEST REPLY"));
    lv_obj_set_style_text_font(title, muse_lang_label_font(lv_label_get_text(title), &lv_font_unscii_16), 0);
    muse_theme_set_style_text_color(title, lv_color_hex(0x8b84a8), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, height * 55 / 466);

    s_scroll = lv_obj_create(s_tile);
    lv_obj_remove_style_all(s_scroll);
    lv_obj_set_size(s_scroll, s_scroll_w, s_scroll_h);
    lv_obj_align(s_scroll, LV_ALIGN_TOP_MID, 0, height * 106 / 466);
    lv_obj_set_scroll_dir(s_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_scroll, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_remove_flag(s_scroll, LV_OBJ_FLAG_SCROLL_ELASTIC);
    lv_obj_set_style_pad_all(s_scroll, 4, 0);
    muse_theme_set_style_bg_color(s_scroll, lv_color_hex(0x8b84a8), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_scroll, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_width(s_scroll, 2, LV_PART_SCROLLBAR);

    s_label = lv_label_create(s_scroll);
    lv_obj_set_width(s_label, s_scroll_w - 12);
    lv_label_set_long_mode(s_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(s_label, s_font_for(muse_lang_menu("No reply yet")), 0);
    muse_theme_set_style_text_color(s_label, lv_color_hex(0xd8d2ff), 0);
    lv_obj_set_style_text_line_space(s_label, 6, 0);
    lv_obj_set_style_text_align(s_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(s_label, muse_lang_menu("No reply yet"));
    lv_obj_remove_flag(s_label, LV_OBJ_FLAG_CLICKABLE);


    s_new = lv_button_create(s_tile);
    lv_obj_set_size(s_new, 190, 42);
    lv_obj_align(s_new, LV_ALIGN_TOP_MID, 0, height - 94);
    muse_theme_set_style_bg_color(s_new, lv_color_hex(0xa77dff), 0);
    lv_obj_set_style_radius(s_new, 21, 0);
    lv_obj_set_style_shadow_width(s_new, 0, 0);
    lv_obj_t *new_label = lv_label_create(s_new);
    lv_label_set_text(new_label, muse_lang_menu("New reply"));
    lv_obj_set_style_text_font(new_label, muse_lang_label_font(lv_label_get_text(new_label), &lv_font_unscii_16), 0);
    lv_obj_align(new_label, LV_ALIGN_CENTER, -16, 0);
    lv_obj_t *arrow = lv_label_create(s_new);
    lv_label_set_text(arrow, LV_SYMBOL_DOWN);
    lv_obj_set_style_text_font(arrow, &lv_font_montserrat_20, 0);
    lv_obj_align(arrow, LV_ALIGN_CENTER, 76, 0);
    lv_obj_add_event_cb(s_new, new_reply_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_new, LV_OBJ_FLAG_HIDDEN);
#if WATCHER_PAGES
    s_class_tile = make_class_page(tileview, col + 1, height);   /* one swipe right of the face */
#endif
}

lv_obj_t *muse_latest_reply_tile(void) { return s_tile; }

void muse_latest_reply_set_visible(bool visible)
{
    /* Returning is a reread: retain this answer and its scroll position.
     * A newer stored answer is offered by the button instead of replacing it. */
    if (!visible && s_transition) {
        lv_anim_delete(s_scroll, scroll_reply);
        finish_transition(NULL);
    }
    if (visible && !s_visible) {
        muse_review_snapshot_t snapshot;
        muse_review_snapshot(NULL, 0, &snapshot);
        /* The kept answer forgotten (another account, muse_review_forget()): the copy shown goes with it, whatever
         * the new account has stored since. */
        if (!s_display || !s_revision || snapshot.epoch != s_epoch) load_reply();
    }
    s_visible = visible;
}

void muse_latest_reply_tick(void)
{
    int flip = atomic_exchange(&s_wheel_flip, 0);
    while (flip > 0) { wheel_flip_page(1); flip--; }
    while (flip < 0) { wheel_flip_page(-1); flip++; }
    int wheel = atomic_exchange(&s_wheel_pending, 0);
    if (wheel) {
        lv_obj_t *scroll = NULL;
        if (s_active_tile && s_active_tile == s_tile) scroll = s_scroll;
#if WATCHER_PAGES
        else if (s_active_tile && s_active_tile == s_history_tile) scroll = s_history_scroll;
        else if (s_active_tile && s_active_tile == s_notes_tile) scroll = s_notes_scroll;
#endif
        if (scroll) {
            /* Scroll text first; at the edge a further turn flips page
             * instead of dead-ending (wheel must move pages too). */
            int step = wheel > 0 ? 1 : -1;
            for (int n = wheel > 0 ? wheel : -wheel; n > 0; n--) {
                bool at_edge = step > 0 ? lv_obj_get_scroll_bottom(scroll) <= 0
                                        : lv_obj_get_scroll_y(scroll) <= 0;
                if (at_edge) wheel_flip_page(step);
                else lv_obj_scroll_by(scroll, 0, -72 * step, LV_ANIM_OFF);
            }
        }
    }
#if LV_USE_SNAPSHOT
    int action = atomic_exchange(&s_bench_action, 0);
    if (action && s_tile) {
        lv_tileview_set_tile(lv_obj_get_parent(s_tile), s_tile, LV_ANIM_OFF);
        if (action == 2) lv_obj_scroll_by(s_scroll, 0, -200, LV_ANIM_OFF);
        if (action == 4) {
            /* A synthetic oversized answer for repeatable hardware checks. */
            uint32_t turn = muse_review_turn();
            char part[512];
            memset(part, 'a', sizeof(part) - 1);
            for (size_t i = 31; i < sizeof(part) - 1; i += 32) part[i] = '\n';
            part[sizeof(part) - 1] = '\0';
            for (unsigned i = 0; i < 80; i++) muse_review_store(turn, part);
        }
        if (action == 3 || action == 4) new_reply_cb(NULL);
        if (action == 5) lv_obj_scroll_to_y(s_scroll, LV_COORD_MAX, LV_ANIM_OFF);
    }
#endif
#if WATCHER_PAGES
    /* The Record button follows the voice task, not just its own taps:
     * Stop, call end, screen close, or a failed start all clear the
     * recording there, and the button returns to Record note. */
    if (s_active_tile == s_class_tile) {
        int64_t unix_ms; int16_t off; uint8_t flags;
        muse_clock_get(&unix_ms, &off, &flags);
        int minute = unix_ms == INT64_MIN ? -1 : (int)(((unix_ms / 1000 + 8 * 3600) / 60) % 1440);
        if (minute != s_class_minute) refresh_class();
    }
    if (s_recording_note && !muse_voice_notes_recording()) {
        s_recording_note = false;
        if (s_record_label) lv_label_set_text(s_record_label, "Record note");
        notes_buttons_layout();   /* pause hidden/reset with the record button */
    }
    if (s_recording_note && s_pause_label) {
        const char *want = muse_voice_notes_paused() ? "Resume" : "Pause";
        if (strcmp(lv_label_get_text(s_pause_label), want)) lv_label_set_text(s_pause_label, want);
    }
    /* A turn or photo landing while its page is up shows without a swipe. */
    if (muse_history_revision() != s_pages_revision) {   /* sync even if active-tile tracking lagged a swipe */
        refresh_history();
        refresh_notes();
        s_pages_revision = muse_history_revision();
        s_pages_shown = true;
    }
#if CONFIG_MUSE_WATCHER_CAMERA
    if (s_active_tile == s_gallery_tile
        && watcher_gallery_revision() != s_gallery_revision) {
        s_gallery_index = 0;
        refresh_gallery();
    }
#endif
#endif
    if (!s_visible || s_transition) return;
    muse_review_snapshot_t snapshot;
    muse_review_snapshot(NULL, 0, &snapshot);
    if (snapshot.epoch != s_epoch) {
        load_reply();   /* forgotten while shown */
        return;
    }
    lv_obj_set_flag(s_new, LV_OBJ_FLAG_HIDDEN,
                    !snapshot.available || snapshot.revision == s_revision);
}
