#pragma once

#include <glib-object.h>

G_BEGIN_DECLS

gboolean niri_start (GObject     *stage,
                     GObject     *panel,
                     const gchar *outputs,
                     GError     **error);

void niri_stop (void);

void niri_set_input_rects (GVariant *rects);

void niri_clear_keyboard_focus (void);

void niri_set_keyboard_focus (gboolean focused);

GBytes *niri_capture_stage (GObject  *stage,
                            gint      x,
                            gint      y,
                            gint      width,
                            gint      height,
                            gfloat    scale,
                            GError  **error);

G_END_DECLS
