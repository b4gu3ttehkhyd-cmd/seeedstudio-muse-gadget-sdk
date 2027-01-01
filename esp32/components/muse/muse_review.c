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

#include "muse_review.h"

#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_log.h"
#endif
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "muse_chat_priv.h"
#include "muse_text.h"

#define REVIEW_CAP MUSE_REVIEW_CAP

static SemaphoreHandle_t s_lock;
static char *s_text;
static uint32_t s_turn, s_next_turn, s_version;
static uint32_t s_first_turn;   /* the first turn whose reply may still be stored (muse_review_forget()) */
static bool s_have_turn, s_active, s_shortened, s_failed;
static uint32_t s_content_version;
static int s_page, s_pages;   /* s_pages: 0 until the text is paged */

/* History + notes rings (muse_review.h): one PSRAM block each, allocated on
 * first use so boards that never store a turn pay nothing. Entries are
 * fixed-size slots; s_hist_head/s_note_head index the next slot to write. */
typedef struct {
    uint32_t turn;
    char user[MUSE_HISTORY_USER_CAP];
    char reply[MUSE_HISTORY_REPLY_CAP];
} hist_entry_t;
static hist_entry_t *s_hist;
static int s_hist_count, s_hist_head;
static char (*s_notes)[MUSE_NOTE_CAP];
static int s_note_count, s_note_head;
static uint32_t s_hist_revision;

/* Cut a slot's text on a UTF-8 boundary, as the review text is cut. */
static void slot_cut(char *text)
{
    size_t len = strlen(text);
    if (!len) return;
    size_t at = len - 1;
    while (at && ((unsigned char)text[at] & 0xc0) == 0x80) at--;
    unsigned char lead = (unsigned char)text[at];
    size_t need = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (len - at < need) text[at] = '\0';
}

static bool hist_alloc_locked(void)
{
    if (!s_hist) {
        s_hist = heap_caps_malloc(sizeof(hist_entry_t) * MUSE_HISTORY_TURNS,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_hist) memset(s_hist, 0, sizeof(hist_entry_t) * MUSE_HISTORY_TURNS);
    }
    return s_hist != NULL;
}

/* The slot for `turn`: the newest entry if it is this turn's, else a fresh
 * (recycled) slot. Lock held. */
static hist_entry_t *hist_slot_locked(uint32_t turn)
{
    if (!hist_alloc_locked()) return NULL;
    if (s_hist_count) {
        hist_entry_t *newest = &s_hist[(s_hist_head + MUSE_HISTORY_TURNS - 1) % MUSE_HISTORY_TURNS];
        if (newest->turn == turn) return newest;
    }
    hist_entry_t *slot = &s_hist[s_hist_head];
    memset(slot, 0, sizeof(*slot));
    slot->turn = turn;
    s_hist_head = (s_hist_head + 1) % MUSE_HISTORY_TURNS;
    if (s_hist_count < MUSE_HISTORY_TURNS) s_hist_count++;
    return slot;
}

static void hist_reply_locked(uint32_t turn, const char *text)
{
    if (!text || !text[0]) return;
    hist_entry_t *slot = hist_slot_locked(turn);
    if (!slot) return;
    /* The same reply arriving live and again from a history fetch (or
     * stored again when a held row is finally played) shows once. */
    size_t have = strlen(slot->reply), add = strlen(text);
    if (have >= add && !strcmp(slot->reply + have - add, text)
        && (have == add || (have >= add + 2 && slot->reply[have - add - 1] == '\n'))) return;
    if (slot->reply[0]) strlcat(slot->reply, "\n\n", sizeof(slot->reply));
    strlcat(slot->reply, text, sizeof(slot->reply));
    slot_cut(slot->reply);
    s_hist_revision++;
}

void muse_history_add_user(uint32_t turn, const char *text)
{
    if (!s_lock || !text || !text[0]) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if ((int32_t)(turn - s_first_turn) >= 0) {
        hist_entry_t *slot = hist_slot_locked(turn);
        if (slot) {
            strlcpy(slot->user, text, sizeof(slot->user));
            slot_cut(slot->user);
            s_hist_revision++;
        }
    }
    xSemaphoreGive(s_lock);
}

void muse_history_add_reply(uint32_t turn, const char *text)
{
    if (!s_lock || !text || !text[0]) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if ((int32_t)(turn - s_first_turn) >= 0) hist_reply_locked(turn, text);
    xSemaphoreGive(s_lock);
}

void muse_notes_add(const char *text)
{
    if (!s_lock || !text || !text[0]) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_notes) {
        s_notes = heap_caps_malloc(sizeof(*s_notes) * MUSE_NOTES_MAX,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_notes) memset(s_notes, 0, sizeof(*s_notes) * MUSE_NOTES_MAX);
    }
    if (s_notes) {
        strlcpy(s_notes[s_note_head], text, MUSE_NOTE_CAP);
        slot_cut(s_notes[s_note_head]);
        s_note_head = (s_note_head + 1) % MUSE_NOTES_MAX;
        if (s_note_count < MUSE_NOTES_MAX) s_note_count++;
        s_hist_revision++;
    }
    xSemaphoreGive(s_lock);
}

int muse_history_count(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int count = s_hist_count;
    xSemaphoreGive(s_lock);
    return count;
}

bool muse_history_get(int index, char *user, size_t user_cap, char *reply, size_t reply_cap)
{
    if (!s_lock || index < 0) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_hist && index < s_hist_count;
    if (ok) {
        const hist_entry_t *slot =
            &s_hist[(s_hist_head + MUSE_HISTORY_TURNS - 1 - index) % MUSE_HISTORY_TURNS];
        if (user && user_cap) strlcpy(user, slot->user, user_cap);
        if (reply && reply_cap) strlcpy(reply, slot->reply, reply_cap);
    }
    xSemaphoreGive(s_lock);
    return ok;
}

int muse_notes_count(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int count = s_note_count;
    xSemaphoreGive(s_lock);
    return count;
}

bool muse_notes_get(int index, char *out, size_t cap)
{
    if (!s_lock || index < 0 || !out || !cap) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_notes && index < s_note_count;
    if (ok) {
        strlcpy(out, s_notes[(s_note_head + MUSE_NOTES_MAX - 1 - index) % MUSE_NOTES_MAX], cap);
    }
    xSemaphoreGive(s_lock);
    return ok;
}

uint32_t muse_history_revision(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t revision = s_hist_revision;
    xSemaphoreGive(s_lock);
    return revision;
}

esp_err_t muse_review_init(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    return s_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

uint32_t muse_review_turn(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t turn = ++s_next_turn;
    xSemaphoreGive(s_lock);
    return turn;
}

void muse_review_store(uint32_t turn, const char *text)
{
    muse_review_store_complete(turn, text, false);
}

void muse_review_store_complete(uint32_t turn, const char *text, bool shortened)
{
    if (!s_lock || !text || !text[0]) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if ((int32_t)(turn - s_first_turn) < 0) {   /* a turn handed out before the account changed: never stored */
        xSemaphoreGive(s_lock);
        return;
    }
    if (!s_text) s_text = heap_caps_malloc(REVIEW_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_failed = !s_text;
#ifdef ESP_PLATFORM
    if (s_failed) ESP_LOGW("muse_review", "reply storage allocation failed");
#endif
    if (s_text) {
        s_content_version++;
        bool fresh = !s_have_turn || turn != s_turn;
        s_version++;
        if (fresh) {
            s_text[0] = '\0';
            s_shortened = false;
            s_turn = turn;
            s_have_turn = true;
            s_active = false;
            s_page = 0;
        } else if (s_text[0] && !s_shortened) {
            strlcat(s_text, "\n\n", REVIEW_CAP);
        }
        if (!s_shortened) {
            size_t used = strlen(s_text);
            if (strlen(text) >= REVIEW_CAP - used) shortened = true;
            strlcat(s_text, text, REVIEW_CAP);
        }
        s_shortened |= shortened;
        s_pages = 0;   /* steps before the next paging aren't clamped to the old count */
        /* Truncation must not leave half a UTF-8 character at the end. */
        size_t len = strlen(s_text);
        if (len) {
            size_t at = len - 1;
            while (at && ((unsigned char)s_text[at] & 0xc0) == 0x80) at--;
            unsigned char lead = (unsigned char)s_text[at];
            size_t need = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
            if (len - at < need) s_text[at] = '\0';
        }
        hist_reply_locked(turn, text);   /* the history page's copy, cut to its slot */
    }
    xSemaphoreGive(s_lock);
}

void muse_review_forget(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_text) memset(s_text, 0, REVIEW_CAP);
    if (s_hist) memset(s_hist, 0, sizeof(hist_entry_t) * MUSE_HISTORY_TURNS);
    if (s_notes) memset(s_notes, 0, sizeof(*s_notes) * MUSE_NOTES_MAX);
    s_hist_count = s_hist_head = s_note_count = s_note_head = 0;
    s_hist_revision++;
    s_have_turn = s_active = s_shortened = s_failed = false;
    s_page = s_pages = 0;
    s_content_version++;
    s_version++;
    s_first_turn = s_next_turn + 1;
    xSemaphoreGive(s_lock);
}

void muse_review_unavailable(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_failed = true;
    xSemaphoreGive(s_lock);
}

void muse_review_snapshot(char *out, size_t cap, muse_review_snapshot_t *snapshot)
{
    *snapshot = (muse_review_snapshot_t){0};
    if (out && cap) out[0] = '\0';
    if (!s_lock) { snapshot->failed = true; return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snapshot->revision = s_content_version;
    snapshot->epoch = s_first_turn;
    snapshot->available = s_text && s_text[0];
    snapshot->failed = s_failed;
    snapshot->shortened = s_shortened;
    if (out && cap && snapshot->available) strlcpy(out, s_text, cap);
    xSemaphoreGive(s_lock);
}

bool muse_review_step(int direction)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool have = s_text && s_text[0];
    if (have) {
        s_version++;
        if (!s_active) {
            s_active = true;
            s_page = 0;
        } else {
            s_page += direction;
            if (s_page < 0) s_page = 0;
            if (s_pages && s_page >= s_pages) s_page = s_pages - 1;
        }
    }
    xSemaphoreGive(s_lock);
    return have;
}

void muse_review_close(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active) s_version++;
    s_active = false;
    xSemaphoreGive(s_lock);
}

bool muse_review_active(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_active;
    xSemaphoreGive(s_lock);
    return active;
}

bool muse_review_page(char *out, size_t cap, int *page, int *pages)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_active && s_text && s_text[0];
    if (active) {
        s_pages = muse_chat_caption_page(s_text, s_page, out, cap);
        if (s_pages) muse_text_to_caption(out, cap);
        if (!s_pages) {
            s_active = active = false;
            s_version++;
        } else {
            if (s_page >= s_pages) s_page = s_pages - 1;
            *page = s_page + 1;
            *pages = s_pages;
        }
    }
    xSemaphoreGive(s_lock);
    return active;
}

bool muse_review_frame(muse_review_view_t *view, char *out, size_t cap, bool *changed)
{
    *changed = false;
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_active && s_text && s_text[0];
    uint32_t version = s_version;
    xSemaphoreGive(s_lock);
    if (active && (!view->shown || view->stale || view->version != version)) {
        /* Another store or step in between moves the version again: the next frame catches it. */
        view->version = version;
        view->stale = false;
        active = muse_review_page(out, cap, &view->page, &view->pages);
        *changed = active;
    }
    if (active != view->shown) {
        view->shown = active;
        *changed = true;
    }
    return active;
}
