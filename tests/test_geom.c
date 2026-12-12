/* Unit tests for the pure helpers: run with `meson test -C build`. */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../src/geom.h"

#define NEAR(a, b) assert(fabs((a) - (b)) < 1e-6)

static void test_rects(void) {
  Rect r = rect_from_points(10, 20, 4, 2);
  NEAR(r.x, 4); NEAR(r.y, 2); NEAR(r.w, 6); NEAR(r.h, 18);
  Rect i = rect_intersect((Rect){0, 0, 10, 10}, (Rect){5, 5, 10, 10});
  NEAR(i.x, 5); NEAR(i.w, 5);
  assert(rect_empty(rect_intersect((Rect){0, 0, 1, 1}, (Rect){2, 2, 1, 1})));
  Rect u = rect_union((Rect){0}, (Rect){3, 3, 2, 2});
  NEAR(u.x, 3);
  assert(rect_contains((Rect){0, 0, 10, 10}, 9.9, 0));
  assert(!rect_contains((Rect){0, 0, 10, 10}, 10, 5));
}

static void test_pick_window(void) {
  /* A tiled terminal, a floating dialog over it, and a scratchpad window above both. */
  WinInfo w[3] = {
    {{0, 0, 960, 1080}, false, false, false, 0},
    {{100, 100, 400, 300}, true, false, false, 2},
    {{50, 50, 200, 200}, false, true, false, 1},
  };
  assert(pick_window(w, 3, 700, 700) == 0);
  assert(pick_window(w, 3, 400, 350) == 1); /* floating beats the tiled window under it */
  assert(pick_window(w, 3, 120, 120) == 2); /* the special workspace is drawn above */
  assert(pick_window(w, 3, 1500, 500) == -1); /* empty space: the caller takes the monitor */
  /* Two tiled windows overlapping (during an animation): the most recently focused wins. */
  WinInfo t[2] = {{{0, 0, 500, 500}, false, false, false, 3}, {{0, 0, 500, 500}, false, false, false, 0}};
  assert(pick_window(t, 2, 10, 10) == 1);
}

static void test_handles(void) {
  Rect s = {100, 100, 200, 100};
  assert(hit_handle(s, 100, 100, 8) == 0);
  assert(hit_handle(s, 300, 200, 8) == 4);
  assert(hit_handle(s, 200, 105, 8) == 1);
  assert(hit_handle(s, 200, 150, 8) == -1);
  Rect r = resize_with_handle(s, 4, 400, 260, 1920, 1080, 6);
  NEAR(r.w, 300); NEAR(r.h, 160);
  /* Dragging the left handle past the right edge keeps a minimum width. */
  r = resize_with_handle(s, 7, 900, 150, 1920, 1080, 6);
  NEAR(r.x, 294); NEAR(r.w, 6);
  /* Clamped to the monitor. */
  r = resize_with_handle(s, 0, -50, -50, 1920, 1080, 6);
  NEAR(r.x, 0); NEAR(r.y, 0);
}

static void test_monitor_size(void) {
  double w, h;
  monitor_logical_size(2560, 1600, 1.6, 0, &w, &h);
  NEAR(w, 1600); NEAR(h, 1000);
  monitor_logical_size(1920, 1080, 1, 1, &w, &h); /* rotated 90 degrees */
  NEAR(w, 1080); NEAR(h, 1920);
}

static void test_device_crop(void) {
  int c[4];
  /* Scale 2: a logical selection maps to twice the pixels. */
  device_crop((Rect){10, 20, 100, 50}, 1280, 800, 2560, 1600, c);
  assert(c[0] == 20 && c[1] == 40 && c[2] == 200 && c[3] == 100);
  /* Fractional 1.6 and an edge selection stay inside the image. */
  device_crop((Rect){1500, 900, 100, 100}, 1600, 1000, 2560, 1600, c);
  assert(c[0] + c[2] <= 2560 && c[1] + c[3] <= 1600 && c[2] >= 1 && c[3] >= 1);
}

static void test_theme(void) {
  char key[32];
  Rgb c;
  assert(parse_color_line("accent = \"#78824b\"", key, sizeof key, &c));
  assert(!strcmp(key, "accent"));
  NEAR(c.r, 0x78 / 255.0); NEAR(c.b, 0x4b / 255.0);
  assert(parse_color_line("  dark_background='#191919'", key, sizeof key, &c));
  assert(!strcmp(key, "dark_background"));
  assert(!parse_color_line("mode = \"dark\"", key, sizeof key, &c));
  assert(!parse_color_line("# comment", key, sizeof key, &c));
  assert(!parse_hex("#12345", &c));
}

int main(void) {
  test_rects();
  test_pick_window();
  test_handles();
  test_monitor_size();
  test_device_crop();
  test_theme();
  puts("geom: all tests passed");
  return 0;
}
