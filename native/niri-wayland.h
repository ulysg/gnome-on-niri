#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef struct _NiriWayland NiriWayland;

typedef struct
{
  void (*motion) (gpointer user_data, guint32 time, gdouble x, gdouble y);
  void (*button) (gpointer user_data, guint32 time,
                  guint32 button, gboolean pressed);
  void (*axis)   (gpointer user_data, guint32 time,
                  gboolean horizontal, gdouble value);
  void (*leave)  (gpointer user_data);
} NiriWaylandPointerCallbacks;

typedef struct
{
  void (*key)   (gpointer user_data, guint32 time,
                 guint32 keyval, gboolean pressed);
  void (*leave) (gpointer user_data);
} NiriWaylandKeyboardCallbacks;

NiriWayland *niri_wayland_new (const gchar  *display_name,
                               GError      **error);

gboolean niri_wayland_present (NiriWayland        *self,
                               const gchar        *output_name,
                               guint               width,
                               guint               height,
                               guint               exclusive_height,
                               guint               render_scale,
                               const guint8       *frame,
                               gint                frame_width,
                               gint                frame_height,
                               gint                frame_stride,
                               GError            **error);

void niri_wayland_set_pointer_callbacks (NiriWayland                        *self,
                                         const NiriWaylandPointerCallbacks  *callbacks,
                                         gpointer                            user_data);

void niri_wayland_set_keyboard_callbacks (NiriWayland                         *self,
                                          const NiriWaylandKeyboardCallbacks  *callbacks,
                                          gpointer                             user_data);

gboolean niri_wayland_is_buffer_busy (NiriWayland *self);

gboolean niri_wayland_update_frame (NiriWayland  *self,
                                    const guint8 *pixels,
                                    gint          x,
                                    gint          y,
                                    gint          width,
                                    gint          height,
                                    GError      **error);

gboolean niri_wayland_set_input_full (NiriWayland  *self,
                                      gboolean      full,
                                      GError      **error);

void niri_wayland_set_keyboard_on_demand (NiriWayland *self,
                                          gboolean     active);

void niri_wayland_set_input_rect (NiriWayland *self,
                                  gint         x,
                                  gint         y,
                                  gint         width,
                                  gint         height);

void niri_wayland_free (NiriWayland *self);

G_END_DECLS
