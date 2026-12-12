#define _GNU_SOURCE /* memfd_create */
/* dshot-omarchy: Lightshot-style screenshot, annotation and OCR for Omarchy (Hyprland).
 *
 * No toolkit: one Wayland connection, a layer-shell surface drawn by hand with cairo into shared
 * memory, input read directly (xkbcommon for the keyboard). The focused monitor is captured in
 * process (ext-image-copy-capture) before anything is shown. Smart selection (drag a region,
 * click a window, or click empty space for the monitor), then annotate in place and copy, save
 * or OCR. Colors and font follow the current Omarchy theme.
 */
#include <errno.h>
#include <fcntl.h>
#include <cairo.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <json-glib/json-glib.h>
#include <linux/input-event-codes.h>
#include <locale.h>
#include <pango/pangocairo.h>
#include <sys/mman.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>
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
#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "geom.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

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
typedef struct Overlay Overlay;

typedef struct {
  Overlay *owner;
  struct wl_buffer *wl;
  void *data;
  size_t size;
  int w, h, stride;
  bool busy;
  cairo_surface_t *cs;
} Buffer;

struct Overlay {
  App *app;
  struct wl_output *output;
  char *name;
  double vw, vh;
  GBytes *pixels; /* the monitor's frame, device pixels: BGRX rows (in-process) or packed RGB (grim) */
  int iw, ih, stride;
  bool packed_rgb, dpms_off;
  cairo_surface_t *shot; /* the frame as cairo RGB24 (in place for BGRX) */
  WinInfo *wins;
  size_t nwins;
  bool focused;

  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer;
  struct wp_viewport *viewport;
  struct wp_fractional_scale_v1 *fractional;
  double scale;
  bool configured, mapped, frame_pending, dirty, kb_exclusive;
  Buffer bufs[2];

  bool has_sel, selecting, pressing, dragging;
  Rect sel, hover;
  double px0, py0, mx, my;
  int resize_handle;
  Rect resize_origin;
  int bar_hover, bar_press;
  Mark *active, *editing;
  GPtrArray *marks;
};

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

typedef struct {
  struct wl_output *output;
  char *name;
} Output;

/* The Wayland side: one connection, its globals, and the seat's input state. */
static struct {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct wl_seat *seat;
  struct zwlr_layer_shell_v1 *layer_shell;
  struct wp_cursor_shape_manager_v1 *cursor_manager;
  struct wp_viewporter *viewporter;
  struct wp_fractional_scale_manager_v1 *fractional;
  GPtrArray *outputs;
  struct wl_pointer *pointer;
  struct wl_keyboard *keyboard;
  struct wp_cursor_shape_device_v1 *cursor_device;
  uint32_t pointer_serial, cursor_shape;
  Overlay *pointer_focus, *kb_focus;
  double px, py;
  struct xkb_context *xkb;
  struct xkb_keymap *keymap;
  struct xkb_state *state;
  struct xkb_compose_state *compose;
  int repeat_rate, repeat_delay;
  guint repeat_source;
  uint32_t repeat_key;
} W;

static App *APP;

static void render(Overlay *o);
static void take_keyboard(Overlay *o);
static void set_cursor(uint32_t shape);

/* ---------------------------------------------------------------- helpers */

static gint64 start_time;

static void mark_time(const char *what) {
  if (g_getenv("DSHOT_TIMING")) g_print("timing: %s %.0f ms\n", what, (g_get_monotonic_time() - start_time) / 1000.0);
}

static Rgb current_color(App *a) { return PALETTE[a->color % PALETTE_N]; }

static void set_rgb(cairo_t *cr, Rgb c, double alpha) { cairo_set_source_rgba(cr, c.r, c.g, c.b, alpha); }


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


/* ---------------------------------------------------------------- session */

static void redraw(Overlay *o) { render(o); }

static void quit(App *a) {
  if (a->loop && g_main_loop_is_running(a->loop)) g_main_loop_quit(a->loop);
}

static void commit_text(Overlay *o) {
  if (!o->editing) return;
  Mark *m = o->editing;
  o->editing = NULL;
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
  cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, c[2], c[3]);
  cairo_t *cr = cairo_create(out);
  cairo_set_source_surface(cr, o->shot, -c[0], -c[1]);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_paint(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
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
  redraw(o);
}

static Rect hover_rect(Overlay *o, double x, double y) {
  int i = pick_window(o->wins, o->nwins, x, y);
  Rect whole = {0, 0, o->vw, o->vh};
  return i >= 0 ? rect_intersect(o->wins[i].rect, whole) : whole;
}

static void update_cursor(Overlay *o, double x, double y) {
  uint32_t shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
  if (o->has_sel && !o->app->busy) {
    int h = hit_handle(o->sel, x, y, HANDLE_SIZE + 2);
    int b = bar_hit(o, x, y);
    static const uint32_t resize[8] = {
      WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE,
      WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE,
      WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE,
      WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE};
    if (b != -1) shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    else if (h >= 0) shape = resize[h];
    else if (o->app->tool == TOOL_TEXT && rect_contains(o->sel, x, y)) shape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
  }
  if (W.pointer_focus == o) set_cursor(shape);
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


/* ---------------------------------------------------------------- drawing */

static void dim(cairo_t *cr, Overlay *o, Rect lit) {
  cairo_set_source_rgba(cr, 0, 0, 0, DIM_ALPHA);
  if (rect_empty(lit)) {
    cairo_rectangle(cr, 0, 0, o->vw, o->vh);
  } else {
    double x0 = lit.x, y0 = lit.y, x1 = lit.x + lit.w, y1 = lit.y + lit.h;
    cairo_rectangle(cr, 0, 0, o->vw, y0);
    cairo_rectangle(cr, 0, y1, o->vw, o->vh - y1);
    cairo_rectangle(cr, 0, y0, x0, y1 - y0);
    cairo_rectangle(cr, x1, y0, o->vw - x1, y1 - y0);
  }
  cairo_fill(cr);
}

/* A border drawn just outside `r`, so it never covers captured pixels. */
static void outline(cairo_t *cr, Rect r, Rgb c, double width) {
  set_rgb(cr, c, 1);
  cairo_set_line_width(cr, width);
  cairo_rectangle(cr, r.x - width / 2, r.y - width / 2, r.w + width, r.h + width);
  cairo_stroke(cr);
}

static void size_badge(cairo_t *cr, Overlay *o, Rect r) {
  int crop[4];
  device_crop(r, o->vw, o->vh, o->iw, o->ih, crop);
  char text[64];
  if (o->app->busy && o->app->busy_text) g_strlcpy(text, o->app->busy_text, sizeof text);
  else g_snprintf(text, sizeof text, "%d × %d", crop[2], crop[3]);
  double y = r.y - 4 >= 26 ? r.y - 4 : r.y + 4 + 24;
  label(cr, &o->app->theme, text, r.x, y, true, o->vw);
}

static void paint(cairo_t *cr, Overlay *o) {
  Theme *t = &o->app->theme;
  /* The frozen frame, pixel for pixel when the buffer matches the capture. */
  cairo_save(cr);
  cairo_scale(cr, o->vw / o->iw, o->vh / o->ih);
  cairo_set_source_surface(cr, o->shot, 0, 0);
  int bw = (int)lround(o->vw * o->scale);
  cairo_pattern_set_filter(cairo_get_source(cr), bw == o->iw ? CAIRO_FILTER_NEAREST : CAIRO_FILTER_GOOD);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_paint(cr);
  cairo_restore(cr);

  if (!o->has_sel) {
    Rect lit = rect_empty(o->hover) ? (Rect){0} : o->hover;
    dim(cr, o, lit);
    if (!rect_empty(lit)) {
      outline(cr, lit, t->accent, 2);
      size_badge(cr, o, lit);
    }
    return;
  }

  Rect sel = o->sel;
  dim(cr, o, sel);
  if (o->marks->len || o->active || o->editing) {
    cairo_save(cr);
    cairo_rectangle(cr, sel.x, sel.y, sel.w, sel.h);
    cairo_clip(cr);
    for (guint i = 0; i < o->marks->len; i++) draw_mark(cr, g_ptr_array_index(o->marks, i), false);
    if (o->active) draw_mark(cr, o->active, false);
    if (o->editing) draw_mark(cr, o->editing, true);
    cairo_restore(cr);
  }
  outline(cr, sel, t->accent, 1.5);
  if (!o->selecting) {
    double c[16];
    handle_centers(sel, c);
    for (int i = 0; i < 8; i++) {
      double hx = c[2 * i] - HANDLE_SIZE / 2, hy = c[2 * i + 1] - HANDLE_SIZE / 2;
      set_rgb(cr, t->accent, 1);
      cairo_rectangle(cr, hx - 1, hy - 1, HANDLE_SIZE + 2, HANDLE_SIZE + 2);
      cairo_fill(cr);
      set_rgb(cr, t->background, 1);
      cairo_rectangle(cr, hx + 1, hy + 1, HANDLE_SIZE - 2, HANDLE_SIZE - 2);
      cairo_fill(cr);
    }
  }
  size_badge(cr, o, sel);
  if (bar_visible(o)) draw_bar(cr, o);
}

/* ---------------------------------------------------------------- wayland: buffers and frames */

static void buffer_release(void *data, struct wl_buffer *wb) {
  (void)wb;
  Buffer *b = data;
  b->busy = false;
  Overlay *o = b->owner;
  if (o->dirty && !o->frame_pending) render(o);
}
static const struct wl_buffer_listener buffer_listener = {buffer_release};

static void buffer_free(Buffer *b) {
  if (b->cs) cairo_surface_destroy(b->cs);
  if (b->wl) wl_buffer_destroy(b->wl);
  if (b->data) munmap(b->data, b->size);
  Overlay *owner = b->owner;
  memset(b, 0, sizeof *b);
  b->owner = owner;
}

static bool buffer_alloc(Buffer *b, int w, int h) {
  b->w = w;
  b->h = h;
  b->stride = cairo_format_stride_for_width(CAIRO_FORMAT_RGB24, w);
  b->size = (size_t)b->stride * h;
  int fd = memfd_create("dshot-buffer", MFD_CLOEXEC);
  if (fd < 0) return false;
  if (ftruncate(fd, (off_t)b->size) < 0) {
    close(fd);
    return false;
  }
  b->data = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (b->data == MAP_FAILED) {
    b->data = NULL;
    close(fd);
    return false;
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(W.shm, fd, (int32_t)b->size);
  b->wl = wl_shm_pool_create_buffer(pool, 0, w, h, b->stride, WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  wl_buffer_add_listener(b->wl, &buffer_listener, b);
  b->cs = cairo_image_surface_create_for_data(b->data, CAIRO_FORMAT_RGB24, w, h, b->stride);
  return true;
}

static Buffer *buffer_get(Overlay *o, int w, int h) {
  for (int i = 0; i < 2; i++) {
    Buffer *b = &o->bufs[i];
    if (b->busy) continue;
    if (b->wl && (b->w != w || b->h != h)) buffer_free(b);
    if (!b->wl && !buffer_alloc(b, w, h)) return NULL;
    return b;
  }
  return NULL; /* both with the compositor: drawn again on release */
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t t) {
  (void)t;
  wl_callback_destroy(cb);
  Overlay *o = data;
  o->frame_pending = false;
  if (o->dirty) render(o);
}
static const struct wl_callback_listener frame_listener = {frame_done};

static void render(Overlay *o) {
  o->dirty = true;
  if (!o->configured || !o->shot || o->frame_pending) return;
  int bw = (int)lround(o->vw * o->scale), bh = (int)lround(o->vh * o->scale);
  Buffer *b = buffer_get(o, bw, bh);
  if (!b) return;
  cairo_t *cr = cairo_create(b->cs);
  cairo_scale(cr, bw / o->vw, bh / o->vh);
  paint(cr, o);
  cairo_destroy(cr);
  cairo_surface_flush(b->cs);
  wl_surface_attach(o->surface, b->wl, 0, 0);
  wl_surface_damage_buffer(o->surface, 0, 0, bw, bh);
  struct wl_callback *cb = wl_surface_frame(o->surface);
  wl_callback_add_listener(cb, &frame_listener, o);
  wl_surface_commit(o->surface);
  b->busy = true;
  o->frame_pending = true;
  o->dirty = false;
  if (!o->mapped) {
    o->mapped = true;
    mark_time("overlay mapped");
  }
}

/* ---------------------------------------------------------------- wayland: surfaces */

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *l, uint32_t serial, uint32_t w, uint32_t h) {
  Overlay *o = data;
  zwlr_layer_surface_v1_ack_configure(l, serial);
  if (w > 0 && h > 0) {
    o->vw = w;
    o->vh = h;
  }
  if (o->viewport) wp_viewport_set_destination(o->viewport, (int)o->vw, (int)o->vh);
  o->configured = true;
  render(o);
}
static void layer_closed(void *data, struct zwlr_layer_surface_v1 *l) {
  (void)l;
  quit(((Overlay *)data)->app);
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};

static void preferred_scale(void *data, struct wp_fractional_scale_v1 *f, uint32_t scale) {
  (void)f;
  Overlay *o = data;
  double s = scale / 120.0;
  if (s > 0 && fabs(s - o->scale) > 1e-6) {
    o->scale = s;
    render(o);
  }
}
static const struct wp_fractional_scale_v1_listener fractional_listener = {preferred_scale};

static void create_surface(Overlay *o) {
  o->surface = wl_compositor_create_surface(W.compositor);
  if (W.viewporter && W.fractional) {
    o->viewport = wp_viewporter_get_viewport(W.viewporter, o->surface);
    o->fractional = wp_fractional_scale_manager_v1_get_fractional_scale(W.fractional, o->surface);
    wp_fractional_scale_v1_add_listener(o->fractional, &fractional_listener, o);
  }
  o->layer = zwlr_layer_shell_v1_get_layer_surface(W.layer_shell, o->surface, o->output,
                                                   ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "dshot");
  zwlr_layer_surface_v1_add_listener(o->layer, &layer_listener, o);
  zwlr_layer_surface_v1_set_anchor(o->layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                                 ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  zwlr_layer_surface_v1_set_exclusive_zone(o->layer, -1); /* cover the bar too */
  zwlr_layer_surface_v1_set_keyboard_interactivity(o->layer, o->focused ? 1 : 0);
  o->kb_exclusive = o->focused;
  /* No buffer yet: the surface is not shown until the frame is captured and drawn. */
  wl_surface_commit(o->surface);
}

static void destroy_surface(Overlay *o) {
  for (int i = 0; i < 2; i++) buffer_free(&o->bufs[i]);
  if (o->layer) zwlr_layer_surface_v1_destroy(o->layer);
  if (o->fractional) wp_fractional_scale_v1_destroy(o->fractional);
  if (o->viewport) wp_viewport_destroy(o->viewport);
  if (o->surface) wl_surface_destroy(o->surface);
  o->layer = NULL;
  o->fractional = NULL;
  o->viewport = NULL;
  o->surface = NULL;
}

static Overlay *overlay_for(struct wl_surface *s) {
  if (!APP || !s) return NULL;
  for (guint i = 0; i < APP->overlays->len; i++) {
    Overlay *o = g_ptr_array_index(APP->overlays, i);
    if (o->surface == s) return o;
  }
  return NULL;
}

/* ---------------------------------------------------------------- wayland: pointer */

static void set_cursor(uint32_t shape) {
  if (!W.cursor_device || !W.pointer_serial || shape == W.cursor_shape) return;
  wp_cursor_shape_device_v1_set_shape(W.cursor_device, W.pointer_serial, shape);
  W.cursor_shape = shape;
}

static void p_enter(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
  (void)d; (void)p;
  W.pointer_serial = serial;
  W.cursor_shape = 0; /* the compositor forgets it on enter */
  W.pointer_focus = overlay_for(s);
  W.px = wl_fixed_to_double(x);
  W.py = wl_fixed_to_double(y);
  Overlay *o = W.pointer_focus;
  if (!o) return;
  set_cursor(WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR);
  on_motion(o, W.px, W.py);
  if (!o->app->owner || o->app->owner == o) take_keyboard(o);
}
static void p_leave(void *d, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
  (void)d; (void)p; (void)serial;
  Overlay *o = overlay_for(s);
  if (o && !o->has_sel && !o->pressing) {
    o->hover = (Rect){0};
    render(o);
  }
  W.pointer_focus = NULL;
}
static void p_motion(void *d, struct wl_pointer *p, uint32_t time, wl_fixed_t x, wl_fixed_t y) {
  (void)d; (void)p; (void)time;
  W.px = wl_fixed_to_double(x);
  W.py = wl_fixed_to_double(y);
  if (W.pointer_focus) on_motion(W.pointer_focus, W.px, W.py);
}
static void p_button(void *d, struct wl_pointer *p, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
  (void)d; (void)p; (void)serial; (void)time;
  Overlay *o = W.pointer_focus;
  if (!o) return;
  guint b = button == BTN_LEFT ? 1 : button == BTN_MIDDLE ? 2 : button == BTN_RIGHT ? 3 : 0;
  if (!b) return;
  if (state == WL_POINTER_BUTTON_STATE_PRESSED) on_press(o, b, W.px, W.py);
  else on_release(o, b, W.px, W.py);
}
static void p_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) { (void)d; (void)p; (void)t; (void)a; (void)v; }
static void p_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void p_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void p_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void p_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void p_axis_value120(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void p_axis_dir(void *d, struct wl_pointer *p, uint32_t a, uint32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void p_warp(void *d, struct wl_pointer *p, wl_fixed_t x, wl_fixed_t y) { (void)d; (void)p; (void)x; (void)y; }
static const struct wl_pointer_listener pointer_listener = {
  p_enter, p_leave, p_motion, p_button, p_axis, p_frame, p_axis_source, p_axis_stop, p_axis_discrete, p_axis_value120, p_axis_dir,
#ifdef WL_POINTER_WARP_SINCE_VERSION
  p_warp,
#endif
};

/* ---------------------------------------------------------------- wayland: keyboard */

static void handle_key(xkb_keysym_t sym, const char *utf8) {
  App *a = APP;
  if (!a || !a->overlays->len) return;
  Overlay *o = a->owner ? a->owner : W.kb_focus ? W.kb_focus : g_ptr_array_index(a->overlays, 0);
  if (sym == XKB_KEY_Escape) {
    if (o->editing) commit_text(o);
    else quit(a);
    return;
  }
  if (a->busy) return;
  bool ctrl = W.state && xkb_state_mod_name_is_active(W.state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
  xkb_keysym_t k = xkb_keysym_to_lower(sym);
  if (ctrl) {
    if (!o->has_sel || o->selecting) return;
    if (k == XKB_KEY_c) copy_image(o);
    else if (k == XKB_KEY_s) save_image(o);
    else if (k == XKB_KEY_z) undo(o);
    return;
  }
  if (o->editing) {
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
      g_string_append_c(o->editing->text, '\n');
    } else if (sym == XKB_KEY_BackSpace) {
      if (o->editing->text->len) {
        const char *start = o->editing->text->str;
        const char *prev = g_utf8_find_prev_char(start, start + o->editing->text->len);
        g_string_truncate(o->editing->text, prev ? (gsize)(prev - start) : 0);
      }
    } else if (utf8 && *utf8 && g_utf8_validate(utf8, -1, NULL)) {
      for (const char *p = utf8; *p; p = g_utf8_next_char(p)) {
        gunichar ch = g_utf8_get_char(p);
        if (g_unichar_isprint(ch)) g_string_append_unichar(o->editing->text, ch);
      }
    } else {
      return;
    }
    render(o);
    return;
  }
  if (!o->has_sel || o->selecting) return;
  switch (k) {
  case XKB_KEY_Return: case XKB_KEY_KP_Enter: copy_image(o); break;
  case XKB_KEY_r: set_tool(o, TOOL_RECT); break;
  case XKB_KEY_a: set_tool(o, TOOL_ARROW); break;
  case XKB_KEY_p: case XKB_KEY_f: set_tool(o, TOOL_PEN); break;
  case XKB_KEY_t: set_tool(o, TOOL_TEXT); break;
  case XKB_KEY_c: next_color(o); break;
  case XKB_KEY_o: extract_text(o); break;
  default: break;
  }
}

/* One key press through the keymap and the compose table (dead keys: ´ + e = é). */
static void process_key(uint32_t code) {
  xkb_keysym_t sym = xkb_state_key_get_one_sym(W.state, code);
  char buf[64] = {0};
  if (W.compose && sym != XKB_KEY_NoSymbol && xkb_compose_state_feed(W.compose, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
    switch (xkb_compose_state_get_status(W.compose)) {
    case XKB_COMPOSE_COMPOSING:
      return;
    case XKB_COMPOSE_COMPOSED:
      xkb_compose_state_get_utf8(W.compose, buf, sizeof buf);
      sym = xkb_compose_state_get_one_sym(W.compose);
      xkb_compose_state_reset(W.compose);
      handle_key(sym, buf);
      return;
    case XKB_COMPOSE_CANCELLED:
      xkb_compose_state_reset(W.compose);
      return;
    case XKB_COMPOSE_NOTHING:
      break;
    }
  }
  xkb_state_key_get_utf8(W.state, code, buf, sizeof buf);
  handle_key(sym, buf);
}

static void stop_repeat(void) {
  if (W.repeat_source) g_source_remove(W.repeat_source);
  W.repeat_source = 0;
  W.repeat_key = 0;
}

static gboolean repeat_tick(gpointer data) {
  (void)data;
  if (!W.repeat_key || !W.state) return G_SOURCE_REMOVE;
  process_key(W.repeat_key);
  return G_SOURCE_CONTINUE;
}

static gboolean repeat_start(gpointer data) {
  (void)data;
  if (!W.repeat_key) return G_SOURCE_REMOVE;
  process_key(W.repeat_key);
  W.repeat_source = g_timeout_add(MAX(1, 1000 / W.repeat_rate), repeat_tick, NULL);
  return G_SOURCE_REMOVE;
}

static void k_keymap(void *d, struct wl_keyboard *k, uint32_t format, int32_t fd, uint32_t size) {
  (void)d; (void)k;
  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
    close(fd);
    return;
  }
  char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map == MAP_FAILED) return;
  struct xkb_keymap *km = xkb_keymap_new_from_string(W.xkb, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map, size);
  if (!km) return;
  if (W.state) xkb_state_unref(W.state);
  if (W.keymap) xkb_keymap_unref(W.keymap);
  W.keymap = km;
  W.state = xkb_state_new(km);
}
static void k_enter(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s, struct wl_array *keys) {
  (void)d; (void)k; (void)serial; (void)keys;
  W.kb_focus = overlay_for(s);
}
static void k_leave(void *d, struct wl_keyboard *k, uint32_t serial, struct wl_surface *s) {
  (void)d; (void)k; (void)serial; (void)s;
  stop_repeat();
}
static void k_key(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
  (void)d; (void)k; (void)serial; (void)time;
  if (!W.state) return;
  uint32_t code = key + 8;
  if (state != WL_KEYBOARD_KEY_STATE_PRESSED) {
    if (W.repeat_key == code) stop_repeat();
    return;
  }
  stop_repeat();
  process_key(code);
  if (W.repeat_rate > 0 && xkb_keymap_key_repeats(W.keymap, code)) {
    W.repeat_key = code;
    W.repeat_source = g_timeout_add(MAX(1, W.repeat_delay), repeat_start, NULL);
  }
}
static void k_modifiers(void *d, struct wl_keyboard *k, uint32_t serial, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
  (void)d; (void)k; (void)serial;
  if (W.state) xkb_state_update_mask(W.state, dep, lat, lock, 0, 0, group);
}
static void k_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {
  (void)d; (void)k;
  W.repeat_rate = rate;
  W.repeat_delay = delay;
}
static const struct wl_keyboard_listener keyboard_listener = {k_keymap, k_enter, k_leave, k_key, k_modifiers, k_repeat};

static void take_keyboard(Overlay *o) {
  for (guint i = 0; i < o->app->overlays->len; i++) {
    Overlay *x = g_ptr_array_index(o->app->overlays, i);
    bool want = x == o;
    if (x->kb_exclusive == want || !x->layer) continue;
    zwlr_layer_surface_v1_set_keyboard_interactivity(x->layer, want ? 1 : 0);
    wl_surface_commit(x->surface);
    x->kb_exclusive = want;
  }
}

/* ---------------------------------------------------------------- wayland: globals */

static void seat_caps(void *d, struct wl_seat *s, uint32_t caps) {
  (void)d;
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !W.pointer) {
    W.pointer = wl_seat_get_pointer(s);
    wl_pointer_add_listener(W.pointer, &pointer_listener, NULL);
    if (W.cursor_manager) W.cursor_device = wp_cursor_shape_manager_v1_get_pointer(W.cursor_manager, W.pointer);
  }
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !W.keyboard) {
    W.keyboard = wl_seat_get_keyboard(s);
    wl_keyboard_add_listener(W.keyboard, &keyboard_listener, NULL);
  }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = {seat_caps, seat_name};

static void o_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t sp,
                       const char *make, const char *model, int32_t t) {
  (void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph; (void)sp; (void)make; (void)model; (void)t;
}
static void o_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) { (void)d; (void)o; (void)f; (void)w; (void)h; (void)r; }
static void o_done(void *d, struct wl_output *o) { (void)d; (void)o; }
static void o_scale(void *d, struct wl_output *o, int32_t s) { (void)d; (void)o; (void)s; }
static void o_name(void *d, struct wl_output *o, const char *name) {
  (void)o;
  Output *out = d;
  g_free(out->name);
  out->name = g_strdup(name);
}
static void o_description(void *d, struct wl_output *o, const char *s) { (void)d; (void)o; (void)s; }
static const struct wl_output_listener output_listener = {o_geometry, o_mode, o_done, o_scale, o_name, o_description};

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
  (void)d;
  if (!strcmp(iface, wl_compositor_interface.name)) {
    W.compositor = wl_registry_bind(r, name, &wl_compositor_interface, MIN(version, 4));
  } else if (!strcmp(iface, wl_shm_interface.name)) {
    W.shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
  } else if (!strcmp(iface, wl_seat_interface.name) && !W.seat) {
    W.seat = wl_registry_bind(r, name, &wl_seat_interface, MIN(version, 7));
    wl_seat_add_listener(W.seat, &seat_listener, NULL);
  } else if (!strcmp(iface, zwlr_layer_shell_v1_interface.name)) {
    W.layer_shell = wl_registry_bind(r, name, &zwlr_layer_shell_v1_interface, MIN(version, 4));
  } else if (!strcmp(iface, wp_cursor_shape_manager_v1_interface.name)) {
    W.cursor_manager = wl_registry_bind(r, name, &wp_cursor_shape_manager_v1_interface, 1);
  } else if (!strcmp(iface, wp_viewporter_interface.name)) {
    W.viewporter = wl_registry_bind(r, name, &wp_viewporter_interface, 1);
  } else if (!strcmp(iface, wp_fractional_scale_manager_v1_interface.name)) {
    W.fractional = wl_registry_bind(r, name, &wp_fractional_scale_manager_v1_interface, 1);
  } else if (!strcmp(iface, wl_output_interface.name) && version >= 4) {
    Output *out = g_new0(Output, 1);
    out->output = wl_registry_bind(r, name, &wl_output_interface, 4);
    wl_output_add_listener(out->output, &output_listener, out);
    g_ptr_array_add(W.outputs, out);
  }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener registry_listener = {reg_global, reg_remove};

/* The Wayland connection as a GLib event source, so OCR, timers and signals share one loop. */
typedef struct {
  GSource source;
  gpointer tag;
  bool reading;
} WlSource;

static gboolean wl_prepare(GSource *s, gint *timeout) {
  WlSource *w = (WlSource *)s;
  *timeout = -1;
  if (w->reading) return FALSE;
  if (wl_display_prepare_read(W.display) != 0) return TRUE; /* events already queued */
  w->reading = true;
  wl_display_flush(W.display);
  return FALSE;
}
static gboolean wl_check(GSource *s) {
  WlSource *w = (WlSource *)s;
  GIOCondition rev = g_source_query_unix_fd(s, w->tag);
  if (w->reading) {
    w->reading = false;
    if (rev & G_IO_IN) {
      if (wl_display_read_events(W.display) < 0) return TRUE;
    } else {
      wl_display_cancel_read(W.display);
    }
  }
  return (rev & (G_IO_IN | G_IO_ERR | G_IO_HUP)) != 0;
}
static gboolean wl_dispatch(GSource *s, GSourceFunc cb, gpointer data) {
  (void)s; (void)cb; (void)data;
  if (wl_display_dispatch_pending(W.display) < 0 || wl_display_get_error(W.display)) {
    if (APP) quit(APP);
    return G_SOURCE_REMOVE;
  }
  wl_display_flush(W.display);
  return G_SOURCE_CONTINUE;
}
static GSourceFuncs wl_source_funcs = {wl_prepare, wl_check, wl_dispatch, NULL, NULL, NULL};

static void attach_wayland_source(void) {
  GSource *s = g_source_new(&wl_source_funcs, sizeof(WlSource));
  ((WlSource *)s)->tag = g_source_add_unix_fd(s, wl_display_get_fd(W.display), G_IO_IN | G_IO_ERR | G_IO_HUP);
  g_source_attach(s, NULL);
  g_source_unref(s);
}


/* ---------------------------------------------------------------- capture */

typedef struct {
  char *name;
  double x, y, w, h;
  gint64 active_ws, special_ws;
  bool focused, dpms_off;
  int transform;
  double scale;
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
    h.scale = scale;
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

/* Undoes a wl_output rotation (1 = 90, 2 = 180, 3 = 270 degrees) if the compositor ever
 * delivers a rotated monitor in panel orientation (Hyprland already delivers it upright). */
static cairo_surface_t *upright(cairo_surface_t *raw, uint32_t transform) {
  int w = cairo_image_surface_get_width(raw), h = cairo_image_surface_get_height(raw);
  bool swap = transform % 2 == 1;
  cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_RGB24, swap ? h : w, swap ? w : h);
  cairo_t *cr = cairo_create(out);
  double angle = transform * G_PI / 2;
  int ow = cairo_image_surface_get_width(out), oh = cairo_image_surface_get_height(out);
  cairo_translate(cr, ow / 2.0, oh / 2.0);
  cairo_rotate(cr, angle);
  cairo_translate(cr, -w / 2.0, -h / 2.0);
  cairo_set_source_surface(cr, raw, 0, 0);
  cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_NEAREST);
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_paint(cr);
  cairo_destroy(cr);
  cairo_surface_flush(out);
  return out;
}

/* grim: the fallback for flipped monitors or when the compositor gives no frame in time.
 * Raw PPM: no compression either side. */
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

static gboolean warm_fonts(gpointer data) {
  App *a = data;
  cairo_surface_t *warm = cairo_image_surface_create(CAIRO_FORMAT_RGB24, 64, 32);
  cairo_t *cr = cairo_create(warm);
  label(cr, &a->theme, "0 × 0", 0, 30, true, 64);
  PangoLayout *l = text_layout(cr, "a");
  g_object_unref(l);
  cairo_destroy(cr);
  cairo_surface_destroy(warm);
  mark_time("fonts loaded");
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
  setlocale(LC_ALL, "");

  g_autoptr(GArray) hmons = hypr_monitors();
  if (hmons->len == 0) {
    g_printerr("dshot-omarchy: Hyprland no devolvió monitores.\n");
    return 1;
  }
  bool any_on = false;
  for (guint j = 0; j < hmons->len; j++) any_on |= !g_array_index(hmons, HyprMon, j).dpms_off;
  if (!any_on) { /* like Omasnap: nothing to capture while the screens are off */
    g_printerr("dshot-omarchy: las pantallas están apagadas.\n");
    return 1;
  }

  W.outputs = g_ptr_array_new();
  W.display = wl_display_connect(NULL);
  if (!W.display) {
    g_printerr("dshot-omarchy: no hay conexión con Wayland.\n");
    return 1;
  }
  W.registry = wl_display_get_registry(W.display);
  wl_registry_add_listener(W.registry, &registry_listener, NULL);
  wl_display_roundtrip(W.display); /* globals */
  wl_display_roundtrip(W.display); /* output names, seat capabilities */
  if (!W.compositor || !W.shm || !W.layer_shell) {
    g_printerr("dshot-omarchy: el compositor no ofrece layer-shell.\n");
    return 1;
  }
  mark_time("wayland");

  /* Like Omasnap, only the monitor you are working on (DSHOT_ALL_MONITORS=1 for all). */
  bool all_monitors = g_strcmp0(g_getenv("DSHOT_ALL_MONITORS"), "1") == 0;
  bool have_focused = any_focused_monitor(hmons);
  GPtrArray *chosen = g_ptr_array_new();  /* HyprMon* */
  GPtrArray *wl_outs = g_ptr_array_new(); /* struct wl_output* paired with `chosen` */
  for (guint j = 0; j < hmons->len; j++) {
    HyprMon *hm = &g_array_index(hmons, HyprMon, j);
    if (hm->dpms_off || (!all_monitors && have_focused && !hm->focused)) continue;
    for (guint k = 0; k < W.outputs->len; k++) {
      Output *out = g_ptr_array_index(W.outputs, k);
      if (out->name && !strcmp(out->name, hm->name)) {
        g_ptr_array_add(chosen, hm);
        g_ptr_array_add(wl_outs, out->output);
      }
    }
  }
  guint n = chosen->len;
  if (n == 0) {
    g_printerr("dshot-omarchy: no se encontró el monitor activo.\n");
    return 1;
  }

  /* The frames are requested before any surface of ours has content, so the overlay never sees
   * itself. While the compositor works, everything else is prepared. */
  struct wl_output **ext = g_new0(struct wl_output *, n);
  for (guint i = 0; i < n; i++)
    ext[i] = ((HyprMon *)g_ptr_array_index(chosen, i))->transform <= 3 ? g_ptr_array_index(wl_outs, i) : NULL;
  Capture *cap = g_getenv("DSHOT_GRIM") ? NULL : capture_begin(W.display, ext, n);
  g_free(ext);
  mark_time("capture requested");

  App app = {0};
  APP = &app;
  app.overlays = g_ptr_array_new();
  load_theme(&app.theme);
  g_autoptr(JsonNode) clients = hyprctl_json("clients");
  JsonArray *carr = clients && JSON_NODE_HOLDS_ARRAY(clients) ? json_node_get_array(clients) : NULL;
  mark_time("theme + windows list");

  for (guint i = 0; i < n; i++) {
    HyprMon *hm = g_ptr_array_index(chosen, i);
    Overlay *o = g_new0(Overlay, 1);
    o->app = &app;
    o->output = g_ptr_array_index(wl_outs, i);
    o->name = g_strdup(hm->name);
    o->vw = hm->w;
    o->vh = hm->h;
    o->scale = hm->scale > 0 ? hm->scale : 1;
    o->focused = hm->focused || n == 1;
    o->resize_handle = -1;
    o->bar_hover = o->bar_press = -1;
    o->marks = g_ptr_array_new_with_free_func(mark_free);
    o->bufs[0].owner = o->bufs[1].owner = o;
    load_windows(o, hm, carr);
    g_ptr_array_add(app.overlays, o);
    create_surface(o);
  }
  wl_display_flush(W.display);

  /* Keyboard and fonts are loaded while the compositor captures. */
  W.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  const char *locale = g_getenv("LC_ALL");
  if (!locale || !*locale) locale = g_getenv("LC_CTYPE");
  if (!locale || !*locale) locale = g_getenv("LANG");
  if (!locale || !*locale) locale = "C";
  struct xkb_compose_table *table = xkb_compose_table_new_from_locale(W.xkb, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
  if (table) {
    W.compose = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
    xkb_compose_table_unref(table);
  }
  mark_time("keyboard compose table");
  mark_time("prepared");

  Frame *frames = g_new0(Frame, n);
  capture_finish(cap, frames);
  mark_time("capture");

  for (guint i = 0; i < app.overlays->len;) {
    Overlay *o = g_ptr_array_index(app.overlays, i);
    guint k = 0;
    while (k < n && g_ptr_array_index(wl_outs, k) != o->output) k++;
    bool packed = false;
    if (!frames[k].pixels) { /* rotated output, or no frame in time: grim */
      g_autoptr(GError) err = NULL;
      GSubprocess *p = grim_start(o->name);
      frames[k].pixels = grim_finish(p, &frames[k].width, &frames[k].height, &err);
      g_clear_object(&p);
      frames[k].stride = frames[k].width * 3;
      packed = true;
      if (!frames[k].pixels) {
        g_printerr("dshot-omarchy: no se pudo capturar %s: %s\n", o->name, err ? err->message : "?");
        destroy_surface(o);
        g_ptr_array_remove_index(app.overlays, i);
        continue;
      }
    }
    o->pixels = frames[k].pixels;
    o->iw = frames[k].width;
    o->ih = frames[k].height;
    o->stride = frames[k].stride;
    o->packed_rgb = packed;
    if (!packed && frames[k].transform == 0) { /* BGRX is cairo's own RGB24 layout: used in place */
      o->shot = cairo_image_surface_create_for_data((unsigned char *)g_bytes_get_data(o->pixels, NULL),
                                                    CAIRO_FORMAT_RGB24, o->iw, o->ih, o->stride);
    } else if (!packed) { /* a rotated monitor: turn the panel-oriented frame upright */
      cairo_surface_t *raw = cairo_image_surface_create_for_data((unsigned char *)g_bytes_get_data(o->pixels, NULL),
                                                                 CAIRO_FORMAT_RGB24, o->iw, o->ih, o->stride);
      o->shot = upright(raw, frames[k].transform);
      cairo_surface_destroy(raw);
      g_clear_pointer(&o->pixels, g_bytes_unref);
      o->iw = cairo_image_surface_get_width(o->shot);
      o->ih = cairo_image_surface_get_height(o->shot);
      o->stride = cairo_image_surface_get_stride(o->shot);
    } else {
      o->shot = cairo_image_surface_create(CAIRO_FORMAT_RGB24, o->iw, o->ih);
      const guint8 *px = g_bytes_get_data(o->pixels, NULL);
      guint8 *dst = cairo_image_surface_get_data(o->shot);
      int ds = cairo_image_surface_get_stride(o->shot);
      for (int y = 0; y < o->ih; y++) {
        guint32 *row = (guint32 *)(dst + (gsize)y * ds);
        const guint8 *src = px + (gsize)y * o->stride;
        for (int x = 0; x < o->iw; x++, src += 3) row[x] = 0xff000000u | (guint32)src[0] << 16 | (guint32)src[1] << 8 | src[2];
      }
      cairo_surface_mark_dirty(o->shot);
    }
    i++;
  }
  g_free(frames);
  g_ptr_array_free(chosen, TRUE);
  g_ptr_array_free(wl_outs, TRUE);
  if (app.overlays->len == 0) {
    notify("󰅙", "No se pudo capturar la pantalla", "La pantalla está apagada o el compositor no respondió.", NULL);
    return 1;
  }

  /* Show: each surface is drawn as soon as it is configured (usually already). */
  for (guint i = 0; i < app.overlays->len; i++) render(g_ptr_array_index(app.overlays, i));
  wl_display_flush(W.display);

  app.loop = g_main_loop_new(NULL, FALSE);
  attach_wayland_source();
  /* The first frame has no text, so fonts load only once it is on screen. */
  g_idle_add(warm_fonts, &app);
  g_unix_signal_add(SIGTERM, on_signal, &app);
  g_unix_signal_add(SIGINT, on_signal, &app);
  if (g_strcmp0(g_getenv("DSHOT_SELFTEST"), "1") == 0) g_timeout_add(300, selftest, &app);
  g_main_loop_run(app.loop);

  for (guint i = 0; i < app.overlays->len; i++) destroy_surface(g_ptr_array_index(app.overlays, i));
  wl_display_flush(W.display);
  wl_display_roundtrip(W.display);
  wl_display_disconnect(W.display);
  return app.exit_status;
}
