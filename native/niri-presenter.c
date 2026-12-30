#include "niri-panel.h"
#include "niri-wayland.h"

#include <gio/gio.h>
#include <clutter/clutter.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <mtk/mtk.h>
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
  guint32 pressed_buttons[8];
  guint n_pressed_buttons;

  guint8 *master;
  gint master_stride;
  gboolean damage_valid;
  gboolean damage_full;
  MtkRectangle damage;

  guint tick_id;
  gulong after_paint_id;
  gulong paint_view_id;

  gint stage_width;
  gint stage_height;
  gint panel_height;
  gint render_scale;

  gboolean dirty;
  gboolean input_full;
  gboolean pointer_inside;
  gboolean keyboard_on_demand;
  gboolean keyboard_clearing;
  guint keyboard_reenable_id;
  gboolean logged_update;
  guint tick_count;
} Presenter;

static Presenter *presenter = NULL;

static void
update_keyboard_interactivity (Presenter *p)
{
  gboolean want;

  if (!p || !p->wayland)
    return;

  want = !p->keyboard_clearing && (p->input_full || p->pointer_inside);
  if (want == p->keyboard_on_demand)
    return;

  p->keyboard_on_demand = want;
  niri_wayland_set_keyboard_on_demand (p->wayland, want);
}

static gboolean
keyboard_reenable_cb (gpointer user_data)
{
  Presenter *p = user_data;

  p->keyboard_reenable_id = 0;
  p->keyboard_clearing = FALSE;
  update_keyboard_interactivity (p);
  return G_SOURCE_REMOVE;
}

static void
clear_keyboard_focus (Presenter *p)
{
  if (p->keyboard_reenable_id) {
    g_source_remove (p->keyboard_reenable_id);
    p->keyboard_reenable_id = 0;
  }

  p->keyboard_clearing = TRUE;
  update_keyboard_interactivity (p);
  p->keyboard_reenable_id = g_timeout_add (50, keyboard_reenable_cb, p);
}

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
release_pressed_buttons (Presenter *p, guint32 time)
{
  guint i;

  if (!p->pointer) {
    p->n_pressed_buttons = 0;
    return;
  }

  for (i = 0; i < p->n_pressed_buttons; i++) {
    clutter_virtual_input_device_notify_button (
      p->pointer, event_time_us (time),
      evdev_button_to_clutter (p->pressed_buttons[i]),
      CLUTTER_BUTTON_STATE_RELEASED);
  }
  p->n_pressed_buttons = 0;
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

  p->pointer_inside = TRUE;
  update_keyboard_interactivity (p);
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
  guint i;
  gboolean known = FALSE;

  if (!p->pointer)
    return;

  for (i = 0; i < p->n_pressed_buttons; i++) {
    if (p->pressed_buttons[i] == button) {
      known = TRUE;
      break;
    }
  }

  if (pressed) {
    if (known)
      return;
    if (p->n_pressed_buttons < G_N_ELEMENTS (p->pressed_buttons))
      p->pressed_buttons[p->n_pressed_buttons++] = button;
  } else {
    if (!known)
      return;
    p->pressed_buttons[i] = p->pressed_buttons[--p->n_pressed_buttons];
  }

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
park_pointer (ClutterVirtualInputDevice *pointer,
              gint                      stage_width,
              gint                      stage_height)
{
  if (!pointer)
    return;

  /* Move the pointer to an inert corner inside the stage. Mutter clamps
   * out-of-stage coordinates to (0,0), which is over the Activities button. */
  clutter_virtual_input_device_notify_absolute_motion (
    pointer,
    0,
    MAX (0.0, (gdouble) stage_width - 1.0),
    MAX (0.0, (gdouble) stage_height - 1.0));
}

static void
pointer_leave_cb (gpointer user_data)
{
  Presenter *p = user_data;

  p->pointer_inside = FALSE;
  update_keyboard_interactivity (p);
  release_pressed_buttons (p, 0);
  park_pointer (p->pointer, p->stage_width, p->stage_height);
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
  if (p->input_full && p->keyboard) {
    clutter_virtual_input_device_notify_keyval (
      p->keyboard, 0, XKB_KEY_Escape, CLUTTER_KEY_STATE_PRESSED);
    clutter_virtual_input_device_notify_keyval (
      p->keyboard, 0, XKB_KEY_Escape, CLUTTER_KEY_STATE_RELEASED);
  }
  p->dirty = TRUE;
}

static const NiriWaylandKeyboardCallbacks keyboard_callbacks = {
  .key = keyboard_key_cb,
  .leave = keyboard_leave_cb,
};

static void
on_stage_paint_view (ClutterStage     *stage,
                     ClutterStageView *view,
                     MtkRegion        *redraw_clip,
                     ClutterFrame     *frame,
                     gpointer          user_data)
{
  Presenter *p = user_data;
  MtkRectangle rect;

  (void) stage;
  (void) view;
  (void) frame;

  if (p->damage_full)
    return;

  if (!redraw_clip) {
    p->damage_full = TRUE;
    return;
  }

  rect = mtk_region_get_extents (redraw_clip);
  rect.x = CLAMP (rect.x, 0, p->stage_width);
  rect.y = CLAMP (rect.y, 0, p->stage_height);
  if (rect.x + rect.width > p->stage_width)
    rect.width = p->stage_width - rect.x;
  if (rect.y + rect.height > p->stage_height)
    rect.height = p->stage_height - rect.y;
  if (rect.width <= 0 || rect.height <= 0)
    return;

  if (!p->damage_valid) {
    p->damage = rect;
    p->damage_valid = TRUE;
  } else {
    gint x1 = MIN (p->damage.x, rect.x);
    gint y1 = MIN (p->damage.y, rect.y);
    gint x2 = MAX (p->damage.x + p->damage.width, rect.x + rect.width);
    gint y2 = MAX (p->damage.y + p->damage.height, rect.y + rect.height);
    p->damage.x = x1;
    p->damage.y = y1;
    p->damage.width = x2 - x1;
    p->damage.height = y2 - y1;
  }
}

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
      if (modal) {
        if (p->keyboard_reenable_id) {
          g_source_remove (p->keyboard_reenable_id);
          p->keyboard_reenable_id = 0;
        }
        p->keyboard_clearing = FALSE;
        update_keyboard_interactivity (p);
      } else {
        clear_keyboard_focus (p);
      }
    }
  }

  if (p->dirty && !niri_wayland_is_buffer_busy (p->wayland)) {
    gint cap_x, cap_y, cap_w, cap_h;
    gint scale = p->render_scale;
    gint pixel_w, pixel_h;
    gsize row_bytes;
    gint row;
    g_autoptr (GBytes) bytes = NULL;
    gsize size;
    const guint8 *data;

    p->dirty = FALSE;

    if (p->damage_valid && !p->damage_full) {
      cap_x = p->damage.x;
      cap_y = p->damage.y;
      cap_w = p->damage.width;
      cap_h = p->damage.height;
    } else if (p->damage_full) {
      cap_x = 0;
      cap_y = 0;
      cap_w = p->stage_width;
      cap_h = p->stage_height;
    } else {
      /* Fallback refresh (e.g. clock) without a recorded redraw clip. */
      cap_x = 0;
      cap_y = 0;
      cap_w = p->stage_width;
      cap_h = p->panel_height;
    }

    cap_x = CLAMP (cap_x, 0, p->stage_width);
    cap_y = CLAMP (cap_y, 0, p->stage_height);
    cap_w = MIN (cap_w, p->stage_width - cap_x);
    cap_h = MIN (cap_h, p->stage_height - cap_y);
    if (cap_w <= 0 || cap_h <= 0) {
      p->damage_valid = FALSE;
      p->damage_full = FALSE;
      return G_SOURCE_CONTINUE;
    }

    bytes = niri_capture_stage (G_OBJECT (p->stage),
                                cap_x, cap_y, cap_w, cap_h,
                                (gfloat) scale, &error);
    if (!bytes) {
      g_warning ("niri-panel: capture failed: %s", error->message);
      g_clear_error (&error);
      p->damage_valid = FALSE;
      p->damage_full = FALSE;
      return G_SOURCE_CONTINUE;
    }

    pixel_w = cap_w * scale;
    pixel_h = cap_h * scale;
    row_bytes = (gsize) pixel_w * 4;

    data = g_bytes_get_data (bytes, &size);
    if (!data || size < row_bytes * (gsize) pixel_h) {
      g_warning ("niri-panel: capture returned an unexpectedly small buffer");
      p->damage_valid = FALSE;
      p->damage_full = FALSE;
      return G_SOURCE_CONTINUE;
    }

    for (row = 0; row < pixel_h; row++) {
      memcpy (p->master +
              (gsize) (cap_y * scale + row) * p->master_stride +
              (gsize) cap_x * scale * 4,
              data + (gsize) row * row_bytes,
              row_bytes);
    }
    p->damage_valid = FALSE;
    p->damage_full = FALSE;

    if (!niri_wayland_update_frame (p->wayland, p->master,
                                    cap_x, cap_y, cap_w, cap_h,
                                    &error)) {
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
  gfloat view_scale;
  ClutterStageView *stage_view;
  gint stage_width, stage_height;
  gint capture_height;
  gint render_scale;
  gint frame_pixel_width, frame_pixel_height, frame_stride;
  gint master_width, master_height;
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

  stage_view = clutter_stage_get_view_at (clutter_stage, 0, 0);
  view_scale = stage_view ? clutter_stage_view_get_scale (stage_view) : 1.0f;
  render_scale = MAX (1, (gint) roundf (view_scale));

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

  /* Headless Mutter skips initial pointer positioning, leaving it at (0,0). */
  park_pointer (pointer, stage_width, stage_height);

  frame = niri_capture_stage (stage, 0, 0,
                              stage_width, capture_height,
                              (gfloat) render_scale, error);
  if (!frame) {
    g_object_unref (keyboard);
    g_object_unref (pointer);
    niri_wayland_free (wayland);
    return FALSE;
  }

  frame_data = g_bytes_get_data (frame, &frame_size);
  frame_pixel_width = stage_width * render_scale;
  frame_pixel_height = capture_height * render_scale;
  frame_stride = frame_pixel_width * 4;
  if (!frame_data ||
      frame_size < (gsize) frame_stride * frame_pixel_height) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Capture returned an unexpectedly small buffer");
    g_object_unref (keyboard);
    g_object_unref (pointer);
    niri_wayland_free (wayland);
    return FALSE;
  }

  g_message ("niri-panel: captured %dx%d panel at %dx "
             "(stage %dx%d logical, buffer %dx%d)",
             stage_width, capture_height, render_scale,
             stage_width, stage_height,
             frame_pixel_width, frame_pixel_height);

  if (!niri_wayland_present (wayland,
                             (guint) stage_width,
                             (guint) stage_height,
                             (guint) capture_height,
                             (guint) render_scale,
                             frame_data,
                             frame_pixel_width,
                             frame_pixel_height,
                             frame_stride,
                             error)) {
    g_object_unref (keyboard);
    g_object_unref (pointer);
    niri_wayland_free (wayland);
    return FALSE;
  }

  p = g_new0 (Presenter, 1);
  master_width = stage_width * render_scale;
  master_height = stage_height * render_scale;
  p->master = g_try_malloc0 ((gsize) master_width * 4 * master_height);
  if (!p->master) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                 "Unable to allocate master frame buffer");
    g_free (p);
    g_object_unref (keyboard);
    g_object_unref (pointer);
    niri_wayland_free (wayland);
    return FALSE;
  }
  p->master_stride = master_width * 4;
  for (gint row = 0; row < frame_pixel_height; row++) {
    memcpy (p->master + (gsize) row * p->master_stride,
            frame_data + (gsize) row * frame_stride,
            (gsize) frame_stride);
  }

  p->wayland = wayland;
  p->stage = clutter_stage;
  p->panel = panel_actor;
  p->pointer = pointer;
  p->keyboard = keyboard;
  p->stage_width = stage_width;
  p->stage_height = stage_height;
  p->panel_height = capture_height;
  p->render_scale = render_scale;
  p->input_full = FALSE;

  niri_wayland_set_pointer_callbacks (wayland, &pointer_callbacks, p);
  niri_wayland_set_keyboard_callbacks (wayland, &keyboard_callbacks, p);

  p->after_paint_id =
    g_signal_connect (clutter_stage, "after-paint",
                      G_CALLBACK (on_stage_after_paint), p);
  p->paint_view_id =
    g_signal_connect (clutter_stage, "paint-view",
                      G_CALLBACK (on_stage_paint_view), p);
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
  if (p->paint_view_id) {
    g_signal_handler_disconnect (p->stage, p->paint_view_id);
    p->paint_view_id = 0;
  }
  if (p->keyboard_reenable_id) {
    g_source_remove (p->keyboard_reenable_id);
    p->keyboard_reenable_id = 0;
  }
  release_pressed_keys (p, 0);
  release_pressed_buttons (p, 0);
  if (p->keyboard) {
    g_object_unref (p->keyboard);
    p->keyboard = NULL;
  }
  if (p->pointer) {
    g_object_unref (p->pointer);
    p->pointer = NULL;
  }

  niri_wayland_free (p->wayland);
  g_free (p->master);
  g_free (p);
}

void
niri_set_input_rect (gint x,
                     gint y,
                     gint width,
                     gint height)
{
  if (!presenter)
    return;

  niri_wayland_set_input_rect (presenter->wayland, x, y, width, height);
}

void
niri_clear_keyboard_focus (void)
{
  if (!presenter)
    return;

  clear_keyboard_focus (presenter);
}
