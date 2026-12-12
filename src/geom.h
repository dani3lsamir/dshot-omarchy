/* Pure helpers (no GTK): rectangles, smart window picking, handles, theme parsing.
 * Kept separate so they are unit-tested without a display. */
#pragma once

#include <stdbool.h>
#include <stddef.h>

typedef struct {
  double x, y, w, h;
} Rect;

typedef struct {
  double r, g, b;
} Rgb;

Rect rect_from_points(double x0, double y0, double x1, double y1);
Rect rect_intersect(Rect a, Rect b);
Rect rect_union(Rect a, Rect b);
Rect rect_inflate(Rect r, double d);
bool rect_empty(Rect r);
bool rect_contains(Rect r, double x, double y);

/* A Hyprland window as seen on one monitor, in that monitor's logical coordinates. */
typedef struct {
  Rect rect;
  bool floating;
  bool special;     /* on the monitor's special workspace (scratchpad), drawn above */
  bool fullscreen;
  int focus_history; /* 0 = most recently focused */
} WinInfo;

/* Index of the topmost window containing (x, y), or -1. Stacking order approximated as
 * Hyprland draws it: special workspace, then floating, then fullscreen/tiled; within a layer
 * the most recently focused first. */
int pick_window(const WinInfo *wins, size_t n, double x, double y);

/* The eight resize handles: 0 top-left, then clockwise (1 top, 2 top-right, 3 right,
 * 4 bottom-right, 5 bottom, 6 bottom-left, 7 left). */
void handle_centers(Rect sel, double out_xy[16]);
int hit_handle(Rect sel, double x, double y, double radius);
Rect resize_with_handle(Rect origin, int handle, double px, double py, double view_w, double view_h,
                        double min_size);

/* Logical size of a Hyprland monitor from its mode, scale and transform. */
void monitor_logical_size(int width, int height, double scale, int transform, double *w, double *h);

/* Device-pixel crop rectangle of `sel` (logical) inside an image `img_w` x `img_h` that covers
 * a `view_w` x `view_h` logical monitor. Always at least 1x1 and inside the image. */
void device_crop(Rect sel, double view_w, double view_h, int img_w, int img_h, int out[4]);

/* Parses one `key = "#rrggbb"` line of Omarchy's colors.toml. Returns true and fills
 * key/color when the line holds a color. */
bool parse_color_line(const char *line, char *key, size_t key_size, Rgb *color);
bool parse_hex(const char *hex, Rgb *out);
