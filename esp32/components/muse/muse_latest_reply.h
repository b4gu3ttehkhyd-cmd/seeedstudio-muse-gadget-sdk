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
#include "lvgl.h"

/* LVGL-task-only view of the latest locally received answer. On the
 * SenseCAP Watcher, build() also makes the Phase 2 pages left of it —
 * chat history, notes and (with the camera) gallery — all RAM-only. */
typedef const lv_font_t *(*muse_latest_reply_font_t)(const char *text);
void muse_latest_reply_build(lv_obj_t *tileview, muse_latest_reply_font_t font_for);
lv_obj_t *muse_latest_reply_tile(void);
void muse_latest_reply_set_visible(bool visible);
void muse_latest_reply_tick(void);
/* Tiles build() made left of the face (the latest reply, plus the Watcher
 * pages), for the face/Settings columns and the page dots. */
int muse_latest_reply_left_pages(void);
/* The active tile is one of these pages (a page to read: no idle close,
 * and the tappable-options overlay stays available over it). */
bool muse_latest_reply_is_page(lv_obj_t *tile);
/* Its page-dot index, or -1. */
int muse_latest_reply_dot(lv_obj_t *tile);
/* "history" / "notes" / "gallery" / "latest_reply", or NULL. */
const char *muse_latest_reply_page_name(lv_obj_t *tile);
/* Tileview's active tile changed: refresh whichever page is now shown. */
void muse_latest_reply_set_active(lv_obj_t *tile);
/* Wheel turn while a text page (latest reply/history/notes) is up: scroll
 * that page's text by a few lines. False when no text page is active (the
 * caller pages the face caption instead). Swipe changes tile pages. */
bool muse_latest_reply_wheel_scroll(int direction);
/* Wheel turn off a text page: flip to the neighbouring tile page. */
bool muse_latest_reply_wheel_flip(int direction);
/* Show the named page ("history"/"notes"/"gallery"/"latest_reply") in its
 * tileview; false for an unknown name. Bench/console navigation. */
bool muse_latest_reply_goto(const char *page);

#if LV_USE_SNAPSHOT
/* Serial bench requests, queued for the LVGL task; false for unknown keys. */
bool muse_latest_reply_bench(const char *command);
#endif
