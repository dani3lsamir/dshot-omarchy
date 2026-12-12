/* In-process screen capture through ext-image-copy-capture-v1 (no grim process, no pixel
 * conversion: the frame arrives as BGRX bytes that GTK and cairo use as they are). */
#pragma once

#include <glib.h>
#include <stdbool.h>
#include <wayland-client.h>

typedef struct {
  GBytes *pixels; /* rows of `stride` bytes, B G R X per pixel (little-endian XRGB8888) */
  int width, height, stride;
  uint32_t transform; /* wl_output transform of the buffer content (0 = upright) */
} Frame;

typedef struct Capture Capture;

/* Asks the compositor for one frame of every monitor and returns at once, so the caller can
 * prepare its windows while the compositor works. NULL entries in `outputs` are skipped. */
Capture *capture_begin(struct wl_display *wl, struct wl_output **outputs, guint n);

/* Waits for the frames and fills `frames[i]` for each monitor that could be read (others stay
 * empty: the caller falls back to grim). Frees `c`. */
void capture_finish(Capture *c, Frame *frames);
