#include "niri-wayland.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib-unix.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

struct _NiriWayland
{
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct zwlr_layer_shell_v1 *layer_shell;

  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer_surface;
  struct wl_shm_pool *pool;
  struct wl_buffer *buffer;

  gint shm_fd;
  gpointer shm_data;
  gsize shm_size;

  guint width;
  guint height;
  gboolean configured;
  gboolean committed;

  /* Separate transparent surface used only to reserve panel height. */
  struct wl_surface *reserve_surface;
  struct zwlr_layer_surface_v1 *reserve_layer_surface;
  struct wl_shm_pool *reserve_pool;
  struct wl_buffer *reserve_buffer;

  gint reserve_shm_fd;
  gpointer reserve_shm_data;
  gsize reserve_shm_size;

  guint reserve_width;
  guint reserve_height;
  gboolean reserve_configured;
  gboolean reserve_committed;

  guint8 *frame;
  gint frame_width;
  gint frame_height;
  gint frame_stride;

  guint source_id;
};

static void
registry_global (void               *data,
                 struct wl_registry *registry,
                 uint32_t            name,
                 const char         *interface,
                 uint32_t            version)
{
  NiriWayland *self = data;

  if (g_strcmp0 (interface, wl_compositor_interface.name) == 0) {
    self->compositor =
      wl_registry_bind (registry, name, &wl_compositor_interface,
                        MIN (version, 4));
  } else if (g_strcmp0 (interface, wl_shm_interface.name) == 0) {
    self->shm = wl_registry_bind (registry, name, &wl_shm_interface, 1);
  } else if (g_strcmp0 (interface, zwlr_layer_shell_v1_interface.name) == 0) {
    self->layer_shell =
      wl_registry_bind (registry, name, &zwlr_layer_shell_v1_interface,
                        MIN (version, 4));
  }
}

static void
registry_global_remove (void               *data,
                        struct wl_registry *registry,
                        uint32_t            name)
{
  (void) data;
  (void) registry;
  (void) name;
}

static const struct wl_registry_listener registry_listener = {
  .global = registry_global,
  .global_remove = registry_global_remove,
};

static void
surface_enter (void               *data,
               struct wl_surface *surface,
               struct wl_output  *output)
{
  (void) data;
  (void) surface;
  (void) output;
}

static void
surface_leave (void               *data,
               struct wl_surface *surface,
               struct wl_output  *output)
{
  (void) data;
  (void) surface;
  (void) output;
}

static const struct wl_surface_listener surface_listener = {
  .enter = surface_enter,
  .leave = surface_leave,
};

static void
buffer_release (void             *data,
                struct wl_buffer *buffer)
{
  (void) data;
  (void) buffer;
}

static const struct wl_buffer_listener buffer_listener = {
  .release = buffer_release,
};

static gboolean
commit_frame (NiriWayland  *self,
              GError      **error)
{
  guint width = self->width;
  guint height = self->height;
  gint stride;
  guint size;
  guint8 *mapped;
  gint copy_width;
  gint copy_height;
  gint y;

  if (self->committed)
    return TRUE;

  if (!self->surface || !self->configured || width == 0 || height == 0)
    return TRUE;

  stride = (gint) width * 4;
  size = (guint) stride * height;

  self->shm_fd = memfd_create ("niri-panel-shm", MFD_CLOEXEC);
  if (self->shm_fd < 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "memfd_create failed: %s", g_strerror (errno));
    return FALSE;
  }

  if (ftruncate (self->shm_fd, size) < 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "ftruncate failed: %s", g_strerror (errno));
    return FALSE;
  }

  mapped = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                 self->shm_fd, 0);
  if (mapped == MAP_FAILED) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "mmap failed: %s", g_strerror (errno));
    return FALSE;
  }

  memset (mapped, 0, size);

  copy_width = MIN ((gint) width, self->frame_width);
  copy_height = MIN ((gint) height, self->frame_height);
  if (self->frame && copy_width > 0 && copy_height > 0) {
    for (y = 0; y < copy_height; y++) {
      memcpy (mapped + (gsize) y * stride,
              self->frame + (gsize) y * self->frame_stride,
              (gsize) copy_width * 4);
    }
  }

  self->shm_data = mapped;
  self->shm_size = size;

  self->pool = wl_shm_create_pool (self->shm, self->shm_fd, (gint32) size);
  self->buffer = wl_shm_pool_create_buffer (self->pool, 0,
                                            (gint32) width, (gint32) height,
                                            stride, WL_SHM_FORMAT_ARGB8888);
  wl_buffer_add_listener (self->buffer, &buffer_listener, self);

  wl_surface_attach (self->surface, self->buffer, 0, 0);
  wl_surface_damage (self->surface, 0, 0, (gint32) width, (gint32) height);
  wl_surface_commit (self->surface);
  self->committed = TRUE;

  if (wl_display_flush (self->display) < 0 && errno != EAGAIN)
    g_warning ("niri-panel: failed to flush Wayland commit: %s",
               g_strerror (errno));

  g_message ("niri-panel: committed %ux%u layer surface", width, height);

  return TRUE;
}

static gboolean
commit_reserve_frame (NiriWayland  *self,
                      GError      **error)
{
  guint width = self->reserve_width;
  guint height = self->reserve_height;
  gint stride;
  guint size;
  guint8 *mapped;

  if (self->reserve_committed)
    return TRUE;

  if (!self->reserve_surface || !self->reserve_configured ||
      width == 0 || height == 0)
    return TRUE;

  stride = (gint) width * 4;
  size = (guint) stride * height;

  self->reserve_shm_fd = memfd_create ("niri-panel-reserve-shm", MFD_CLOEXEC);
  if (self->reserve_shm_fd < 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "memfd_create failed: %s", g_strerror (errno));
    return FALSE;
  }

  if (ftruncate (self->reserve_shm_fd, size) < 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "ftruncate failed: %s", g_strerror (errno));
    return FALSE;
  }

  mapped = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                 self->reserve_shm_fd, 0);
  if (mapped == MAP_FAILED) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "mmap failed: %s", g_strerror (errno));
    return FALSE;
  }

  memset (mapped, 0, size);
  self->reserve_shm_data = mapped;
  self->reserve_shm_size = size;

  self->reserve_pool = wl_shm_create_pool (self->shm,
                                          self->reserve_shm_fd,
                                          (gint32) size);
  self->reserve_buffer = wl_shm_pool_create_buffer (self->reserve_pool, 0,
                                                     (gint32) width,
                                                     (gint32) height,
                                                     stride,
                                                     WL_SHM_FORMAT_ARGB8888);
  wl_buffer_add_listener (self->reserve_buffer, &buffer_listener, self);

  wl_surface_attach (self->reserve_surface, self->reserve_buffer, 0, 0);
  wl_surface_damage (self->reserve_surface, 0, 0,
                     (gint32) width, (gint32) height);
  wl_surface_commit (self->reserve_surface);
  self->reserve_committed = TRUE;

  if (wl_display_flush (self->display) < 0 && errno != EAGAIN)
    g_warning ("niri-panel: failed to flush reserve commit: %s",
               g_strerror (errno));

  g_message ("niri-panel: reserved %ux%u top exclusive zone", width, height);

  return TRUE;
}

static void
layer_surface_configure (void                         *data,
                         struct zwlr_layer_surface_v1 *surface,
                         uint32_t                      serial,
                         uint32_t                      width,
                         uint32_t                      height)
{
  NiriWayland *self = data;
  GError *error = NULL;

  zwlr_layer_surface_v1_ack_configure (surface, serial);

  if (surface == self->reserve_layer_surface) {
    self->reserve_configured = TRUE;

    g_message ("niri-panel: reserve surface configured %ux%u (requested %ux%u)",
               width, height, self->reserve_width, self->reserve_height);

    if (width > 0)
      self->reserve_width = width;
    if (height > 0)
      self->reserve_height = height;

    if (!commit_reserve_frame (self, &error)) {
      g_warning ("niri-panel: failed to commit reserve surface: %s",
                 error->message);
      g_clear_error (&error);
    }
    return;
  }

  self->configured = TRUE;

  g_message ("niri-panel: layer surface configured %ux%u (requested %ux%u)",
             width, height, self->width, self->height);

  if (width > 0)
    self->width = width;
  if (height > 0)
    self->height = height;

  if (!commit_frame (self, &error)) {
    g_warning ("niri-panel: failed to commit frame: %s", error->message);
    g_clear_error (&error);
  }
}

static void
layer_surface_closed (void                         *data,
                      struct zwlr_layer_surface_v1 *surface)
{
  NiriWayland *self = data;

  g_debug ("niri-panel: %s layer surface closed by compositor",
           surface == self->reserve_layer_surface ? "reserve" : "panel");
  if (surface == self->layer_surface && self->source_id) {
    g_source_remove (self->source_id);
    self->source_id = 0;
  }
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
  .configure = layer_surface_configure,
  .closed = layer_surface_closed,
};

static gboolean
wayland_fd_cb (gint          fd,
               GIOCondition  condition,
               gpointer      user_data)
{
  NiriWayland *self = user_data;

  (void) fd;

  if (condition & (G_IO_HUP | G_IO_ERR | G_IO_NVAL)) {
    self->source_id = 0;
    return G_SOURCE_REMOVE;
  }

  while (wl_display_prepare_read (self->display) != 0) {
    if (wl_display_dispatch_pending (self->display) < 0) {
      self->source_id = 0;
      return G_SOURCE_REMOVE;
    }
  }

  if (wl_display_flush (self->display) < 0 && errno != EAGAIN) {
    wl_display_cancel_read (self->display);
    self->source_id = 0;
    return G_SOURCE_REMOVE;
  }

  if (wl_display_read_events (self->display) < 0) {
    self->source_id = 0;
    return G_SOURCE_REMOVE;
  }

  if (wl_display_dispatch_pending (self->display) < 0) {
    self->source_id = 0;
    return G_SOURCE_REMOVE;
  }

  wl_display_flush (self->display);
  return G_SOURCE_CONTINUE;
}

NiriWayland *
niri_wayland_new (const gchar  *display_name,
                  GError      **error)
{
  NiriWayland *self;

  if (!display_name || !*display_name) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "No host Wayland display set "
                 "(NIRI_PANEL_WAYLAND_DISPLAY or WAYLAND_DISPLAY)");
    return NULL;
  }

  self = g_new0 (NiriWayland, 1);
  self->shm_fd = -1;
  self->reserve_shm_fd = -1;

  self->display = wl_display_connect (display_name);
  if (!self->display) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Unable to connect to Wayland display '%s'", display_name);
    g_free (self);
    return NULL;
  }

  self->registry = wl_display_get_registry (self->display);
  wl_registry_add_listener (self->registry, &registry_listener, self);

  if (wl_display_roundtrip (self->display) < 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Wayland roundtrip failed while binding globals");
    niri_wayland_free (self);
    return NULL;
  }

  if (!self->compositor || !self->shm || !self->layer_shell) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Host Wayland compositor is missing wl_compositor, "
                 "wl_shm, or zwlr_layer_shell_v1");
    niri_wayland_free (self);
    return NULL;
  }

  return self;
}

gboolean
niri_wayland_present (NiriWayland        *self,
                      guint               width,
                      guint               height,
                      guint               exclusive_height,
                      const guint8       *frame,
                      gint                frame_width,
                      gint                frame_height,
                      gint                frame_stride,
                      GError            **error)
{
  struct wl_region *input_region;

  g_return_val_if_fail (self != NULL, FALSE);
  g_return_val_if_fail (error != NULL, FALSE);

  if (self->surface) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Presenter surface already exists");
    return FALSE;
  }

  if (width == 0 || height == 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                 "Invalid surface size %ux%u", width, height);
    return FALSE;
  }

  if (exclusive_height == 0 || exclusive_height >= height) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                 "Invalid exclusive height %u for surface height %u",
                 exclusive_height, height);
    return FALSE;
  }

  if (frame && frame_width > 0 && frame_height > 0) {
    gsize frame_size = (gsize) frame_stride * frame_height;

    self->frame = g_malloc (frame_size);
    memcpy (self->frame, frame, frame_size);
    self->frame_width = frame_width;
    self->frame_height = frame_height;
    self->frame_stride = frame_stride;
  }

  self->width = width;
  self->height = height;

  self->surface = wl_compositor_create_surface (self->compositor);
  wl_surface_add_listener (self->surface, &surface_listener, self);

  self->layer_surface =
    zwlr_layer_shell_v1_get_layer_surface (self->layer_shell,
                                           self->surface,
                                           NULL,
                                           ZWLR_LAYER_SHELL_V1_LAYER_TOP,
                                           "niri-panel");
  zwlr_layer_surface_v1_add_listener (self->layer_surface,
                                      &layer_surface_listener,
                                      self);

  zwlr_layer_surface_v1_set_anchor (
    self->layer_surface,
    ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
    ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
    ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
    ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  zwlr_layer_surface_v1_set_exclusive_zone (self->layer_surface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity (
    self->layer_surface,
    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  zwlr_layer_surface_v1_set_size (self->layer_surface, width, height);

  input_region = wl_compositor_create_region (self->compositor);
  wl_surface_set_input_region (self->surface, input_region);
  wl_region_destroy (input_region);

  /* Invisible reservation surface so Niri reserves the panel height. */
  self->reserve_width = width;
  self->reserve_height = exclusive_height;
  self->reserve_surface = wl_compositor_create_surface (self->compositor);
  wl_surface_add_listener (self->reserve_surface, &surface_listener, self);

  self->reserve_layer_surface =
    zwlr_layer_shell_v1_get_layer_surface (self->layer_shell,
                                           self->reserve_surface,
                                           NULL,
                                           ZWLR_LAYER_SHELL_V1_LAYER_TOP,
                                           "niri-panel-reserve");
  zwlr_layer_surface_v1_add_listener (self->reserve_layer_surface,
                                      &layer_surface_listener,
                                      self);
  zwlr_layer_surface_v1_set_anchor (
    self->reserve_layer_surface,
    ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
    ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
    ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  zwlr_layer_surface_v1_set_exclusive_zone (self->reserve_layer_surface,
                                            (gint32) exclusive_height);
  zwlr_layer_surface_v1_set_keyboard_interactivity (
    self->reserve_layer_surface,
    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  zwlr_layer_surface_v1_set_size (self->reserve_layer_surface,
                                  width, exclusive_height);

  input_region = wl_compositor_create_region (self->compositor);
  wl_surface_set_input_region (self->reserve_surface, input_region);
  wl_region_destroy (input_region);

  wl_surface_commit (self->surface);
  wl_surface_commit (self->reserve_surface);
  wl_display_flush (self->display);

  if (wl_display_roundtrip (self->display) < 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Wayland roundtrip failed while creating layer surfaces");
    return FALSE;
  }

  if (!self->committed) {
    if (!commit_frame (self, error))
      return FALSE;
  }

  if (!self->reserve_committed) {
    if (!commit_reserve_frame (self, error))
      return FALSE;
  }

  if (wl_display_flush (self->display) < 0 && errno != EAGAIN)
    g_warning ("niri-panel: failed to flush Wayland requests: %s",
               g_strerror (errno));

  self->source_id = g_unix_fd_add_full (G_PRIORITY_DEFAULT,
                                       wl_display_get_fd (self->display),
                                       G_IO_IN | G_IO_ERR | G_IO_HUP,
                                       wayland_fd_cb,
                                       self,
                                       NULL);
  return TRUE;
}

void
niri_wayland_free (NiriWayland *self)
{
  if (!self)
    return;

  if (self->source_id) {
    g_source_remove (self->source_id);
    self->source_id = 0;
  }

  if (self->buffer)
    wl_buffer_destroy (self->buffer);
  if (self->pool)
    wl_shm_pool_destroy (self->pool);
  if (self->reserve_buffer)
    wl_buffer_destroy (self->reserve_buffer);
  if (self->reserve_pool)
    wl_shm_pool_destroy (self->reserve_pool);
  if (self->reserve_layer_surface)
    zwlr_layer_surface_v1_destroy (self->reserve_layer_surface);
  if (self->reserve_surface)
    wl_surface_destroy (self->reserve_surface);
  if (self->layer_surface)
    zwlr_layer_surface_v1_destroy (self->layer_surface);
  if (self->surface)
    wl_surface_destroy (self->surface);

  if (self->layer_shell)
    zwlr_layer_shell_v1_destroy (self->layer_shell);
  if (self->compositor)
    wl_compositor_destroy (self->compositor);
  if (self->shm)
    wl_shm_destroy (self->shm);
  if (self->registry)
    wl_registry_destroy (self->registry);

  if (self->display) {
    wl_display_flush (self->display);
    wl_display_disconnect (self->display);
  }

  if (self->shm_data && self->shm_data != MAP_FAILED)
    munmap (self->shm_data, self->shm_size);
  if (self->shm_fd >= 0)
    close (self->shm_fd);

  if (self->reserve_shm_data && self->reserve_shm_data != MAP_FAILED)
    munmap (self->reserve_shm_data, self->reserve_shm_size);
  if (self->reserve_shm_fd >= 0)
    close (self->reserve_shm_fd);

  g_free (self->frame);
  g_free (self);
}
