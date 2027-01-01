#include "niri-panel.h"
#include "niri-wayland.h"

#include <gio/gio.h>
#include <clutter/clutter.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <mtk/mtk.h>
#include <xkbcommon/xkbcommon-keysyms.h>

typedef struct _Presenter Presenter;

typedef struct
{
  Presenter *presenter;
  NiriWayland *wayland;
  gchar *name;
  gint x;
  gint y;
  gint width;
  gint height;
  gint render_scale;
  gint panel_height;
  guint8 *master;
  gint master_stride;
  gboolean damage_valid;
  gboolean damage_full;
  MtkRectangle damage;
  gboolean dirty;
  gboolean pointer_inside;
  gboolean keyboard_on_demand;
  gboolean keyboard_exclusive;
  gboolean logged_update;
  guint tick_count;
} PresenterOutput;

struct _Presenter
{
  ClutterStage *stage;
  ClutterActor *panel;
  ClutterVirtualInputDevice *pointer;
  ClutterVirtualInputDevice *keyboard;
  GPtrArray *outputs;

  guint32 pressed_keys[32];
  guint n_pressed_keys;
  guint32 pressed_buttons[8];
  guint n_pressed_buttons;

  guint tick_id;
  gulong after_paint_id;
  gulong paint_view_id;

  gint stage_width;
  gint stage_height;
  gint panel_height;

  gboolean input_full;
  gboolean keyboard_clearing;
  gboolean keyboard_focus;
  guint keyboard_reenable_id;

  GArray *input_rects;
};

typedef struct
{
  gchar *name;
  gint render_scale;
  gint x;
  gint y;
  gint width;
  gint height;
} OutputSpec;

static Presenter *presenter = NULL;

static void
output_spec_clear (OutputSpec *spec)
{
  g_free (spec->name);
}

static void
presenter_output_free (PresenterOutput *output)
{
  if (!output)
    return;

  niri_wayland_free (output->wayland);
  g_free (output->master);
  g_free (output->name);
  g_free (output);
}

static void
update_keyboard_interactivity (Presenter *p)
{
  guint i;

  if (!p || !p->outputs)
    return;

  for (i = 0; i < p->outputs->len; i++) {
    PresenterOutput *o = g_ptr_array_index (p->outputs, i);
    gboolean on_demand;
    gboolean exclusive;

    exclusive = !p->keyboard_clearing && p->keyboard_focus;
    on_demand = !p->keyboard_clearing && !exclusive &&
                (p->input_full || o->pointer_inside);
    if (on_demand == o->keyboard_on_demand &&
        exclusive == o->keyboard_exclusive)
      continue;

    o->keyboard_on_demand = on_demand;
    o->keyboard_exclusive = exclusive;
    niri_wayland_set_keyboard_interactivity (o->wayland,
                                             on_demand, exclusive);
  }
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

static void
mark_all_dirty (Presenter *p)
{
  guint i;

  for (i = 0; i < p->outputs->len; i++) {
    PresenterOutput *o = g_ptr_array_index (p->outputs, i);
    o->dirty = TRUE;
  }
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
  PresenterOutput *o = user_data;
  Presenter *p = o->presenter;

  if (!p->pointer)
    return;

  o->pointer_inside = TRUE;
  update_keyboard_interactivity (p);
  clutter_virtual_input_device_notify_absolute_motion (p->pointer,
                                                       event_time_us (time),
                                                       o->x + x, o->y + y);
  o->dirty = TRUE;
}

static void
pointer_button_cb (gpointer user_data,
                   guint32  time,
                   guint32  button,
                   gboolean pressed)
{
  PresenterOutput *o = user_data;
  Presenter *p = o->presenter;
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
  o->dirty = TRUE;
}

static void
pointer_axis_cb (gpointer user_data,
                 guint32  time,
                 gboolean horizontal,
                 gdouble  value)
{
  PresenterOutput *o = user_data;
  Presenter *p = o->presenter;

  if (!p->pointer)
    return;

  clutter_virtual_input_device_notify_scroll_continuous (
    p->pointer,
    event_time_us (time),
    horizontal ? value : 0.0,
    horizontal ? 0.0 : value,
    CLUTTER_SCROLL_SOURCE_WHEEL,
    CLUTTER_SCROLL_FINISHED_NONE);
  o->dirty = TRUE;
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
  PresenterOutput *o = user_data;
  Presenter *p = o->presenter;

  o->pointer_inside = FALSE;
  update_keyboard_interactivity (p);
  release_pressed_buttons (p, 0);
  park_pointer (p->pointer, p->stage_width, p->stage_height);
  o->dirty = TRUE;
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
  PresenterOutput *o = user_data;
  Presenter *p = o->presenter;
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

  mark_all_dirty (p);
}

static void
keyboard_leave_cb (gpointer user_data)
{
  PresenterOutput *o = user_data;
  Presenter *p = o->presenter;

  release_pressed_keys (p, 0);
  if (p->input_full && p->keyboard) {
    clutter_virtual_input_device_notify_keyval (
      p->keyboard, 0, XKB_KEY_Escape, CLUTTER_KEY_STATE_PRESSED);
    clutter_virtual_input_device_notify_keyval (
      p->keyboard, 0, XKB_KEY_Escape, CLUTTER_KEY_STATE_RELEASED);
  }
  mark_all_dirty (p);
}

static const NiriWaylandKeyboardCallbacks keyboard_callbacks = {
  .key = keyboard_key_cb,
  .leave = keyboard_leave_cb,
};

static void
merge_output_damage (PresenterOutput *o, MtkRectangle rect)
{
  if (o->damage_full)
    return;

  if (!o->damage_valid) {
    o->damage = rect;
    o->damage_valid = TRUE;
    return;
  }

  {
    gint x1 = MIN (o->damage.x, rect.x);
    gint y1 = MIN (o->damage.y, rect.y);
    gint x2 = MAX (o->damage.x + o->damage.width, rect.x + rect.width);
    gint y2 = MAX (o->damage.y + o->damage.height, rect.y + rect.height);

    o->damage.x = x1;
    o->damage.y = y1;
    o->damage.width = x2 - x1;
    o->damage.height = y2 - y1;
  }
}

static void
on_stage_paint_view (ClutterStage     *stage,
                     ClutterStageView *view,
                     MtkRegion        *redraw_clip,
                     ClutterFrame     *frame,
                     gpointer          user_data)
{
  Presenter *p = user_data;
  MtkRectangle rect;
  guint i;

  (void) stage;
  (void) view;
  (void) frame;

  if (!redraw_clip) {
    for (i = 0; i < p->outputs->len; i++) {
      PresenterOutput *o = g_ptr_array_index (p->outputs, i);
      o->damage_full = TRUE;
      o->damage_valid = FALSE;
    }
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

  for (i = 0; i < p->outputs->len; i++) {
    PresenterOutput *o = g_ptr_array_index (p->outputs, i);
    MtkRectangle local;
    gint x1 = MAX (rect.x, o->x);
    gint y1 = MAX (rect.y, o->y);
    gint x2 = MIN (rect.x + rect.width, o->x + o->width);
    gint y2 = MIN (rect.y + rect.height, o->y + o->height);

    if (x2 <= x1 || y2 <= y1)
      continue;

    local.x = x1 - o->x;
    local.y = y1 - o->y;
    local.width = x2 - x1;
    local.height = y2 - y1;
    merge_output_damage (o, local);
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

  mark_all_dirty (p);
}

static void
update_input_rects (Presenter *p)
{
  guint i, j;

  for (i = 0; i < p->outputs->len; i++) {
    PresenterOutput *o = g_ptr_array_index (p->outputs, i);
    GArray *local = g_array_new (FALSE, FALSE, sizeof (gint));

    for (j = 0; j < p->input_rects->len; j++) {
      MtkRectangle *rect = &g_array_index (p->input_rects, MtkRectangle, j);
      gint x1 = MAX (rect->x, o->x);
      gint y1 = MAX (rect->y, o->y);
      gint x2 = MIN (rect->x + rect->width, o->x + o->width);
      gint y2 = MIN (rect->y + rect->height, o->y + o->height);
      gint coords[4];

      if (x2 <= x1 || y2 <= y1)
        continue;

      coords[0] = x1 - o->x;
      coords[1] = y1 - o->y;
      coords[2] = x2 - x1;
      coords[3] = y2 - y1;
      g_array_append_vals (local, coords, 4);
    }

    niri_wayland_set_input_rects (o->wayland,
                                  (const gint *) local->data,
                                  local->len / 4);
    g_array_free (local, TRUE);
  }
}

static gboolean
tick_cb (gpointer user_data)
{
  Presenter *p = user_data;
  gboolean modal;
  guint i;

  modal = clutter_stage_get_grab_actor (p->stage) != NULL;

  if (modal != p->input_full) {
    gboolean ok = TRUE;

    for (i = 0; i < p->outputs->len; i++) {
      PresenterOutput *o = g_ptr_array_index (p->outputs, i);
      GError *error = NULL;

      if (!niri_wayland_set_input_full (o->wayland, modal, &error)) {
        g_warning ("niri-panel: failed to update input region for %s: %s",
                   o->name, error->message);
        g_clear_error (&error);
        ok = FALSE;
      }
    }

    if (ok) {
      p->input_full = modal;
      mark_all_dirty (p);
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

  for (i = 0; i < p->outputs->len; i++) {
    PresenterOutput *o = g_ptr_array_index (p->outputs, i);
    gint cap_x, cap_y, cap_w, cap_h;
    gint scale = o->render_scale;
    gint pixel_w, pixel_h;
    gsize row_bytes;
    gint row;
    g_autoptr (GBytes) bytes = NULL;
    gsize size;
    const guint8 *data;
    GError *error = NULL;

    if (++o->tick_count >= 60) {
      o->tick_count = 0;
      o->dirty = TRUE;
    }

    if (!o->dirty || niri_wayland_is_buffer_busy (o->wayland))
      continue;

    o->dirty = FALSE;

    if (o->damage_valid && !o->damage_full) {
      cap_x = o->damage.x;
      cap_y = o->damage.y;
      cap_w = o->damage.width;
      cap_h = o->damage.height;
    } else if (o->damage_full) {
      cap_x = 0;
      cap_y = 0;
      cap_w = o->width;
      cap_h = o->height;
    } else {
      /* Fallback refresh (e.g. clock) without a recorded redraw clip. */
      cap_x = 0;
      cap_y = 0;
      cap_w = o->width;
      cap_h = o->panel_height;
    }

    cap_x = CLAMP (cap_x, 0, o->width);
    cap_y = CLAMP (cap_y, 0, o->height);
    cap_w = MIN (cap_w, o->width - cap_x);
    cap_h = MIN (cap_h, o->height - cap_y);
    if (cap_w <= 0 || cap_h <= 0) {
      o->damage_valid = FALSE;
      o->damage_full = FALSE;
      continue;
    }

    bytes = niri_capture_stage (G_OBJECT (p->stage),
                                o->x + cap_x, o->y + cap_y,
                                cap_w, cap_h,
                                (gfloat) scale, &error);
    if (!bytes) {
      g_warning ("niri-panel: capture failed for %s: %s",
                 o->name, error->message);
      g_clear_error (&error);
      o->damage_valid = FALSE;
      o->damage_full = FALSE;
      continue;
    }

    pixel_w = cap_w * scale;
    pixel_h = cap_h * scale;
    row_bytes = (gsize) pixel_w * 4;

    data = g_bytes_get_data (bytes, &size);
    if (!data || size < row_bytes * (gsize) pixel_h) {
      g_warning ("niri-panel: capture returned an unexpectedly small buffer "
                 "for %s", o->name);
      o->damage_valid = FALSE;
      o->damage_full = FALSE;
      continue;
    }

    for (row = 0; row < pixel_h; row++) {
      memcpy (o->master +
              (gsize) (cap_y * scale + row) * o->master_stride +
              (gsize) cap_x * scale * 4,
              data + (gsize) row * row_bytes,
              row_bytes);
    }
    o->damage_valid = FALSE;
    o->damage_full = FALSE;

    if (!niri_wayland_update_frame (o->wayland, o->master,
                                    cap_x, cap_y, cap_w, cap_h,
                                    &error)) {
      g_warning ("niri-panel: frame update failed for %s: %s",
                 o->name, error->message);
      g_clear_error (&error);
      continue;
    }

    if (!o->logged_update) {
      o->logged_update = TRUE;
      g_message ("niri-panel: live updates active for %s", o->name);
    }
  }

  return G_SOURCE_CONTINUE;
}

static gboolean
parse_output_specs (const gchar *outputs,
                    GArray      *specs,
                    GError     **error)
{
  g_auto(GStrv) entries = NULL;
  guint i;

  if (!outputs || !*outputs)
    return TRUE;

  entries = g_strsplit (outputs, ";", -1);
  for (i = 0; entries[i]; i++) {
    g_auto(GStrv) fields = NULL;
    OutputSpec spec = { 0 };
    gchar *end = NULL;
    gint64 value;

    if (!*entries[i])
      continue;

    fields = g_strsplit (entries[i], ":", 6);
    if (g_strv_length (fields) != 6) {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                   "Invalid output descriptor '%s'", entries[i]);
      return FALSE;
    }

    spec.name = g_strdup (fields[0]);

    value = g_ascii_strtoll (fields[1], &end, 10);
    if (!end || *end || value <= 0) {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                   "Invalid render scale in output descriptor '%s'",
                   entries[i]);
      output_spec_clear (&spec);
      return FALSE;
    }
    spec.render_scale = (gint) value;

    value = g_ascii_strtoll (fields[2], &end, 10);
    if (!end || *end) {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                   "Invalid x in output descriptor '%s'", entries[i]);
      output_spec_clear (&spec);
      return FALSE;
    }
    spec.x = (gint) value;

    value = g_ascii_strtoll (fields[3], &end, 10);
    if (!end || *end) {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                   "Invalid y in output descriptor '%s'", entries[i]);
      output_spec_clear (&spec);
      return FALSE;
    }
    spec.y = (gint) value;

    value = g_ascii_strtoll (fields[4], &end, 10);
    if (!end || *end || value <= 0) {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                   "Invalid width in output descriptor '%s'", entries[i]);
      output_spec_clear (&spec);
      return FALSE;
    }
    spec.width = (gint) value;

    value = g_ascii_strtoll (fields[5], &end, 10);
    if (!end || *end || value <= 0) {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                   "Invalid height in output descriptor '%s'", entries[i]);
      output_spec_clear (&spec);
      return FALSE;
    }
    spec.height = (gint) value;

    g_array_append_val (specs, spec);
  }

  return TRUE;
}

gboolean
niri_start (GObject     *stage,
            GObject     *panel,
            const gchar *outputs,
            GError     **error)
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
  g_autoptr(GArray) specs = NULL;
  Presenter *p;
  guint i;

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
    return FALSE;
  }

  specs = g_array_new (FALSE, FALSE, sizeof (OutputSpec));
  g_array_set_clear_func (specs, (GDestroyNotify) output_spec_clear);

  if (!parse_output_specs (outputs, specs, error))
    return FALSE;

  if (specs->len == 0) {
    OutputSpec spec = { 0 };

    stage_view = clutter_stage_get_view_at (clutter_stage, 0, 0);
    view_scale = stage_view ? clutter_stage_view_get_scale (stage_view) : 1.0f;
    spec.name = g_strdup (g_getenv ("NIRI_PANEL_OUTPUT"));
    spec.render_scale = MAX (1, (gint) roundf (view_scale));
    spec.x = 0;
    spec.y = 0;
    spec.width = stage_width;
    spec.height = stage_height;
    g_array_append_val (specs, spec);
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
    return FALSE;
  }

  keyboard = seat
    ? clutter_seat_create_virtual_device (seat, CLUTTER_KEYBOARD_DEVICE)
    : NULL;
  if (!keyboard) {
    g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                 "Unable to create Clutter virtual keyboard");
    g_object_unref (pointer);
    return FALSE;
  }

  p = g_new0 (Presenter, 1);
  p->stage = clutter_stage;
  p->panel = panel_actor;
  p->pointer = pointer;
  p->keyboard = keyboard;
  p->stage_width = stage_width;
  p->stage_height = stage_height;
  p->panel_height = capture_height;
  p->outputs = g_ptr_array_new ();
  p->input_rects = g_array_new (FALSE, FALSE, sizeof (MtkRectangle));
  presenter = p;

  /* Headless Mutter skips initial pointer positioning, leaving it at (0,0). */
  park_pointer (pointer, stage_width, stage_height);

  for (i = 0; i < specs->len; i++) {
    OutputSpec *spec = &g_array_index (specs, OutputSpec, i);
    PresenterOutput *o;
    NiriWayland *wayland;
    g_autoptr (GBytes) frame = NULL;
    gsize frame_size;
    const guint8 *frame_data;
    gint frame_pixel_width, frame_pixel_height, frame_stride;
    gint master_width, master_height;
    gint row;

    wayland = niri_wayland_new (display_name, error);
    if (!wayland)
      goto fail;

    frame = niri_capture_stage (stage, spec->x, spec->y,
                                spec->width, capture_height,
                                (gfloat) spec->render_scale, error);
    if (!frame) {
      niri_wayland_free (wayland);
      goto fail;
    }

    frame_data = g_bytes_get_data (frame, &frame_size);
    frame_pixel_width = spec->width * spec->render_scale;
    frame_pixel_height = capture_height * spec->render_scale;
    frame_stride = frame_pixel_width * 4;
    if (!frame_data ||
        frame_size < (gsize) frame_stride * frame_pixel_height) {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Capture returned an unexpectedly small buffer");
      niri_wayland_free (wayland);
      goto fail;
    }

    g_message ("niri-panel: captured %dx%d panel on %s at %dx "
               "(stage %dx%d@%d,%d logical, buffer %dx%d)",
               spec->width, capture_height,
               spec->name && *spec->name ? spec->name : "?",
               spec->render_scale,
               spec->width, spec->height, spec->x, spec->y,
               frame_pixel_width, frame_pixel_height);

    if (!niri_wayland_present (wayland,
                               spec->name,
                               (guint) spec->width,
                               (guint) spec->height,
                               (guint) capture_height,
                               (guint) spec->render_scale,
                               frame_data,
                               frame_pixel_width,
                               frame_pixel_height,
                               frame_stride,
                               error)) {
      niri_wayland_free (wayland);
      goto fail;
    }

    o = g_new0 (PresenterOutput, 1);
    o->presenter = p;
    o->wayland = wayland;
    o->name = g_strdup (spec->name && *spec->name ? spec->name : "?");
    o->x = spec->x;
    o->y = spec->y;
    o->width = spec->width;
    o->height = spec->height;
    o->render_scale = spec->render_scale;
    o->panel_height = capture_height;

    master_width = o->width * o->render_scale;
    master_height = o->height * o->render_scale;
    o->master = g_try_malloc0 ((gsize) master_width * 4 * master_height);
    if (!o->master) {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                   "Unable to allocate master frame buffer");
      presenter_output_free (o);
      goto fail;
    }
    o->master_stride = master_width * 4;
    for (row = 0; row < frame_pixel_height; row++) {
      memcpy (o->master + (gsize) row * o->master_stride,
              frame_data + (gsize) row * frame_stride,
              (gsize) frame_stride);
    }

    g_ptr_array_add (p->outputs, o);
    niri_wayland_set_pointer_callbacks (wayland, &pointer_callbacks, o);
    niri_wayland_set_keyboard_callbacks (wayland, &keyboard_callbacks, o);
  }

  p->after_paint_id =
    g_signal_connect (clutter_stage, "after-paint",
                      G_CALLBACK (on_stage_after_paint), p);
  p->paint_view_id =
    g_signal_connect (clutter_stage, "paint-view",
                      G_CALLBACK (on_stage_paint_view), p);
  p->tick_id = g_timeout_add (16, tick_cb, p);

  return TRUE;

fail:
  niri_stop ();
  return FALSE;
}

void
niri_stop (void)
{
  Presenter *p = presenter;
  guint i;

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

  for (i = 0; i < p->outputs->len; i++) {
    PresenterOutput *o = g_ptr_array_index (p->outputs, i);
    presenter_output_free (o);
  }
  g_ptr_array_free (p->outputs, TRUE);
  g_array_free (p->input_rects, TRUE);
  g_free (p);
}

void
niri_set_input_rects (GVariant *rects)
{
  GVariantIter iter;
  gint32 x, y, width, height;

  if (!presenter)
    return;

  g_array_set_size (presenter->input_rects, 0);
  if (rects && g_variant_is_of_type (rects, G_VARIANT_TYPE ("a(iiii)"))) {
    g_variant_iter_init (&iter, rects);
    while (g_variant_iter_next (&iter, "(iiii)", &x, &y, &width, &height)) {
      MtkRectangle rect;

      if (width <= 0 || height <= 0)
        continue;
      rect.x = x;
      rect.y = y;
      rect.width = width;
      rect.height = height;
      g_array_append_val (presenter->input_rects, rect);
    }
  }
  update_input_rects (presenter);
}

void
niri_clear_keyboard_focus (void)
{
  if (!presenter)
    return;

  clear_keyboard_focus (presenter);
}

void
niri_set_keyboard_focus (gboolean focused)
{
  if (!presenter || presenter->keyboard_focus == focused)
    return;

  presenter->keyboard_focus = focused;
  if (focused) {
    if (presenter->keyboard_reenable_id) {
      g_source_remove (presenter->keyboard_reenable_id);
      presenter->keyboard_reenable_id = 0;
    }
    presenter->keyboard_clearing = FALSE;
  }
  update_keyboard_interactivity (presenter);
}
