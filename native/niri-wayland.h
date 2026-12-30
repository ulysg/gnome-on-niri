#pragma once

#include <glib.h>

G_BEGIN_DECLS

typedef struct _NiriWayland NiriWayland;

NiriWayland *niri_wayland_new (const gchar  *display_name,
                               GError      **error);

gboolean niri_wayland_present (NiriWayland        *self,
                               guint               width,
                               guint               height,
                               guint               exclusive_height,
                               const guint8       *frame,
                               gint                frame_width,
                               gint                frame_height,
                               gint                frame_stride,
                               GError            **error);

void niri_wayland_free (NiriWayland *self);

G_END_DECLS
