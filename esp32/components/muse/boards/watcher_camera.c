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

#include "watcher_camera.h"

#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#include "watcher_camera.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "muse_board.h"
#include "muse_chat.h"
#include "sdkconfig.h"
#include "muse_state.h"
#include "muse_ui.h"
#include "rom/tjpgd.h"

/*
 * The Watcher's camera.capture and live preview, on the board's camera
 * (components/camera; board_sensecap_watcher.c registers the Himax). The
 * camera is powered only while a capture or the preview runs.
 */

static const char *TAG = "watcher.camera";
static SemaphoreHandle_t s_lock;     /* s_last, s_pending, the gallery */
static uint8_t *s_last;              /* the preview's newest frame, a JPEG */
static size_t s_last_len;
static atomic_bool s_preview_active;
static atomic_bool s_busy;           /* a capture, or the preview starting or stopping */
static bool s_preview_saved;         /* this preview's frame already went to the gallery */

/*
 * Preview pipeline (Phase 2): the stream task only copies each frame into
 * the pending slot, replacing (dropping) a frame the decoder hasn't taken
 * yet — latest frame wins, stale frames never queue. A decode task draws
 * the pending frame; stopping bumps s_generation so a decode in flight
 * aborts at the next MCU instead of finishing a stale frame.
 */
static uint8_t *s_pending;
static size_t s_pending_len;
static SemaphoreHandle_t s_pending_sem;
static atomic_uint s_generation;
static atomic_uint s_dropped;
static bool s_decode_started;

#define CAMERA_PREVIEW_SIZE 412
#define CAMERA_JPEG_POOL 3100
#define GALLERY_JPEG_MAX (160 * 1024)

typedef struct {
    const uint8_t *data;
    size_t length;
    size_t offset;
} jpeg_source_t;

static UINT jpeg_read(JDEC *jd, BYTE *buffer, UINT count)
{
    jpeg_source_t *src = jd->device;
    size_t remain = src->length - src->offset;
    if (count > remain) count = remain;
    if (buffer && count) memcpy(buffer, src->data + src->offset, count);
    src->offset += count;
    return count;
}

static unsigned s_draw_generation;   /* decode task: the generation being drawn */
/* The frame being decoded, byte-swapped RGB565 as muse_ui_image_draw takes
 * it. Decoding into this back buffer and blitting only a finished frame
 * keeps LVGL from flushing a half-drawn MCU band over the previous frame
 * (the old direct-to-screen decode tore/glitched every frame). */
static uint16_t *s_preview_rgb;
static int s_preview_factor;   /* 2 when the JPEG decoded at half size */

static UINT jpeg_draw(JDEC *jd, void *bitmap, JRECT *rect)
{
    (void)jd;
    if (atomic_load(&s_generation) != s_draw_generation) return 0;   /* stopped: abort */
    int source_w = rect->right - rect->left + 1;
    const uint8_t *rgb = bitmap;
    uint8_t *dst = (uint8_t *)s_preview_rgb;
    for (int y = rect->top; y <= rect->bottom; y++) {
        int dy = y * s_preview_factor;
        if (dy >= CAMERA_PREVIEW_SIZE) break;
        for (int x = rect->left; x <= rect->right; x++) {
            int dx = x * s_preview_factor;
            if (dx >= CAMERA_PREVIEW_SIZE) break;
            size_t si = ((size_t)(y - rect->top) * source_w + (x - rect->left)) * 3;
            uint16_t px = ((rgb[si] & 0xF8) << 8) | ((rgb[si + 1] & 0xFC) << 3) | (rgb[si + 2] >> 3);
            for (int oy = 0; oy < s_preview_factor && dy + oy < CAMERA_PREVIEW_SIZE; oy++) {
                size_t di = ((size_t)(dy + oy) * CAMERA_PREVIEW_SIZE + dx) * 2;
                for (int ox = 0; ox < s_preview_factor && dx + ox < CAMERA_PREVIEW_SIZE; ox++) {
                    dst[di + ox * 2] = px >> 8;
                    dst[di + ox * 2 + 1] = px & 0xFF;
                }
            }
        }
    }
    return 1;
}

static void preview_draw(const uint8_t *jpeg, size_t len)
{
    /* One pool, kept: the decode task is its only user. */
    static void *pool;
    if (!pool) pool = heap_caps_malloc(CAMERA_JPEG_POOL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pool) return;
    if (!s_preview_rgb) {
        s_preview_rgb = heap_caps_malloc((size_t)CAMERA_PREVIEW_SIZE * CAMERA_PREVIEW_SIZE * 2,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_preview_rgb) return;
    }
    jpeg_source_t src = { .data = jpeg, .length = len };
    JDEC jd = {0};  /* the ROM decoder doesn't clear it */
    if (jd_prepare(&jd, jpeg_read, pool, CAMERA_JPEG_POOL, &src) != JDR_OK) return;
    if (jd.width > 416 || jd.height > 416) {
        muse_state_set_caption("CAMERA FRAME TOO LARGE");
        return;
    }
    /* Half-size decode, upscaled into the back buffer: a quarter of the
     * IDCT work for a viewfinder (the kept photo stays full-size), so the
     * decode stops competing with LVGL and the stream task. */
    int scale = jd.width > CAMERA_PREVIEW_SIZE / 2 || jd.height > CAMERA_PREVIEW_SIZE / 2 ? 1 : 0;
    s_preview_factor = 1 << scale;
    if ((jd.width >> scale) * s_preview_factor < CAMERA_PREVIEW_SIZE
        || (jd.height >> scale) * s_preview_factor < CAMERA_PREVIEW_SIZE) {
        memset(s_preview_rgb, 0, (size_t)CAMERA_PREVIEW_SIZE * CAMERA_PREVIEW_SIZE * 2);
    }
    if (jd_decomp(&jd, jpeg_draw, (BYTE)scale) != JDR_OK) return;
    if (atomic_load(&s_generation) != s_draw_generation || !s_preview_active) return;
    /* One finished frame, in strips: LVGL can only ever flush whole frames. */
    for (int y = 0; y < CAMERA_PREVIEW_SIZE; y += 32) {
        int rows = CAMERA_PREVIEW_SIZE - y < 32 ? CAMERA_PREVIEW_SIZE - y : 32;
        muse_ui_image_draw(0, y, CAMERA_PREVIEW_SIZE, rows,
                           s_preview_rgb + (size_t)y * CAMERA_PREVIEW_SIZE);
    }
}

/* Draws the newest pending frame; a frame replaced before this takes it
 * was dropped, never drawn late. */
static void decode_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_pending_sem, portMAX_DELAY);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint8_t *jpeg = s_pending;
        size_t len = s_pending_len;
        s_pending = NULL;
        s_pending_len = 0;
        unsigned generation = atomic_load(&s_generation);
        xSemaphoreGive(s_lock);
        if (!jpeg) continue;
        /* The frame on screen becomes s_last (the shutter's photo), so the
         * stream task makes one copy per frame, not two. Adopted under the
         * lock only while this preview still runs: preview_stop_begin()
         * clears s_preview_active before taking the lock, so a frame adopted
         * before it is freed by preview_stop_finish(), and one arriving
         * after is dropped here instead of going stale. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool adopt = s_preview_active && generation == atomic_load(&s_generation);
        if (adopt) {
            free(s_last);
            s_last = jpeg;
            s_last_len = len;
        }
        xSemaphoreGive(s_lock);
        if (!adopt) {
            free(jpeg);
            continue;
        }
        s_draw_generation = generation;
        preview_draw(jpeg, len);   /* s_last now: freed only under s_lock, never mutated */
    }
}

static bool decode_start(void)
{
    if (s_decode_started) return true;
    if (!s_pending_sem) s_pending_sem = xSemaphoreCreateBinary();
    if (!s_pending_sem) return false;
    if (xTaskCreateWithCaps(decode_task, "camera_draw", 8192, NULL, 4, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        return false;
    }
    s_decode_started = true;
    return true;
}

/* Each streamed frame: kept for a capture during the preview, and handed
 * to the decoder as the pending frame. Never decodes here, so the stream
 * task is back reading the next frame at once. */
static void on_frame(const camera_frame_t *frame, void *ctx)
{
    (void)ctx;
    if (!s_preview_active) return;
    uint8_t *pending = heap_caps_malloc(frame->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pending) memcpy(pending, frame->jpeg, frame->len);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (pending) {
        if (s_pending) atomic_fetch_add(&s_dropped, 1);   /* stale: replaced undrawn */
        free(s_pending);
        s_pending = pending;
        s_pending_len = frame->len;
    }
    xSemaphoreGive(s_lock);
    if (pending) xSemaphoreGive(s_pending_sem);
}

/* ---- Gallery: last photos as JPEGs in PSRAM (watcher_camera.h) ---- */

static uint8_t *s_gallery[WATCHER_GALLERY_MAX];
static size_t s_gallery_len[WATCHER_GALLERY_MAX];
static int s_gallery_count, s_gallery_head;   /* head: next slot to write */
static atomic_uint s_gallery_revision;

/* Keeps a copy of a taken photo. s_lock held (the source may be s_last). */
static void gallery_add_locked(const uint8_t *jpeg, size_t len)
{
    if (!jpeg || !len || len > GALLERY_JPEG_MAX) return;
    uint8_t *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) return;
    memcpy(copy, jpeg, len);
    free(s_gallery[s_gallery_head]);
    s_gallery[s_gallery_head] = copy;
    s_gallery_len[s_gallery_head] = len;
    s_gallery_head = (s_gallery_head + 1) % WATCHER_GALLERY_MAX;
    if (s_gallery_count < WATCHER_GALLERY_MAX) s_gallery_count++;
    atomic_fetch_add(&s_gallery_revision, 1);
    ESP_LOGI(TAG, "gallery: %u-byte photo kept (%d)", (unsigned)len, s_gallery_count);
}

static void gallery_add(const uint8_t *jpeg, size_t len)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    gallery_add_locked(jpeg, len);
    xSemaphoreGive(s_lock);
}

int watcher_gallery_count(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int count = s_gallery_count;
    xSemaphoreGive(s_lock);
    return count;
}

uint32_t watcher_gallery_revision(void)
{
    return atomic_load(&s_gallery_revision);
}

bool watcher_gallery_delete(int index)
{
    if (index < 0 || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = index < s_gallery_count;
    if (ok) {
        /* Rebuild oldest-first without the deleted photo, so the ring's
         * head/count stay the only bookkeeping. */
        uint8_t *keep[WATCHER_GALLERY_MAX];
        size_t keep_len[WATCHER_GALLERY_MAX];
        int kept = 0;
        for (int i = 0; i < s_gallery_count; i++) {
            int slot = (s_gallery_head + WATCHER_GALLERY_MAX - s_gallery_count + i) % WATCHER_GALLERY_MAX;
            if (i == s_gallery_count - 1 - index) {
                free(s_gallery[slot]);
            } else {
                keep[kept] = s_gallery[slot];
                keep_len[kept] = s_gallery_len[slot];
                kept++;
            }
        }
        for (int i = 0; i < WATCHER_GALLERY_MAX; i++) {
            s_gallery[i] = i < kept ? keep[i] : NULL;
            s_gallery_len[i] = i < kept ? keep_len[i] : 0;
        }
        s_gallery_count = kept;
        s_gallery_head = kept % WATCHER_GALLERY_MAX;
        atomic_fetch_add(&s_gallery_revision, 1);
        ESP_LOGI(TAG, "gallery: photo deleted (%d left)", kept);
    }
    xSemaphoreGive(s_lock);
    return ok;
}

/* The gallery decode target: one cached RGB565 frame, LVGL task only. */
static uint16_t *s_gallery_rgb;
static int s_gallery_rgb_w, s_gallery_rgb_h;
static uint8_t *s_gallery_src;
static size_t s_gallery_src_len;
static int s_gallery_scale;
static int s_gallery_cached_index = -1;      /* LVGL task only, with the buffer above */
static uint32_t s_gallery_cached_revision;

static UINT gallery_draw(JDEC *jd, void *bitmap, JRECT *rect)
{
    (void)jd;
    int w = rect->right - rect->left + 1, h = rect->bottom - rect->top + 1;
    const uint8_t *rgb = bitmap;
    for (int y = 0; y < h; y++) {
        int dy = rect->top + y;
        if (dy >= s_gallery_rgb_h) break;
        for (int x = 0; x < w; x++) {
            int dx = rect->left + x;
            if (dx >= s_gallery_rgb_w) break;
            size_t si = ((size_t)y * w + x) * 3;
            s_gallery_rgb[(size_t)dy * s_gallery_rgb_w + dx] =
                (uint16_t)(((rgb[si] & 0xF8) << 8) | ((rgb[si + 1] & 0xFC) << 3) | (rgb[si + 2] >> 3));
        }
    }
    return 1;
}

bool watcher_gallery_frame(int index, const uint16_t **rgb565, int *width, int *height)
{
    if (index < 0 || !s_lock) return false;
    /* Same photo as last time (a page revisit, a status-label refresh):
     * the decoded buffer is still good; don't re-decode on the LVGL task.
     * Any add/delete bumps the revision and misses the cache. */
    if (index == s_gallery_cached_index && s_gallery_rgb
        && watcher_gallery_revision() == s_gallery_cached_revision) {
        *rgb565 = s_gallery_rgb;
        *width = s_gallery_rgb_w;
        *height = s_gallery_rgb_h;
        return true;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = index < s_gallery_count;
    const uint8_t *jpeg = NULL;
    size_t len = 0;
    if (ok) {
        int slot = (s_gallery_head + WATCHER_GALLERY_MAX - 1 - index) % WATCHER_GALLERY_MAX;
        jpeg = s_gallery[slot];
        len = s_gallery_len[slot];
    }
    /* Copy out under the lock: a new photo may recycle the slot while the
     * LVGL task decodes. */
    uint8_t *copy = ok ? heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
    if (copy) memcpy(copy, jpeg, len);
    xSemaphoreGive(s_lock);
    if (!copy) return false;
    free(s_gallery_src);
    s_gallery_src = copy;
    s_gallery_src_len = len;

    static void *pool;
    if (!pool) pool = heap_caps_malloc(CAMERA_JPEG_POOL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!pool) return false;
    jpeg_source_t src = { .data = s_gallery_src, .length = s_gallery_src_len };
    JDEC jd = {0};
    if (jd_prepare(&jd, jpeg_read, pool, CAMERA_JPEG_POOL, &src) != JDR_OK) return false;
    /* A 640x480 still halves to 320x240; a 416 preview draws as-is. */
    s_gallery_scale = jd.width > CAMERA_PREVIEW_SIZE || jd.height > CAMERA_PREVIEW_SIZE ? 1 : 0;
    int w = jd.width >> s_gallery_scale, h = jd.height >> s_gallery_scale;
    if (w > CAMERA_PREVIEW_SIZE) w = CAMERA_PREVIEW_SIZE;
    if (h > CAMERA_PREVIEW_SIZE) h = CAMERA_PREVIEW_SIZE;
    if (w != s_gallery_rgb_w || h != s_gallery_rgb_h || !s_gallery_rgb) {
        free(s_gallery_rgb);
        s_gallery_rgb = heap_caps_malloc((size_t)w * h * sizeof(uint16_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s_gallery_rgb_w = s_gallery_rgb ? w : 0;
        s_gallery_rgb_h = s_gallery_rgb ? h : 0;
        if (!s_gallery_rgb) return false;
    }
    memset(s_gallery_rgb, 0, (size_t)w * h * sizeof(uint16_t));
    if (jd_decomp(&jd, gallery_draw, (BYTE)s_gallery_scale) != JDR_OK) return false;
    s_gallery_cached_index = index;
    s_gallery_cached_revision = watcher_gallery_revision();
    *rgb565 = s_gallery_rgb;
    *width = w;
    *height = h;
    return true;
}

esp_err_t watcher_camera_prepare(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    return s_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

/* `jpeg` as base64, for camera.capture's result. */
static char *to_base64(const uint8_t *jpeg, size_t len)
{
    size_t cap = (len + 2) / 3 * 4 + 1, out = 0;
    char *b64 = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (b64 && mbedtls_base64_encode((unsigned char *)b64, cap, &out, jpeg, len) != 0) {
        free(b64);
        return NULL;
    }
    return b64;
}

bool watcher_gallery_send(int index)
{
    if (index < 0 || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint8_t *copy = NULL;
    size_t len = 0;
    if (index < s_gallery_count) {
        int slot = (s_gallery_head + WATCHER_GALLERY_MAX - 1 - index) % WATCHER_GALLERY_MAX;
        len = s_gallery_len[slot];
        copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (copy) memcpy(copy, s_gallery[slot], len);
    }
    xSemaphoreGive(s_lock);
    if (!copy) return false;
    char *b64 = to_base64(copy, len);
    free(copy);
    if (!b64) return false;
#if CONFIG_MUSE_PHOTO_NOTES
    /* Takes the base64 either way; the photo stays in the gallery too. */
    return muse_chat_send_photo_jpeg(b64, strlen(b64));
#else
    free(b64);
    return false;
#endif
}

static bool capture_frame(char **jpeg_base64, const char **error)
{
    if (s_preview_active) {
        /* The preview has the camera: the frame it's showing is the photo. */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        *jpeg_base64 = s_last ? to_base64(s_last, s_last_len) : NULL;
        bool had = s_last != NULL;
        xSemaphoreGive(s_lock);
        if (*jpeg_base64) {
            /* Also the gallery's; the shutter-stop won't add it twice.
             * s_last may have moved on since the base64 copy: keep the
             * newest frame, which is the one on screen now. */
            xSemaphoreTake(s_lock, portMAX_DELAY);
            gallery_add_locked(s_last, s_last_len);
            s_preview_saved = true;
            xSemaphoreGive(s_lock);
        }
        *error = !had ? "no camera frame yet" : *jpeg_base64 ? NULL : "camera memory allocation failed";
        return *jpeg_base64 != NULL;
    }
    camera_frame_t frame;
    esp_err_t err = camera_capture(&frame);
    if (err != ESP_OK) {
        *error = err == ESP_ERR_TIMEOUT ? "Himax camera did not respond"
                 : err == ESP_ERR_NO_MEM ? "camera memory allocation failed"
                 : err == ESP_ERR_NOT_SUPPORTED ? "camera unavailable"
                                                 : "camera capture failed";
        return false;
    }
    *jpeg_base64 = to_base64(frame.jpeg, frame.len);
    if (*jpeg_base64) gallery_add(frame.jpeg, frame.len);   /* photo notes land here too */
    camera_release(&frame);
    *error = *jpeg_base64 ? NULL : "camera memory allocation failed";
    return *jpeg_base64 != NULL;
}

bool watcher_camera_capture(char **jpeg_base64, const char **error)
{
    if (!jpeg_base64 || !error) return false;
    *jpeg_base64 = NULL;
    if (watcher_camera_prepare() != ESP_OK) {
        *error = "camera memory allocation failed";
        return false;
    }
    if (atomic_exchange(&s_busy, true)) {
        *error = "camera busy";
        return false;
    }
    bool ok = capture_frame(jpeg_base64, error);
    atomic_store(&s_busy, false);
    return ok;
}

/* Stopping, in two halves. Begin is instant: no new frames are taken, a
 * decode in flight aborts at the next MCU, and the shutter's photo is kept
 * — the caller puts the gallery/face back on screen right away. Finish
 * waits for the stream task (a frame read plus AT+BREAK can take the better
 * part of a second; that wait used to happen with the frozen preview still
 * covering the screen, which read as "stuck after taking a picture") and
 * only then frees the frame buffers, once no task can touch them.
 * `keep_photo`: the shutter — the frame on screen goes to the gallery
 * (once). Begin returns whether a frame existed. */
static bool preview_stop_begin(bool keep_photo)
{
    s_preview_active = false;
    atomic_fetch_add(&s_generation, 1);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool have_frame = s_last != NULL;
    if (keep_photo && have_frame && !s_preview_saved) {
        gallery_add_locked(s_last, s_last_len);
    }
    xSemaphoreGive(s_lock);
    return have_frame;
}

static void preview_stop_finish(void)
{
    camera_stream_stop();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    free(s_last);
    s_last = NULL;
    s_last_len = 0;
    free(s_pending);
    s_pending = NULL;
    s_pending_len = 0;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "preview stopped, %u stale frames dropped", atomic_load(&s_dropped));
}

static void preview_toggle_task(void *arg)
{
    (void)arg;
    if (!s_preview_active) {
        if (!decode_start()) {
            muse_state_set_caption("CAMERA MEMORY ERROR");
            atomic_store(&s_busy, false);
            vTaskDeleteWithCaps(NULL);
            return;
        }
        atomic_fetch_add(&s_generation, 1);
        atomic_store(&s_dropped, 0);
        s_preview_saved = false;
        /* Say so at once: powering the Himax up takes a moment, and a
         * silent face for that long reads as a hang. No show_face() slide
         * either — its full-screen animation fought the first frames; the
         * preview image overlays whichever page is up, and the shutter
         * lands on the gallery. */
        s_preview_active = true;
        muse_state_set_caption("OPENING CAMERA...");
        muse_ui_image_hide();
        muse_ui_camera_hint(true);
        esp_err_t err = camera_stream_start(on_frame, NULL);
        if (err != ESP_OK) {
            s_preview_active = false;
            muse_ui_camera_hint(false);
            ESP_LOGW(TAG, "preview didn't start: %s", esp_err_to_name(err));
            muse_state_set_caption(err == ESP_ERR_TIMEOUT ? "HIMAX CAMERA NOT READY" : "CAMERA PREVIEW FAILED");
        } else if (s_preview_active) {
            muse_state_set_caption("LIVE VIEW - TAP IMAGE TO TAKE PHOTO");
        }
    } else {
        bool have_frame = preview_stop_begin(true);
        muse_ui_camera_hint(false);
        muse_ui_image_hide();   /* the frozen frame goes now, not after teardown */
        muse_state_set_caption(have_frame ? "PHOTO CAPTURED" : "NO CAMERA FRAME - TRY AGAIN");
        /* The LVGL post slot holds one function; a bench post in it frees
         * at the next frame tick, so retry briefly rather than stay put. */
        for (int i = 0; have_frame && i < 25 && !muse_ui_run_in_lvgl(muse_ui_goto, "gallery"); i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        preview_stop_finish();
    }
    atomic_store(&s_busy, false);
    vTaskDeleteWithCaps(NULL);
}

bool watcher_camera_preview_active(void)
{
    return s_preview_active;
}

void watcher_camera_preview_close(void)
{
    if (!s_preview_active || atomic_exchange(&s_busy, true)) return;
    preview_stop_begin(false);   /* a decode in flight aborts at the next MCU */
    muse_ui_camera_hint(false);
    muse_ui_image_hide();
    preview_stop_finish();
    atomic_store(&s_busy, false);
}

void watcher_camera_preview_toggle(void)
{
    if (watcher_camera_prepare() != ESP_OK) {
        muse_state_set_caption("CAMERA MEMORY ERROR");
        return;
    }
    if (atomic_exchange(&s_busy, true)) return;
    if (xTaskCreateWithCaps(preview_toggle_task, "camera_view", 8192, NULL, 4, NULL,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
        != pdPASS) {
        ESP_LOGE(TAG, "could not start camera preview task");
        atomic_store(&s_busy, false);
    }
}
