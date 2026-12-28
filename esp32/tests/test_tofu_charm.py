#!/usr/bin/env python3
# Copyright (c) 2026 Tofu SenseCAP Watcher Contributors
# SPDX-License-Identifier: Apache-2.0
"""Host tests for Tofu Watcher Phase 1: asset matting, overlay config, and flash scripts."""

import importlib.util
from pathlib import Path
import unittest

ESP32_DIR = Path(__file__).resolve().parents[1]
REPO_ROOT = ESP32_DIR.parent


class TestTofuWatcherPhase1(unittest.TestCase):
    def test_overlay_has_phase1_flags(self) -> None:
        overlay = (ESP32_DIR / "devices" / "sdkconfig.muse-sensecap-watcher-tofu").read_text(encoding="utf-8")
        for expected in (
            "CONFIG_MUSE_REALTIME_VOICE=y",
            "CONFIG_MUSE_WATCHER_CAMERA=y",
            "CONFIG_MUSE_STACKS_IN_PSRAM=y",
            "CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=512",
            "CONFIG_MUSE_CHARM_UI=y",
            "CONFIG_MUSE_TOFU_AVATAR=y",
            "CONFIG_MUSE_UI_THEME=y",
            "CONFIG_MUSE_EMOJI=y",
            "CONFIG_MUSE_CJK_FONT=n",
        ):
            self.assertIn(expected, overlay)

    def test_tofu_sprites_generated_and_valid(self) -> None:
        c_file = ESP32_DIR / "components" / "muse" / "muse_tofu_sprites.c"
        h_file = ESP32_DIR / "components" / "muse" / "muse_tofu_sprites.h"
        self.assertTrue(c_file.exists(), "muse_tofu_sprites.c missing")
        self.assertTrue(h_file.exists(), "muse_tofu_sprites.h missing")
        h_text = h_file.read_text(encoding="utf-8")
        c_text = c_file.read_text(encoding="utf-8")
        for sym in (
            "TOFU_FRAME_IDLE_0",
            "TOFU_FRAME_BLINK_CLOSED",
            "TOFU_FRAME_LISTEN_0",
            "TOFU_FRAME_TALK_2",
            "TOFU_FRAME_THINK_0",
            "TOFU_FRAME_WAVE_0",
            "TOFU_FRAME_HAPPY_1",
            "TOFU_FRAME_KISS_0",
            "TOFU_FRAME_SHY_0",
            "TOFU_FRAME_SLEEPY_0",
            "TOFU_FRAME_WAKE_0",
            "g_tofu_frames",
        ):
            self.assertIn(sym, h_text)
        self.assertIn("g_tofu_frames", c_text)

    def test_tofu_sprite_rle_and_matting(self) -> None:
        import sys
        gen_path = ESP32_DIR / "tools" / "muse" / "gen_tofu_sprites.py"
        spec = importlib.util.spec_from_file_location("gen_tofu_sprites", gen_path)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = mod
        spec.loader.exec_module(mod)

        # RLE round-trip across runs, literals, and max run boundaries
        sample = bytes([0] * 260 + [1, 2, 3, 4, 5] + [42] * 3 + [7, 8] + [99] * 130 + [1])
        enc = mod.rle_encode(sample)
        self.assertLess(len(enc), len(sample))
        self.assertEqual(mod.rle_decode(enc, len(sample)), sample)

        try:
            from PIL import Image
        except ImportError:
            self.skipTest("Pillow not installed")

        sheet = ESP32_DIR / "components" / "muse" / "assets" / "tofu_sprites" / "01-tofu-idle-blink-talking-listening.webp"
        im = Image.open(sheet).convert("RGB")
        grid = mod.detect_sheet_cells(im)
        self.assertEqual(len(grid), 4)
        self.assertEqual(len(grid[0]), 4)
        x0, y0, x1, y1 = grid[0][0]
        matted = mod.remove_white_bg(im.crop((x0, y0, x1 + 1, y1 + 1)))
        w, h = matted.size
        # Exterior corners must be transparent; torso camisole center stays opaque.
        self.assertEqual(matted.getpixel((0, 0))[3], 0)
        self.assertEqual(matted.getpixel((w - 1, 0))[3], 0)
        self.assertEqual(matted.getpixel((w // 2, int(0.36 * h)))[3], 255)

    def test_flash_scripts_guard_com14_and_preserve_nvs(self) -> None:
        flash_ps1 = (ESP32_DIR / "tools" / "muse" / "flash_watcher_com15.ps1").read_text(encoding="utf-8")
        rollback_ps1 = (ESP32_DIR / "tools" / "muse" / "rollback_watcher_com15.ps1").read_text(encoding="utf-8")
        for script in (flash_ps1, rollback_ps1):
            self.assertIn("COM14", script)
            self.assertIn("paced_esptool.py", script)
            self.assertIn("115200", script)
            self.assertNotIn("erase-flash", script)
            self.assertNotIn("erase_flash", script)
            self.assertIn("0x1d000", script)
            self.assertIn("0x20000", script)
            self.assertIn("muse-gadget.bin", script)


if __name__ == "__main__":
    unittest.main()
