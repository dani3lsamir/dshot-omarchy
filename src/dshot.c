/* dshot-omarchy: Lightshot-style screenshot, annotation and OCR for Omarchy (Hyprland).
 *
 * One process per capture: every monitor is read with grim before anything is shown, then a
 * layer-shell overlay per monitor shows that frozen frame. Smart selection (drag a region,
 * click a window, or click empty space for the monitor), then annotate in place and copy,
 * save or OCR. Colors and font follow the current Omarchy theme.
 */
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "capture.h"
#include "geom.h"

#define DIM_ALPHA (110.0 / 255.0)
#define MIN_SELECTION 6.0
#define DRAG_THRESHOLD 4.0
#define STROKE_WIDTH 2.5
#define TEXT_PIXEL_SIZE 20
#define HANDLE_SIZE 7.0
#define BTN 34.0
#define BAR_PAD 4.0
#define SEP_W 9.0

typedef enum { TOOL_NONE, TOOL_RECT, TOOL_ARROW, TOOL_PEN, TOOL_TEXT } Tool;

typedef enum {
  ITEM_RECT, ITEM_ARROW, ITEM_PEN, ITEM_TEXT, ITEM_COLOR, ITEM_SEP1, ITEM_UNDO, ITEM_SEP2,
  ITEM_OCR, ITEM_COPY, ITEM_SAVE, ITEM_SEP3, ITEM_CLOSE, ITEM_COUNT
} Item;

static const char *ITEM_TIPS[ITEM_COUNT] = {
  "Rectángulo (R)", "Flecha (A)", "Lápiz (P)", "Texto (T)", "Color (C)", NULL, "Deshacer (Ctrl+Z)",
  NULL, "Copiar texto · OCR (O)", "Copiar imagen (Ctrl+C · Enter)", "Guardar PNG (Ctrl+S)", NULL, "Cerrar (Esc)",
};

static const Rgb PALETTE[] = {
  {1, 0, 0}, {0x1e / 255.0, 0x90 / 255.0, 1}, {0x32 / 255.0, 0xcd / 255.0, 0x32 / 255.0}, {1, 1, 0}, {1, 1, 1},
};
#define PALETTE_N (sizeof PALETTE / sizeof PALETTE[0])

typedef struct {
  Rgb background, foreground, accent, selection, muted;
} Theme;

typedef struct {
  Tool tool;
  Rgb color;
  GArray *pts; /* double x, y pairs, overlay logical coordinates */
  GString *text;
} Mark;

typedef struct App App;

typedef struct {
  App *app;
  GdkMonitor *gmon;
  char *name;
  double vw, vh;
  GBytes *pixels; /* the monitor's frame, device pixels: BGRX rows (in-process) or packed RGB (grim) */
  int iw, ih, stride;
  bool packed_rgb, dpms_off;
  GdkTexture *texture;
  WinInfo *wins;
  size_t nwins;
  bool focused;

  GtkWindow *window;
  GtkWidget *view;
  GtkIMContext *im;

  bool has_sel, selecting, pressing, dragging;
  Rect sel, hover;
  double px0, py0, mx, my;
  int resize_handle;
  Rect resize_origin;
  int bar_hover, bar_press;
  Mark *active, *editing;
  GPtrArray *marks;
} Overlay;

struct App {
  GMainLoop *loop;
  GPtrArray *overlays;
  Overlay *owner; /* overlay holding the selection */
  Tool tool;
  unsigned color;
  Theme theme;
  bool busy;
  const char *busy_text;
  int exit_status;
};

/* ---------------------------------------------------------------- helpers */

static gint64 start_time;

static void mark_time(const char *what) {
  if (g_getenv("DSHOT_TIMING")) g_print("timing: %s %.0f ms\n", what, (g_get_monotonic_time() - start_time) / 1000.0);
}

static Rgb current_color(App *a) { return PALETTE[a->color % PALETTE_N]; }

static void set_rgb(cairo_t *cr, Rgb c, double alpha) { cairo_set_source_rgba(cr, c.r, c.g, c.b, alpha); }

static GdkRGBA rgba(Rgb c, double a) { return (GdkRGBA){(float)c.r, (float)c.g, (float)c.b, (float)a}; }

static void load_theme(Theme *t) {
  parse_hex("#1e1e2e", &t->background);
  parse_hex("#cdd6f4", &t->foreground);
  parse_hex("#89b4fa", &t->accent);
  parse_hex("#45475a", &t->selection);
  parse_hex("#6c7086", &t->muted);
  const char *state = g_getenv("XDG_STATE_HOME");
  g_autofree char *base = state && *state ? g_strdup(state) : g_build_filename(g_get_home_dir(), ".local", "state", NULL);
  g_autofree char *path = g_build_filename(base, "omarchy", "current", "theme", "colors.toml", NULL);
  g_autofree char *data = NULL;
  if (!g_file_get_contents(path, &data, NULL, NULL)) return;
  g_auto(GStrv) lines = g_strsplit(data, "\n", -1);
  for (char **l = lines; *l; l++) {
    char key[64];
    Rgb c;
    if (!parse_color_line(*l, key, sizeof key, &c)) continue;
    if (!strcmp(key, "background")) t->background = c;
    else if (!strcmp(key, "foreground")) t->foreground = c;
    else if (!strcmp(key, "accent")) t->accent = c;
    else if (!strcmp(key, "selection")) t->selection = c;
    else if (!strcmp(key, "muted")) t->muted = c;
  }
}

static void notify(const char *glyph, const char *headline, const char *body, const char *image) {
  GPtrArray *argv = g_ptr_array_new();
  bool omarchy = g_find_program_in_path("omarchy-notification-send") != NULL;
  if (omarchy) {
    g_ptr_array_add(argv, "omarchy-notification-send");
    g_ptr_array_add(argv, "--app-name");
    g_ptr_array_add(argv, "dshot");
    if (glyph) {
      g_ptr_array_add(argv, "-g");
      g_ptr_array_add(argv, (char *)glyph);
    }
    if (image) {
      g_ptr_array_add(argv, "--image");
      g_ptr_array_add(argv, (char *)image);
    }
  } else {
    g_ptr_array_add(argv, "notify-send");
    g_ptr_array_add(argv, "-a");
    g_ptr_array_add(argv, "dshot");
  }
  g_ptr_array_add(argv, (char *)headline);
  if (body) g_ptr_array_add(argv, (char *)body);
  g_ptr_array_add(argv, NULL);
  g_spawn_async(NULL, (char **)argv->pdata, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                NULL, NULL, NULL, NULL);
  g_ptr_array_free(argv, TRUE);
}

static cairo_status_t png_write(void *closure, const unsigned char *data, unsigned int length) {
  g_byte_array_append(closure, data, length);
  return CAIRO_STATUS_SUCCESS;
}

static GBytes *surface_png(cairo_surface_t *s) {
  GByteArray *buf = g_byte_array_new();
  cairo_surface_write_to_png_stream(s, png_write, buf);
  return g_byte_array_free_to_bytes(buf);
}

/* Runs argv, feeding `input`; returns stdout (or NULL on failure). */
static GBytes *run(const char *const *argv, GBytes *input, GError **error) {
  GSubprocessFlags flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE;
  if (input) flags |= G_SUBPROCESS_FLAGS_STDIN_PIPE;
  g_autoptr(GSubprocess) p = g_subprocess_newv(argv, flags, error);
  if (!p) return NULL;
  GBytes *out = NULL;
  if (!g_subprocess_communicate(p, input, NULL, &out, NULL, error)) return NULL;
  if (!g_subprocess_get_successful(p)) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s failed", argv[0]);
    g_clear_pointer(&out, g_bytes_unref);
    return NULL;
  }
  return out;
}

/* Asks Hyprland directly over its IPC socket (no hyprctl process); NULL on failure. */
static GBytes *hypr_socket(const char *request) {
  const char *sig = g_getenv("HYPRLAND_INSTANCE_SIGNATURE");
  if (!sig) return NULL;
  g_autofree char *path = g_build_filename(g_get_user_runtime_dir(), "hypr", sig, ".socket.sock", NULL);
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  if (strlen(path) >= sizeof addr.sun_path) return NULL;
  strcpy(addr.sun_path, path);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return NULL;
  struct timeval tv = {2, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0 || write(fd, request, strlen(request)) < 0) {
    close(fd);
    return NULL;
  }
  GByteArray *buf = g_byte_array_new();
  guint8 chunk[65536];
  ssize_t n;
  while ((n = read(fd, chunk, sizeof chunk)) > 0) g_byte_array_append(buf, chunk, (guint)n);
  close(fd);
  return g_byte_array_free_to_bytes(buf);
}

static JsonNode *hyprctl_json(const char *what) {
  g_autofree char *request = g_strdup_printf("j/%s", what);
  g_autoptr(GBytes) out = hypr_socket(request);
  if (!out || g_bytes_get_size(out) == 0) {
    g_clear_pointer(&out, g_bytes_unref);
    const char *argv[] = {"hyprctl", "-j", what, NULL};
    out = run(argv, NULL, NULL);
  }
  if (!out) return NULL;
  gsize n;
  const char *data = g_bytes_get_data(out, &n);
  g_autoptr(JsonParser) parser = json_parser_new();
  if (!json_parser_load_from_data(parser, data, (gssize)n, NULL)) return NULL;
  return json_node_copy(json_parser_get_root(parser));
}

static gint64 obj_int(JsonObject *o, const char *k) {
  return o && json_object_has_member(o, k) ? json_object_get_int_member(o, k) : 0;
}

static gint64 nested_id(JsonObject *o, const char *k) {
  if (!o || !json_object_has_member(o, k)) return 0;
  JsonNode *n = json_object_get_member(o, k);
  if (!JSON_NODE_HOLDS_OBJECT(n)) return 0;
  return obj_int(json_node_get_object(n), "id");
}

static bool obj_bool(JsonObject *o, const char *k) {
  return o && json_object_has_member(o, k) && json_object_get_boolean_member(o, k);
}

/* ---------------------------------------------------------------- marks */

static Mark *mark_new(Tool tool, Rgb color, double x, double y) {
  Mark *m = g_new0(Mark, 1);
  m->tool = tool;
  m->color = color;
  m->pts = g_array_new(FALSE, FALSE, sizeof(double));
  double p[2] = {x, y};
  g_array_append_vals(m->pts, p, 2);
  if (tool != TOOL_PEN && tool != TOOL_TEXT) g_array_append_vals(m->pts, p, 2);
  m->text = g_string_new(NULL);
  return m;
}

static void mark_free(gpointer p) {
  Mark *m = p;
  if (!m) return;
  g_array_free(m->pts, TRUE);
  g_string_free(m->text, TRUE);
  g_free(m);
}

static double ptx(Mark *m, guint i) { return g_array_index(m->pts, double, 2 * i); }
static double pty(Mark *m, guint i) { return g_array_index(m->pts, double, 2 * i + 1); }
static guint npts(Mark *m) { return m->pts->len / 2; }

static PangoLayout *text_layout(cairo_t *cr, const char *text) {
  PangoLayout *l = pango_cairo_create_layout(cr);
  PangoFontDescription *fd = pango_font_description_from_string("Sans Bold");
  pango_font_description_set_absolute_size(fd, TEXT_PIXEL_SIZE * PANGO_SCALE);
  pango_layout_set_font_description(l, fd);
  pango_font_description_free(fd);
  pango_layout_set_text(l, text, -1);
  return l;
}

static void draw_mark(cairo_t *cr, Mark *m, bool caret) {
  cairo_save(cr);
  set_rgb(cr, m->color, 1);
  cairo_set_line_width(cr, STROKE_WIDTH);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  guint n = npts(m);
  if (m->tool == TOOL_RECT && n >= 2) {
    Rect r = rect_from_points(ptx(m, 0), pty(m, 0), ptx(m, n - 1), pty(m, n - 1));
    cairo_rectangle(cr, r.x, r.y, r.w, r.h);
    cairo_stroke(cr);
  } else if (m->tool == TOOL_ARROW && n >= 2) {
    double x0 = ptx(m, 0), y0 = pty(m, 0), x1 = ptx(m, n - 1), y1 = pty(m, n - 1);
    if (hypot(x1 - x0, y1 - y0) >= 4) {
      double a = atan2(y1 - y0, x1 - x0), head = 14, wing = 0.45;
      cairo_move_to(cr, x0, y0);
      cairo_line_to(cr, x1 - head * 0.8 * cos(a), y1 - head * 0.8 * sin(a));
      cairo_stroke(cr);
      cairo_move_to(cr, x1, y1);
      cairo_line_to(cr, x1 - head * cos(a - wing), y1 - head * sin(a - wing));
      cairo_line_to(cr, x1 - head * cos(a + wing), y1 - head * sin(a + wing));
      cairo_close_path(cr);
      cairo_fill(cr);
    }
  } else if (m->tool == TOOL_PEN && n >= 1) {
    if (n == 1) {
      cairo_arc(cr, ptx(m, 0), pty(m, 0), STROKE_WIDTH / 2, 0, 2 * G_PI);
      cairo_fill(cr);
    } else {
      cairo_move_to(cr, ptx(m, 0), pty(m, 0));
      for (guint i = 1; i < n; i++) cairo_line_to(cr, ptx(m, i), pty(m, i));
      cairo_stroke(cr);
    }
  } else if (m->tool == TOOL_TEXT && n >= 1) {
    PangoLayout *l = text_layout(cr, m->text->str);
    cairo_move_to(cr, ptx(m, 0), pty(m, 0));
    pango_cairo_show_layout(cr, l);
    if (caret) {
      PangoRectangle pos;
      pango_layout_get_cursor_pos(l, (int)m->text->len, &pos, NULL);
      double cx = ptx(m, 0) + pos.x / (double)PANGO_SCALE, cy = pty(m, 0) + pos.y / (double)PANGO_SCALE;
      cairo_rectangle(cr, cx + 1, cy, 2, pos.height / (double)PANGO_SCALE);
      cairo_fill(cr);
    }
    g_object_unref(l);
  }
  cairo_restore(cr);
}

/* ---------------------------------------------------------------- toolbar */

static void bar_layout(Overlay *o, Rect *bar, Rect btn[ITEM_COUNT]) {
  double x = BAR_PAD;
  for (int i = 0; i < ITEM_COUNT; i++) {
    bool sep = !ITEM_TIPS[i];
    double w = sep ? SEP_W : BTN;
    btn[i] = (Rect){x, BAR_PAD, w, BTN};
    x += w + (sep ? 0 : 2);
  }
  double bw = x - 2 + BAR_PAD, bh = BTN + 2 * BAR_PAD;
  Rect s = o->sel;
  double bx = fmin(fmax(s.x, 0), fmax(0, o->vw - bw));
  double by = s.y + s.h + 9;
  if (by + bh > o->vh) by = s.y - bh - 9;
  if (by < 0) by = s.y + s.h - bh - 9;
  by = fmax(0, by);
  *bar = (Rect){bx, by, bw, bh};
  for (int i = 0; i < ITEM_COUNT; i++) {
    btn[i].x += bx;
    btn[i].y += by;
  }
}

static bool bar_visible(Overlay *o) {
  return o->has_sel && !o->selecting && o->resize_handle < 0 && !o->active && !o->app->busy;
}

static int bar_hit(Overlay *o, double x, double y) {
  if (!bar_visible(o)) return -1;
  Rect bar, btn[ITEM_COUNT];
  bar_layout(o, &bar, btn);
  if (!rect_contains(bar, x, y)) return -1;
  for (int i = 0; i < ITEM_COUNT; i++)
    if (ITEM_TIPS[i] && rect_contains(btn[i], x, y)) return i;
  return -2; /* on the bar, between buttons */
}

static void icon_path(cairo_t *cr, Item it, double cx, double cy) {
  double s = 8; /* half size */
  switch (it) {
  case ITEM_RECT:
    cairo_rectangle(cr, cx - s, cy - s + 1.5, 2 * s, 2 * s - 3);
    break;
  case ITEM_ARROW:
    cairo_move_to(cr, cx - s + 1, cy + s - 1);
    cairo_line_to(cr, cx + s - 1, cy - s + 1);
    cairo_move_to(cr, cx + s - 8, cy - s + 1);
    cairo_line_to(cr, cx + s - 1, cy - s + 1);
    cairo_line_to(cr, cx + s - 1, cy - s + 8);
    break;
  case ITEM_PEN:
    cairo_move_to(cr, cx - s + 1, cy + s - 1);
    cairo_line_to(cr, cx - s + 2, cy + s - 5);
    cairo_line_to(cr, cx + s - 4, cy - s + 1);
    cairo_line_to(cr, cx + s - 1, cy - s + 4);
    cairo_line_to(cr, cx - s + 5, cy + s - 2);
    cairo_close_path(cr);
    break;
  case ITEM_TEXT:
    cairo_move_to(cr, cx - s + 1, cy - s + 3);
    cairo_line_to(cr, cx - s + 1, cy - s + 1);
    cairo_line_to(cr, cx + s - 1, cy - s + 1);
    cairo_line_to(cr, cx + s - 1, cy - s + 3);
    cairo_move_to(cr, cx, cy - s + 1);
    cairo_line_to(cr, cx, cy + s - 1);
    cairo_move_to(cr, cx - 3, cy + s - 1);
    cairo_line_to(cr, cx + 3, cy + s - 1);
    break;
  case ITEM_UNDO:
    cairo_arc(cr, cx + 1, cy + 1, s - 2, -G_PI * 0.95, G_PI * 0.55);
    cairo_move_to(cr, cx - s - 1, cy - 4);
    cairo_line_to(cr, cx - s + 1, cy + 2);
    cairo_line_to(cr, cx - s + 7, cy);
    break;
  case ITEM_OCR: {
    double c = 4;
    cairo_move_to(cr, cx - s, cy - s + c); cairo_line_to(cr, cx - s, cy - s); cairo_line_to(cr, cx - s + c, cy - s);
    cairo_move_to(cr, cx + s - c, cy - s); cairo_line_to(cr, cx + s, cy - s); cairo_line_to(cr, cx + s, cy - s + c);
    cairo_move_to(cr, cx + s, cy + s - c); cairo_line_to(cr, cx + s, cy + s); cairo_line_to(cr, cx + s - c, cy + s);
    cairo_move_to(cr, cx - s + c, cy + s); cairo_line_to(cr, cx - s, cy + s); cairo_line_to(cr, cx - s, cy + s - c);
    cairo_move_to(cr, cx - 4, cy - 3); cairo_line_to(cr, cx + 4, cy - 3);
    cairo_move_to(cr, cx - 4, cy); cairo_line_to(cr, cx + 4, cy);
    cairo_move_to(cr, cx - 4, cy + 3); cairo_line_to(cr, cx + 1, cy + 3);
    break;
  }
  case ITEM_COPY:
    cairo_rectangle(cr, cx - s + 4, cy - s + 4, 2 * s - 4, 2 * s - 4);
    cairo_move_to(cr, cx - s, cy + s - 5);
    cairo_line_to(cr, cx - s, cy - s);
    cairo_line_to(cr, cx + s - 5, cy - s);
    break;
  case ITEM_SAVE:
    cairo_move_to(cr, cx, cy - s);
    cairo_line_to(cr, cx, cy + 3);
    cairo_move_to(cr, cx - 4, cy - 1);
    cairo_line_to(cr, cx, cy + 3);
    cairo_line_to(cr, cx + 4, cy - 1);
    cairo_move_to(cr, cx - s, cy + 2);
    cairo_line_to(cr, cx - s, cy + s);
    cairo_line_to(cr, cx + s, cy + s);
    cairo_line_to(cr, cx + s, cy + 2);
    break;
  case ITEM_CLOSE:
    cairo_move_to(cr, cx - 6, cy - 6);
    cairo_line_to(cr, cx + 6, cy + 6);
    cairo_move_to(cr, cx + 6, cy - 6);
    cairo_line_to(cr, cx - 6, cy + 6);
    break;
  default:
    break;
  }
}

static Tool item_tool(int i) {
  switch (i) {
  case ITEM_RECT: return TOOL_RECT;
  case ITEM_ARROW: return TOOL_ARROW;
  case ITEM_PEN: return TOOL_PEN;
  case ITEM_TEXT: return TOOL_TEXT;
  default: return TOOL_NONE;
  }
}

static void label(cairo_t *cr, Theme *t, const char *text, double x, double y, bool above_anchor, double maxw) {
  PangoLayout *l = pango_cairo_create_layout(cr);
  PangoFontDescription *fd = pango_font_description_from_string("JetBrainsMono Nerd Font, monospace Bold");
  pango_font_description_set_absolute_size(fd, 12 * PANGO_SCALE);
  pango_layout_set_font_description(l, fd);
  pango_font_description_free(fd);
  pango_layout_set_text(l, text, -1);
  int tw, th;
  pango_layout_get_pixel_size(l, &tw, &th);
  double w = tw + 14, h = th + 8;
  x = fmin(fmax(x, 2), fmax(2, maxw - w - 2));
  if (above_anchor) y -= h;
  set_rgb(cr, t->background, 0.95);
  cairo_rectangle(cr, x, y, w, h);
  cairo_fill_preserve(cr);
  set_rgb(cr, t->accent, 1);
  cairo_set_line_width(cr, 1);
  cairo_stroke(cr);
  set_rgb(cr, t->foreground, 1);
  cairo_move_to(cr, x + 7, y + 4);
  pango_cairo_show_layout(cr, l);
  g_object_unref(l);
}

static void draw_bar(cairo_t *cr, Overlay *o) {
  App *a = o->app;
  Theme *t = &a->theme;
  Rect bar, btn[ITEM_COUNT];
  bar_layout(o, &bar, btn);
  /* Omarchy look: square panel, theme background, 2px accent border. */
  set_rgb(cr, t->background, 0.96);
  cairo_rectangle(cr, bar.x, bar.y, bar.w, bar.h);
  cairo_fill(cr);
  set_rgb(cr, t->accent, 1);
  cairo_set_line_width(cr, 2);
  cairo_rectangle(cr, bar.x + 1, bar.y + 1, bar.w - 2, bar.h - 2);
  cairo_stroke(cr);
  for (int i = 0; i < ITEM_COUNT; i++) {
    Rect b = btn[i];
    if (!ITEM_TIPS[i]) {
      set_rgb(cr, t->muted, 0.6);
      cairo_rectangle(cr, b.x + b.w / 2 - 0.5, b.y + 7, 1, b.h - 14);
      cairo_fill(cr);
      continue;
    }
    bool active = item_tool(i) != TOOL_NONE && item_tool(i) == a->tool;
    bool hover = o->bar_hover == i;
    if (active) {
      set_rgb(cr, t->accent, 1);
      cairo_rectangle(cr, b.x, b.y, b.w, b.h);
      cairo_fill(cr);
    } else if (hover) {
      if (i == ITEM_CLOSE) cairo_set_source_rgb(cr, 0.85, 0.24, 0.24);
      else set_rgb(cr, t->selection, 1);
      cairo_rectangle(cr, b.x, b.y, b.w, b.h);
      cairo_fill(cr);
    }
    double cx = b.x + b.w / 2, cy = b.y + b.h / 2;
    if (i == ITEM_COLOR) {
      Rgb c = current_color(a);
      cairo_arc(cr, cx, cy, 8, 0, 2 * G_PI);
      set_rgb(cr, c, 1);
      cairo_fill_preserve(cr);
      set_rgb(cr, t->foreground, 1);
      cairo_set_line_width(cr, 1.5);
      cairo_stroke(cr);
      continue;
    }
    Rgb fg = active ? t->background : t->foreground;
    if (hover && i == ITEM_CLOSE) fg = (Rgb){1, 1, 1};
    set_rgb(cr, fg, 1);
    cairo_set_line_width(cr, 1.8);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_new_path(cr);
    icon_path(cr, (Item)i, cx, cy);
    cairo_stroke(cr);
  }
  if (o->bar_hover >= 0 && ITEM_TIPS[o->bar_hover]) {
    Rect b = btn[o->bar_hover];
    bool below = bar.y + bar.h + 30 < o->vh;
    label(cr, t, ITEM_TIPS[o->bar_hover], b.x, below ? bar.y + bar.h + 4 : bar.y - 4, !below, o->vw);
  }
}

/* ---------------------------------------------------------------- view widget */

#define DSHOT_TYPE_VIEW (dshot_view_get_type())
G_DECLARE_FINAL_TYPE(DshotView, dshot_view, DSHOT, VIEW, GtkWidget)
struct _DshotView {
  GtkWidget parent;
  Overlay *overlay;
};
G_DEFINE_TYPE(DshotView, dshot_view, GTK_TYPE_WIDGET)

static void dim(GtkSnapshot *s, Overlay *o, Rect lit) {
  GdkRGBA black = {0, 0, 0, (float)DIM_ALPHA};
  if (rect_empty(lit)) {
    gtk_snapshot_append_color(s, &black, &GRAPHENE_RECT_INIT(0, 0, (float)o->vw, (float)o->vh));
    return;
  }
  float x0 = (float)lit.x, y0 = (float)lit.y, x1 = (float)(lit.x + lit.w), y1 = (float)(lit.y + lit.h);
  float W = (float)o->vw, H = (float)o->vh;
  gtk_snapshot_append_color(s, &black, &GRAPHENE_RECT_INIT(0, 0, W, y0));
  gtk_snapshot_append_color(s, &black, &GRAPHENE_RECT_INIT(0, y1, W, H - y1));
  gtk_snapshot_append_color(s, &black, &GRAPHENE_RECT_INIT(0, y0, x0, y1 - y0));
  gtk_snapshot_append_color(s, &black, &GRAPHENE_RECT_INIT(x1, y0, W - x1, y1 - y0));
}

static void outline(GtkSnapshot *s, Rect r, GdkRGBA c, float width) {
  GskRoundedRect rr;
  gsk_rounded_rect_init_from_rect(&rr, &GRAPHENE_RECT_INIT((float)r.x - width, (float)r.y - width,
                                                           (float)r.w + 2 * width, (float)r.h + 2 * width), 0);
  float widths[4] = {width, width, width, width};
  GdkRGBA colors[4] = {c, c, c, c};
  gtk_snapshot_append_border(s, &rr, widths, colors);
}

static void size_badge(GtkSnapshot *s, Overlay *o, Rect r) {
  int crop[4];
  device_crop(r, o->vw, o->vh, o->iw, o->ih, crop);
  char text[64];
  if (o->app->busy && o->app->busy_text) g_strlcpy(text, o->app->busy_text, sizeof text);
  else g_snprintf(text, sizeof text, "%d × %d", crop[2], crop[3]);
  double y = r.y - 4 >= 26 ? r.y - 4 : r.y + 4 + 24;
  cairo_t *cr = gtk_snapshot_append_cairo(s, &GRAPHENE_RECT_INIT(0, (float)fmax(0, y - 30), (float)o->vw, 34));
  label(cr, &o->app->theme, text, r.x, y, true, o->vw);
  cairo_destroy(cr);
}

static void dshot_view_snapshot(GtkWidget *w, GtkSnapshot *s) {
  Overlay *o = DSHOT_VIEW(w)->overlay;
  if (!o->texture) return;
  Theme *t = &o->app->theme;
  graphene_rect_t full = GRAPHENE_RECT_INIT(0, 0, (float)o->vw, (float)o->vh);
  gtk_snapshot_append_scaled_texture(s, o->texture, GSK_SCALING_FILTER_LINEAR, &full);
  GdkRGBA accent = rgba(t->accent, 1);

  if (!o->has_sel) {
    Rect lit = rect_empty(o->hover) ? (Rect){0} : o->hover;
    dim(s, o, lit);
    if (!rect_empty(lit)) {
      outline(s, lit, accent, 2);
      size_badge(s, o, lit);
    }
    return;
  }

  Rect sel = o->sel;
  dim(s, o, sel);
  if (o->marks->len || o->active || o->editing) {
    cairo_t *cr = gtk_snapshot_append_cairo(s, &GRAPHENE_RECT_INIT((float)sel.x, (float)sel.y, (float)sel.w, (float)sel.h));
    cairo_rectangle(cr, sel.x, sel.y, sel.w, sel.h);
    cairo_clip(cr);
    for (guint i = 0; i < o->marks->len; i++) draw_mark(cr, g_ptr_array_index(o->marks, i), false);
    if (o->active) draw_mark(cr, o->active, false);
    if (o->editing) draw_mark(cr, o->editing, true);
    cairo_destroy(cr);
  }
  outline(s, sel, accent, 1.5);
  if (!o->selecting) {
    double c[16];
    handle_centers(sel, c);
    GdkRGBA bg = rgba(t->background, 1);
    for (int i = 0; i < 8; i++) {
      float hx = (float)(c[2 * i] - HANDLE_SIZE / 2), hy = (float)(c[2 * i + 1] - HANDLE_SIZE / 2);
      gtk_snapshot_append_color(s, &accent, &GRAPHENE_RECT_INIT(hx - 1, hy - 1, HANDLE_SIZE + 2, HANDLE_SIZE + 2));
      gtk_snapshot_append_color(s, &bg, &GRAPHENE_RECT_INIT(hx + 1, hy + 1, HANDLE_SIZE - 2, HANDLE_SIZE - 2));
    }
  }
  size_badge(s, o, sel);
  if (bar_visible(o)) {
    Rect bar, btn[ITEM_COUNT];
    bar_layout(o, &bar, btn);
    /* Room for the tooltip under or over the bar. */
    cairo_t *cr = gtk_snapshot_append_cairo(s, &GRAPHENE_RECT_INIT(0, (float)fmax(0, bar.y - 34), (float)o->vw, (float)bar.h + 68));
    draw_bar(cr, o);
    cairo_destroy(cr);
  }
}

static void dshot_view_class_init(DshotViewClass *k) { GTK_WIDGET_CLASS(k)->snapshot = dshot_view_snapshot; }
static void dshot_view_init(DshotView *v) { (void)v; }

/* ---------------------------------------------------------------- session */

static void redraw(Overlay *o) { gtk_widget_queue_draw(o->view); }

static void quit(App *a) {
  if (a->loop && g_main_loop_is_running(a->loop)) g_main_loop_quit(a->loop);
}

static void commit_text(Overlay *o) {
  if (!o->editing) return;
  Mark *m = o->editing;
  o->editing = NULL;
  gtk_im_context_focus_out(o->im);
  if (m->text->len) g_ptr_array_add(o->marks, m);
  else mark_free(m);
  redraw(o);
}

static void clear_selection(Overlay *o) {
  commit_text(o);
  o->has_sel = o->selecting = false;
  o->sel = (Rect){0};
  g_ptr_array_set_size(o->marks, 0);
  o->bar_hover = -1;
  if (o->app->owner == o) o->app->owner = NULL;
  redraw(o);
}

static cairo_surface_t *composed(Overlay *o) {
  int c[4];
  device_crop(o->sel, o->vw, o->vh, o->iw, o->ih, c);
  double sx = o->iw / o->vw, sy = o->ih / o->vh;
  /* Only the selected pixels are converted from grim's RGB to cairo's xRGB. */
  cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, c[2], c[3]);
  const guint8 *px = g_bytes_get_data(o->pixels, NULL);
  guint8 *dst = cairo_image_surface_get_data(out);
  int stride = cairo_image_surface_get_stride(out);
  for (int y = 0; y < c[3]; y++) {
    guint32 *row = (guint32 *)(dst + (gsize)y * stride);
    if (!o->packed_rgb) { /* BGRX is cairo's own RGB24 layout */
      memcpy(row, px + (gsize)(c[1] + y) * o->stride + (gsize)c[0] * 4, (gsize)c[2] * 4);
      continue;
    }
    const guint8 *src = px + (gsize)(c[1] + y) * o->stride + (gsize)c[0] * 3;
    for (int x = 0; x < c[2]; x++, src += 3) row[x] = 0xff000000u | (guint32)src[0] << 16 | (guint32)src[1] << 8 | src[2];
  }
  cairo_surface_mark_dirty(out);
  cairo_t *cr = cairo_create(out);
  cairo_translate(cr, -c[0], -c[1]);
  cairo_scale(cr, sx, sy);
  cairo_rectangle(cr, o->sel.x, o->sel.y, o->sel.w, o->sel.h);
  cairo_clip(cr);
  for (guint i = 0; i < o->marks->len; i++) draw_mark(cr, g_ptr_array_index(o->marks, i), false);
  cairo_destroy(cr);
  cairo_surface_flush(out);
  return out;
}

static bool wl_copy(GBytes *data, const char *mime) {
  const char *argv[] = {"wl-copy", "--type", mime, NULL};
  g_autoptr(GError) err = NULL;
  g_autoptr(GBytes) out = run(argv, data, &err);
  if (err) g_printerr("dshot: wl-copy: %s\n", err->message);
  return err == NULL;
}

static void copy_image(Overlay *o) {
  commit_text(o);
  cairo_surface_t *img = composed(o);
  g_autoptr(GBytes) png = surface_png(img);
  cairo_surface_destroy(img);
  if (wl_copy(png, "image/png")) notify("󰄀", "Captura copiada", NULL, NULL);
  else notify("󰅙", "No se pudo copiar", "¿Está instalado wl-clipboard?", NULL);
  quit(o->app);
}

static char *screenshot_dir(void) {
  const char *env = g_getenv("OMARCHY_SCREENSHOT_DIR");
  if (env && *env) return g_strdup(env);
  const char *pics = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
  return g_build_filename(pics ? pics : g_get_home_dir(), "Screenshots", NULL);
}

static void save_image(Overlay *o) {
  commit_text(o);
  g_autofree char *dir = screenshot_dir();
  g_mkdir_with_parents(dir, 0755);
  g_autoptr(GDateTime) now = g_date_time_new_now_local();
  g_autofree char *stamp = g_date_time_format(now, "%Y-%m-%d_%H-%M-%S");
  g_autofree char *name = g_strdup_printf("dshot-%s.png", stamp);
  g_autofree char *path = g_build_filename(dir, name, NULL);
  for (int i = 2; g_file_test(path, G_FILE_TEST_EXISTS); i++) {
    g_free(path);
    g_autofree char *n2 = g_strdup_printf("dshot-%s-%d.png", stamp, i);
    path = g_build_filename(dir, n2, NULL);
  }
  cairo_surface_t *img = composed(o);
  cairo_status_t st = cairo_surface_write_to_png(img, path);
  cairo_surface_destroy(img);
  if (st == CAIRO_STATUS_SUCCESS) notify("󰄀", "Captura guardada", path, path);
  else notify("󰅙", "No se pudo guardar", path, NULL);
  quit(o->app);
}

static void ocr_done(GObject *src, GAsyncResult *res, gpointer data) {
  Overlay *o = data;
  App *a = o->app;
  g_autoptr(GBytes) out = NULL;
  g_autoptr(GError) err = NULL;
  g_subprocess_communicate_finish(G_SUBPROCESS(src), res, &out, NULL, &err);
  a->busy = false;
  a->busy_text = NULL;
  gsize n = 0;
  const char *raw = out ? g_bytes_get_data(out, &n) : NULL;
  g_autofree char *text = raw ? g_strndup(raw, n) : g_strdup("");
  g_strstrip(text);
  if (err || !*text) {
    notify("󰴑", err ? "OCR falló" : "No se encontró texto", err ? err->message : NULL, NULL);
    redraw(o);
    return;
  }
  g_autoptr(GBytes) bytes = g_bytes_new(text, strlen(text));
  if (wl_copy(bytes, "text/plain;charset=utf-8")) notify("󰴑", "Texto copiado", NULL, NULL);
  quit(a);
}

static void extract_text(Overlay *o) {
  App *a = o->app;
  commit_text(o);
  cairo_surface_t *img = composed(o);
  int h = cairo_image_surface_get_height(img);
  if (h < 400) { /* small captures are upscaled: much better accuracy on UI text */
    int f = h >= 100 ? 2 : 3, w = cairo_image_surface_get_width(img);
    cairo_surface_t *big = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w * f, h * f);
    cairo_t *cr = cairo_create(big);
    cairo_scale(cr, f, f);
    cairo_set_source_surface(cr, img, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_destroy(img);
    img = big;
  }
  g_autoptr(GBytes) png = surface_png(img);
  cairo_surface_destroy(img);
  const char *langs = g_getenv("OMARCHY_OCR_LANGS");
  if (!langs || !*langs) langs = "spa+eng";
  const char *argv[] = {"tesseract", "stdin", "stdout", "-l", langs, "--psm", "3", NULL};
  g_autoptr(GError) err = NULL;
  GSubprocess *p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                               G_SUBPROCESS_FLAGS_STDERR_SILENCE, &err);
  if (!p) {
    notify("󰴑", "OCR no disponible", err->message, NULL);
    return;
  }
  a->busy = true;
  a->busy_text = "Reconociendo texto…";
  redraw(o);
  g_subprocess_communicate_async(p, png, NULL, ocr_done, o);
  g_object_unref(p);
}

static void undo(Overlay *o) {
  if (o->editing) {
    commit_text(o);
    return; /* the text just committed is the one Ctrl+Z means; a second press removes it */
  }
  if (o->marks->len) g_ptr_array_remove_index(o->marks, o->marks->len - 1);
  redraw(o);
}

static void next_color(Overlay *o) {
  App *a = o->app;
  a->color = (a->color + 1) % PALETTE_N;
  if (o->editing) o->editing->color = current_color(a);
  redraw(o);
}

static void set_tool(Overlay *o, Tool t) {
  commit_text(o);
  o->app->tool = t;
  redraw(o);
}

static void activate_item(Overlay *o, int i) {
  switch (i) {
  case ITEM_RECT: case ITEM_ARROW: case ITEM_PEN: case ITEM_TEXT: set_tool(o, item_tool(i)); break;
  case ITEM_COLOR: next_color(o); break;
  case ITEM_UNDO: undo(o); break;
  case ITEM_OCR: extract_text(o); break;
  case ITEM_COPY: copy_image(o); break;
  case ITEM_SAVE: save_image(o); break;
  case ITEM_CLOSE: quit(o->app); break;
  default: break;
  }
}

static void begin_text(Overlay *o, double x, double y) {
  o->editing = mark_new(TOOL_TEXT, current_color(o->app), x, y - TEXT_PIXEL_SIZE * 0.6);
  gtk_im_context_focus_in(o->im);
  redraw(o);
}

static void take_keyboard(Overlay *o) {
  for (guint i = 0; i < o->app->overlays->len; i++) {
    Overlay *x = g_ptr_array_index(o->app->overlays, i);
    gtk_layer_set_keyboard_mode(x->window, x == o ? GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE
                                                  : GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
  }
}

static Rect hover_rect(Overlay *o, double x, double y) {
  int i = pick_window(o->wins, o->nwins, x, y);
  Rect whole = {0, 0, o->vw, o->vh};
  return i >= 0 ? rect_intersect(o->wins[i].rect, whole) : whole;
}

static void update_cursor(Overlay *o, double x, double y) {
  const char *name = "crosshair";
  if (o->has_sel && !o->app->busy) {
    int h = hit_handle(o->sel, x, y, HANDLE_SIZE + 2);
    int b = bar_hit(o, x, y);
    static const char *resize[8] = {"nw-resize", "n-resize", "ne-resize", "e-resize",
                                    "se-resize", "s-resize", "sw-resize", "w-resize"};
    if (b != -1) name = "default";
    else if (h >= 0) name = resize[h];
    else if (o->app->tool == TOOL_TEXT && rect_contains(o->sel, x, y)) name = "text";
  }
  gtk_widget_set_cursor_from_name(o->view, name);
}

static void on_press(Overlay *o, guint button, double x, double y) {
  App *a = o->app;
  if (a->busy) return;
  if (button == 3) { /* right click: finish text, clear the region, or close (Lightshot) */
    if (o->editing) commit_text(o);
    else if (a->owner) clear_selection(a->owner);
    else quit(a);
    return;
  }
  if (button != 1) return;
  take_keyboard(o);
  commit_text(o);
  if (o->has_sel) {
    int b = bar_hit(o, x, y);
    if (b != -1) {
      o->bar_press = b;
      return;
    }
    int h = hit_handle(o->sel, x, y, HANDLE_SIZE + 2);
    if (h >= 0) {
      o->resize_handle = h;
      o->resize_origin = o->sel;
      redraw(o);
      return;
    }
    if (rect_contains(o->sel, x, y) && a->tool != TOOL_NONE) {
      if (a->tool == TOOL_TEXT) begin_text(o, x, y);
      else o->active = mark_new(a->tool, current_color(a), x, y);
      return;
    }
  }
  /* A new selection: only one monitor holds a region at a time. */
  for (guint i = 0; i < a->overlays->len; i++) clear_selection(g_ptr_array_index(a->overlays, i));
  a->tool = TOOL_NONE;
  o->pressing = true;
  o->dragging = false;
  o->px0 = x;
  o->py0 = y;
  o->hover = hover_rect(o, x, y);
  redraw(o);
}

static void on_motion(Overlay *o, double x, double y) {
  App *a = o->app;
  o->mx = x;
  o->my = y;
  if (o->bar_press != -1) return;
  if (o->resize_handle >= 0) {
    o->sel = resize_with_handle(o->resize_origin, o->resize_handle, x, y, o->vw, o->vh, MIN_SELECTION);
    redraw(o);
    return;
  }
  if (o->pressing) {
    if (!o->dragging && hypot(x - o->px0, y - o->py0) >= DRAG_THRESHOLD) {
      o->dragging = true;
      o->has_sel = o->selecting = true;
      a->owner = o;
    }
    if (o->dragging) {
      o->sel = rect_intersect(rect_from_points(o->px0, o->py0, x, y), (Rect){0, 0, o->vw, o->vh});
      redraw(o);
    }
    return;
  }
  if (o->active) {
    Rect s = o->sel;
    double cx = fmin(fmax(x, s.x), s.x + s.w), cy = fmin(fmax(y, s.y), s.y + s.h);
    Mark *m = o->active;
    guint n = npts(m);
    if (m->tool == TOOL_PEN) {
      if (hypot(cx - ptx(m, n - 1), cy - pty(m, n - 1)) >= 1.5) {
        double p[2] = {cx, cy};
        g_array_append_vals(m->pts, p, 2);
      }
    } else {
      g_array_index(m->pts, double, 2 * (n - 1)) = cx;
      g_array_index(m->pts, double, 2 * (n - 1) + 1) = cy;
    }
    redraw(o);
    return;
  }
  if (!o->has_sel) {
    Rect h = hover_rect(o, x, y);
    if (memcmp(&h, &o->hover, sizeof h)) {
      o->hover = h;
      redraw(o);
    }
  } else {
    int b = bar_hit(o, x, y);
    int hv = b >= 0 ? b : -1;
    if (hv != o->bar_hover) {
      o->bar_hover = hv;
      redraw(o);
    }
  }
  update_cursor(o, x, y);
}

static void on_release(Overlay *o, guint button, double x, double y) {
  App *a = o->app;
  if (button != 1) return;
  if (o->bar_press != -1) {
    int b = bar_hit(o, x, y);
    int pressed = o->bar_press;
    o->bar_press = -1;
    if (b == pressed && b >= 0) activate_item(o, b);
    return;
  }
  if (o->resize_handle >= 0) {
    o->resize_handle = -1;
    redraw(o);
    return;
  }
  if (o->pressing) {
    on_motion(o, x, y); /* the release point ends the drag */
    o->pressing = false;
    if (o->dragging) {
      o->selecting = false;
      if (o->sel.w < MIN_SELECTION || o->sel.h < MIN_SELECTION) {
        clear_selection(o);
        o->hover = hover_rect(o, x, y);
        return;
      }
    } else { /* a click: the window under the pointer, or the whole monitor */
      o->sel = hover_rect(o, x, y);
      o->has_sel = true;
      a->owner = o;
    }
    a->tool = TOOL_RECT; /* once a region is chosen, dragging inside it draws (as in dshot) */
    update_cursor(o, x, y);
    redraw(o);
    return;
  }
  if (o->active) {
    on_motion(o, x, y); /* the release point ends the stroke */
    g_ptr_array_add(o->marks, o->active);
    o->active = NULL;
    redraw(o);
  }
}

static gboolean on_event(GtkEventControllerLegacy *c, GdkEvent *e, gpointer data) {
  (void)c;
  Overlay *o = data;
  double x, y;
  switch (gdk_event_get_event_type(e)) {
  case GDK_BUTTON_PRESS:
    gdk_event_get_position(e, &x, &y);
    on_press(o, gdk_button_event_get_button(e), x, y);
    return TRUE;
  case GDK_BUTTON_RELEASE:
    gdk_event_get_position(e, &x, &y);
    on_release(o, gdk_button_event_get_button(e), x, y);
    return TRUE;
  case GDK_MOTION_NOTIFY:
    gdk_event_get_position(e, &x, &y);
    on_motion(o, x, y);
    return TRUE;
  case GDK_ENTER_NOTIFY:
    if (gdk_event_get_position(e, &x, &y)) on_motion(o, x, y);
    if (!o->app->owner || o->app->owner == o) take_keyboard(o);
    return FALSE;
  case GDK_LEAVE_NOTIFY:
    if (!o->has_sel && !o->pressing) {
      o->hover = (Rect){0};
      redraw(o);
    }
    return FALSE;
  default:
    return FALSE;
  }
}

static void on_im_commit(GtkIMContext *im, const char *text, gpointer data) {
  (void)im;
  Overlay *o = data;
  Overlay *t = o->app->owner ? o->app->owner : o;
  if (!t->editing) return;
  for (const char *p = text; *p; p = g_utf8_next_char(p)) {
    gunichar ch = g_utf8_get_char(p);
    if (g_unichar_isprint(ch)) g_string_append_unichar(t->editing->text, ch);
  }
  redraw(t);
}

static gboolean on_key(GtkEventControllerKey *c, guint keyval, guint keycode, GdkModifierType state, gpointer data) {
  (void)c;
  (void)keycode;
  Overlay *self = data;
  App *a = self->app;
  Overlay *o = a->owner ? a->owner : self;
  if (keyval == GDK_KEY_Escape) {
    if (o->editing) commit_text(o);
    else quit(a);
    return TRUE;
  }
  if (a->busy) return TRUE;
  bool ctrl = state & GDK_CONTROL_MASK;
  guint k = gdk_keyval_to_lower(keyval);
  if (ctrl) {
    if (!o->has_sel || o->selecting) return TRUE;
    if (k == GDK_KEY_c) copy_image(o);
    else if (k == GDK_KEY_s) save_image(o);
    else if (k == GDK_KEY_z) undo(o);
    return TRUE;
  }
  if (o->editing) {
    if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) g_string_append_c(o->editing->text, '\n');
    else if (keyval == GDK_KEY_BackSpace && o->editing->text->len) {
      const char *start = o->editing->text->str;
      const char *prev = g_utf8_find_prev_char(start, start + o->editing->text->len);
      g_string_truncate(o->editing->text, prev ? (gsize)(prev - start) : 0);
    } else return FALSE; /* printable keys reach the input method's "commit" */
    redraw(o);
    return TRUE;
  }
  if (!o->has_sel || o->selecting) return FALSE;
  switch (k) {
  case GDK_KEY_Return: case GDK_KEY_KP_Enter: copy_image(o); return TRUE;
  case GDK_KEY_r: set_tool(o, TOOL_RECT); return TRUE;
  case GDK_KEY_a: set_tool(o, TOOL_ARROW); return TRUE;
  case GDK_KEY_p: case GDK_KEY_f: set_tool(o, TOOL_PEN); return TRUE;
  case GDK_KEY_t: set_tool(o, TOOL_TEXT); return TRUE;
  case GDK_KEY_c: next_color(o); return TRUE;
  case GDK_KEY_o: extract_text(o); return TRUE;
  default: return FALSE;
  }
}

/* ---------------------------------------------------------------- capture */

typedef struct {
  char *name;
  double x, y, w, h;
  gint64 active_ws, special_ws;
  bool focused, dpms_off;
  int transform;
} HyprMon;

static bool any_focused_monitor(GArray *mons);

static GArray *hypr_monitors(void) {
  GArray *mons = g_array_new(FALSE, TRUE, sizeof(HyprMon));
  g_autoptr(JsonNode) root = hyprctl_json("monitors");
  if (!root || !JSON_NODE_HOLDS_ARRAY(root)) return mons;
  JsonArray *arr = json_node_get_array(root);
  for (guint i = 0; i < json_array_get_length(arr); i++) {
    JsonObject *m = json_array_get_object_element(arr, i);
    if (obj_bool(m, "disabled")) continue;
    HyprMon h = {0};
    h.name = g_strdup(json_object_get_string_member_with_default(m, "name", ""));
    h.x = (double)obj_int(m, "x");
    h.y = (double)obj_int(m, "y");
    double scale = json_object_get_double_member_with_default(m, "scale", 1);
    monitor_logical_size((int)obj_int(m, "width"), (int)obj_int(m, "height"), scale, (int)obj_int(m, "transform"), &h.w, &h.h);
    h.active_ws = nested_id(m, "activeWorkspace");
    h.special_ws = nested_id(m, "specialWorkspace");
    h.focused = obj_bool(m, "focused");
    h.transform = (int)obj_int(m, "transform");
    h.dpms_off = json_object_has_member(m, "dpmsStatus") && !json_object_get_boolean_member(m, "dpmsStatus");
    g_array_append_val(mons, h);
  }
  return mons;
}

static bool any_focused_monitor(GArray *mons) {
  for (guint i = 0; i < mons->len; i++)
    if (g_array_index(mons, HyprMon, i).focused && !g_array_index(mons, HyprMon, i).dpms_off) return true;
  return false;
}

static void load_windows(Overlay *o, HyprMon *hm, JsonArray *clients) {
  GArray *wins = g_array_new(FALSE, TRUE, sizeof(WinInfo));
  Rect view = {0, 0, o->vw, o->vh};
  for (guint i = 0; clients && i < json_array_get_length(clients); i++) {
    JsonObject *c = json_array_get_object_element(clients, i);
    if (!obj_bool(c, "mapped") || obj_bool(c, "hidden")) continue;
    gint64 ws = nested_id(c, "workspace");
    bool special = hm->special_ws != 0 && ws == hm->special_ws;
    if (!(ws == hm->active_ws || special || obj_bool(c, "pinned"))) continue;
    JsonArray *at = json_object_get_array_member(c, "at"), *size = json_object_get_array_member(c, "size");
    if (!at || !size || json_array_get_length(at) < 2 || json_array_get_length(size) < 2) continue;
    WinInfo w = {0};
    w.rect = (Rect){json_array_get_int_element(at, 0) - hm->x, json_array_get_int_element(at, 1) - hm->y,
                    (double)json_array_get_int_element(size, 0), (double)json_array_get_int_element(size, 1)};
    w.rect = rect_intersect(w.rect, view);
    if (rect_empty(w.rect)) continue;
    w.floating = obj_bool(c, "floating");
    w.special = special;
    w.fullscreen = obj_int(c, "fullscreen") != 0;
    w.focus_history = (int)obj_int(c, "focusHistoryID");
    g_array_append_val(wins, w);
  }
  o->nwins = wins->len;
  o->wins = (WinInfo *)g_array_free(wins, FALSE);
}

/* grim is started for every monitor before GTK starts, so the frames are taken before anything
 * is shown and the capture overlaps GTK's own startup. Raw PPM: no compression either side. */
static GSubprocess *grim_start(const char *name) {
  const char *argv[] = {"grim", "-o", name, "-t", "ppm", "-", NULL};
  return g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
}

/* The packed RGB pixels of grim's PPM output (no copy), or NULL. */
static GBytes *grim_finish(GSubprocess *p, int *w, int *h, GError **error) {
  g_autoptr(GBytes) ppm = NULL;
  if (!p || !g_subprocess_communicate(p, NULL, NULL, &ppm, NULL, error)) return NULL;
  gsize size;
  const guint8 *d = g_bytes_get_data(ppm, &size);
  int maxval = 0, off = 0;
  if (!g_subprocess_get_successful(p) || size < 16 ||
      sscanf((const char *)d, "P6 %d %d %d%n", w, h, &maxval, &off) != 3 || maxval != 255 || *w <= 0 || *h <= 0 ||
      (gsize)off + 1 + (gsize)*w * *h * 3 > size) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "grim did not return an image");
    return NULL;
  }
  return g_bytes_new_from_bytes(ppm, (gsize)off + 1, (gsize)*w * *h * 3);
}

static void on_map(GtkWidget *w, gpointer data) {
  (void)w;
  (void)data;
  if (g_getenv("DSHOT_TIMING")) g_print("timing: overlay mapped after %.0f ms\n", (g_get_monotonic_time() - start_time) / 1000.0);
}

static void build_window(Overlay *o) {
  App *a = o->app;
  o->window = GTK_WINDOW(gtk_window_new());
  gtk_window_set_title(o->window, "dshot");
  gtk_window_set_decorated(o->window, FALSE);
  gtk_layer_init_for_window(o->window);
  gtk_layer_set_namespace(o->window, "dshot");
  gtk_layer_set_layer(o->window, GTK_LAYER_SHELL_LAYER_OVERLAY);
  gtk_layer_set_monitor(o->window, o->gmon);
  for (int e = 0; e < GTK_LAYER_SHELL_EDGE_ENTRY_NUMBER; e++) gtk_layer_set_anchor(o->window, e, TRUE);
  gtk_layer_set_exclusive_zone(o->window, -1); /* cover the bar too */
  gtk_layer_set_keyboard_mode(o->window, o->focused ? GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE
                                                    : GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
  gtk_window_set_default_size(o->window, (int)o->vw, (int)o->vh);

  DshotView *v = g_object_new(DSHOT_TYPE_VIEW, NULL);
  v->overlay = o;
  o->view = GTK_WIDGET(v);
  gtk_widget_set_focusable(o->view, TRUE);
  gtk_widget_set_cursor_from_name(o->view, "crosshair");
  gtk_window_set_child(o->window, o->view);

  GtkEventController *legacy = gtk_event_controller_legacy_new();
  g_signal_connect(legacy, "event", G_CALLBACK(on_event), o);
  gtk_widget_add_controller(o->view, legacy);

  o->im = gtk_im_multicontext_new();
  gtk_im_context_set_client_widget(o->im, o->view);
  g_signal_connect(o->im, "commit", G_CALLBACK(on_im_commit), o);
  GtkEventController *keys = gtk_event_controller_key_new();
  gtk_event_controller_key_set_im_context(GTK_EVENT_CONTROLLER_KEY(keys), o->im);
  g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key), o);
  gtk_widget_add_controller(GTK_WIDGET(o->window), keys);

  g_signal_connect_swapped(o->window, "close-request", G_CALLBACK(quit), a);
  g_signal_connect(o->window, "map", G_CALLBACK(on_map), NULL);
  gtk_widget_realize(GTK_WIDGET(o->window)); /* starts the renderer now; presented later */
}

/* ---------------------------------------------------------------- single instance */

static int lock_fd = -1;

/* Pressing the key again while a capture is open closes it (as Omasnap does). */
static bool acquire_lock(void) {
  g_autofree char *path = g_build_filename(g_get_user_runtime_dir(), "dshot-omarchy.lock", NULL);
  lock_fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lock_fd < 0) return true; /* no runtime dir: just run */
  if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
    char pid[32];
    int n = g_snprintf(pid, sizeof pid, "%d\n", getpid());
    if (ftruncate(lock_fd, 0) == 0 && write(lock_fd, pid, (size_t)n) < 0) { /* best effort */ }
    return true;
  }
  char buf[32] = {0};
  if (pread(lock_fd, buf, sizeof buf - 1, 0) > 0) {
    pid_t other = (pid_t)atoi(buf);
    if (other > 1) kill(other, SIGTERM);
  }
  return false;
}

/* DSHOT_SELFTEST=1 (tests only): drives the pointer handlers of the focused monitor the way a
 * user would (select a region, draw a rectangle and an arrow, start a text), so the session can
 * then be finished with real keys (wtype) and the result checked. */
static gboolean selftest(gpointer data) {
  App *a = data;
  Overlay *o = NULL;
  for (guint i = 0; i < a->overlays->len; i++)
    if (((Overlay *)g_ptr_array_index(a->overlays, i))->focused) o = g_ptr_array_index(a->overlays, i);
  if (!o) return G_SOURCE_REMOVE;
  on_motion(o, 400, 300);
  on_press(o, 1, 400, 300);
  on_motion(o, 600, 450);
  on_release(o, 1, 900, 700);
  on_press(o, 1, 450, 350);
  on_motion(o, 600, 500);
  on_release(o, 1, 700, 600);
  set_tool(o, TOOL_ARROW);
  on_press(o, 1, 760, 380);
  on_motion(o, 800, 500);
  on_release(o, 1, 860, 660);
  next_color(o);
  set_tool(o, TOOL_TEXT);
  on_press(o, 1, 460, 650);
  on_release(o, 1, 460, 650);
  Rect bar, btn[ITEM_COUNT];
  bar_layout(o, &bar, btn);
  on_motion(o, btn[ITEM_COPY].x + 5, btn[ITEM_COPY].y + 5); /* show a tooltip */
  g_print("selftest: selection %.0fx%.0f, %u marks, editing=%d\n", o->sel.w, o->sel.h, o->marks->len, o->editing != NULL);
  return G_SOURCE_REMOVE;
}

static gboolean on_signal(gpointer data) {
  quit(data);
  return G_SOURCE_REMOVE;
}

int main(int argc, char **argv) {
  start_time = g_get_monotonic_time();
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--version")) {
      puts("dshot-omarchy " DSHOT_VERSION);
      return 0;
    }
    if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
      puts("Uso: dshot-omarchy\n\nCaptura estilo Lightshot para Omarchy: arrastra una región, haz clic en una ventana o\n"
           "en un espacio vacío para el monitor entero; dibuja y copia (Ctrl+C / Enter), guarda (Ctrl+S)\n"
           "o copia el texto (OCR). Esc cierra; volver a pulsar la tecla también la cierra.");
      return 0;
    }
  }
  if (!g_getenv("HYPRLAND_INSTANCE_SIGNATURE")) {
    g_printerr("dshot-omarchy: necesita Hyprland (Omarchy).\n");
    return 1;
  }
  if (!acquire_lock()) return 0;

  /* Read every monitor before GTK maps anything, so the overlay never sees itself. */
  g_autoptr(GArray) hmons = hypr_monitors();
  if (hmons->len == 0) {
    g_printerr("dshot-omarchy: hyprctl no devolvió monitores.\n");
    return 1;
  }
  bool any_on = false;
  for (guint j = 0; j < hmons->len; j++) any_on |= !g_array_index(hmons, HyprMon, j).dpms_off;
  if (!any_on) { /* like Omasnap: nothing to capture while the screens are off */
    g_printerr("dshot-omarchy: las pantallas están apagadas.\n");
    return 1;
  }
  g_autoptr(JsonNode) clients = hyprctl_json("clients");
  mark_time("hyprland ipc");
  JsonArray *carr = clients && JSON_NODE_HOLDS_ARRAY(clients) ? json_node_get_array(clients) : NULL;

  gtk_init();
  mark_time("gtk_init");
  if (!gtk_layer_is_supported()) {
    g_printerr("dshot-omarchy: el compositor no soporta layer-shell.\n");
    return 1;
  }

  App app = {0};
  app.overlays = g_ptr_array_new();
  load_theme(&app.theme);

  /* Pair GTK's monitors with Hyprland's by connector name. */
  GdkDisplay *display = gdk_display_get_default();
  GListModel *gmons = gdk_display_get_monitors(display);
  guint ng = g_list_model_get_n_items(gmons);
  GdkMonitor **gm_list = g_new0(GdkMonitor *, ng);
  HyprMon **hm_list = g_new0(HyprMon *, ng);
  guint n = 0;
  for (guint i = 0; i < ng; i++) {
    GdkMonitor *gm = g_list_model_get_item(gmons, i);
    const char *conn = gdk_monitor_get_connector(gm);
    HyprMon *hm = NULL;
    for (guint j = 0; j < hmons->len; j++)
      if (conn && !strcmp(g_array_index(hmons, HyprMon, j).name, conn)) hm = &g_array_index(hmons, HyprMon, j);
    /* Like Omasnap, only the monitor you are working on (DSHOT_ALL_MONITORS=1 for all):
     * capturing an idle second monitor makes the overlay wait for it. */
    bool all_monitors = g_strcmp0(g_getenv("DSHOT_ALL_MONITORS"), "1") == 0;
    if (!hm || (!all_monitors && !hm->focused && any_focused_monitor(hmons))) {
      g_object_unref(gm);
      continue;
    }
    gm_list[n] = gm;
    hm_list[n++] = hm;
  }
  /* The frames are requested now and taken by the compositor before any of our windows is
   * mapped, so the overlay never sees itself. While the compositor works, the windows are built
   * and realized (GTK's renderer starts up), but only presented once the frames are in. */
  Frame *frames = g_new0(Frame, n ? n : 1);
  GdkMonitor **ext_list = g_new0(GdkMonitor *, n ? n : 1);
  for (guint i = 0; i < n; i++)
    ext_list[i] = hm_list[i]->transform == 0 && !hm_list[i]->dpms_off ? gm_list[i] : NULL; /* rotated: grim */
  Capture *cap = g_getenv("DSHOT_GRIM") ? NULL : capture_begin(display, ext_list, n);
  g_free(ext_list);
  mark_time("capture requested");

  for (guint i = 0; i < n; i++) {
    GdkMonitor *gm = gm_list[i];
    HyprMon *hm = hm_list[i];
    Overlay *o = g_new0(Overlay, 1);
    o->app = &app;
    o->gmon = gm; /* takes the reference from the list model */
    o->name = g_strdup(hm->name);
    GdkRectangle geo;
    gdk_monitor_get_geometry(gm, &geo);
    o->vw = geo.width > 0 ? geo.width : hm->w;
    o->vh = geo.height > 0 ? geo.height : hm->h;
    o->focused = hm->focused;
    o->dpms_off = hm->dpms_off;
    o->resize_handle = -1;
    o->bar_hover = o->bar_press = -1;
    o->marks = g_ptr_array_new_with_free_func(mark_free);
    load_windows(o, hm, carr);
    g_ptr_array_add(app.overlays, o);
    build_window(o);
  }
  mark_time("windows realized");
  capture_finish(cap, frames);
  mark_time("capture");

  for (guint i = 0; i < app.overlays->len;) {
    Overlay *o = g_ptr_array_index(app.overlays, i);
    guint k = 0; /* this overlay's index in the monitor lists */
    while (k < n && gm_list[k] != o->gmon) k++;
    bool packed = false;
    if (!frames[k].pixels && o->dpms_off) {
      g_printerr("dshot-omarchy: %s está apagado\n", o->name);
      gtk_window_destroy(o->window);
      g_ptr_array_remove_index(app.overlays, i);
      continue;
    }
    if (!frames[k].pixels) { /* protocol missing or rotated output: grim */
      g_autoptr(GError) err = NULL;
      GSubprocess *p = grim_start(o->name);
      frames[k].pixels = grim_finish(p, &frames[k].width, &frames[k].height, &err);
      g_clear_object(&p);
      frames[k].stride = frames[k].width * 3;
      packed = true;
      if (!frames[k].pixels) {
        g_printerr("dshot-omarchy: no se pudo capturar %s: %s\n", o->name, err ? err->message : "?");
        gtk_window_destroy(o->window);
        g_ptr_array_remove_index(app.overlays, i);
        continue;
      }
    }
    o->pixels = frames[k].pixels;
    o->iw = frames[k].width;
    o->ih = frames[k].height;
    o->stride = frames[k].stride;
    o->packed_rgb = packed;
    o->texture = gdk_memory_texture_new(o->iw, o->ih, packed ? GDK_MEMORY_R8G8B8 : GDK_MEMORY_B8G8R8X8, o->pixels,
                                        (gsize)o->stride);
    i++;
  }
  g_free(frames);
  g_free(hm_list);
  g_free(gm_list); /* the overlays keep their own references */
  if (app.overlays->len == 0) {
    notify("󰅙", "No se pudo capturar la pantalla", "La pantalla está apagada o el compositor no respondió.", NULL);
    return 1;
  }
  mark_time("grim + textures");
  bool any_focused = false;
  for (guint i = 0; i < app.overlays->len; i++) any_focused |= ((Overlay *)g_ptr_array_index(app.overlays, i))->focused;
  if (!any_focused) ((Overlay *)g_ptr_array_index(app.overlays, 0))->focused = true;

  for (guint i = 0; i < app.overlays->len; i++) {
    Overlay *o = g_ptr_array_index(app.overlays, i);
    gtk_layer_set_keyboard_mode(o->window, o->focused ? GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE
                                                      : GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    gtk_window_present(o->window);
  }

  mark_time("windows built");
  app.loop = g_main_loop_new(NULL, FALSE);
  g_unix_signal_add(SIGTERM, on_signal, &app);
  g_unix_signal_add(SIGINT, on_signal, &app);
  if (g_strcmp0(g_getenv("DSHOT_SELFTEST"), "1") == 0) g_timeout_add(300, selftest, &app);
  g_main_loop_run(app.loop);

  for (guint i = 0; i < app.overlays->len; i++) {
    Overlay *o = g_ptr_array_index(app.overlays, i);
    gtk_window_destroy(o->window);
  }
  /* Let the compositor unmap the layers before exiting. */
  while (g_main_context_pending(NULL)) g_main_context_iteration(NULL, FALSE);
  return app.exit_status;
}
