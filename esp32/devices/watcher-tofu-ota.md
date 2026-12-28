# Tofu Watcher: updating over Wi-Fi (OTA)

Verdict: **no partition or bootloader change is needed, and no "final flash"
is required to enable OTA.** The flashed Phase 2 build already carries the
whole OTA engine. What is missing is only a trigger Jeffrey can press and a
place that hosts the image. Until those exist, updates still go on by the
paced COM15 flash; do not promise Wi-Fi updates yet.

## What is already on the device

- Dual app slots with rollback (`partitions_muse.csv`): `nvs` at `0x11000`
  (0xC000), `otadata` at `0x1D000`, `ota_0` at `0x20000` (4 MB), `ota_1` at
  `0x420000` (4 MB). The Watcher has 32 MB flash; the table uses the first
  16 MB. An OTA writes the *other* slot only: NVS (pairing, Wi-Fi, token,
  settings including ding/voice volumes), the partition table and the
  bootloader are never touched, so pairing and settings survive.
- `CONFIG_HOMEHUB_OTA_ENABLED=y` reaches the Tofu build through
  `devices/sdkconfig.muse` (the Tofu overlay does not turn it off), and
  `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` is in `sdkconfig.defaults`.
  CI (`watcher-tofu.yml`) now checks both, so an overlay edit cannot
  silently kill OTA.
- The downloader (`main/ota.c`) is HTTPS-only (a redirect off HTTPS is
  refused before anything is written), checks the image header before
  writing (chip, chip revision, and device model — another model's image
  is refused), verifies SHA-256 and the app signature in `esp_ota_end`,
  records the install in NVS, then switches the boot partition and
  reboots. The Tofu build is not a musegadgets-BLE-audio build, so the
  Wi-Fi-OTA refusal policy for gadgets does not apply to it.
- Rollback: the new image boots `PENDING_VERIFY` and must reach the
  authenticated control WebSocket within 300 s (`main/app.c`,
  `OTA_VERIFY_TIMEOUT_US`), or it marks itself invalid and reboots into
  the previous slot. Consequence: only offer an OTA while the Charm is on
  a network where it can actually reach Muse, and expect a bad image to
  cost one ~5-minute rollback cycle, not a brick. A power cut mid-download
  leaves the running slot untouched; a power cut after the boot switch is
  covered by the same pending-verify rollback.
- Signing is the shared development key checked into the repo
  (`CONFIG_SECURE_BOOT_SIGNING_KEY="dev_signing_key.pem"`, secure boot
  itself off). The signature therefore proves integrity, **not**
  authenticity: anyone with the repo can sign an image this device would
  accept. The real authenticity boundary is TLS to the hosting origin
  plus the model check, so the image URL must only ever come from a
  trusted trigger (below), never from an unauthenticated source.

## The two missing pieces

1. **A trigger.** The engine's existing callers are Link BLE setup
   (`ota_url` in provisioning — ignored on a re-setup of an already set-up
   gadget, `main/ble_server.c`) and Link's `device.ota` BLE action
   (`main/app.c` `on_ble_ota`), plus `app_start_remote_ota()`
   (`main/app.c`), which has no caller in this tree. There is no
   on-device "check for update" and no console word. Options, in order of
   preference:
   - Settings > About > "Update over Wi-Fi": fetch a small HTTPS manifest
     (version + image URL + SHA-256) from a fixed URL in the Tofu overlay,
     compare versions, ask Jeffrey to confirm on screen, then call
     `ota_start()`. Needs a glue callback from `components/muse` into
     `main/` (the settings UI cannot call `main/ota.h` directly) and a
     status line for downloading/failed/rolled-back.
   - A coordinator-sent remote command wired to `app_start_remote_ota()`
     (optionally with `CONFIG_HOMEHUB_OTA_BOOT=y`, which restarts first so
     the download runs before BLE/tunnel take memory). Needs the command
     authenticated as the owner; do not accept a URL from chat text.
   - Link's `device.ota` from the phone app, if the app exposes it for
     this gadget: zero firmware work, but it is a setup-session flow, not
     something Jeffrey presses on the Charm.
2. **Hosting + versioning.** Host the signed app image only
   (`build/muse-gadget.bin`, the same file the paced flash writes at
   `0x20000`; CI packages it and now also as `muse-gadget-ota.bin` with a
   SHA-256) at a stable HTTPS URL, e.g. a GitHub Release asset on the
   fork. It must stay under the 4 MB slot (CI already fails the build
   otherwise). Bump `esp32/version.txt` for every OTA release: the
   version gate (`main/ota.c` `version_is_newer`) treats an equal
   `X.Y.Z` with a different `+g<commit>` suffix as newer, so without a
   bump even an older commit would install as an "update" and a rollback
   image could be re-offered forever. Never host a merged/full-flash
   image or `ota_data_initial.bin` as the OTA payload.

## First OTA rehearsal (coordinator, on hardware)

1. Flash the current build by COM15 as usual (app + `otadata`); confirm
   in About/logs the running version and that it reaches Muse.
2. Publish the *same* code with `version.txt` bumped as the OTA image;
   trigger it through whichever trigger above was built.
3. Verify: download completes, device reboots into the other slot,
   pairing/Wi-Fi/settings (ding + voice volumes) intact, control WS up
   inside 300 s so the image is marked valid, About shows the new
   version.
4. Rehearse rollback once with a deliberately unreachable-server build or
   by blocking its network after install, and confirm it returns to the
   previous slot by itself.
5. Keep the COM15 paced flash as the recovery path: it writes `ota_0` +
   `otadata` and preserves NVS regardless of which slot OTA last booted.
   Never COM14, never erase.
