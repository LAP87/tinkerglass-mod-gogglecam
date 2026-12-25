# GoggleCam (tinkerglass mod)

Logitech C920 webcam live view for the DJI Goggles N3, as a tinkerglass mod:

- **Live preview (PiP)** is a toggle entry (and the GoggleCam Home card): it starts
  `capture` (UVC MJPEG through Linux `uvcvideo`/V4L2 on the N3, usbfs fallback, decoded
  with the stock libjpeg) and `live`, which
  publishes the camera through `core.display`'s overlay card as a picture-in-picture.
- **GoggleCam controls** opens a full-screen live view with **Screenshot** and
  **Record / Stop recording** buttons (LEFT/RIGHT selects, OK presses, BACK closes).
- The mod page also has direct **Take screenshot**, **Start recording** and
  **Stop recording** actions.
- Files are written to `/data/tinkerglass/data/gogglecam/`:
  `shot-YYYYmmdd-HHMMSS.jpg` and `rec-YYYYmmdd-HHMMSS.avi` (MJPEG AVI).
- **Stock quick-bar Record** (and the hardware record key) is enabled without an
  aircraft: DJI's own screen recorder writes 1920×1080 H.264 `DJI_NNNN.MOV` files to
  `/mnt/media_rw/sdcard0/DCIM/100MEDIA/` on the SD card, capturing the Tinkerglass UI
  and PiP. The preload switches the recorder to 59.94 fps while recording and restores
  DJI's 50 fps when it is idle, so recordings run in real time. An SD card must be
  mounted (while tethered to a PC the goggles export it as USB mass storage; detach
  the PC mass-storage export to record while connected, or record untethered).
- **Camera settings** are in the mod's settings (goggles: Settings → Mods →
  GoggleCam; PC: `tg config gogglecam key=value`). Changes apply within ~0.5 s:
  `live` restarts only its `capture` child with the new flags (the PiP stays).
  - `dynamic_fps` (bool, default off): off keeps the C920 at a constant 30 fps
    (UVC `CT_AE_PRIORITY_CONTROL=0`); on lets low light stretch exposure and drop
    to 15–20 fps.
  - `ae_mode` (enum, default `Aperture priority`): normal C920 auto exposure, or
    `Manual` with `exposure_ms` (default 33 ms, keep ≤ 33 ms for 30 fps) and
    `gain` (raw UVC 0–255, default 128).
  - `powerline` (enum, default `50 Hz`): mains anti-flicker; also `60 Hz` / `Off`.
  - `pip_width` / `pip_corner` control the PiP card and apply without a capture
    restart.

The capture daemon is GoggleCam's MIT-licensed code (`gogglecam/`, see
`gogglecam/LICENSE`); the tinkerglass integration is AGPL-3.0-or-later (see `LICENSE`).

## Repository layout

- `mod/` — tinkerglass integration (AGPL-3.0-or-later): the `record_hook.c` preload,
  the `live`, `ui`, `ctl` binaries and shared helpers. `live` owns the capture child,
  the overlay card and the camera-settings hot reload.
- `gogglecam/` — vendored GoggleCam capture daemon and libraries (MIT; see
  `gogglecam/LICENSE` and `THIRD-PARTY-NOTICES`): usbfs UVC capture, MJPEG
  decoder, AVI recorder and canvas.
- `.github/workflows/ci.yml` — builds the mod on branches/PRs and publishes a
  provenance-attested release archive on `v*` tags via tinkerglass's reusable
  workflows.

Tested on DJI Goggles N3 (`e3t_zv300`), firmware `01.00.1300` (build
`10.00.67.15` / incremental `38448`), with a Logitech C920 (`046d:082d`).
