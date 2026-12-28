# GoggleCam (tinkerglass mod)

Logitech C920 webcam live view for the DJI Goggles N3, as a tinkerglass mod:

- **Live preview (PiP)** is a toggle entry (and the GoggleCam Home card): it starts
  `capture` (UVC MJPEG through Linux `uvcvideo`/V4L2 on the N3, usbfs fallback, decoded
  with the stock libjpeg) and `live`, which
  publishes the camera through `core.display`'s overlay card as a picture-in-picture.
- **GoggleCam controls** opens a full-screen live view with **Screenshot** and
  **Record / Stop recording** buttons (LEFT/RIGHT selects, OK presses, BACK closes).
- The mod page is kept compact: only **Live preview (PiP)** and **GoggleCam controls**
  are listed; the standalone `ctl` screenshot/record actions are hidden from the page
  (the buttons live in GoggleCam controls).
- Files are written to `/data/tinkerglass/data/gogglecam/`:
  `shot-YYYYmmdd-HHMMSS.jpg` and `rec-YYYYmmdd-HHMMSS.avi` (MJPEG AVI).
  A camera without MJPEG (YUYV only) has its frames encoded with the stock libjpeg for
  these, at the camera's own size.
- **Stock quick-bar Record** (and the hardware record key) is enabled without an
  aircraft: DJI's own screen recorder writes 1920×1080 H.264 `DJI_NNNN.MOV` files to
  `/mnt/media_rw/sdcard0/DCIM/100MEDIA/` on the SD card, capturing the Tinkerglass UI
  and PiP. The preload switches the recorder to the `record_fps` setting (default
  59.94 fps) while recording and restores DJI's 50 fps when it is idle, so recordings
  run in real time. An SD card must be
  mounted (while tethered to a PC the goggles export it as USB mass storage; detach
  the PC mass-storage export to record while connected, or record untethered).
- **Settings** are in the mod's page (goggles: tinkerglass console → Mods →
  GoggleCam; PC: `tg config gogglecam key=value`). The page is compact: manual
  exposure/gain appear only in `Manual`, and the low-light/anti-flicker controls
  sit behind `advanced`. Changes apply within ~0.5 s: `live` restarts only its
  `capture` child with the new flags (the PiP stays).
  - `pip_corner` / `pip_width` control the PiP card and apply without a capture
    restart.
  - `rotate` (enum, default `Off`): `90 clockwise`, `180` or `270 clockwise`, for the PiP,
    the live view, screenshots and recordings. A turned MJPEG frame is encoded again to
    save it.
  - `ae_mode` (enum, default `Aperture priority`): normal C920 auto exposure, or
    `Manual` with `exposure_ms` (default 33 ms, keep ≤ 33 ms for 30 fps) and
    `gain` (raw UVC 0–255, default 128).
  - `record_fps` (enum, default `59.94 fps`): frame rate of the stock quick-bar
    screen recorder: `59.94 fps` matches the N3 display and runs in real time,
    `60 fps` is close, and `50 fps (DJI)` uses DJI's default 50 fps rate (smaller
    files, choppier). Applies to the next recording; DJI's 50 fps is restored
    afterwards.
  - `advanced` (bool, default off): shows `dynamic_fps` (bool, default off; off
    keeps the C920 at a constant 30 fps, on lets low light stretch exposure and
    drop to 15–20 fps) and `powerline` (enum, default `50 Hz`; anti-flicker
    `50 Hz` / `60 Hz` / `Off`). Hidden values are kept.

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
