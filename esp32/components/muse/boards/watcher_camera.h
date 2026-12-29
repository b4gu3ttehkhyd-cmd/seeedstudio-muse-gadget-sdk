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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Double-click to open live preview, then tap the shutter or double-click again. */
void watcher_camera_preview_toggle(void);
bool watcher_camera_preview_active(void);
/* Closes the live view now, from the caller's task, and clears its frame
 * from the screen; a photo note's photo was its frame. */
void watcher_camera_preview_close(void);
/* Captures one frame for the Home Link camera.capture command. */
bool watcher_camera_capture(char **jpeg_base64, const char **error);
esp_err_t watcher_camera_prepare(void);

/*
 * Gallery (Phase 2): the last few photos taken on this board — preview
 * shutter, camera.capture and photo notes all land here — kept as JPEGs
 * in PSRAM and persisted to the "files" LittleFS partition
 * (/files/gallery/<seq>.jpg + index), so they survive reboot and OTA
 * (which only writes the app slot). Without a usable files partition
 * the gallery degrades to RAM-only and says so in the log.
 */
#define WATCHER_GALLERY_MAX 6
int watcher_gallery_count(void);
uint32_t watcher_gallery_revision(void);
/* Decode photo `index` (0 = newest) to a cached native RGB565 buffer for
 * an LVGL image. LVGL task only; the buffer is reused by the next call. */
bool watcher_gallery_frame(int index, const uint16_t **rgb565, int *width, int *height);
/* Delete photo `index` (0 = newest). False if there is no such photo. */
bool watcher_gallery_delete(int index);
/* Photo `index` as a malloc'd base64 JPEG (caller frees), or NULL. */
char *watcher_gallery_base64(int index);
/* True when every gallery photo is on flash (or there are none and the
 * store loaded): safe to reboot/OTA without losing photos. */
bool watcher_gallery_persisted(void);

#ifdef __cplusplus
}
#endif
