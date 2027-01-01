#include "niri-wayland.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib-unix.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

typedef struct
{
  struct wl_shm_pool *pool;
  struct wl_buffer *buffer;
  gint fd;
  gpointer data;
  gsize size;
  gboolean busy;
  gboolean dirty_full;
  gboolean dirty_valid;
  gint dirty_x;
  gint dirty_y;
  gint dirty_width;
  gint dirty_height;
} BufferSlot;

typedef struct
{
  struct wl_output *output;
  gchar *name;
} NiriOutput;

typedef struct
{
  gint x;
  gint y;
  gint width;
  gint height;
} NiriInputRect;

struct _NiriWayland
{
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct zwlr_layer_shell_v1 *layer_shell;
  GList *outputs;

  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer_surface;
  BufferSlot buffers[2];

  guint width;
  guint height;
  guint render_scale;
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

  guint panel_height;
  gboolean input_full;
  GArray *input_rects;

  struct wl_seat *seat;
  struct wl_pointer *pointer;
  NiriWaylandPointerCallbacks pointer_callbacks;
  gpointer pointer_user_data;
  guint32 pointer_time;

  struct wl_keyboard *keyboard;
  struct xkb_context *xkb_context;
  struct xkb_keymap *xkb_keymap;
  struct xkb_state *xkb_state;
  NiriWaylandKeyboardCallbacks keyboard_callbacks;
  gpointer keyboard_user_data;

  guint source_id;
};

static void
pointer_enter (void               *data,
               struct wl_pointer *pointer,
               uint32_t            serial,
               struct wl_surface *surface,
               wl_fixed_t          surface_x,
               wl_fixed_t          surface_y)
{
  NiriWayland *self = data;

  (void) pointer;
  (void) serial;
  (void) surface;

  if (self->pointer_callbacks.motion) {
    self->pointer_callbacks.motion (self->pointer_user_data,
                                    self->pointer_time,
                                    wl_fixed_to_double (surface_x),
                                    wl_fixed_to_double (surface_y));
  }
}

static void
pointer_leave (void               *data,
               struct wl_pointer *pointer,
               uint32_t            serial,
               struct wl_surface *surface)
{
  NiriWayland *self = data;

  (void) pointer;
  (void) serial;
  (void) surface;

  if (self->pointer_callbacks.leave)
    self->pointer_callbacks.leave (self->pointer_user_data);
}

static void
pointer_motion (void               *data,
                struct wl_pointer *pointer,
                uint32_t            time,
                wl_fixed_t          surface_x,
                wl_fixed_t          surface_y)
{
  NiriWayland *self = data;

  (void) pointer;
  self->pointer_time = time;

  if (self->pointer_callbacks.motion) {
    self->pointer_callbacks.motion (self->pointer_user_data,
                                    time,
                                    wl_fixed_to_double (surface_x),
                                    wl_fixed_to_double (surface_y));
  }
}

static void
pointer_button (void               *data,
                struct wl_pointer *pointer,
                uint32_t            serial,
                uint32_t            time,
                uint32_t            button,
                uint32_t            state)
{
  NiriWayland *self = data;

  (void) pointer;
  (void) serial;
  self->pointer_time = time;

  if (self->pointer_callbacks.button) {
    self->pointer_callbacks.button (self->pointer_user_data,
                                    time,
                                    button,
                                    state == WL_POINTER_BUTTON_STATE_PRESSED);
  }
}

static void
pointer_axis (void               *data,
              struct wl_pointer *pointer,
              uint32_t            time,
              uint32_t            axis,
              wl_fixed_t          value)
{
  NiriWayland *self = data;

  (void) pointer;
  self->pointer_time = time;

  if (self->pointer_callbacks.axis) {
    self->pointer_callbacks.axis (self->pointer_user_data,
                                  time,
                                  axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                  wl_fixed_to_double (value));
  }
}

static const struct wl_pointer_listener pointer_listener = {
  .enter = pointer_enter,
  .leave = pointer_leave,
  .motion = pointer_motion,
  .button = pointer_button,
  .axis = pointer_axis,
};

static void
keyboard_keymap (void               *data,
                 struct wl_keyboard *keyboard,
                 uint32_t            format,
                 int32_t             fd,
                 uint32_t            size)
{
  NiriWayland *self = data;
  g_autofree char *map = NULL;
  struct xkb_keymap *keymap;
  struct xkb_state *state;
  gpointer mapped;

  (void) keyboard;

  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0) {
    close (fd);
    return;
  }

  mapped = mmap (NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close (fd);
  if (mapped == MAP_FAILED) {
    g_warning ("niri-panel: failed to map keyboard keymap: %s",
               g_strerror (errno));
    return;
  }

  map = g_strndup (mapped, size);
  munmap (mapped, size);

  if (!self->xkb_context) {
    g_warning ("niri-panel: no xkb context for keyboard keymap");
    return;
  }

  keymap = xkb_keymap_new_from_string (self->xkb_context, map,
                                       XKB_KEYMAP_FORMAT_TEXT_V1,
                                       XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!keymap) {
    g_warning ("niri-panel: failed to compile keyboard keymap");
    return;
  }

  state = xkb_state_new (keymap);
  if (!state) {
    g_warning ("niri-panel: failed to create keyboard state");
    xkb_keymap_unref (keymap);
    return;
  }

  if (self->xkb_state)
    xkb_state_unref (self->xkb_state);
  if (self->xkb_keymap)
    xkb_keymap_unref (self->xkb_keymap);
  self->xkb_keymap = keymap;
  self->xkb_state = state;
}

static void
keyboard_enter (void               *data,
                struct wl_keyboard *keyboard,
                uint32_t            serial,
                struct wl_surface *surface,
                struct wl_array   *keys)
{
  (void) data;
  (void) keyboard;
  (void) serial;
  (void) surface;
  (void) keys;
}

static void
keyboard_leave (void               *data,
                struct wl_keyboard *keyboard,
                uint32_t            serial,
                struct wl_surface *surface)
{
  NiriWayland *self = data;

  (void) keyboard;
  (void) serial;
  (void) surface;

  if (self->keyboard_callbacks.leave)
    self->keyboard_callbacks.leave (self->keyboard_user_data);
}

static void
keyboard_key (void               *data,
              struct wl_keyboard *keyboard,
              uint32_t            serial,
              uint32_t            time,
              uint32_t            key,
              uint32_t            state)
{
  NiriWayland *self = data;
  xkb_keysym_t keyval;
  gboolean pressed;

  (void) keyboard;
  (void) serial;

  if (!self->xkb_state || !self->keyboard_callbacks.key)
    return;

  keyval = xkb_state_key_get_one_sym (self->xkb_state, key + 8);
  if (keyval == XKB_KEY_NoSymbol)
    return;

  pressed = state != WL_KEYBOARD_KEY_STATE_RELEASED;
  self->keyboard_callbacks.key (self->keyboard_user_data,
                                time, (guint32) keyval, pressed);
}

static void
keyboard_modifiers (void               *data,
                    struct wl_keyboard *keyboard,
                    uint32_t            serial,
                    uint32_t            mods_depressed,
                    uint32_t            mods_latched,
                    uint32_t            mods_locked,
                    uint32_t            group)
{
  NiriWayland *self = data;

  (void) keyboard;
  (void) serial;

  if (self->xkb_state) {
    xkb_state_update_mask (self->xkb_state,
                           mods_depressed, mods_latched, mods_locked,
                           0, 0, group);
  }
}

static void
keyboard_repeat_info (void               *data,
                      struct wl_keyboard *keyboard,
                      int32_t             rate,
                      int32_t             delay)
{
  (void) data;
  (void) keyboard;
  (void) rate;
  (void) delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
  .keymap = keyboard_keymap,
  .enter = keyboard_enter,
  .leave = keyboard_leave,
  .key = keyboard_key,
  .modifiers = keyboard_modifiers,
  .repeat_info = keyboard_repeat_info,
};

static void
seat_capabilities (void           *data,
                   struct wl_seat *seat,
                   uint32_t        capabilities)
{
  NiriWayland *self = data;

  if ((capabilities & WL_SEAT_CAPABILITY_POINTER) && !self->pointer) {
    self->pointer = wl_seat_get_pointer (seat);
    wl_pointer_add_listener (self->pointer, &pointer_listener, self);
  }

  if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !self->keyboard) {
    self->keyboard = wl_seat_get_keyboard (seat);
    wl_keyboard_add_listener (self->keyboard, &keyboard_listener, self);
  }
}

static void
seat_name (void           *data,
           struct wl_seat *seat,
           const char     *name)
{
  (void) data;
  (void) seat;
  (void) name;
}

static const struct wl_seat_listener seat_listener = {
  .capabilities = seat_capabilities,
  .name = seat_name,
};

static void
output_geometry (void            *data,
                 struct wl_output *output,
                 int32_t          x,
                 int32_t          y,
                 int32_t          physical_width,
                 int32_t          physical_height,
                 int32_t          subpixel,
                 const char      *make,
                 const char      *model,
                 int32_t          transform)
{
  (void) data;
  (void) output;
  (void) x;
  (void) y;
  (void) physical_width;
  (void) physical_height;
  (void) subpixel;
  (void) make;
  (void) model;
  (void) transform;
}

static void
output_mode (void            *data,
             struct wl_output *output,
             uint32_t          flags,
             int32_t           width,
             int32_t           height,
             int32_t           refresh)
{
  (void) data;
  (void) output;
  (void) flags;
  (void) width;
  (void) height;
  (void) refresh;
}

static void
output_done (void            *data,
             struct wl_output *output)
{
  (void) data;
  (void) output;
}

static void
output_scale (void            *data,
              struct wl_output *output,
              int32_t          factor)
{
  (void) data;
  (void) output;
  (void) factor;
}

static void
output_name (void            *data,
             struct wl_output *output,
             const char      *name)
{
  NiriOutput *entry = data;

  (void) output;
  g_free (entry->name);
  entry->name = g_strdup (name);
}

static void
output_description (void            *data,
                    struct wl_output *output,
                    const char      *description)
{
  (void) data;
  (void) output;
  (void) description;
}

static const struct wl_output_listener output_listener = {
  .geometry = output_geometry,
  .mode = output_mode,
  .done = output_done,
  .scale = output_scale,
  .name = output_name,
  .description = output_description,
};

static struct wl_output *
find_output (NiriWayland *self, const gchar *name)
{
  GList *l;

  if (!name || !*name)
    return NULL;

  for (l = self->outputs; l; l = l->next) {
    NiriOutput *entry = l->data;
    if (g_strcmp0 (entry->name, name) == 0)
      return entry->output;
  }

  return NULL;
}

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
  } else if (g_strcmp0 (interface, wl_output_interface.name) == 0) {
    NiriOutput *entry = g_new0 (NiriOutput, 1);
    entry->output = wl_registry_bind (registry, name, &wl_output_interface,
                                      MIN (version, 4));
    wl_output_add_listener (entry->output, &output_listener, entry);
    self->outputs = g_list_append (self->outputs, entry);
  } else if (g_strcmp0 (interface, wl_seat_interface.name) == 0 && !self->seat) {
    self->seat = wl_registry_bind (registry, name, &wl_seat_interface,
                                   MIN (version, 4));
    wl_seat_add_listener (self->seat, &seat_listener, self);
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
  BufferSlot *slot = data;

  (void) buffer;
  slot->busy = FALSE;
}

static const struct wl_buffer_listener buffer_listener = {
  .release = buffer_release,
};

static void
reserve_buffer_release (void             *data,
                        struct wl_buffer *buffer)
{
  (void) data;
  (void) buffer;
}

static const struct wl_buffer_listener reserve_buffer_listener = {
  .release = reserve_buffer_release,
};

static gboolean
ensure_buffer_slot (NiriWayland *self,
                    BufferSlot  *slot,
                    GError     **error)
{
  guint width = self->width * self->render_scale;
  guint height = self->height * self->render_scale;
  gint stride = (gint) width * 4;
  gsize size = (gsize) stride * height;
  guint8 *mapped;

  if (slot->buffer)
    return TRUE;

  slot->fd = memfd_create ("niri-panel-shm", MFD_CLOEXEC);
  if (slot->fd < 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "memfd_create failed: %s", g_strerror (errno));
    return FALSE;
  }

  if (ftruncate (slot->fd, size) < 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "ftruncate failed: %s", g_strerror (errno));
    return FALSE;
  }

  mapped = mmap (NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED,
                 slot->fd, 0);
  if (mapped == MAP_FAILED) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "mmap failed: %s", g_strerror (errno));
    return FALSE;
  }

  memset (mapped, 0, size);
  slot->data = mapped;
  slot->size = size;

  slot->pool = wl_shm_create_pool (self->shm, slot->fd, (gint32) size);
  slot->buffer = wl_shm_pool_create_buffer (slot->pool, 0,
                                            (gint32) width, (gint32) height,
                                            stride, WL_SHM_FORMAT_ARGB8888);
  wl_buffer_add_listener (slot->buffer, &buffer_listener, slot);
  return TRUE;
}

static gboolean
commit_frame (NiriWayland  *self,
              GError      **error)
{
  guint scale = self->render_scale;
  guint pixel_width = self->width * scale;
  guint pixel_height = self->height * scale;
  gint stride = (gint) pixel_width * 4;
  BufferSlot *slot = &self->buffers[0];
  guint8 *mapped;
  gint copy_width;
  gint copy_height;
  gint y;

  if (self->committed)
    return TRUE;

  if (!self->surface || !self->configured ||
      self->width == 0 || self->height == 0)
    return TRUE;

  if (!ensure_buffer_slot (self, slot, error))
    return FALSE;

  mapped = slot->data;
  copy_width = MIN ((gint) pixel_width, self->frame_width);
  copy_height = MIN ((gint) pixel_height, self->frame_height);
  if (self->frame && copy_width > 0 && copy_height > 0) {
    for (y = 0; y < copy_height; y++) {
      memcpy (mapped + (gsize) y * stride,
              self->frame + (gsize) y * self->frame_stride,
              (gsize) copy_width * 4);
    }
  }

  slot->dirty_full = FALSE;
  slot->dirty_valid = FALSE;

  wl_surface_attach (self->surface, slot->buffer, 0, 0);
  wl_surface_damage (self->surface, 0, 0,
                     (gint32) self->width, (gint32) self->height);
  wl_surface_commit (self->surface);
  self->committed = TRUE;
  slot->busy = TRUE;

  if (wl_display_flush (self->display) < 0 && errno != EAGAIN)
    g_warning ("niri-panel: failed to flush Wayland commit: %s",
               g_strerror (errno));

  g_message ("niri-panel: committed %ux%u layer surface at %ux "
             "(buffer %ux%u)",
             self->width, self->height, scale, pixel_width, pixel_height);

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
  wl_buffer_add_listener (self->reserve_buffer, &reserve_buffer_listener,
                          self);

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
  self->buffers[0].fd = -1;
  self->buffers[1].fd = -1;
  self->buffers[0].dirty_full = TRUE;
  self->buffers[1].dirty_full = TRUE;
  self->reserve_shm_fd = -1;
  self->xkb_context = xkb_context_new (XKB_CONTEXT_NO_FLAGS);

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

  /* Output bind requests were issued during the first roundtrip; dispatch
   * their name/geometry events before looking up outputs by name. */
  if (wl_display_roundtrip (self->display) < 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Wayland roundtrip failed while discovering outputs");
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
                      const gchar        *output_name,
                      guint               width,
                      guint               height,
                      guint               exclusive_height,
                      guint               render_scale,
                      const guint8       *frame,
                      gint                frame_width,
                      gint                frame_height,
                      gint                frame_stride,
                      GError            **error)
{
  struct wl_region *input_region;
  struct wl_output *target_output;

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

  if (render_scale == 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                 "Invalid render scale %u", render_scale);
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
  self->render_scale = render_scale;
  self->panel_height = exclusive_height;
  self->input_full = FALSE;

  target_output = find_output (self, output_name);
  if (output_name && *output_name && !target_output) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                 "Wayland output '%s' not found", output_name);
    return FALSE;
  }

  self->surface = wl_compositor_create_surface (self->compositor);
  wl_surface_add_listener (self->surface, &surface_listener, self);
  wl_surface_set_buffer_scale (self->surface, (gint32) render_scale);

  self->layer_surface =
    zwlr_layer_shell_v1_get_layer_surface (self->layer_shell,
                                           self->surface,
                                           target_output,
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

  /* Start with the panel strip receiving input; the rest is click-through. */
  input_region = wl_compositor_create_region (self->compositor);
  wl_region_add (input_region, 0, 0, (gint32) width, (gint32) exclusive_height);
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
                                           target_output,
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
niri_wayland_set_pointer_callbacks (NiriWayland                       *self,
                                    const NiriWaylandPointerCallbacks *callbacks,
                                    gpointer                           user_data)
{
  g_return_if_fail (self != NULL);

  if (callbacks)
    self->pointer_callbacks = *callbacks;
  else
    self->pointer_callbacks = (NiriWaylandPointerCallbacks) { 0 };
  self->pointer_user_data = user_data;
}

void
niri_wayland_set_keyboard_callbacks (NiriWayland                        *self,
                                     const NiriWaylandKeyboardCallbacks *callbacks,
                                     gpointer                            user_data)
{
  g_return_if_fail (self != NULL);

  if (callbacks)
    self->keyboard_callbacks = *callbacks;
  else
    self->keyboard_callbacks = (NiriWaylandKeyboardCallbacks) { 0 };
  self->keyboard_user_data = user_data;
}

gboolean
niri_wayland_is_buffer_busy (NiriWayland *self)
{
  if (!self)
    return TRUE;
  if (!self->configured || !self->committed)
    return TRUE;
  return self->buffers[0].busy && self->buffers[1].busy;
}

static void
merge_buffer_damage (BufferSlot *slot,
                     gint        x,
                     gint        y,
                     gint        width,
                     gint        height)
{
  gint x2, y2;

  if (slot->dirty_full)
    return;

  if (!slot->dirty_valid) {
    slot->dirty_x = x;
    slot->dirty_y = y;
    slot->dirty_width = width;
    slot->dirty_height = height;
    slot->dirty_valid = TRUE;
    return;
  }

  x2 = MAX (slot->dirty_x + slot->dirty_width, x + width);
  y2 = MAX (slot->dirty_y + slot->dirty_height, y + height);
  slot->dirty_x = MIN (slot->dirty_x, x);
  slot->dirty_y = MIN (slot->dirty_y, y);
  slot->dirty_width = x2 - slot->dirty_x;
  slot->dirty_height = y2 - slot->dirty_y;
}

static void
sync_buffer_slot (BufferSlot   *slot,
                  const guint8 *pixels,
                  gint          pixel_width,
                  gint          pixel_height,
                  gint          stride)
{
  guint8 *mapped = slot->data;
  gint x = 0, y = 0, width = pixel_width, height = pixel_height;
  gint row;

  if (!slot->dirty_full) {
    if (!slot->dirty_valid)
      return;

    x = CLAMP (slot->dirty_x, 0, pixel_width);
    y = CLAMP (slot->dirty_y, 0, pixel_height);
    width = CLAMP (slot->dirty_x + slot->dirty_width, x, pixel_width) - x;
    height = CLAMP (slot->dirty_y + slot->dirty_height, y, pixel_height) - y;
    if (width <= 0 || height <= 0) {
      slot->dirty_valid = FALSE;
      return;
    }
  }

  for (row = y; row < y + height; row++) {
    memcpy (mapped + (gsize) row * stride + (gsize) x * 4,
            pixels + (gsize) row * stride + (gsize) x * 4,
            (gsize) width * 4);
  }

  slot->dirty_full = FALSE;
  slot->dirty_valid = FALSE;
}

gboolean
niri_wayland_update_frame (NiriWayland  *self,
                           const guint8 *pixels,
                           gint          x,
                           gint          y,
                           gint          width,
                           gint          height,
                           GError      **error)
{
  BufferSlot *slot = NULL;
  gint scale;
  gint pixel_width;
  gint pixel_height;
  gint stride;
  gint pixel_x, pixel_y, pixel_w, pixel_h;
  guint i;

  g_return_val_if_fail (self != NULL, FALSE);
  g_return_val_if_fail (error != NULL, FALSE);

  if (!self->surface || !self->configured || !self->committed)
    return TRUE;

  if (!pixels || width <= 0 || height <= 0)
    return TRUE;

  if (x < 0)
    x = 0;
  if (y < 0)
    y = 0;
  if (x + width > (gint) self->width)
    width = (gint) self->width - x;
  if (y + height > (gint) self->height)
    height = (gint) self->height - y;
  if (width <= 0 || height <= 0)
    return TRUE;

  scale = (gint) self->render_scale;
  pixel_width = (gint) self->width * scale;
  pixel_height = (gint) self->height * scale;
  stride = pixel_width * 4;
  pixel_x = x * scale;
  pixel_y = y * scale;
  pixel_w = width * scale;
  pixel_h = height * scale;

  for (i = 0; i < G_N_ELEMENTS (self->buffers); i++)
    merge_buffer_damage (&self->buffers[i],
                         pixel_x, pixel_y, pixel_w, pixel_h);

  for (i = 0; i < G_N_ELEMENTS (self->buffers); i++) {
    if (!self->buffers[i].busy) {
      slot = &self->buffers[i];
      break;
    }
  }
  if (!slot)
    return TRUE;

  if (!ensure_buffer_slot (self, slot, error))
    return FALSE;

  sync_buffer_slot (slot, pixels, pixel_width, pixel_height, stride);

  wl_surface_attach (self->surface, slot->buffer, 0, 0);
  wl_surface_damage (self->surface, x, y, width, height);
  wl_surface_commit (self->surface);
  slot->busy = TRUE;

  if (wl_display_flush (self->display) < 0 && errno != EAGAIN)
    g_warning ("niri-panel: failed to flush frame update: %s",
               g_strerror (errno));

  return TRUE;
}

static void
apply_input_region (NiriWayland *self)
{
  struct wl_region *region;

  if (!self->surface || !self->compositor)
    return;

  region = wl_compositor_create_region (self->compositor);
  if (self->input_full) {
    wl_region_add (region, 0, 0,
                   (gint32) self->width, (gint32) self->height);
  } else {
    wl_region_add (region, 0, 0,
                   (gint32) self->width, (gint32) self->panel_height);
    for (guint i = 0; self->input_rects && i < self->input_rects->len; i++) {
      NiriInputRect *rect = &g_array_index (self->input_rects, NiriInputRect, i);
      wl_region_add (region, rect->x, rect->y, rect->width, rect->height);
    }
  }

  wl_surface_set_input_region (self->surface, region);
  wl_region_destroy (region);
  wl_surface_commit (self->surface);

  if (wl_display_flush (self->display) < 0 && errno != EAGAIN)
    g_warning ("niri-panel: failed to flush input region: %s",
               g_strerror (errno));
}

gboolean
niri_wayland_set_input_full (NiriWayland  *self,
                             gboolean      full,
                             GError      **error)
{
  g_return_val_if_fail (self != NULL, FALSE);
  g_return_val_if_fail (error != NULL, FALSE);

  if (!self->surface || !self->compositor) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Surface is not initialized");
    return FALSE;
  }

  self->input_full = full;
  apply_input_region (self);

  return TRUE;
}

void
niri_wayland_set_keyboard_interactivity (NiriWayland *self,
                                         gboolean     on_demand,
                                         gboolean     exclusive)
{
  guint32 interactivity;

  if (!self || !self->surface || !self->layer_surface)
    return;

  if (exclusive)
    interactivity = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE;
  else if (on_demand)
    interactivity = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND;
  else
    interactivity = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;

  zwlr_layer_surface_v1_set_keyboard_interactivity (self->layer_surface,
                                                    interactivity);
  wl_surface_commit (self->surface);

  if (wl_display_flush (self->display) < 0 && errno != EAGAIN)
    g_warning ("niri-panel: failed to flush keyboard interactivity: %s",
               g_strerror (errno));
}

void
niri_wayland_set_input_rects (NiriWayland *self,
                              const gint  *rects,
                              guint        n_rects)
{
  if (!self)
    return;

  if (!self->input_rects)
    self->input_rects = g_array_new (FALSE, FALSE, sizeof (NiriInputRect));
  g_array_set_size (self->input_rects, 0);

  for (guint i = 0; i < n_rects && rects; i++) {
    NiriInputRect rect;
    gint x = rects[i * 4];
    gint y = rects[i * 4 + 1];
    gint width = rects[i * 4 + 2];
    gint height = rects[i * 4 + 3];

    if (width <= 0 || height <= 0)
      continue;
    x = CLAMP (x, 0, (gint) self->width);
    y = CLAMP (y, 0, (gint) self->height);
    width = MIN (width, (gint) self->width - x);
    height = MIN (height, (gint) self->height - y);
    if (width <= 0 || height <= 0)
      continue;

    rect = (NiriInputRect) { x, y, width, height };
    g_array_append_val (self->input_rects, rect);
  }

  if (!self->input_full)
    apply_input_region (self);
}

void
niri_wayland_free (NiriWayland *self)
{
  if (!self)
    return;

  if (self->input_rects)
    g_array_free (self->input_rects, TRUE);

  if (self->source_id) {
    g_source_remove (self->source_id);
    self->source_id = 0;
  }

  for (guint i = 0; i < G_N_ELEMENTS (self->buffers); i++) {
    if (self->buffers[i].buffer)
      wl_buffer_destroy (self->buffers[i].buffer);
    if (self->buffers[i].pool)
      wl_shm_pool_destroy (self->buffers[i].pool);
    if (self->buffers[i].data)
      munmap (self->buffers[i].data, self->buffers[i].size);
    if (self->buffers[i].fd >= 0)
      close (self->buffers[i].fd);
  }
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

  if (self->pointer) {
    if (wl_pointer_get_version (self->pointer) >= WL_POINTER_RELEASE_SINCE_VERSION)
      wl_pointer_release (self->pointer);
    else
      wl_pointer_destroy (self->pointer);
  }
  if (self->keyboard) {
    if (wl_keyboard_get_version (self->keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
      wl_keyboard_release (self->keyboard);
    else
      wl_keyboard_destroy (self->keyboard);
  }
  if (self->xkb_state)
    xkb_state_unref (self->xkb_state);
  if (self->xkb_keymap)
    xkb_keymap_unref (self->xkb_keymap);
  if (self->xkb_context)
    xkb_context_unref (self->xkb_context);
  if (self->seat) {
    if (wl_seat_get_version (self->seat) >= WL_SEAT_RELEASE_SINCE_VERSION)
      wl_seat_release (self->seat);
    else
      wl_seat_destroy (self->seat);
  }

  if (self->layer_shell)
    zwlr_layer_shell_v1_destroy (self->layer_shell);
  if (self->compositor)
    wl_compositor_destroy (self->compositor);
  if (self->shm)
    wl_shm_destroy (self->shm);
  for (GList *l = self->outputs; l; l = l->next) {
    NiriOutput *entry = l->data;
    if (entry->output)
      wl_output_destroy (entry->output);
    g_free (entry->name);
    g_free (entry);
  }
  g_list_free (self->outputs);
  if (self->registry)
    wl_registry_destroy (self->registry);

  if (self->display) {
    wl_display_flush (self->display);
    wl_display_disconnect (self->display);
  }

  if (self->reserve_shm_data && self->reserve_shm_data != MAP_FAILED)
    munmap (self->reserve_shm_data, self->reserve_shm_size);
  if (self->reserve_shm_fd >= 0)
    close (self->reserve_shm_fd);

  g_free (self->frame);
  g_free (self);
}
