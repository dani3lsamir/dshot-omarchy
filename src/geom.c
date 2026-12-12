#include "geom.h"

#include <ctype.h>
#include <math.h>
#include <string.h>

Rect rect_from_points(double x0, double y0, double x1, double y1) {
  Rect r = {fmin(x0, x1), fmin(y0, y1), fabs(x1 - x0), fabs(y1 - y0)};
  return r;
}

bool rect_empty(Rect r) { return r.w <= 0 || r.h <= 0; }

Rect rect_intersect(Rect a, Rect b) {
  double x0 = fmax(a.x, b.x), y0 = fmax(a.y, b.y);
  double x1 = fmin(a.x + a.w, b.x + b.w), y1 = fmin(a.y + a.h, b.y + b.h);
  if (x1 <= x0 || y1 <= y0) return (Rect){0, 0, 0, 0};
  return (Rect){x0, y0, x1 - x0, y1 - y0};
}

Rect rect_union(Rect a, Rect b) {
  if (rect_empty(a)) return b;
  if (rect_empty(b)) return a;
  double x0 = fmin(a.x, b.x), y0 = fmin(a.y, b.y);
  double x1 = fmax(a.x + a.w, b.x + b.w), y1 = fmax(a.y + a.h, b.y + b.h);
  return (Rect){x0, y0, x1 - x0, y1 - y0};
}

Rect rect_inflate(Rect r, double d) { return (Rect){r.x - d, r.y - d, r.w + 2 * d, r.h + 2 * d}; }

bool rect_contains(Rect r, double x, double y) {
  return !rect_empty(r) && x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h;
}

static int layer_of(const WinInfo *w) {
  if (w->special) return 0;
  if (w->floating) return 1;
  return 2;
}

int pick_window(const WinInfo *wins, size_t n, double x, double y) {
  int best = -1;
  for (size_t i = 0; i < n; i++) {
    if (!rect_contains(wins[i].rect, x, y)) continue;
    if (best < 0) {
      best = (int)i;
      continue;
    }
    const WinInfo *a = &wins[i], *b = &wins[best];
    int la = layer_of(a), lb = layer_of(b);
    if (la < lb || (la == lb && a->focus_history < b->focus_history)) best = (int)i;
  }
  return best;
}

void handle_centers(Rect s, double o[16]) {
  double xs[3] = {s.x, s.x + s.w / 2, s.x + s.w};
  double ys[3] = {s.y, s.y + s.h / 2, s.y + s.h};
  int idx[8][2] = {{0, 0}, {1, 0}, {2, 0}, {2, 1}, {2, 2}, {1, 2}, {0, 2}, {0, 1}};
  for (int i = 0; i < 8; i++) {
    o[2 * i] = xs[idx[i][0]];
    o[2 * i + 1] = ys[idx[i][1]];
  }
}

int hit_handle(Rect sel, double x, double y, double radius) {
  if (rect_empty(sel)) return -1;
  double c[16];
  handle_centers(sel, c);
  for (int i = 0; i < 8; i++)
    if (fabs(x - c[2 * i]) <= radius && fabs(y - c[2 * i + 1]) <= radius) return i;
  return -1;
}

Rect resize_with_handle(Rect o, int h, double px, double py, double vw, double vh, double min) {
  px = fmin(fmax(px, 0), vw);
  py = fmin(fmax(py, 0), vh);
  double left = o.x, top = o.y, right = o.x + o.w, bottom = o.y + o.h;
  if (h == 0 || h == 6 || h == 7) left = fmin(px, right - min);
  if (h == 2 || h == 3 || h == 4) right = fmax(px, left + min);
  if (h == 0 || h == 1 || h == 2) top = fmin(py, bottom - min);
  if (h == 4 || h == 5 || h == 6) bottom = fmax(py, top + min);
  return (Rect){left, top, right - left, bottom - top};
}

void monitor_logical_size(int width, int height, double scale, int transform, double *w, double *h) {
  if (scale <= 0) scale = 1;
  double lw = width / scale, lh = height / scale;
  if (transform % 2 == 1) { /* 90 / 270 degrees (and their flipped variants) */
    double t = lw;
    lw = lh;
    lh = t;
  }
  *w = round(lw);
  *h = round(lh);
}

void device_crop(Rect sel, double vw, double vh, int iw, int ih, int out[4]) {
  double sx = vw > 0 ? iw / vw : 1, sy = vh > 0 ? ih / vh : 1;
  int x = (int)lround(sel.x * sx), y = (int)lround(sel.y * sy);
  int x1 = (int)lround((sel.x + sel.w) * sx), y1 = (int)lround((sel.y + sel.h) * sy);
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  if (x1 > iw) x1 = iw;
  if (y1 > ih) y1 = ih;
  if (x >= iw) x = iw - 1;
  if (y >= ih) y = ih - 1;
  if (x1 <= x) x1 = x + 1;
  if (y1 <= y) y1 = y + 1;
  out[0] = x;
  out[1] = y;
  out[2] = x1 - x;
  out[3] = y1 - y;
}

bool parse_hex(const char *hex, Rgb *out) {
  if (!hex || hex[0] != '#' || strlen(hex) < 7) return false;
  unsigned v[3];
  for (int i = 0; i < 3; i++) {
    unsigned n = 0;
    for (int j = 0; j < 2; j++) {
      char c = (char)tolower((unsigned char)hex[1 + 2 * i + j]);
      if (c >= '0' && c <= '9') n = n * 16 + (unsigned)(c - '0');
      else if (c >= 'a' && c <= 'f') n = n * 16 + (unsigned)(c - 'a' + 10);
      else return false;
    }
    v[i] = n;
  }
  out->r = v[0] / 255.0;
  out->g = v[1] / 255.0;
  out->b = v[2] / 255.0;
  return true;
}

bool parse_color_line(const char *line, char *key, size_t key_size, Rgb *color) {
  while (*line == ' ' || *line == '\t') line++;
  size_t k = 0;
  while ((isalnum((unsigned char)line[k]) || line[k] == '_') && k + 1 < key_size) {
    key[k] = line[k];
    k++;
  }
  key[k] = 0;
  if (k == 0) return false;
  const char *p = line + k;
  while (*p == ' ' || *p == '\t') p++;
  if (*p != '=') return false;
  p++;
  while (*p == ' ' || *p == '\t') p++;
  if (*p == '"' || *p == '\'') p++;
  return parse_hex(p, color);
}
