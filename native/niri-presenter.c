#include "niri-panel.h"
#include "niri-wayland.h"

#include <gio/gio.h>
#include <clutter/clutter.h>
#include <math.h>

static NiriWayland *presenter = NULL;

gboolean
niri_start (GObject  *stage,
            GObject  *panel,
            GError  **error)
{
  const gchar *display_name;
  ClutterActor *stage_actor;
  ClutterActor *panel_actor;
  gfloat panel_unused_x, panel_unused_y;
  gfloat panel_width, panel_height;
  gint stage_width, stage_height;
  gint capture_height;
  g_autoptr (GBytes) frame = NULL;
  gsize frame_size;
  const guint8 *frame_data;
  NiriWayland *wayland;

  if (!stage || !CLUTTER_IS_STAGE (stage)) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                 "stage is not a ClutterStage");
    return FALSE;
  }

  if (!panel || !CLUTTER_IS_ACTOR (panel)) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                 "panel is not a ClutterActor");
    return FALSE;
  }

  if (presenter) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Presenter is already running");
    return FALSE;
  }

  display_name = g_getenv ("NIRI_PANEL_WAYLAND_DISPLAY");
  if (!display_name || !*display_name)
    display_name = g_getenv ("WAYLAND_DISPLAY");

  g_message ("niri-panel: starting presenter on host display '%s'",
             display_name ? display_name : "(unset)");

  wayland = niri_wayland_new (display_name, error);
  if (!wayland)
    return FALSE;

  stage_actor = CLUTTER_ACTOR (stage);
  panel_actor = CLUTTER_ACTOR (panel);

  stage_width = (gint) roundf (clutter_actor_get_width (stage_actor));
  stage_height = (gint) roundf (clutter_actor_get_height (stage_actor));

  clutter_actor_get_transformed_position (panel_actor,
                                          &panel_unused_x, &panel_unused_y);
  clutter_actor_get_transformed_size (panel_actor,
                                      &panel_width, &panel_height);
  capture_height = (gint) roundf (panel_height);
  if (capture_height <= 0)
    capture_height = (gint) roundf (clutter_actor_get_height (panel_actor));

  (void) panel_unused_x;
  (void) panel_unused_y;
  (void) panel_width;

  if (stage_width <= 0 || stage_height <= 0 || capture_height <= 0) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Invalid stage/panel geometry: stage %dx%d, panel height %d",
                 stage_width, stage_height, capture_height);
    niri_wayland_free (wayland);
    return FALSE;
  }

  /* Milestone 0: panel is anchored at the top; capture the top strip once. */
  frame = niri_capture_stage (stage, 0, 0,
                              stage_width, capture_height, 1.0f,
                              error);
  if (!frame) {
    niri_wayland_free (wayland);
    return FALSE;
  }

  frame_data = g_bytes_get_data (frame, &frame_size);
  if (!frame_data || frame_size < (gsize) stage_width * 4 * capture_height) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Capture returned an unexpectedly small buffer");
    niri_wayland_free (wayland);
    return FALSE;
  }

  g_message ("niri-panel: captured %dx%d panel (stage %dx%d)",
             stage_width, capture_height, stage_width, stage_height);

  if (!niri_wayland_present (wayland,
                             (guint) stage_width,
                             (guint) stage_height,
                             (guint) capture_height,
                             frame_data,
                             stage_width,
                             capture_height,
                             stage_width * 4,
                             error)) {
    niri_wayland_free (wayland);
    return FALSE;
  }

  presenter = wayland;
  return TRUE;
}

void
niri_stop (void)
{
  g_clear_pointer (&presenter, niri_wayland_free);
}
