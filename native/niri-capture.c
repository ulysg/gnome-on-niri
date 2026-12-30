#include "niri-panel.h"

#include <gio/gio.h>
#include <clutter/clutter.h>
#include <cogl/cogl.h>
#include <math.h>
#include <mtk/mtk.h>

GBytes *
niri_capture_stage (GObject  *stage,
                    gint      x,
                    gint      y,
                    gint      width,
                    gint      height,
                    gfloat    scale,
                    GError  **error)
{
  ClutterStage *clutter_stage;
  MtkRectangle rect;
  g_autofree guint8 *data = NULL;
  gint pixel_width;
  gint pixel_height;
  gint stride;

  if (!stage || !CLUTTER_IS_STAGE (stage)) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                 "stage is not a ClutterStage");
    return NULL;
  }

  if (width <= 0 || height <= 0 || scale <= 0.0f) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                 "Invalid capture rectangle or scale");
    return NULL;
  }

  clutter_stage = CLUTTER_STAGE (stage);
  rect.x = x;
  rect.y = y;
  rect.width = width;
  rect.height = height;

  pixel_width = (gint) roundf (width * scale);
  pixel_height = (gint) roundf (height * scale);
  if (pixel_width <= 0 || pixel_height <= 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                 "Empty capture rectangle");
    return NULL;
  }

  stride = pixel_width * 4;
  data = g_try_malloc0 ((gsize) stride * pixel_height);
  if (!data) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                 "Unable to allocate %dx%d capture buffer",
                 pixel_width, pixel_height);
    return NULL;
  }

  if (!clutter_stage_paint_to_buffer (clutter_stage,
                                      &rect,
                                      scale,
                                      data,
                                      stride,
                                      COGL_PIXEL_FORMAT_BGRA_8888_PRE,
                                      NULL,
                                      CLUTTER_PAINT_FLAG_CLEAR |
                                      CLUTTER_PAINT_FLAG_NO_CURSORS,
                                      error))
    return NULL;

  return g_bytes_new_take (g_steal_pointer (&data),
                           (gsize) stride * pixel_height);
}
