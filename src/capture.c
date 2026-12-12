#define _GNU_SOURCE /* memfd_create */
#include "capture.h"

#include <gdk/wayland/gdkwayland.h>
#include <poll.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

typedef struct {
  struct wl_shm *shm;
  struct ext_image_copy_capture_manager_v1 *copy;
  struct ext_output_image_capture_source_manager_v1 *sources;
} Globals;

typedef struct {
  struct ext_image_capture_source_v1 *source;
  struct ext_image_copy_capture_session_v1 *session;
  struct ext_image_copy_capture_frame_v1 *frame;
  struct wl_buffer *buffer;
  void *data;
  size_t size;
  int width, height, stride;
  uint32_t format;
  bool has_xrgb, has_argb, constraints_done, ready, failed;
  uint32_t transform;
} Job;

static void reg_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version) {
  Globals *g = data;
  if (!strcmp(iface, wl_shm_interface.name))
    g->shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
  else if (!strcmp(iface, ext_image_copy_capture_manager_v1_interface.name))
    g->copy = wl_registry_bind(r, name, &ext_image_copy_capture_manager_v1_interface, 1);
  else if (!strcmp(iface, ext_output_image_capture_source_manager_v1_interface.name))
    g->sources = wl_registry_bind(r, name, &ext_output_image_capture_source_manager_v1_interface, 1);
  (void)version;
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_listener = {reg_global, reg_remove};

static void s_buffer_size(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t w, uint32_t h) {
  (void)s;
  Job *j = d;
  j->width = (int)w;
  j->height = (int)h;
}
static void s_shm_format(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t f) {
  (void)s;
  Job *j = d;
  if (f == WL_SHM_FORMAT_XRGB8888) j->has_xrgb = true;
  if (f == WL_SHM_FORMAT_ARGB8888) j->has_argb = true;
}
static void s_dmabuf_device(void *d, struct ext_image_copy_capture_session_v1 *s, struct wl_array *a) { (void)d; (void)s; (void)a; }
static void s_dmabuf_format(void *d, struct ext_image_copy_capture_session_v1 *s, uint32_t f, struct wl_array *m) {
  (void)d; (void)s; (void)f; (void)m;
}
static void s_done(void *d, struct ext_image_copy_capture_session_v1 *s) {
  (void)s;
  ((Job *)d)->constraints_done = true;
}
static void s_stopped(void *d, struct ext_image_copy_capture_session_v1 *s) {
  (void)s;
  ((Job *)d)->failed = true;
}
static const struct ext_image_copy_capture_session_v1_listener session_listener = {
  s_buffer_size, s_shm_format, s_dmabuf_device, s_dmabuf_format, s_done, s_stopped,
};

static void f_transform(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) {
  (void)f;
  ((Job *)d)->transform = t;
}
static void f_damage(void *d, struct ext_image_copy_capture_frame_v1 *f, int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)d; (void)f; (void)x; (void)y; (void)w; (void)h;
}
static void f_presentation(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c) {
  (void)d; (void)f; (void)a; (void)b; (void)c;
}
static void f_ready(void *d, struct ext_image_copy_capture_frame_v1 *f) {
  (void)f;
  ((Job *)d)->ready = true;
}
static void f_failed(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t reason) {
  (void)f;
  (void)reason;
  ((Job *)d)->failed = true;
}
static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
  f_transform, f_damage, f_presentation, f_ready, f_failed,
};

static bool make_buffer(Job *j, struct wl_shm *shm) {
  j->stride = j->width * 4;
  j->size = (size_t)j->stride * j->height;
  int fd = memfd_create("dshot-frame", MFD_CLOEXEC);
  if (fd < 0) return false;
  if (ftruncate(fd, (off_t)j->size) < 0) {
    close(fd);
    return false;
  }
  j->data = mmap(NULL, j->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (j->data == MAP_FAILED) {
    j->data = NULL;
    close(fd);
    return false;
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)j->size);
  j->buffer = wl_shm_pool_create_buffer(pool, 0, j->width, j->height, j->stride, j->format);
  wl_shm_pool_destroy(pool);
  close(fd);
  return j->buffer != NULL;
}

static bool all(Job *jobs, guint n, bool done_field_ready) {
  for (guint i = 0; i < n; i++) {
    if (jobs[i].failed || !jobs[i].session) continue;
    if (done_field_ready ? !jobs[i].ready : !jobs[i].constraints_done) return false;
  }
  return true;
}

/* Dispatches the private queue, waiting at most until `deadline` (monotonic µs). False on
 * timeout or error: a monitor that is off (DPMS) never produces a frame. */
static bool dispatch_until(struct wl_display *wl, struct wl_event_queue *q, gint64 deadline) {
  /* Events already queued (often read by GTK on our behalf): handle them and let the caller
   * check whether it is done before waiting for more. */
  if (wl_display_prepare_read_queue(wl, q) != 0) return wl_display_dispatch_queue_pending(wl, q) >= 0;
  wl_display_flush(wl);
  gint64 left = deadline - g_get_monotonic_time();
  struct pollfd pfd = {wl_display_get_fd(wl), POLLIN, 0};
  if (left <= 0 || poll(&pfd, 1, (int)(left / 1000) + 1) <= 0) {
    wl_display_cancel_read(wl);
    return false;
  }
  if (wl_display_read_events(wl) < 0) return false;
  return wl_display_dispatch_queue_pending(wl, q) >= 0;
}

struct Capture {
  struct wl_display *wl;
  struct wl_event_queue *queue;
  struct wl_display *wrapped;
  struct wl_registry *registry;
  Globals g;
  Job *jobs;
  guint n;
};

static void unmap_frame(gpointer data) {
  Job *copy = data;
  munmap(copy->data, copy->size);
  g_free(copy);
}

Capture *capture_begin(GdkDisplay *display, GdkMonitor **monitors, guint n) {
  if (!GDK_IS_WAYLAND_DISPLAY(display)) return NULL;
  Capture *c = g_new0(Capture, 1);
  c->wl = gdk_wayland_display_get_wl_display(display);
  /* A private queue so GTK's own event handling is untouched. */
  c->queue = wl_display_create_queue(c->wl);
  c->wrapped = wl_proxy_create_wrapper(c->wl);
  wl_proxy_set_queue((struct wl_proxy *)c->wrapped, c->queue);
  c->registry = wl_display_get_registry(c->wrapped);
  wl_registry_add_listener(c->registry, &reg_listener, &c->g);
  wl_display_roundtrip_queue(c->wl, c->queue);
  c->n = n;
  c->jobs = g_new0(Job, n ? n : 1);
  Globals *g = &c->g;
  if (!(g->shm && g->copy && g->sources)) return c;

  for (guint i = 0; i < n; i++) {
    if (!monitors[i]) continue; /* the caller reads this one with grim */
    struct wl_output *out = gdk_wayland_monitor_get_wl_output(monitors[i]);
    if (!out) continue;
    c->jobs[i].source = ext_output_image_capture_source_manager_v1_create_source(g->sources, out);
    c->jobs[i].session = ext_image_copy_capture_manager_v1_create_session(g->copy, c->jobs[i].source, 0);
    ext_image_copy_capture_session_v1_add_listener(c->jobs[i].session, &session_listener, &c->jobs[i]);
  }
  gint64 deadline = g_get_monotonic_time() + 1000 * 1000;
  while (!all(c->jobs, n, false))
    if (!dispatch_until(c->wl, c->queue, deadline)) break;
  for (guint i = 0; i < n; i++) {
    Job *j = &c->jobs[i];
    if (!j->session || j->failed || j->width <= 0 || j->height <= 0 || !(j->has_xrgb || j->has_argb)) {
      j->failed = true;
      continue;
    }
    j->format = j->has_xrgb ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888;
    if (!make_buffer(j, g->shm)) {
      j->failed = true;
      continue;
    }
    j->frame = ext_image_copy_capture_session_v1_create_frame(j->session);
    ext_image_copy_capture_frame_v1_add_listener(j->frame, &frame_listener, j);
    ext_image_copy_capture_frame_v1_attach_buffer(j->frame, j->buffer);
    ext_image_copy_capture_frame_v1_damage_buffer(j->frame, 0, 0, j->width, j->height);
    ext_image_copy_capture_frame_v1_capture(j->frame);
  }
  /* The compositor fills the buffers on its next frame; the caller works meanwhile. */
  wl_display_flush(c->wl);
  return c;
}

void capture_finish(Capture *c, Frame *frames) {
  if (!c) return;
  /* Hyprland renders a monitor only when something on it changes; if no frame comes quickly,
   * that monitor is left to grim (wlr-screencopy), which Hyprland answers at once. */
  gint64 deadline = g_get_monotonic_time() + 300 * 1000;
  while (!all(c->jobs, c->n, true))
    if (!dispatch_until(c->wl, c->queue, deadline)) break;
  for (guint i = 0; g_getenv("DSHOT_TIMING") && i < c->n; i++) {
    Job *j = &c->jobs[i];
    g_print("capture[%u]: session=%d constraints=%d %dx%d ready=%d failed=%d transform=%u\n", i, j->session != NULL,
            j->constraints_done, j->width, j->height, j->ready, j->failed, j->transform);
  }
  for (guint i = 0; i < c->n; i++) {
    Job *j = &c->jobs[i];
    /* Rotated outputs arrive in panel orientation: leave those to grim. */
    if (j->ready && !j->failed && j->transform == WL_OUTPUT_TRANSFORM_NORMAL) {
      Job *keep = g_memdup2(j, sizeof *j); /* the mapping now belongs to the GBytes */
      frames[i].pixels = g_bytes_new_with_free_func(j->data, j->size, unmap_frame, keep);
      frames[i].width = j->width;
      frames[i].height = j->height;
      frames[i].stride = j->stride;
      j->data = NULL;
    }
    if (j->frame) ext_image_copy_capture_frame_v1_destroy(j->frame);
    if (j->session) ext_image_copy_capture_session_v1_destroy(j->session);
    if (j->source) ext_image_capture_source_v1_destroy(j->source);
    if (j->buffer) wl_buffer_destroy(j->buffer);
    if (j->data) munmap(j->data, j->size);
  }
  Globals *g = &c->g;
  if (g->copy) ext_image_copy_capture_manager_v1_destroy(g->copy);
  if (g->sources) ext_output_image_capture_source_manager_v1_destroy(g->sources);
  if (g->shm) wl_shm_destroy(g->shm);
  wl_registry_destroy(c->registry);
  wl_proxy_wrapper_destroy(c->wrapped);
  wl_display_roundtrip_queue(c->wl, c->queue);
  wl_event_queue_destroy(c->queue);
  g_free(c->jobs);
  g_free(c);
}
