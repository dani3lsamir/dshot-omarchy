/* In-process screen capture through ext-image-copy-capture-v1 (no grim process, no pixel
 * conversion: the frame arrives as BGRX bytes that GTK and cairo use as they are). */
#pragma once

#include <gdk/gdk.h>
#include <stdbool.h>

typedef struct {
  GBytes *pixels; /* rows of `stride` bytes, B G R X per pixel (little-endian XRGB8888) */
  int width, height, stride;
} Frame;

typedef struct Capture Capture;

/* Asks the compositor for one frame of every monitor and returns at once, so the caller can
 * prepare its windows while the compositor works. NULL if the display is not Wayland. */
Capture *capture_begin(GdkDisplay *display, GdkMonitor **monitors, guint n);

/* Waits for the frames and fills `frames[i]` for each monitor that could be read (others stay
 * empty: the caller falls back to grim). Frees `c`. */
void capture_finish(Capture *c, Frame *frames);
