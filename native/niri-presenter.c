#include "niri-panel.h"
#include "niri-wayland.h"

#include <gio/gio.h>
#include <clutter/clutter.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <xkbcommon/xkbcommon-keysyms.h>

typedef struct
{
  NiriWayland *wayland;
  ClutterStage *stage;
  ClutterActor *panel;
  ClutterVirtualInputDevice *pointer;
  ClutterVirtualInputDevice *keyboard;

  guint32 pressed_keys[32];
  guint n_pressed_keys;

  guint tick_id;
  gulong after_paint_id;

  gint stage_width;
  gint stage_height;
  gint panel_height;

  gboolean dirty;
  gboolean input_full;
  gboolean logged_update;
  guint tick_count;
} Presenter;

static Presenter *presenter = NULL;

static guint64
event_time_us (guint32 time_ms)
{
  return (guint64) time_ms * 1000ULL;
}

static guint32
evdev_button_to_clutter (guint32 evdev_button)
{
  switch (evdev_button) {
  case BTN_LEFT:
    return CLUTTER_BUTTON_PRIMARY;
  case BTN_RIGHT:
    return CLUTTER_BUTTON_SECONDARY;
  case BTN_MIDDLE:
    return CLUTTER_BUTTON_MIDDLE;
  default:
    if (evdev_button > BTN_LEFT)
      return (evdev_button - (BTN_LEFT - 1)) + 4;
    return evdev_button;
  }
}

static void
pointer_motion_cb (gpointer user_data,
                   guint32  time,
                   gdouble  x,
                   gdouble  y)
{
  Presenter *p = user_data;

  if (!p->pointer)
    return;

  clutter_virtual_input_device_notify_absolute_motion (p->pointer,
                                                       event_time_us (time),
                                                       x, y);
  p->dirty = TRUE;
}

static void
pointer_button_cb (gpointer user_data,
                   guint32  time,
                   guint32  button,
                   gboolean pressed)
{
  Presenter *p = user_data;

  if (!p->pointer)
    return;

  clutter_virtual_input_device_notify_button (
    p->pointer,
    event_time_us (time),
    evdev_button_to_clutter (button),
    pressed ? CLUTTER_BUTTON_STATE_PRESSED : CLUTTER_BUTTON_STATE_RELEASED);
  p->dirty = TRUE;
}

static void
pointer_axis_cb (gpointer user_data,
                 guint32  time,
                 gboolean horizontal,
                 gdouble  value)
{
  Presenter *p = user_data;

  if (!p->pointer)
    return;

  clutter_virtual_input_device_notify_scroll_continuous (
    p->pointer,
    event_time_us (time),
    horizontal ? value : 0.0,
    horizontal ? 0.0 : value,
    CLUTTER_SCROLL_SOURCE_WHEEL,
    CLUTTER_SCROLL_FINISHED_NONE);
  p->dirty = TRUE;
}

static void
pointer_leave_cb (gpointer user_data)
{
  Presenter *p = user_data;

  if (!p->pointer)
    return;

  /* Move the virtual pointer off-stage to clear hover state. */
  clutter_virtual_input_device_notify_absolute_motion (p->pointer,
                                                       0, -1.0, -1.0);
  p->dirty = TRUE;
}

static const NiriWaylandPointerCallbacks pointer_callbacks = {
  .motion = pointer_motion_cb,
  .button = pointer_button_cb,
  .axis = pointer_axis_cb,
  .leave = pointer_leave_cb,
};

static gboolean
is_level_modifier (guint32 keyval)
{
  switch (keyval) {
  case XKB_KEY_Shift_L:
  case XKB_KEY_Shift_R:
  case XKB_KEY_Caps_Lock:
  case XKB_KEY_Shift_Lock:
  case XKB_KEY_ISO_Level3_Shift:
  case XKB_KEY_ISO_Level5_Shift:
  case XKB_KEY_Num_Lock:
    return TRUE;
  default:
    return FALSE;
  }
}

static void
release_pressed_keys (Presenter *p, guint32 time)
{
  guint i;

  if (!p->keyboard) {
    p->n_pressed_keys = 0;
    return;
  }

  for (i = 0; i < p->n_pressed_keys; i++) {
    clutter_virtual_input_device_notify_keyval (
      p->keyboard, event_time_us (time),
      p->pressed_keys[i], CLUTTER_KEY_STATE_RELEASED);
  }
  p->n_pressed_keys = 0;
}

static void
keyboard_key_cb (gpointer user_data,
                 guint32  time,
                 guint32  keyval,
                 gboolean pressed)
{
  Presenter *p = user_data;
  guint i;

  if (!p->keyboard || is_level_modifier (keyval))
    return;

  if (pressed) {
    gboolean known = FALSE;
    for (i = 0; i < p->n_pressed_keys; i++) {
      if (p->pressed_keys[i] == keyval) {
        known = TRUE;
        break;
      }
    }
    if (!known && p->n_pressed_keys < G_N_ELEMENTS (p->pressed_keys))
      p->pressed_keys[p->n_pressed_keys++] = keyval;

    clutter_virtual_input_device_notify_keyval (
      p->keyboard, event_time_us (time),
      keyval, CLUTTER_KEY_STATE_PRESSED);
  } else {
    for (i = 0; i < p->n_pressed_keys; i++) {
      if (p->pressed_keys[i] == keyval) {
        p->pressed_keys[i] = p->pressed_keys[--p->n_pressed_keys];
        break;
      }
    }

    clutter_virtual_input_device_notify_keyval (
      p->keyboard, event_time_us (time),
      keyval, CLUTTER_KEY_STATE_RELEASED);
  }

  p->dirty = TRUE;
}

static void
keyboard_leave_cb (gpointer user_data)
{
  Presenter *p = user_data;

  release_pressed_keys (p, 0);
  p->dirty = TRUE;
}

static const NiriWaylandKeyboardCallbacks keyboard_callbacks = {
  .key = keyboard_key_cb,
  .leave = keyboard_leave_cb,
};

static void
on_stage_after_paint (ClutterStage     *stage,
                      ClutterStageView *view,
                      ClutterFrame     *frame,
                      gpointer          user_data)
{
  Presenter *p = user_data;

  (void) stage;
  (void) view;
  (void) frame;

  p->dirty = TRUE;
}

static gboolean
tick_cb (gpointer user_data)
{
  Presenter *p = user_data;
  gboolean modal;
  GError *error = NULL;

  if (++p->tick_count >= 33) {
    p->tick_count = 0;
    p->dirty = TRUE;
  }

  modal = clutter_stage_get_grab_actor (p->stage) != NULL;

  if (modal != p->input_full) {
    if (!niri_wayland_set_input_full (p->wayland, modal, &error)) {
      g_warning ("niri-panel: failed to update input region: %s",
                 error->message);
      g_clear_error (&error);
    } else {
      p->input_full = modal;
      p->dirty = TRUE;
      g_message ("niri-panel: input region %s",
                 modal ? "full (modal)" : "panel only");
    }
  }

  if (p->dirty && !niri_wayland_is_buffer_busy (p->wayland)) {
    gboolean full = modal;
    gint capture_height = full ? p->stage_height : p->panel_height;
    g_autoptr (GBytes) bytes = NULL;
    gsize size;
    const guint8 *data;

    p->dirty = FALSE;

    bytes = niri_capture_stage (G_OBJECT (p->stage),
                                0, 0,
                                p->stage_width, capture_height,
                                1.0f, &error);
    if (!bytes) {
      g_warning ("niri-panel: capture failed: %s", error->message);
      g_clear_error (&error);
      return G_SOURCE_CONTINUE;
    }

    data = g_bytes_get_data (bytes, &size);
    if (!niri_wayland_update_frame (p->wayland,
                                    data,
                                    p->stage_width, capture_height,
                                    p->stage_width * 4,
                                    full, &error)) {
      g_warning ("niri-panel: frame update failed: %s", error->message);
      g_clear_error (&error);
      return G_SOURCE_CONTINUE;
    }

    if (!p->logged_update) {
      p->logged_update = TRUE;
      g_message ("niri-panel: live updates active");
    }
  }

  return G_SOURCE_CONTINUE;
}

gboolean
niri_start (GObject  *stage,
            GObject  *panel,
            GError  **error)
{
  const gchar *display_name;
  ClutterStage *clutter_stage;
  ClutterActor *stage_actor;
  ClutterActor *panel_actor;
  ClutterContext *context;
  ClutterBackend *backend;
  ClutterSeat *seat;
  ClutterVirtualInputDevice *pointer;
  ClutterVirtualInputDevice *keyboard;
  gfloat panel_unused_x, panel_unused_y;
  gfloat panel_width, panel_height;
  gint stage_width, stage_height;
  gint capture_height;
  g_autoptr (GBytes) frame = NULL;
  gsize frame_size;
  const guint8 *frame_data;
  NiriWayland *wayland;
  Presenter *p;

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

  clutter_stage = CLUTTER_STAGE (stage);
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

  context = clutter_actor_get_context (stage_actor);
  backend = context ? clutter_context_get_backend (context) : NULL;
  seat = backend ? clutter_backend_get_default_seat (backend) : NULL;
  pointer = seat
    ? clutter_seat_create_virtual_device (seat, CLUTTER_POINTER_DEVICE)
    : NULL;
  if (!pointer) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Unable to create Clutter virtual pointer");
    niri_wayland_free (wayland);
    return FALSE;
  }

  keyboard = seat
    ? clutter_seat_create_virtual_device (seat, CLUTTER_KEYBOARD_DEVICE)
    : NULL;
  if (!keyboard) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Unable to create Clutter virtual keyboard");
    g_object_unref (pointer);
    niri_wayland_free (wayland);
    return FALSE;
  }

  frame = niri_capture_stage (stage, 0, 0,
                              stage_width, capture_height, 1.0f,
                              error);
  if (!frame) {
    g_object_unref (keyboard);
    g_object_unref (pointer);
    niri_wayland_free (wayland);
    return FALSE;
  }

  frame_data = g_bytes_get_data (frame, &frame_size);
  if (!frame_data || frame_size < (gsize) stage_width * 4 * capture_height) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Capture returned an unexpectedly small buffer");
    g_object_unref (keyboard);
    g_object_unref (pointer);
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
    g_object_unref (keyboard);
    g_object_unref (pointer);
    niri_wayland_free (wayland);
    return FALSE;
  }

  p = g_new0 (Presenter, 1);
  p->wayland = wayland;
  p->stage = clutter_stage;
  p->panel = panel_actor;
  p->pointer = pointer;
  p->keyboard = keyboard;
  p->stage_width = stage_width;
  p->stage_height = stage_height;
  p->panel_height = capture_height;
  p->input_full = FALSE;

  niri_wayland_set_pointer_callbacks (wayland, &pointer_callbacks, p);
  niri_wayland_set_keyboard_callbacks (wayland, &keyboard_callbacks, p);

  p->after_paint_id =
    g_signal_connect (clutter_stage, "after-paint",
                      G_CALLBACK (on_stage_after_paint), p);
  p->tick_id = g_timeout_add (30, tick_cb, p);

  presenter = p;
  return TRUE;
}

void
niri_stop (void)
{
  Presenter *p = presenter;

  if (!p)
    return;
  presenter = NULL;

  if (p->tick_id) {
    g_source_remove (p->tick_id);
    p->tick_id = 0;
  }
  if (p->after_paint_id) {
    g_signal_handler_disconnect (p->stage, p->after_paint_id);
    p->after_paint_id = 0;
  }
  release_pressed_keys (p, 0);
  if (p->keyboard) {
    g_object_unref (p->keyboard);
    p->keyboard = NULL;
  }
  if (p->pointer) {
    g_object_unref (p->pointer);
    p->pointer = NULL;
  }

  niri_wayland_free (p->wayland);
  g_free (p);
}
