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

#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "muse_avatar.h"   /* muse_avatar_files_mount(): the shared "files" mount (main/avatar_files.c) */
#include "muse_board.h"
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
static size_t s_last_len, s_last_cap;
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
static size_t s_pending_len, s_pending_cap;
static uint8_t *s_spare;             /* a drawn frame's buffer, for the next pending frame */
static size_t s_spare_cap;
static SemaphoreHandle_t s_pending_sem;
static atomic_uint s_generation;
static atomic_uint s_dropped;
static bool s_decode_started;

#define CAMERA_PREVIEW_SIZE 412
#define CAMERA_JPEG_POOL 3100
#define GALLERY_JPEG_MAX (160 * 1024)
/* Largest block the decoder emits: a 16x16 MCU. */
#define CAMERA_MCU_PIXELS (16 * 16)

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

/* The frame being decoded, off-screen: LVGL only ever sees a whole frame
 * (one muse_ui_image_draw under its mutex), never MCU strips of a half-new
 * picture — that strip-by-strip draw was the preview tearing/glitching.
 * Decoded at half scale (416 -> 208, a quarter of the pixels) and
 * replicated 2x here: the preview is far smoother, and the photo kept in
 * the gallery is still the full JPEG. Byte-swapped, as muse_ui_image_draw
 * expects. */
static uint16_t *s_frame_rgb;

static UINT jpeg_draw(JDEC *jd, void *bitmap, JRECT *rect)
{
    (void)jd;
    if (atomic_load(&s_generation) != s_draw_generation) return 0;   /* stopped: abort */
    if (!s_frame_rgb) return 0;
    int w = rect->right - rect->left + 1, h = rect->bottom - rect->top + 1;
    const uint8_t *rgb = bitmap;
    for (int y = 0; y < h; y++) {
        int dy = (rect->top + y) * 2;
        if (dy < 0) continue;
        if (dy >= CAMERA_PREVIEW_SIZE) break;
        for (int x = 0; x < w; x++) {
            int dx = CAMERA_PREVIEW_SIZE - 2 - (rect->left + x) * 2;  /* mirrored: opposite of the Himax frame */
            /* Mirroring flips the overflow to the left edge: source
             * columns 206/207 land at dx -2/-4, before the frame buffer.
             * dx only decreases as x grows, so clip by breaking. */
            if (dx < 0) break;
            if (dx >= CAMERA_PREVIEW_SIZE) break;
            size_t si = ((size_t)y * w + x) * 3;
            uint16_t px = (uint16_t)(((rgb[si] & 0xF8) << 8) | ((rgb[si + 1] & 0xFC) << 3) | (rgb[si + 2] >> 3));
            uint16_t swapped = (uint16_t)((px >> 8) | (px << 8));
            uint16_t *dst = s_frame_rgb + (size_t)dy * CAMERA_PREVIEW_SIZE + dx;
            dst[0] = swapped;
            if (dx + 1 < CAMERA_PREVIEW_SIZE) dst[1] = swapped;
            if (dy + 1 < CAMERA_PREVIEW_SIZE) {
                dst[CAMERA_PREVIEW_SIZE] = swapped;
                if (dx + 1 < CAMERA_PREVIEW_SIZE) dst[CAMERA_PREVIEW_SIZE + 1] = swapped;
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
    if (!s_frame_rgb) {
        s_frame_rgb = heap_caps_malloc((size_t)CAMERA_PREVIEW_SIZE * CAMERA_PREVIEW_SIZE * sizeof(uint16_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!pool || !s_frame_rgb) return;
    jpeg_source_t src = { .data = jpeg, .length = len };
    JDEC jd = {0};  /* the ROM decoder doesn't clear it */
    if (jd_prepare(&jd, jpeg_read, pool, CAMERA_JPEG_POOL, &src) == JDR_OK) {
        if (jd.width > 416 || jd.height > 416) {
            muse_state_set_caption("CAMERA FRAME TOO LARGE");
        } else if (jd_decomp(&jd, jpeg_draw, 1) == JDR_OK
                   && atomic_load(&s_generation) == s_draw_generation) {
            muse_ui_image_draw(0, 0, CAMERA_PREVIEW_SIZE, CAMERA_PREVIEW_SIZE, s_frame_rgb);
        }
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
        size_t len = s_pending_len, cap = s_pending_cap;
        s_pending = NULL;
        s_pending_len = s_pending_cap = 0;
        unsigned generation = atomic_load(&s_generation);
        xSemaphoreGive(s_lock);
        if (!jpeg) continue;
        if (s_preview_active && generation == atomic_load(&s_generation)) {
            s_draw_generation = generation;
            preview_draw(jpeg, len);
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!s_spare) {
            s_spare = jpeg;
            s_spare_cap = cap;
            jpeg = NULL;
        }
        xSemaphoreGive(s_lock);
        free(jpeg);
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

/* Grows *buf to hold len bytes (PSRAM); false leaves it untouched. */
static bool buf_fit(uint8_t **buf, size_t *cap, size_t len)
{
    if (*cap >= len) return true;
    uint8_t *grown = heap_caps_realloc(*buf, len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!grown) return false;
    *buf = grown;
    *cap = len;
    return true;
}

/* Each streamed frame: kept for a capture during the preview, and handed
 * to the decoder as the pending frame. Never decodes here, so the stream
 * task is back reading the next frame at once. */
static void on_frame(const camera_frame_t *frame, void *ctx)
{
    (void)ctx;
    if (!s_preview_active) return;
    /* Buffers are reused (s_last, the undrawn pending frame, the decoder's
     * spare), so a steady preview allocates nothing per frame. The copies
     * run under the lock: every other reader of s_last holds it too. */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (buf_fit(&s_last, &s_last_cap, frame->len)) {
        memcpy(s_last, frame->jpeg, frame->len);
        s_last_len = frame->len;
    }
    if (!s_pending && s_spare) {
        s_pending = s_spare;
        s_pending_cap = s_spare_cap;
        s_spare = NULL;
        s_spare_cap = 0;
    }
    bool pending = buf_fit(&s_pending, &s_pending_cap, frame->len);
    if (pending) {
        if (s_pending_len) atomic_fetch_add(&s_dropped, 1);   /* stale: replaced undrawn */
        memcpy(s_pending, frame->jpeg, frame->len);
        s_pending_len = frame->len;
    }
    xSemaphoreGive(s_lock);
    if (pending) xSemaphoreGive(s_pending_sem);
}

/* ---- Gallery: last photos as JPEGs in PSRAM, persisted to flash ----
 *
 * On flash: /files/gallery/<seq>.jpg per photo plus an index file with
 * one seq per line, oldest first. A save writes the photo to a temp
 * name, renames it into place, then rewrites the index the same way,
 * and only then unlinks an evicted/deleted photo — so a power cut
 * leaves either the old index (its photos all still there) or the new
 * one, never an index naming a half-written or deleted file. OTA
 * writes only the inactive app slot, so the files partition (and the
 * gallery) survives an update; only an owner forget wipes it, with
 * the rest of "files". No usable files partition: RAM-only, logged.
 * File I/O runs under s_lock, like the ring it mirrors; captures are
 * the only writers and a 160 KB LittleFS write is tens of ms. */

#define GALLERY_DIR "/files/gallery"
#define GALLERY_INDEX GALLERY_DIR "/index"
#define GALLERY_INDEX_TMP GALLERY_DIR "/index.tmp"

static uint8_t *s_gallery[WATCHER_GALLERY_MAX];
static size_t s_gallery_len[WATCHER_GALLERY_MAX];
static uint32_t s_gallery_seq[WATCHER_GALLERY_MAX];
static int s_gallery_count, s_gallery_head;   /* head: next slot to write */
static atomic_uint s_gallery_revision;
static uint32_t s_gallery_next_seq = 1;
static bool s_gallery_loaded;    /* no load is still owed (read, or a capture beat it) */
static bool s_gallery_store;     /* the flash store is usable: saves may write the index */
static bool s_gallery_on_flash;  /* store up, and the last save/delete reached flash */
static bool s_gallery_warned;    /* the RAM-only degrade was logged */

static void gallery_path(char *out, size_t cap, uint32_t seq, const char *suffix)
{
    snprintf(out, cap, GALLERY_DIR "/%lu.jpg%s", (unsigned long)seq, suffix);
}

/* Rewrites the index from the ring, oldest first. s_lock held. */
static bool gallery_write_index_locked(void)
{
    FILE *f = fopen(GALLERY_INDEX_TMP, "wb");
    if (!f) return false;
    bool ok = true;
    for (int i = s_gallery_count - 1; ok && i >= 0; i--) {
        int slot = (s_gallery_head + WATCHER_GALLERY_MAX - 1 - i) % WATCHER_GALLERY_MAX;
        ok = fprintf(f, "%lu\n", (unsigned long)s_gallery_seq[slot]) > 0;
    }
    ok = fclose(f) == 0 && ok;
    if (!ok) {
        unlink(GALLERY_INDEX_TMP);
        return false;
    }
    return rename(GALLERY_INDEX_TMP, GALLERY_INDEX) == 0;
}

/* Writes one ring photo to its file if that file is missing (an owner
 * forget wiped "files" mid-session, say): the index must never name a
 * photo that isn't there. s_lock held. */
static bool gallery_ensure_file_locked(int slot)
{
    char tmp[48], path[48];
    gallery_path(path, sizeof(path), s_gallery_seq[slot], "");
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size == (off_t)s_gallery_len[slot]) return true;
    gallery_path(tmp, sizeof(tmp), s_gallery_seq[slot], ".tmp");
    FILE *f = fopen(tmp, "wb");
    bool ok = f && fwrite(s_gallery[slot], 1, s_gallery_len[slot], f) == s_gallery_len[slot];
    if (f) ok = fclose(f) == 0 && ok;
    ok = ok && rename(tmp, path) == 0;
    if (!ok) unlink(tmp);
    return ok;
}

static bool gallery_ensure_files_locked(void)
{
    for (int i = 0; i < s_gallery_count; i++) {
        int slot = (s_gallery_head + WATCHER_GALLERY_MAX - 1 - i) % WATCHER_GALLERY_MAX;
        if (!gallery_ensure_file_locked(slot)) return false;
    }
    return true;
}

/* Loads the persisted gallery into an empty ring. s_lock held. False
 * (retry later) while "files" can't mount yet — early boot, while an
 * owner forget is still deciding; a board with no files partition
 * logs once and stays RAM-only. */
static bool gallery_load_locked(void)
{
    if (s_gallery_loaded) return true;
    if (s_gallery_count) {   /* a capture beat the load: keep RAM, never clobber the store */
        s_gallery_loaded = true;
        ESP_LOGW(TAG, "gallery: captured before flash load; RAM-only this boot");
        return true;
    }
    if (!muse_avatar_files_mount()) {
        if (!s_gallery_warned) {
            s_gallery_warned = true;
            ESP_LOGW(TAG, "gallery: files partition unavailable, RAM-only until it mounts");
        }
        return false;
    }
    mkdir(GALLERY_DIR, 0700);
    FILE *f = fopen(GALLERY_INDEX, "rb");
    if (!f) {   /* first boot with persistence: nothing saved yet */
        s_gallery_loaded = s_gallery_store = s_gallery_on_flash = true;
        ESP_LOGI(TAG, "gallery: flash store ready, empty");
        return true;
    }
    uint32_t seqs[WATCHER_GALLERY_MAX];
    int n = 0;
    unsigned long seq;
    while (n < WATCHER_GALLERY_MAX && fscanf(f, "%lu", &seq) == 1) {
        if (seq) seqs[n++] = (uint32_t)seq;
    }
    fclose(f);
    for (int i = 0; i < n; i++) {   /* oldest first, as the ring writes */
        char path[48];
        gallery_path(path, sizeof(path), seqs[i], "");
        FILE *jf = fopen(path, "rb");
        if (!jf) continue;   /* named but gone: skip, never invent a photo */
        fseek(jf, 0, SEEK_END);
        long size = ftell(jf);
        fseek(jf, 0, SEEK_SET);
        uint8_t *jpeg = size > 0 && size <= GALLERY_JPEG_MAX
                            ? heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : NULL;
        if (!jpeg || fread(jpeg, 1, size, jf) != (size_t)size) {
            free(jpeg);
            fclose(jf);
            continue;
        }
        fclose(jf);
        int slot = s_gallery_head;
        s_gallery[slot] = jpeg;
        s_gallery_len[slot] = size;
        s_gallery_seq[slot] = seqs[i];
        s_gallery_head = (s_gallery_head + 1) % WATCHER_GALLERY_MAX;
        s_gallery_count++;
        if (seqs[i] >= s_gallery_next_seq) s_gallery_next_seq = seqs[i] + 1;
    }
    s_gallery_loaded = s_gallery_store = s_gallery_on_flash = true;
    atomic_fetch_add(&s_gallery_revision, 1);
    ESP_LOGI(TAG, "gallery: %d photo(s) loaded from flash", s_gallery_count);
    return true;
}

/* Keeps a copy of a taken photo, on flash too when the store is up.
 * s_lock held (the source may be s_last). */
/* Saved/sent JPEGs carry EXIF orientation 2 (mirror horizontal) so viewers
 * show them the same way as the mirrored preview; pixels are untouched. */
static const uint8_t EXIF_MIRROR[] = {
    0xFF, 0xE1, 0x00, 0x22, 'E', 'x', 'i', 'f', 0, 0,
    'I', 'I', 0x2A, 0, 8, 0, 0, 0, 1, 0,
    0x12, 0x01, 3, 0, 1, 0, 0, 0, 2, 0, 0, 0,
    0, 0, 0, 0,
};
static bool jpeg_has_exif(const uint8_t *jpeg, size_t len)
{
    return len > 10 && jpeg[0] == 0xFF && jpeg[1] == 0xD8 && jpeg[2] == 0xFF && jpeg[3] == 0xE1
           && !memcmp(jpeg + 6, "Exif", 4);
}
static uint8_t *jpeg_mirrored_copy(const uint8_t *jpeg, size_t len, size_t *out_len)
{
    if (len < 2 || jpeg[0] != 0xFF || jpeg[1] != 0xD8 || jpeg_has_exif(jpeg, len)) {
        *out_len = len;
        uint8_t *copy = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (copy) memcpy(copy, jpeg, len);
        return copy;
    }
    *out_len = len + sizeof(EXIF_MIRROR);
    uint8_t *copy = heap_caps_malloc(*out_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) return NULL;
    memcpy(copy, jpeg, 2);
    memcpy(copy + 2, EXIF_MIRROR, sizeof(EXIF_MIRROR));
    memcpy(copy + 2 + sizeof(EXIF_MIRROR), jpeg + 2, len - 2);
    return copy;
}

static void gallery_add_locked(const uint8_t *jpeg, size_t len)
{
    if (!jpeg || !len || len > GALLERY_JPEG_MAX) return;
    gallery_load_locked();
    size_t copy_len = 0;
    uint8_t *copy = jpeg_mirrored_copy(jpeg, len, &copy_len);
    if (!copy) return;
    len = copy_len;
    uint32_t seq = s_gallery_next_seq++;
    if (!seq) seq = s_gallery_next_seq++;
    uint32_t evicted = s_gallery_count == WATCHER_GALLERY_MAX ? s_gallery_seq[s_gallery_head] : 0;
    free(s_gallery[s_gallery_head]);
    s_gallery[s_gallery_head] = copy;
    s_gallery_len[s_gallery_head] = len;
    s_gallery_seq[s_gallery_head] = seq;
    s_gallery_head = (s_gallery_head + 1) % WATCHER_GALLERY_MAX;
    if (s_gallery_count < WATCHER_GALLERY_MAX) s_gallery_count++;
    atomic_fetch_add(&s_gallery_revision, 1);
    bool saved = false;
    if (s_gallery_store && muse_avatar_files_mount()) {
        mkdir(GALLERY_DIR, 0700);
        char tmp[48], path[48];
        gallery_path(tmp, sizeof(tmp), seq, ".tmp");
        gallery_path(path, sizeof(path), seq, "");
        FILE *f = fopen(tmp, "wb");
        saved = f && fwrite(copy, 1, len, f) == len;
        if (f) saved = fclose(f) == 0 && saved;
        saved = saved && rename(tmp, path) == 0 && gallery_ensure_files_locked()
                && gallery_write_index_locked();
        if (!saved) unlink(tmp);
        if (saved && evicted) {
            gallery_path(path, sizeof(path), evicted, "");
            unlink(path);
        }
    }
    s_gallery_on_flash = saved;
    ESP_LOGI(TAG, "gallery: %u-byte photo kept (%d, %s)", (unsigned)len, s_gallery_count,
             saved ? "on flash" : "RAM only");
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
    gallery_load_locked();
    int count = s_gallery_count;
    xSemaphoreGive(s_lock);
    return count;
}

uint32_t watcher_gallery_revision(void)
{
    return atomic_load(&s_gallery_revision);
}

bool watcher_gallery_persisted(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    gallery_load_locked();
    bool ok = s_gallery_on_flash;
    xSemaphoreGive(s_lock);
    return ok;
}

/* The gallery decode target: one cached RGB565 frame, LVGL task only. */
static uint16_t *s_gallery_rgb;
static int s_gallery_rgb_w, s_gallery_rgb_h;
static uint8_t *s_gallery_src;
static size_t s_gallery_src_len;
static int s_gallery_scale;

static UINT gallery_draw(JDEC *jd, void *bitmap, JRECT *rect)
{
    (void)jd;
    int w = rect->right - rect->left + 1, h = rect->bottom - rect->top + 1;
    const uint8_t *rgb = bitmap;
    for (int y = 0; y < h; y++) {
        int dy = rect->top + y;
        if (dy < 0) continue;
        if (dy >= s_gallery_rgb_h) break;
        for (int x = 0; x < w; x++) {
            int dx = s_gallery_rgb_w - 1 - (rect->left + x);  /* mirrored, as preview */
            if (dx < 0) break;   /* mirrored overflow is on the left edge */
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
    xSemaphoreTake(s_lock, portMAX_DELAY);
    gallery_load_locked();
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
    s_gallery_scale = jd.width > 240 || jd.height > 240 ? 1 : 0;   /* half-scale: full decode froze the LVGL task */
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
    *rgb565 = s_gallery_rgb;
    *width = w;
    *height = h;
    return true;
}

static char *to_base64(const uint8_t *jpeg, size_t len);

bool watcher_gallery_delete(int index)
{
    if (index < 0 || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    gallery_load_locked();
    bool ok = index < s_gallery_count;
    if (ok) {
        /* Compact newest-first order into a fresh ring. */
        uint8_t *keep[WATCHER_GALLERY_MAX];
        size_t keep_len[WATCHER_GALLERY_MAX];
        uint32_t keep_seq[WATCHER_GALLERY_MAX];
        uint32_t deleted = 0;
        int kept = 0;
        for (int i = 0; i < s_gallery_count; i++) {
            int slot = (s_gallery_head + WATCHER_GALLERY_MAX - 1 - i) % WATCHER_GALLERY_MAX;
            if (i == index) {
                deleted = s_gallery_seq[slot];
                free(s_gallery[slot]);
            } else {
                keep[kept] = s_gallery[slot];
                keep_len[kept] = s_gallery_len[slot];
                keep_seq[kept] = s_gallery_seq[slot];
                kept++;
            }
        }
        memset(s_gallery, 0, sizeof(s_gallery));
        memset(s_gallery_len, 0, sizeof(s_gallery_len));
        memset(s_gallery_seq, 0, sizeof(s_gallery_seq));
        for (int i = 0; i < kept; i++) {
            int slot = (kept - 1 - i) % WATCHER_GALLERY_MAX;
            s_gallery[slot] = keep[i];
            s_gallery_len[slot] = keep_len[i];
            s_gallery_seq[slot] = keep_seq[i];
        }
        s_gallery_count = kept;
        s_gallery_head = kept % WATCHER_GALLERY_MAX;
        atomic_fetch_add(&s_gallery_revision, 1);
        /* Index first, then the file: a power cut between them leaves an
         * orphan file the index never names, not a named missing photo. */
        bool saved = s_gallery_store && muse_avatar_files_mount()
                     && gallery_ensure_files_locked() && gallery_write_index_locked();
        if (saved && deleted) {
            char path[48];
            gallery_path(path, sizeof(path), deleted, "");
            unlink(path);
        }
        s_gallery_on_flash = saved;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

char *watcher_gallery_base64(int index)
{
    if (index < 0 || !s_lock) return NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    gallery_load_locked();
    char *out = NULL;
    if (index < s_gallery_count) {
        int slot = (s_gallery_head + WATCHER_GALLERY_MAX - 1 - index) % WATCHER_GALLERY_MAX;
        out = to_base64(s_gallery[slot], s_gallery_len[slot]);
    }
    xSemaphoreGive(s_lock);
    return out;
}

/* The files mount can be refused early in boot (an owner forget still
 * deciding, avatar_files.c); retry for a while so the gallery is back
 * before anyone looks, instead of only on first access. */
static void gallery_load_task(void *arg)
{
    (void)arg;
    for (int i = 0; i < 120; i++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool done = gallery_load_locked();
        xSemaphoreGive(s_lock);
        if (done) break;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    vTaskDeleteWithCaps(NULL);
}

esp_err_t watcher_camera_prepare(void)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    static bool load_started;
    if (!load_started) {
        load_started = xTaskCreateWithCaps(gallery_load_task, "gallery_load", 6144, NULL, 3,
                                           NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
    }
    return ESP_OK;
}

/* `jpeg` as base64, for camera.capture's result. */
static char *to_base64(const uint8_t *jpeg, size_t len)
{
    size_t mlen = 0;
    uint8_t *mirrored = jpeg_mirrored_copy(jpeg, len, &mlen);
    if (!mirrored) return NULL;
    jpeg = mirrored;
    len = mlen;
    size_t cap = (len + 2) / 3 * 4 + 1, out = 0;
    char *b64 = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (b64 && mbedtls_base64_encode((unsigned char *)b64, cap, &out, jpeg, len) != 0) {
        free(b64);
        b64 = NULL;
    }
    free(mirrored);
    return b64;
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

/* Stops the preview now: the generation bump aborts a decode in flight and
 * the pending frame is dropped, so the face is back without waiting for a
 * stale frame to finish drawing. `keep_photo`: the shutter — the newest
 * frame goes to the gallery (once). Returns whether a frame existed. */
static bool preview_stop(bool keep_photo)
{
    s_preview_active = false;
    atomic_fetch_add(&s_generation, 1);
    camera_stream_stop();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool have_frame = s_last != NULL;
    if (keep_photo && have_frame && !s_preview_saved) {
        gallery_add_locked(s_last, s_last_len);
    }
    free(s_last);
    s_last = NULL;
    s_last_len = s_last_cap = 0;
    free(s_pending);
    s_pending = NULL;
    s_pending_len = s_pending_cap = 0;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "preview stopped, %u stale frames dropped", atomic_load(&s_dropped));
    return have_frame;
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
        /* The view first, so the stream's first frames land on it. */
        s_preview_active = true;
        muse_state_set_caption("LIVE VIEW - TAP PHOTO, WHEEL/BACK TO EXIT");
        muse_ui_image_hide();
        muse_ui_camera_hint(true);
        muse_board->display_lock(-1);
        muse_ui_show_face();
        muse_board->display_unlock();
        esp_err_t err = camera_stream_start(on_frame, NULL);
        if (err != ESP_OK) {
            s_preview_active = false;
            muse_ui_camera_hint(false);
            ESP_LOGW(TAG, "preview didn't start: %s", esp_err_to_name(err));
            muse_state_set_caption(err == ESP_ERR_TIMEOUT ? "HIMAX CAMERA NOT READY" : "CAMERA PREVIEW FAILED");
        }
    } else {
        /* Face back at once: the stream teardown below can take a moment,
         * and leaving the frozen frame up read as stuck. */
        muse_ui_camera_hint(false);
        muse_ui_image_hide();
        muse_state_set_caption("PHOTO CAPTURED");
        bool have_frame = preview_stop(true);
        if (!have_frame) muse_state_set_caption("NO CAMERA FRAME • TRY AGAIN");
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
    preview_stop(false);   /* a decode in flight aborts at the next MCU */
    muse_ui_camera_hint(false);
    muse_ui_image_hide();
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
