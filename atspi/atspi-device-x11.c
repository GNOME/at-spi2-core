/*
 * AT-SPI - Assistive Technology Service Provider Interface
 * (Gnome Accessibility Project; http://developer.gnome.org/projects/gap)
 *
 * Copyright 2020 SUSE LLC.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "atspi-device-x11.h"
#include "atspi-private.h"

#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xlibint.h>
#include <X11/Xutil.h>
#include <X11/extensions/XI.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/XKBproto.h>
#ifdef HAVE_XRES
#include <X11/extensions/XRes.h>
#endif

#ifdef HAVE_XRES
static gboolean poll_mouse_idle (gpointer data);
#endif

#define ATSPI_VIRTUAL_MODIFIER_MASK 0x0000f000
#define KEY_LISTENER_EVENT_TYPES ((1 << ATSPI_KEY_PRESSED_EVENT) | (1 << ATSPI_KEY_RELEASED_EVENT))
#define N_KEY_RECORDS 16
/* atk-bridge lets a key pass if the registry does not reply within 500 ms */
#define KEY_REPLY_DEADLINE_USEC (400 * G_TIME_SPAN_MILLISECOND)

typedef struct
{
  guint keycode;
  guint32 press_time;
  guint32 release_time;
  gint64 recorded;
  gboolean matched;
  gboolean consumed;
} AtspiX11KeyRecord;

typedef struct _AtspiDeviceX11Private AtspiDeviceX11Private;
struct _AtspiDeviceX11Private
{
  Display *display;
  Window root_window;
  Window focused_window;
  GSource *source;
  int xi_opcode;
  GSList *modifiers;
  GSList *key_grabs;
  guint virtual_mods_enabled;
  gboolean keyboard_grabbed;
  unsigned int numlock_physical_mask;
  AtspiEventListener *event_listener;
  gboolean pointer_monitor_enabled;
  guint pointer_monitor_source;
  AtspiPoint last_mouse_pos;
  guint cached_physical_mods;
  gboolean foreign_grab;
  AtspiDeviceListener *key_listener;
  gboolean key_listener_registered;
  guint key_listener_idle;
  AtspiX11KeyRecord key_records[N_KEY_RECORDS];
  guint next_key_record;
  int xkb_event_base;
  Atom lock_keys_atom;
  Window lock_keys_root;
  Window lock_keys_window;
  gboolean lock_needed;
  gboolean lock_owned;
  guint lock_keys_idle;
};

GObjectClass *device_x11_parent_class;

typedef struct _DisplaySource
{
  GSource source;

  Display *display;
  GPollFD event_poll_fd;
} DisplaySource;

typedef struct
{
  guint keycode;
  guint modifier;
} AtspiX11KeyModifier;

typedef struct
{
  AtspiKeyDefinition *kd;
  gboolean enabled;
  Window window;
} AtspiX11KeyGrab;

static gboolean
event_prepare (GSource *source, gint *timeout)
{
  Display *display = ((DisplaySource *) source)->display;
  gboolean retval;

  *timeout = -1;
  retval = XPending (display);

  return retval;
}

static gboolean
event_check (GSource *source)
{
  DisplaySource *display_source = (DisplaySource *) source;
  gboolean retval;

  if (display_source->event_poll_fd.revents & G_IO_IN)
    retval = XPending (display_source->display);
  else
    retval = FALSE;

  return retval;
}

static void
xi2keyevent (XIDeviceEvent *xievent, XEvent *xkeyevent)
{
                    XkbStateRec st= {};

  memset (xkeyevent, 0, sizeof (*xkeyevent));
                    XkbGetState (xievent->display, XkbUseCoreKbd, &st);

  switch (xievent->evtype)
    {
    case XI_KeyPress:
      xkeyevent->type = KeyPress;
      break;
    case XI_KeyRelease:
      xkeyevent->type = KeyRelease;
      break;
    default:
      break;
    }
  xkeyevent->xkey.serial = xievent->serial;
  xkeyevent->xkey.send_event = xievent->send_event;
  xkeyevent->xkey.display = xievent->display;
  xkeyevent->xkey.window = xievent->event;
  xkeyevent->xkey.root = xievent->root;
  xkeyevent->xkey.subwindow = xievent->child;
  xkeyevent->xkey.time = xievent->time;
  xkeyevent->xkey.x = xievent->event_x;
  xkeyevent->xkey.y = xievent->event_y;
  xkeyevent->xkey.x_root = xievent->root_x;
  xkeyevent->xkey.y_root = xievent->root_y;
  xkeyevent->xkey.state = xievent->mods.effective | (st.group << 13);
  xkeyevent->xkey.keycode = xievent->detail;
  xkeyevent->xkey.same_screen = 1;
}

G_DEFINE_TYPE_WITH_CODE (AtspiDeviceX11, atspi_device_x11, ATSPI_TYPE_DEVICE, G_ADD_PRIVATE (AtspiDeviceX11))

static guint
find_virtual_mapping (AtspiDeviceX11 *x11_device, gint keycode)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  GSList *l;

  for (l = priv->modifiers; l; l = l->next)
    {
      AtspiX11KeyModifier *entry = l->data;
      if (entry->keycode == keycode)
        return entry->modifier;
    }

  return 0;
}

static gboolean
using_raw_key_fallback (AtspiDeviceX11Private *priv)
{
  return priv->focused_window == None || priv->focused_window == PointerRoot;
}

static gboolean
grab_should_be_enabled (AtspiDeviceX11 *x11_device, AtspiX11KeyGrab *grab)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  /* If the whole keyboard is grabbed, then all keys are grabbed elsewhere */
  if (priv->keyboard_grabbed)
    return FALSE;

  /* Without a focused window there is no window to grab keys on; keys are
   * reported from raw events then, and the grabs are enabled when a window
   * gets the focus */
  if (using_raw_key_fallback (priv))
    return FALSE;

  guint virtual_mods_used = grab->kd->modifiers & ATSPI_VIRTUAL_MODIFIER_MASK;
  return ((priv->virtual_mods_enabled & virtual_mods_used) == virtual_mods_used);
}

static gboolean
grab_has_active_duplicate (AtspiDeviceX11 *x11_device, AtspiX11KeyGrab *grab)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  GSList *l;

  for (l = priv->key_grabs; l; l = l->next)
    {
      AtspiX11KeyGrab *other = l->data;
      if (other != grab && other->enabled && other->kd->keycode == grab->kd->keycode && other->kd->keysym == grab->kd->keysym && (other->kd->modifiers & ~ATSPI_VIRTUAL_MODIFIER_MASK) == (grab->kd->modifiers & ~ATSPI_VIRTUAL_MODIFIER_MASK))
        return TRUE;
    }
  return FALSE;
}

static gboolean
grab_key_aux (AtspiDeviceX11 *x11_device, Window window, int keycode, int modmask)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  XIGrabModifiers xi_modifiers;
  XIEventMask eventmask;
  unsigned char mask[XIMaskLen (XI_LASTEVENT)] = { 0 };
  int ret;

  xi_modifiers.modifiers = modmask;
  xi_modifiers.status = 0;

  eventmask.deviceid = XIAllDevices;
  eventmask.mask_len = sizeof (mask);
  eventmask.mask = mask;

  XISetMask (mask, XI_KeyPress);
  XISetMask (mask, XI_KeyRelease);

  ret = XIGrabKeycode (priv->display, XIAllMasterDevices, keycode, window, XIGrabModeSync, XIGrabModeAsync, False, &eventmask, 1, &xi_modifiers);
  return (ret == 0);
}

/* Gets the modifier masks with which grab_key () grabs a key, so that Caps
 * Lock and, except for keypad keys, Num Lock may be on */
static guint
get_grab_masks (AtspiDeviceX11 *x11_device, int keycode, int modmask, int *masks)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  guint n = 0;

  masks[n++] = modmask;
  if (!(modmask & LockMask))
    masks[n++] = modmask | LockMask;
  if (!_atspi_key_is_on_keypad (keycode) && !(modmask & priv->numlock_physical_mask))
    {
      masks[n++] = modmask | priv->numlock_physical_mask;
      if (!(modmask & LockMask))
        masks[n++] = modmask | LockMask | priv->numlock_physical_mask;
    }
  return n;
}

static gboolean
grab_key (AtspiDeviceX11 *x11_device, Window window, int keycode, int modmask)
{
  int masks[4];
  guint i, n = get_grab_masks (x11_device, keycode, modmask, masks);
  gboolean ret = FALSE;

  for (i = 0; i < n; i++)
    ret |= grab_key_aux (x11_device, window, keycode, masks[i]);
  return ret;
}

static gint
get_grab_keycode (AtspiDeviceX11 *x11_device, AtspiX11KeyGrab *grab)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  if (grab->kd->keysym != 0)
    return XKeysymToKeycode (priv->display, grab->kd->keysym);
  return grab->kd->keycode;
}

static gboolean
enable_key_grab (AtspiDeviceX11 *x11_device, AtspiX11KeyGrab *grab)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  gboolean ret;

  g_return_val_if_fail (priv->display != NULL, FALSE);

  if (grab_has_active_duplicate (x11_device, grab))
    ret = TRUE;
  else
    ret = grab_key (x11_device, priv->focused_window, get_grab_keycode (x11_device, grab), grab->kd->modifiers & ~ATSPI_VIRTUAL_MODIFIER_MASK);
  grab->enabled = TRUE;
  grab->window = priv->focused_window;
  return ret;
}

static void
ungrab_key_aux (AtspiDeviceX11 *x11_device, Window window, int keycode, int modmask)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  XIGrabModifiers xi_modifiers;

  xi_modifiers.modifiers = modmask;
  xi_modifiers.status = 0;

  XIUngrabKeycode (priv->display, XIAllMasterDevices, keycode, window, 1, &xi_modifiers);
}

static void
ungrab_key (AtspiDeviceX11 *x11_device, Window window, int keycode, int modmask)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  ungrab_key_aux (x11_device, window, keycode, modmask);
  if (!(modmask & LockMask))
    ungrab_key_aux (x11_device, window, keycode, modmask | LockMask);
  if (!(modmask & priv->numlock_physical_mask))
    {
      ungrab_key_aux (x11_device, window, keycode, modmask | priv->numlock_physical_mask);
      if (!(modmask & LockMask))
        ungrab_key_aux (x11_device, window, keycode, modmask | LockMask | priv->numlock_physical_mask);
    }
}

static void
disable_key_grab (AtspiDeviceX11 *x11_device, AtspiX11KeyGrab *grab)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  g_return_if_fail (priv->display != NULL);

  if (!grab->enabled)
    return;

  grab->enabled = FALSE;

  if (grab_has_active_duplicate (x11_device, grab))
    return;

  ungrab_key (x11_device, grab->window, get_grab_keycode (x11_device, grab), grab->kd->modifiers & ~ATSPI_VIRTUAL_MODIFIER_MASK);
}

static void refresh_key_grabs (AtspiDeviceX11 *x11_device);
static gboolean do_event_dispatch (gpointer user_data);
static void queue_lock_keys_update (AtspiDeviceX11 *x11_device);

/* Passive key grabs do not take effect while another client has actively
 * grabbed the keyboard, as a menu does while it is open.  The keys then go
 * to that client.  A toolkit's accessibility bridge passes each key event
 * to the registry before handling it, so while such a grab is active, a
 * key listener lets the keys that match our grabs be consumed there. */

/* Records each press of a grabbed key during another client's grab when
 * its XInput event arrives, with whether it matches an enabled grab, since
 * the registry asks only later, when the grab state may have changed.  A
 * release is assigned to the last press of its key, also after the grab
 * has ended. */
static void
record_key_event (AtspiDeviceX11 *x11_device, gboolean pressed, gint keycode, guint32 time, guint state)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  AtspiX11KeyRecord *record;
  gboolean grabbed = FALSE;
  gboolean matched = FALSE;
  GSList *l;
  guint i;

  if (!pressed)
    {
      for (i = 1; i <= N_KEY_RECORDS; i++)
        {
          record = &priv->key_records[(priv->next_key_record + N_KEY_RECORDS - i) % N_KEY_RECORDS];
          if (record->keycode == keycode)
            {
              if (!record->release_time)
                record->release_time = time;
              return;
            }
        }
      return;
    }

  /* The FocusOut that starts the grab precedes its key events */
  if (!priv->foreign_grab)
    return;

  for (l = priv->key_grabs; l; l = l->next)
    {
      AtspiX11KeyGrab *grab = l->data;
      int masks[4];
      guint n;

      if (get_grab_keycode (x11_device, grab) != keycode)
        continue;
      grabbed = TRUE;
      n = get_grab_masks (x11_device, keycode, grab->kd->modifiers & ~ATSPI_VIRTUAL_MODIFIER_MASK, masks);
      for (i = 0; i < n; i++)
        if (grab->enabled && masks[i] == state)
          matched = TRUE;
    }
  if (!grabbed)
    return;

  record = &priv->key_records[priv->next_key_record];
  priv->next_key_record = (priv->next_key_record + 1) % N_KEY_RECORDS;
  record->keycode = keycode;
  record->press_time = time;
  record->release_time = 0;
  record->recorded = g_get_monotonic_time ();
  record->matched = matched;
  record->consumed = FALSE;
}

/* Toolkits that pass on the X server time of a key event, as GTK does, are
 * supported.  Qt passes the current time instead, so its keys are not
 * reliably consumed. */
static AtspiX11KeyRecord *
find_key_record (AtspiDeviceX11 *x11_device, const AtspiDeviceEvent *event)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  guint i;

  /* A release time of 0 marks a key that has not been released */
  if (event->timestamp == CurrentTime)
    return NULL;

  for (i = 0; i < N_KEY_RECORDS; i++)
    {
      AtspiX11KeyRecord *record = &priv->key_records[i];
      guint32 time = (event->type == ATSPI_KEY_PRESSED_EVENT) ? record->press_time : record->release_time;

      if (record->keycode == event->hw_code && time == event->timestamp)
        return record;
    }

  return NULL;
}

static gboolean
key_listener_cb (AtspiDeviceEvent *event, void *user_data)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (user_data);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  AtspiX11KeyRecord *record;
  gboolean consumed;

  /* The key itself is reported through the XInput events selected on the
   * root window; only decide whether the toolkit drops it.  Handling the
   * X events runs callbacks that may drop the last reference. */
  g_object_ref (x11_device);
  record = find_key_record (x11_device, event);
  if (!record)
    {
      /* Handle the X events that were sent before the toolkit's request */
      XSync (priv->display, False);
      do_event_dispatch (x11_device);
      record = find_key_record (x11_device, event);
    }
  /* A toolkit that has stopped waiting for the reply handles the press
   * itself and then needs its release.  The time is measured from when the
   * X event was handled here, so an earlier delay is not noticed. */
  if (record && event->type == ATSPI_KEY_PRESSED_EVENT)
    record->consumed = (record->matched &&
                        g_get_monotonic_time () - record->recorded < KEY_REPLY_DEADLINE_USEC);
  consumed = (record && record->consumed);

  g_object_unref (x11_device);
  g_boxed_free (ATSPI_TYPE_DEVICE_EVENT, event);
  return consumed;
}

static void
add_key_to_set (GArray **key_set, gint keycode)
{
  AtspiKeyDefinition kd = { 0 };
  guint i;

  if (!*key_set)
    *key_set = g_array_new (FALSE, FALSE, sizeof (AtspiKeyDefinition));

  for (i = 0; i < (*key_set)->len; i++)
    if (g_array_index (*key_set, AtspiKeyDefinition, i).keycode == keycode)
      return;

  kd.keycode = keycode;
  g_array_append_val (*key_set, kd);
}

/* Registers the listener for the keycodes and modifier masks of all grabs,
 * as grab_key () grabs them, including grabs that are disabled because
 * their virtual modifier is not held, so that most other keys are not
 * passed on to us. */
static void
register_key_listener (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  GArray *key_sets[256] = { NULL };
  GSList *l;
  guint i;

  for (l = priv->key_grabs; l; l = l->next)
    {
      AtspiX11KeyGrab *grab = l->data;
      gint keycode = get_grab_keycode (x11_device, grab);
      int masks[4];
      guint n;

      if (keycode == 0)
        continue;
      n = get_grab_masks (x11_device, keycode, grab->kd->modifiers & ~ATSPI_VIRTUAL_MODIFIER_MASK, masks);
      for (i = 0; i < n; i++)
        add_key_to_set (&key_sets[masks[i] & 0xff], keycode);
    }

  for (i = 0; i < G_N_ELEMENTS (key_sets); i++)
    {
      if (!key_sets[i])
        continue;
      atspi_register_keystroke_listener (priv->key_listener, key_sets[i], i,
                                         KEY_LISTENER_EVENT_TYPES,
                                         ATSPI_KEYLISTENER_SYNCHRONOUS | ATSPI_KEYLISTENER_CANCONSUME,
                                         NULL);
      g_array_unref (key_sets[i]);
      priv->key_listener_registered = TRUE;
    }
}

static void
unregister_key_listener (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  if (!priv->key_listener_registered)
    return;

  /* The registry removes all registrations of the listener at once */
  atspi_deregister_keystroke_listener (priv->key_listener, NULL, 0,
                                       KEY_LISTENER_EVENT_TYPES, NULL);
  priv->key_listener_registered = FALSE;
}

static gboolean
update_key_listener (gpointer user_data)
{
  AtspiDeviceX11 *x11_device = user_data;
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  priv->key_listener_idle = 0;
  unregister_key_listener (x11_device);
  if (priv->foreign_grab)
    register_key_listener (x11_device);
  return G_SOURCE_REMOVE;
}

/* Updates the listener from a high priority idle callback, so that the
 * changes made while handling a batch of X events, such as the FocusOut and
 * FocusIn of one of our own grabs, cause at most one update. */
static void
queue_key_listener_update (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  /* The listener is gone once finalization has started */
  if (priv->key_listener_idle || !priv->key_listener)
    return;

  priv->key_listener_idle = g_idle_add_full (G_PRIORITY_HIGH, update_key_listener,
                                             x11_device, NULL);
  g_source_set_name_by_id (priv->key_listener_idle, "[at-spi2-core] update_key_listener");
}

static void
key_grabs_changed (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  if (priv->foreign_grab)
    queue_key_listener_update (x11_device);
}

static void
set_foreign_grab (AtspiDeviceX11 *x11_device, gboolean foreign_grab)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  if (priv->foreign_grab == foreign_grab)
    return;

  priv->foreign_grab = foreign_grab;
  queue_key_listener_update (x11_device);
}

/* The windows that the device grabs keys on and watches for focus changes
 * belong to other clients and may be destroyed at any time, so requests
 * for them can fail with BadWindow. Drop these errors on the device's own
 * display connection; the default error handler would exit the process. */
static Bool
drop_bad_window (Display *display, XErrorEvent *event, xError *error)
{
  return False;
}

/* Keyboards may be removed between the query for the keyboards and the
 * XKB requests for each of them, which then fail with BadDevice or,
 * without XInput, BadKeyboard, and a server may refuse changes to a
 * compatibility map with BadAccess.  Drop these errors of XKB requests on
 * the device's own display connection by returning False, and report all
 * others. */
static Bool
drop_keyboard_error (Display *display, XErrorEvent *event, xError *error)
{
  int opcode;

  /* XKB is set up on the connection already, so this sends no request */
  if (!XkbQueryExtension (display, &opcode, NULL, NULL, NULL, NULL))
    return True;
  if (event->request_code != opcode)
    return True;
  if (event->error_code == BadAccess)
    return event->minor_code != X_kbSetCompatMap;
  return False;
}

static void
select_focus_events (AtspiDeviceX11 *x11_device, Window window, long event_mask)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  if (window != None && window != PointerRoot && window != priv->root_window)
    XSelectInput (priv->display, window, event_mask);
}

/* Moves the selection of focus events to the newly focused window.  Either
 * window may already have been destroyed. */
static void
watch_focused_window (AtspiDeviceX11 *x11_device, Window old_window, Window new_window)
{
  select_focus_events (x11_device, old_window, NoEventMask);
  select_focus_events (x11_device, new_window, FocusChangeMask);
}

/* An active keyboard grab sends the focused window FocusOut with mode
 * NotifyGrab.  If the grab window is the focused window itself, as for our
 * own passive grabs, or the root window, as for window manager key
 * bindings, FocusIn with mode NotifyGrab follows on that window, normally
 * in the same batch of events, so that the grab is not treated as
 * another client's.  The grab ends with FocusIn with mode NotifyUngrab on
 * the window that has the focus then. */
static void
handle_focus_event (AtspiDeviceX11 *x11_device, XFocusChangeEvent *event)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  gboolean was_foreign_grab = priv->foreign_grab;

  if (event->window != priv->focused_window && event->window != priv->root_window)
    return;

  if (event->type == FocusOut)
    {
      if (event->window != priv->focused_window)
        return;
      if (event->mode == NotifyGrab)
        set_foreign_grab (x11_device, TRUE);
      else if (event->mode == NotifyNormal || event->mode == NotifyWhileGrabbed)
        refresh_key_grabs (x11_device);
      return;
    }

  if (event->mode != NotifyWhileGrabbed)
    set_foreign_grab (x11_device, FALSE);
  if (event->window == priv->root_window || event->mode == NotifyNormal ||
      (event->mode == NotifyUngrab && was_foreign_grab))
    refresh_key_grabs (x11_device);
}

static void
refresh_key_grabs (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  GSList *l;
  Window focused_window;
  int focus_revert;

  XGetInputFocus (priv->display, &focused_window, &focus_revert);
  if (focused_window != priv->focused_window)
    {
      /* The end of a grab may have been reported to the new window before
       * its focus events were selected */
      set_foreign_grab (x11_device, FALSE);
      watch_focused_window (x11_device, priv->focused_window, focused_window);
      priv->focused_window = focused_window;
    }

  for (l = priv->key_grabs; l; l = l->next)
    {
      AtspiX11KeyGrab *grab = l->data;
      if (grab->window != priv->focused_window)
        disable_key_grab (x11_device, grab);
    }

  for (l = priv->key_grabs; l; l = l->next)
    {
      AtspiX11KeyGrab *grab = l->data;
      gboolean new_enabled = grab_should_be_enabled (x11_device, grab);
      if (new_enabled && !grab->enabled)
        enable_key_grab (x11_device, grab);
      else if (grab->enabled && !new_enabled)
        disable_key_grab (x11_device, grab);
    }
}

static void
set_virtual_modifier (AtspiDeviceX11 *x11_device, gint keycode, gboolean enabled)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  guint modifier = find_virtual_mapping (x11_device, keycode);

  if (!modifier)
    return;

  if (enabled)
    {
      if (priv->virtual_mods_enabled & modifier)
        return;
      priv->virtual_mods_enabled |= modifier;
    }
  else
    {
      if (!(priv->virtual_mods_enabled & modifier))
        return;
      priv->virtual_mods_enabled &= ~modifier;
    }

  refresh_key_grabs (x11_device);
}

static gboolean
should_suppress_keygrab_window_events ()
{
  /* The goal here is to only enable this hack for i3 and ratpoison, so,
     as an imperfect proxy, check that XDG_CURRENT_DESKTOP is unset. */
  return (getenv ("XDG_CURRENT_DESKTOP") == NULL);
}

static gboolean
do_event_dispatch (gpointer user_data)
{
  AtspiDeviceX11 *device = user_data;
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (device);
  Display *display = priv->display;
  XEvent xevent;
  char text[10];
  KeySym keysym;
  XComposeStatus status;
  guint modifiers;

  g_object_ref (device);
  while (XPending (display))
    {
      XNextEvent (display, &xevent);
      XEvent keyevent;

      switch (xevent.type)
        {
        case KeyPress:
        case KeyRelease:
          XLookupString (&xevent.xkey, text, sizeof (text), &keysym, &status);
          modifiers = xevent.xkey.state | priv->virtual_mods_enabled;
          if (modifiers & priv->numlock_physical_mask)
            {
              modifiers |= (1 << ATSPI_MODIFIER_NUMLOCK);
              modifiers &= ~priv->numlock_physical_mask;
            }
          atspi_device_notify_key (ATSPI_DEVICE (device), (xevent.type == KeyPress), xevent.xkey.keycode, keysym, modifiers, text);
          break;
        case FocusIn:
        case FocusOut:
          handle_focus_event (device, &xevent.xfocus);
          break;
        case GenericEvent:
          if (xevent.xcookie.extension == priv->xi_opcode)
            {
              XGetEventData (priv->display, &xevent.xcookie);
              XIRawEvent *xiRawEv = (XIRawEvent *) xevent.xcookie.data;
              XIDeviceEvent *xiDevEv = (XIDeviceEvent *) xevent.xcookie.data;
              switch (xevent.xcookie.evtype)
                {
                case XI_KeyPress:
                case XI_KeyRelease:
                  xi2keyevent (xiDevEv, &keyevent);
                  XLookupString ((XKeyEvent *) &keyevent, text, sizeof (text), &keysym, &status);
                  if (text[0] < ' ')
                    text[0] = '\0';
                  set_virtual_modifier (device, xiRawEv->detail, xevent.xcookie.evtype == XI_KeyPress);
                  modifiers = keyevent.xkey.state | priv->virtual_mods_enabled;
                  if (modifiers & priv->numlock_physical_mask)
                    {
                      modifiers |= (1 << ATSPI_MODIFIER_NUMLOCK);
                      modifiers &= ~priv->numlock_physical_mask;
                    }
                  if (xiDevEv->deviceid == xiDevEv->sourceid)
                    {
                      record_key_event (device, xevent.xcookie.evtype == XI_KeyPress, xiDevEv->detail, xiDevEv->time, xiDevEv->mods.effective);
                      /* The raw-event fallback below reports this key */
                      if (!using_raw_key_fallback (priv))
                        atspi_device_notify_key (ATSPI_DEVICE (device), (xevent.xcookie.evtype == XI_KeyPress), xiRawEv->detail, keysym, modifiers, text);
                    }
                  else
                    {
                      if (should_suppress_keygrab_window_events ())
                        _atspi_update_window_filter_time ();
                      /* Thaw only the synchronous master key grab, not slave monitoring. */
                      if (xevent.xcookie.evtype == XI_KeyPress)
                        {
                          XIAllowEvents (display, xiDevEv->deviceid, XIAsyncDevice, xiDevEv->time);
                          XFlush (display);
                        }
                    }
                  XFreeEventData (priv->display, &xevent.xcookie);
                  break;
                case XI_RawKeyPress:
                case XI_RawKeyRelease:
                  {
                    /* Raw events arrive from both the master and the slave device */
                    if (!using_raw_key_fallback (priv) || xiRawEv->deviceid != xiRawEv->sourceid)
                      {
                        XFreeEventData (priv->display, &xevent.xcookie);
                        break;
                      }

                    XIRawEvent *xiRawEvent = (XIRawEvent *) xevent.xcookie.data;
                    XkbDescPtr desc;
                    XkbStateRec raw_state;
                    XKeyEvent raw_keyevent = { 0 };

                    XkbGetState (priv->display, XkbUseCoreKbd, &raw_state);
                    raw_keyevent.type = (xevent.xcookie.evtype == XI_RawKeyPress) ? KeyPress : KeyRelease;
                    raw_keyevent.display = priv->display;
                    raw_keyevent.keycode = xiRawEvent->detail;
                    raw_keyevent.state = priv->cached_physical_mods | (raw_state.group << 13);

                    XLookupString (&raw_keyevent, text, sizeof (text), &keysym, &status);
                    if (text[0] < ' ')
                      text[0] = '\0';

                    set_virtual_modifier (device, xiRawEvent->detail,
                                          xevent.xcookie.evtype == XI_RawKeyPress);

                    modifiers = priv->cached_physical_mods | priv->virtual_mods_enabled;
                    if (modifiers & priv->numlock_physical_mask)
                      {
                        modifiers |= (1 << ATSPI_MODIFIER_NUMLOCK);
                        modifiers &= ~priv->numlock_physical_mask;
                      }

                    atspi_device_notify_key (ATSPI_DEVICE (device),
                                             (xevent.xcookie.evtype == XI_RawKeyPress),
                                             xiRawEvent->detail, keysym, modifiers, text);

                    /* Update cached modifiers after notification so that state
                       reflects the modifier state before the event (X11 convention) */
                    desc = XkbGetMap (priv->display, XkbModifierMapMask, XkbUseCoreKbd);
                    if (xiRawEvent->detail >= desc->min_key_code &&
                        xiRawEvent->detail < desc->max_key_code)
                      {
                        unsigned int mod_mask = desc->map->modmap[xiRawEvent->detail];
                        if (xevent.xcookie.evtype == XI_RawKeyPress)
                          priv->cached_physical_mods |= mod_mask;
                        else
                          priv->cached_physical_mods &= ~mod_mask;
                      }
                    XkbFreeKeyboard (desc, XkbModifierMapMask, TRUE);

                    XFreeEventData (priv->display, &xevent.xcookie);
                  }
                  break;
                case XI_HierarchyChanged:
                  XFreeEventData (priv->display, &xevent.xcookie);
                  queue_lock_keys_update (device);
                  break;
                case FocusIn:
                  refresh_key_grabs (device);
                  break;
                }
            }
        default:
          if (xevent.type == priv->xkb_event_base &&
              (((XkbEvent *) &xevent)->any.xkb_type == XkbNewKeyboardNotify ||
               ((XkbEvent *) &xevent)->any.xkb_type == XkbMapNotify ||
               ((XkbEvent *) &xevent)->any.xkb_type == XkbCompatMapNotify))
            queue_lock_keys_update (device);
          if (XFilterEvent (&xevent, None))
            continue;
        }
    }

  g_object_unref (device);
  return TRUE;
}

static gboolean
event_dispatch (GSource *source, GSourceFunc callback, gpointer user_data)
{
  if (callback)
    callback (user_data);
  return G_SOURCE_CONTINUE;
}

static GSourceFuncs event_funcs = {
  event_prepare,
  event_check,
  event_dispatch,
  NULL
};

static GSource *
display_source_new (Display *display)
{
  GSource *source = g_source_new (&event_funcs, sizeof (DisplaySource));
  DisplaySource *display_source = (DisplaySource *) source;
  g_source_set_name (source, "[at-spi2-core] display_source_funcs");

  display_source->display = display;

  return source;
}

static void
create_event_source (AtspiDeviceX11 *device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (device);
  DisplaySource *display_source;

  int connection_number = ConnectionNumber (priv->display);

  priv->source = display_source_new (priv->display);
  display_source = (DisplaySource *) priv->source;

  g_source_set_priority (priv->source, G_PRIORITY_DEFAULT);

  display_source->event_poll_fd.fd = connection_number;
  display_source->event_poll_fd.events = G_IO_IN;

  g_source_add_poll (priv->source, &display_source->event_poll_fd);
  g_source_set_can_recurse (priv->source, TRUE);
  g_source_set_callback (priv->source, do_event_dispatch, device, NULL);
  g_source_attach (priv->source, NULL);
}

static gboolean
check_virtual_modifier (AtspiDeviceX11 *x11_device, guint modifier)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  GSList *l;

  if (modifier == (1 << ATSPI_MODIFIER_NUMLOCK))
    return TRUE;

  for (l = priv->modifiers; l; l = l->next)
    {
      AtspiX11KeyModifier *entry = l->data;
      if (entry->modifier == modifier)
        return TRUE;
    }

  return FALSE;
}

static guint
get_unused_virtual_modifier (AtspiDeviceX11 *x11_device)
{
  guint ret = 0x1000;

  while (ret < 0x10000)
    {
      if (!check_virtual_modifier (x11_device, ret))
        return ret;
      ret <<= 1;
    }

  return 0;
}

/* A key mapped as a modifier is meant to be held with other keys, but Caps
 * Lock also locks when it is pressed alone, through the LockMods action of
 * the Caps_Lock interpretation in the compatibility map of each keyboard.
 * While a mapped key has the Caps_Lock keysym, this action is turned off on
 * every keyboard, and again after a keyboard is added or a keymap loaded.
 * Only this entry changes, so each keyboard keeps its layout, and a
 * modifier that is locked already stays locked.
 *
 * Devices of several processes may need the action off, and a process may
 * end without finalizing its device.  So each device that needs the action
 * off keeps a record in a property of the first screen's root window: a
 * window of its own, which the server destroys when the connection closes,
 * and whether it owns the action, that is, has to turn it back on.  A device that turns the action off owns it.  An owner that no
 * longer needs it off turns it back on, or, while other live devices need
 * it off, makes them owners.  The next device to update takes over the
 * records of ended processes and clears them.
 *
 * A turned off action keeps its modifiers, so a NoAction without
 * modifiers is taken to come from another client and left alone.  Only
 * while the device owns the action is it taken as a saved and loaded copy
 * of the turned off action. */

#define LOCK_KEYS_EVENTS (XkbNewKeyboardNotifyMask | XkbMapNotifyMask | XkbCompatMapNotifyMask)

/* Returns whether a mapped key has the Caps_Lock keysym on the keyboard */
static gboolean
has_mapped_caps_lock (AtspiDeviceX11 *x11_device, XkbDescPtr xkb)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  GSList *l;
  int i;

  for (l = priv->modifiers; l; l = l->next)
    {
      AtspiX11KeyModifier *entry = l->data;

      if (entry->keycode < xkb->min_key_code || entry->keycode > xkb->max_key_code)
        continue;
      for (i = 0; i < XkbKeyNumSyms (xkb, entry->keycode); i++)
        if (XkbKeySymsPtr (xkb, entry->keycode)[i] == XK_Caps_Lock)
          return TRUE;
    }

  return FALSE;
}

/* Changes the interpretation if it is one of Caps_Lock, and sets changed
 * if it does.  Returns TRUE only if it turned a LockMods action off. */
static gboolean
update_lock_action (XkbSymInterpretPtr interpret, gboolean owned, gboolean keep_off, gboolean turn_on, gboolean *changed)
{
  XkbAction *action = (XkbAction *) &interpret->act;

  if (interpret->sym != XK_Caps_Lock)
    return FALSE;

  /* Taken as a saved and loaded copy of the turned off action */
  if (owned && action->type == XkbSA_NoAction && !action->mods.mask &&
      !(action->mods.flags & XkbSA_UseModMapMods))
    {
      action->mods.mask = LockMask;
      action->mods.real_mods = LockMask;
      *changed = TRUE;
    }

  if (!action->mods.mask && !(action->mods.flags & XkbSA_UseModMapMods))
    return FALSE;

  if (keep_off && action->type == XkbSA_LockMods)
    {
      action->type = XkbSA_NoAction;
      *changed = TRUE;
      return TRUE;
    }
  if (turn_on && action->type == XkbSA_NoAction)
    {
      action->type = XkbSA_LockMods;
      *changed = TRUE;
    }
  return FALSE;
}

static gboolean
is_keyboard (XIDeviceInfo *device)
{
  int i;

  for (i = 0; i < device->num_classes; i++)
    if (device->classes[i]->type == XIKeyClass)
      return TRUE;
  return FALSE;
}

static void
free_keyboard (gpointer xkb)
{
  XkbFreeKeyboard (xkb, 0, True);
}

/* Returns the symbols and compatibility maps of the keyboards, or NULL if
 * the query for the keyboards failed, and sets needed to whether a mapped
 * key has the Caps_Lock keysym on one of them.  With select_events, also
 * selects the events of the keyboards that are not masters while a key is
 * mapped, and deselects them otherwise. */
static GPtrArray *
read_keyboards (AtspiDeviceX11 *x11_device, gboolean select_events, gboolean *needed)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  GPtrArray *keyboards;
  XIDeviceInfo *devices;
  int n_devices = 0;
  int i;

  *needed = FALSE;
  devices = XIQueryDevice (priv->display, XIAllDevices, &n_devices);
  if (!devices)
    return NULL;
  keyboards = g_ptr_array_new_with_free_func (free_keyboard);
  for (i = 0; i < n_devices; i++)
    {
      XkbDescPtr xkb;

      if (!is_keyboard (&devices[i]))
        continue;

      /* A keymap loaded on a master keyboard is loaded on its slaves too,
       * and a master takes the keymap of the slave in use, so the events
       * of the slaves are enough */
      if (select_events && devices[i].use != XIMasterKeyboard)
        XkbSelectEvents (priv->display, devices[i].deviceid, LOCK_KEYS_EVENTS,
                         priv->modifiers ? LOCK_KEYS_EVENTS : 0);

      xkb = XkbGetMap (priv->display, XkbKeySymsMask, devices[i].deviceid);
      if (!xkb)
        continue;
      if (XkbGetCompatMap (priv->display, XkbSymInterpMask, xkb) != Success)
        {
          free_keyboard (xkb);
          continue;
        }
      *needed |= has_mapped_caps_lock (x11_device, xkb);
      g_ptr_array_add (keyboards, xkb);
    }
  XIFreeDeviceInfo (devices);
  return keyboards;
}

/* Returns whether the window is the window of a live device */
static gboolean
is_lock_keys_window (AtspiDeviceX11 *x11_device, Window window)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  Atom type = None;
  int format = 0;
  unsigned long n = 0, after;
  unsigned char *data = NULL;

  /* Fails with BadWindow, which is dropped, once the window is gone */
  if (XGetWindowProperty (priv->display, window, priv->lock_keys_atom, 0, 1, False,
                          XA_CARDINAL, &type, &format, &n, &after, &data) != Success)
    return FALSE;
  if (data)
    XFree (data);
  return type == XA_CARDINAL && format == 32 && n == 1 && after == 0;
}

/* A record is a device's window, whether it needs the action off and
 * whether it owns the action */
typedef struct
{
  GArray *others;              /* The records of the other live devices */
  gboolean others_need;        /* Whether one of these needs the action off */
  gboolean has_record;         /* Whether there is a record of this device */
  gboolean record_owns_action; /* Whether that record owns the action */
  gboolean ended;              /* Whether there are records of ended devices */
  gboolean ended_owner;        /* Whether one of these owned the action */
} AtspiX11LockRecords;

static void
read_lock_records (AtspiDeviceX11 *x11_device, AtspiX11LockRecords *records)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  Atom type = None;
  int format = 0;
  unsigned long n = 0, after, i;
  unsigned char *data = NULL;
  long *values;

  memset (records, 0, sizeof (*records));
  records->others = g_array_new (FALSE, FALSE, sizeof (long));
  /* The whole property, so that writing it back keeps every record */
  XGetWindowProperty (priv->display, priv->lock_keys_root, priv->lock_keys_atom, 0, G_MAXINT32 / 4,
                      False, XA_CARDINAL, &type, &format, &n, &after, &data);
  values = (long *) data;
  for (i = 0; format == 32 && i + 2 < n; i += 3)
    {
      /* While this device writes no record, one with its window ID is from
       * an ended process that had the same ID */
      if (values[i] == (long) priv->lock_keys_window && priv->lock_needed)
        {
          records->has_record = TRUE;
          records->record_owns_action = values[i + 2] != 0;
        }
      else if (values[i] != (long) priv->lock_keys_window &&
               is_lock_keys_window (x11_device, values[i]))
        {
          g_array_append_vals (records->others, &values[i], 3);
          records->others_need |= values[i + 1] != 0;
        }
      else
        {
          records->ended = TRUE;
          records->ended_owner |= values[i + 2] != 0;
        }
    }
  if (data)
    XFree (data);
}

/* Writes the records of the other live devices, which become owners if
 * they need the action off and hand_over is set, and this device's record
 * while it needs the action off */
static void
write_lock_records (AtspiDeviceX11 *x11_device, GArray *others, gboolean needed, gboolean owned, gboolean hand_over)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  guint i;

  for (i = 0; hand_over && i < others->len; i += 3)
    if (g_array_index (others, long, i + 1))
      g_array_index (others, long, i + 2) = 1;
  if (needed)
    {
      long own[3] = { priv->lock_keys_window, 1, owned };

      g_array_append_vals (others, own, 3);
    }
  if (others->len)
    XChangeProperty (priv->display, priv->lock_keys_root, priv->lock_keys_atom, XA_CARDINAL,
                     32, PropModeReplace, (unsigned char *) others->data, others->len);
  else
    XDeleteProperty (priv->display, priv->lock_keys_root, priv->lock_keys_atom);
}

/* Turns the action off on every keyboard while it is needed, and back on
 * if the device owns it and no live device needs it off.  Without apply,
 * changes no keyboard and no record, and only selects the events of the
 * keyboards and takes whether the device owns the action from its record.
 * Returns whether keyboards or records need changes, or were changed. */
static gboolean
update_keyboards_lock_actions (AtspiDeviceX11 *x11_device, gboolean apply)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  GPtrArray *keyboards;
  AtspiX11LockRecords records;
  gboolean needed, owned, turn_on, turned_off = FALSE, owned_after;
  gboolean changed = FALSE;
  guint i;
  int j;

  keyboards = read_keyboards (x11_device, !apply, &needed);
  if (!keyboards)
    return FALSE;
  read_lock_records (x11_device, &records);

  /* Another device may have handed the action over to this one.  If the
   * record is gone, removed by another client, keep what the device knew. */
  if (records.has_record)
    priv->lock_owned = records.record_owns_action;
  owned = priv->lock_owned || records.ended_owner;
  turn_on = owned && !needed && !records.others_need;

  for (i = 0; i < keyboards->len; i++)
    {
      XkbDescPtr xkb = g_ptr_array_index (keyboards, i);
      gboolean keyboard_changed = FALSE;

      for (j = 0; j < xkb->compat->num_si; j++)
        turned_off |= update_lock_action (&xkb->compat->sym_interpret[j], owned, needed,
                                          turn_on, &keyboard_changed);
      /* The server computes the actions of the keyboard's keys again */
      if (keyboard_changed && apply)
        XkbSetCompatMap (priv->display, XkbSymInterpMask, xkb, True);
      changed |= keyboard_changed;
    }

  /* What goes into this device's record */
  owned_after = (owned || turned_off) && needed;
  changed |= records.ended || needed != priv->lock_needed ||
             (needed && !records.has_record) || owned_after != records.record_owns_action;
  if (apply)
    {
      write_lock_records (x11_device, records.others, needed, owned_after,
                          owned && !needed && records.others_need);
      priv->lock_needed = needed;
      priv->lock_owned = owned_after;
    }

  g_array_unref (records.others);
  g_ptr_array_unref (keyboards);
  return changed;
}

static void
update_lock_actions (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  if (!priv->lock_keys_window)
    return;

  /* Grab the server only for changes, so that no other client changes a
   * keyboard, a keymap or the records between reading and writing them */
  if (update_keyboards_lock_actions (x11_device, FALSE))
    {
      XGrabServer (priv->display);
      update_keyboards_lock_actions (x11_device, TRUE);
      XUngrabServer (priv->display);
      /* Make the changes take effect before returning */
      XSync (priv->display, False);
    }
  else
    XFlush (priv->display);
}

static gboolean
update_lock_actions_cb (gpointer user_data)
{
  AtspiDeviceX11 *x11_device = user_data;
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  priv->lock_keys_idle = 0;
  update_lock_actions (x11_device);
  return G_SOURCE_REMOVE;
}

/* Turns the lock actions off again after a keyboard was added or a keymap
 * loaded, once for a batch of events, which our own changes also cause */
static void
queue_lock_keys_update (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  if (priv->lock_keys_idle || !priv->modifiers)
    return;

  priv->lock_keys_idle = g_idle_add (update_lock_actions_cb, x11_device);
  g_source_set_name_by_id (priv->lock_keys_idle, "[at-spi2-core] update_lock_actions_cb");
}

static guint
atspi_device_x11_map_modifier (AtspiDevice *device, gint keycode)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  XkbDescPtr desc;
  guint ret;
  AtspiX11KeyModifier *entry;

  desc = XkbGetMap (priv->display, XkbModifierMapMask, XkbUseCoreKbd);

  if (keycode < desc->min_key_code || keycode >= desc->max_key_code)
    {
      XkbFreeKeyboard (desc, XkbModifierMapMask, TRUE);
      g_warning ("Passed invalid keycode %d", keycode);
      return 0;
    }

  ret = desc->map->modmap[keycode];
  XkbFreeKeyboard (desc, XkbModifierMapMask, TRUE);
  if (ret & (ShiftMask | ControlMask))
    return ret;

  ret = find_virtual_mapping (x11_device, keycode);
  if (ret)
    return ret;

  ret = get_unused_virtual_modifier (x11_device);
  if (!ret)
    return 0;

  entry = g_new (AtspiX11KeyModifier, 1);
  entry->keycode = keycode;
  entry->modifier = ret;
  priv->modifiers = g_slist_append (priv->modifiers, entry);
  update_lock_actions (x11_device);

  return ret;
}

static void
atspi_device_x11_unmap_modifier (AtspiDevice *device, gint keycode)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  GSList *l;

  for (l = priv->modifiers; l; l = l->next)
    {
      AtspiX11KeyModifier *entry = l->data;
      if (entry->keycode == keycode)
        {
          priv->modifiers = g_slist_remove (priv->modifiers, entry);
          g_free (entry);
          update_lock_actions (x11_device);
          return;
        }
    }
}

static guint
atspi_device_x11_get_modifier (AtspiDevice *device, gint keycode)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  XkbDescPtr desc;
  guint ret;

  desc = XkbGetMap (priv->display, XkbModifierMapMask, XkbUseCoreKbd);

  if (keycode < desc->min_key_code || keycode >= desc->max_key_code)
    {
      XkbFreeKeyboard (desc, XkbModifierMapMask, TRUE);
      g_warning ("Passed invalid keycode %d", keycode);
      return 0;
    }

  ret = desc->map->modmap[keycode];
  XkbFreeKeyboard (desc, XkbModifierMapMask, TRUE);
  if (ret)
    return ret;

  return find_virtual_mapping (x11_device, keycode);
}

static void
event_listener_cb (AtspiEvent *event, void *user_data)
{
  AtspiDeviceX11 *x11_device = user_data;

  refresh_key_grabs (x11_device);
  g_boxed_free (ATSPI_TYPE_EVENT, event);
}

static void
atspi_device_x11_init (AtspiDeviceX11 *device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (device);
  int first_event, first_error = 0;
  int xkb_error;
  int focus_revert;

  priv->xkb_event_base = -1;
  priv->display = XOpenDisplay ("");
  g_return_if_fail (priv->display != NULL);
  XESetWireToError (priv->display, BadWindow, drop_bad_window);
  priv->root_window = DefaultRootWindow (priv->display);
  XGetInputFocus (priv->display, &priv->focused_window, &focus_revert);

  /* Initialize cached modifier state */
  {
    XkbStateRec state;
    memset (&state, 0, sizeof (state));
    XkbGetState (priv->display, XkbUseCoreKbd, &state);
    priv->cached_physical_mods = state.mods;
  }

  if (XQueryExtension (priv->display, "XInputExtension", &priv->xi_opcode, &first_event, &first_error))
    {
      int major = 2;
      int minor = 1;
      if (XIQueryVersion (priv->display, &major, &minor) != BadRequest)
        {
          XIEventMask eventmask;
          unsigned char mask[XIMaskLen (XI_LASTEVENT)] = { 0 };

          eventmask.deviceid = XIAllDevices;
          eventmask.mask_len = sizeof (mask);
          eventmask.mask = mask;

          XISetMask (mask, XI_KeyPress);
          XISetMask (mask, XI_KeyRelease);
          XISetMask (mask, XI_RawKeyPress);
          XISetMask (mask, XI_RawKeyRelease);
          XISetMask (mask, XI_ButtonPress);
          XISetMask (mask, XI_ButtonRelease);
          XISetMask (mask, XI_Motion);
          XISetMask (mask, XI_HierarchyChanged);
          XISelectEvents (priv->display, priv->root_window, &eventmask, 1);
          XSelectInput (priv->display, priv->root_window, FocusChangeMask);
          create_event_source (device);
        }
    }

  priv->numlock_physical_mask = XkbKeysymToModifiers (priv->display,
                                                      XK_Num_Lock);

  if (priv->source && XkbQueryExtension (priv->display, NULL, &priv->xkb_event_base, &xkb_error, NULL, NULL))
    {
      long live = 1;

      XESetWireToError (priv->display, first_error + XI_BadDevice, drop_keyboard_error);
      XESetWireToError (priv->display, xkb_error + XkbKeyboard, drop_keyboard_error);
      XESetWireToError (priv->display, BadAccess, drop_keyboard_error);

      /* The keyboards belong to the server, not to a screen */
      priv->lock_keys_root = RootWindow (priv->display, 0);
      priv->lock_keys_atom = XInternAtom (priv->display, "_AT_SPI_LOCK_KEYS", False);
      priv->lock_keys_window = XCreateWindow (priv->display, priv->root_window, -1, -1, 1, 1, 0, 0,
                                              InputOnly, CopyFromParent, 0, NULL);
      XChangeProperty (priv->display, priv->lock_keys_window, priv->lock_keys_atom, XA_CARDINAL,
                       32, PropModeReplace, (unsigned char *) &live, 1);
      /* Turn back on lock actions left behind by an ended process */
      update_lock_actions (device);
    }

  if (priv->source)
    watch_focused_window (device, None, priv->focused_window);
  priv->key_listener = atspi_device_listener_new (key_listener_cb, device, NULL);

  priv->event_listener = atspi_event_listener_new (event_listener_cb, device, NULL);
  atspi_event_listener_register (priv->event_listener, "window:activate", NULL);
  atspi_event_listener_register (priv->event_listener, "window:deactivate", NULL);
}

static void
free_key_grab (AtspiX11KeyGrab *grab)
{
  g_boxed_free (ATSPI_TYPE_KEY_DEFINITION, grab->kd);
  g_free (grab);
}

static void
atspi_device_x11_finalize (GObject *object)
{
  AtspiDeviceX11 *device = ATSPI_DEVICE_X11 (object);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (device);
  Display *display = priv->display;

  while (priv->key_grabs)
    {
      AtspiX11KeyGrab *grab = priv->key_grabs->data;
      disable_key_grab (device, grab);
      priv->key_grabs = g_slist_remove (priv->key_grabs, grab);
      free_key_grab (grab);
    }

  g_slist_free_full (priv->modifiers, g_free);
  priv->modifiers = NULL;
  g_clear_handle_id (&priv->lock_keys_idle, g_source_remove);
  if (display)
    update_lock_actions (device);
  /* Later calls, as from the destroy notifies of grabs, do not change the
   * keyboards */
  priv->lock_keys_window = None;

  priv->pointer_monitor_enabled = FALSE;
  g_clear_handle_id (&priv->pointer_monitor_source, g_source_remove);
  if (priv->key_listener_idle)
    g_source_remove (priv->key_listener_idle);
  unregister_key_listener (device);
  g_clear_object (&priv->key_listener);

  if (priv->source)
    {
      g_source_destroy ((GSource *) priv->source);
      g_source_unref ((GSource *) priv->source);
      priv->source = NULL;
    }

  /* TODO: deregister event listeners automatically when the listener is finalized */
  /* NULL if init returned early because the display could not be opened */
  if (priv->event_listener)
    {
      atspi_event_listener_deregister (priv->event_listener, "window:deactivate", NULL);
      atspi_event_listener_deregister (priv->event_listener, "window:activate", NULL);
      g_object_unref (priv->event_listener);
    }

  device_x11_parent_class->finalize (object);

  /* The parent class calls the destroy notifies of the key grabs, which
   * may still call into the device */
  if (display)
    XCloseDisplay (display);
}

static gboolean
atspi_device_x11_add_key_grab (AtspiDevice *device, AtspiKeyDefinition *kd)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  AtspiX11KeyGrab *grab;
  gboolean ret;

  grab = g_new0 (AtspiX11KeyGrab, 1);
  grab->kd = g_boxed_copy (ATSPI_TYPE_KEY_DEFINITION, kd);
  grab->enabled = FALSE;
  if (grab_should_be_enabled (x11_device, grab))
    {
      Window window = priv->focused_window;

      ret = enable_key_grab (x11_device, grab);
      if (!ret)
        {
          /* The window may have been destroyed after it lost the focus,
           * before we handled the focus events.  Catch up with the focus
           * and grab the key on the window that has it now. */
          grab->enabled = FALSE;
          refresh_key_grabs (x11_device);
          if (priv->focused_window != window)
            ret = !grab_should_be_enabled (x11_device, grab) || enable_key_grab (x11_device, grab);
        }
    }
  else
    ret = TRUE;

  if (ret)
    {
      priv->key_grabs = g_slist_append (priv->key_grabs, grab);
      key_grabs_changed (x11_device);
    }
  else
    free_key_grab (grab);

  return ret;
}

static void
atspi_device_x11_remove_key_grab (AtspiDevice *device, guint id)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  AtspiKeyDefinition *kd;
  GSList *l;

  kd = atspi_device_get_grab_by_id (device, id);

  for (l = priv->key_grabs; l; l = g_slist_next (l))
    {
      AtspiX11KeyGrab *other = l->data;
      if (((kd->keycode && other->kd->keycode == kd->keycode) || (kd->keysym && other->kd->keysym == kd->keysym)) && other->kd->modifiers == kd->modifiers)
        {
          disable_key_grab (x11_device, other);
          priv->key_grabs = g_slist_remove (priv->key_grabs, other);
          free_key_grab (other);
          key_grabs_changed (x11_device);
          break;
        }
    }

  g_free (kd);
}

static guint
atspi_device_x11_get_locked_modifiers (AtspiDevice *device)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  XkbStateRec state_rec;

  memset (&state_rec, 0, sizeof (state_rec));
  XkbGetState (priv->display, XkbUseCoreKbd, &state_rec);
  return state_rec.locked_mods;
}

static void
get_keycode_range (AtspiDeviceX11 *x11_device, int *min, int *max)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  XkbDescPtr desc;

  desc = XkbGetMap (priv->display, XkbModifierMapMask, XkbUseCoreKbd);
  *min = desc->min_key_code;
  *max = desc->max_key_code;
  XkbFreeKeyboard (desc, XkbModifierMapMask, TRUE);
}

static gboolean
atspi_device_x11_grab_keyboard (AtspiDevice *device)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  int min, max;
  gint i;

  g_return_val_if_fail (priv->display != NULL, FALSE);
#if 0
  /* THis seems like the right thing to do, but it fails for me */
  return (XGrabKeyboard (priv->display, priv->focused_window, TRUE, GrabModeAsync, GrabModeSync, CurrentTime)) == 0;
#else
  if (priv->keyboard_grabbed)
    return TRUE;
  priv->keyboard_grabbed = TRUE;
  refresh_key_grabs (x11_device);

  if (using_raw_key_fallback (priv))
    return TRUE;

  get_keycode_range (x11_device, &min, &max);
  for (i = min; i < max; i++)
    grab_key (x11_device, priv->focused_window, i, 0);
  return TRUE;
#endif
}

static void
atspi_device_x11_ungrab_keyboard (AtspiDevice *device)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  int min, max;
  gint i;

  g_return_if_fail (priv->display != NULL);
#if 0
  XUngrabKeyboard (priv->display, CurrentTime);
#else
  if (!priv->keyboard_grabbed)
    return;
  priv->keyboard_grabbed = FALSE;

  if (!using_raw_key_fallback (priv))
    {
      get_keycode_range (x11_device, &min, &max);
      for (i = min; i < max; i++)
        ungrab_key (x11_device, priv->focused_window, i, 0);
    }

  refresh_key_grabs (x11_device);
#endif
}

static void
atspi_device_x11_generate_mouse_event (AtspiDevice *device, AtspiAccessible *obj, gint x, gint y, const gchar *name, GError **error)
{
  AtspiPoint *p;

  p = atspi_component_get_position (ATSPI_COMPONENT (obj), ATSPI_COORD_TYPE_SCREEN, error);
  if (p->y == -1 && atspi_accessible_get_role (obj, NULL) == ATSPI_ROLE_APPLICATION)
    {
      g_clear_error (error);
      AtspiAccessible *child = atspi_accessible_get_child_at_index (obj, 0, NULL);
      if (child)
        {
          g_free (p);
          p = atspi_component_get_position (ATSPI_COMPONENT (child), ATSPI_COORD_TYPE_SCREEN, error);
          g_object_unref (child);
        }
    }

  if (p->y == -1 || p->x == -1)
    {
      g_free (p);
      return;
    }

  x += p->x;
  y += p->y;
  g_free (p);

  /* TODO: do this in process */
  atspi_generate_mouse_event (x, y, name, error);
}

static guint
atspi_device_x11_map_keysym_modifier (AtspiDevice *device, guint keysym)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  gint keycode = XKeysymToKeycode (priv->display, keysym);
  return atspi_device_x11_map_modifier (device, keycode);
}

static void
atspi_device_x11_unmap_keysym_modifier (AtspiDevice *device, guint keysym)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  gint keycode = XKeysymToKeycode (priv->display, keysym);
  atspi_device_x11_unmap_modifier (device, keycode);
}

static guint
atspi_device_x11_get_keysym_modifier (AtspiDevice *device, guint keysym)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  gint keycode = XKeysymToKeycode (priv->display, keysym);
  return atspi_device_x11_get_modifier (device, keycode);
}

static AtspiDeviceCapability
atspi_device_x11_get_capabilities (AtspiDevice *device)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  AtspiDeviceCapability caps = ATSPI_DEVICE_CAP_KEYBOARD_MONITOR | ATSPI_DEVICE_CAP_KEYBOARD_GRAB | ATSPI_DEVICE_CAP_POINTER_SYNTH;

  if (priv->pointer_monitor_enabled)
    caps |= ATSPI_DEVICE_CAP_POINTER_MONITOR;

  return caps;
}

#ifdef HAVE_XRES
static pid_t
get_pid_from_window (Display *display, Window window)
{
  int pid = -1;
  XResClientIdSpec client_spec;
  long client_id_count = 0;
  XResClientIdValue *client_ids = NULL;

  client_spec.client = window;
  client_spec.mask = XRES_CLIENT_ID_PID_MASK;

  if (XResQueryClientIds (display, 1, &client_spec,
                          &client_id_count, &client_ids) == Success)
    {
      long i;

      for (i = 0; i < client_id_count; i++)
        {
          pid = XResGetClientPid (&client_ids[i]);
          if (pid != -1)
            break;
        }

      XResClientIdsDestroy (client_id_count, client_ids);
    }

  return pid;
}

static gboolean
poll_mouse_moved (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  int x_return = 0, y_return = 0;
  int win_x_return, win_y_return;
  unsigned int mask_return;
  Window root_return = 0, child_return = 0;
  Window child;
  pid_t pid;
  AtspiAccessible *accessible;

  if (!priv->display)
    return FALSE;

  XQueryPointer (priv->display, priv->root_window,
                 &root_return, &child,
                 &x_return, &y_return,
                 &win_x_return, &win_y_return, &mask_return);
  XQueryPointer (priv->display, child,
                 &root_return, &child_return,
                 &x_return, &y_return,
                 &win_x_return, &win_y_return, &mask_return);

  if (x_return == priv->last_mouse_pos.x && y_return == priv->last_mouse_pos.y)
    return FALSE;

  priv->last_mouse_pos.x = x_return;
  priv->last_mouse_pos.y = y_return;

  /* Bail out if this position appears to have no window associated with it */
  if (win_x_return == x_return && win_y_return == y_return)
    return TRUE;

  pid = get_pid_from_window (priv->display, child);
  accessible = _atspi_get_accessible_from_pid (pid);
  if (accessible)
    {
      g_signal_emit_by_name (x11_device, "pointer-moved", accessible, win_x_return, win_y_return);
      g_object_unref (accessible);
    }
  return TRUE;
}

static gboolean
poll_mouse_moving (gpointer data)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (data);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  gboolean moved;

  /* Callbacks run from here may drop the last reference, or disable the
   * monitor, which destroys this source */
  g_object_ref (x11_device);
  moved = poll_mouse_moved (x11_device);
  if (!moved && !g_source_is_destroyed (g_main_current_source ()))
    {
      priv->pointer_monitor_source = g_timeout_add (100, poll_mouse_idle, data);
      g_source_set_name_by_id (priv->pointer_monitor_source, "[at-spi2-core] poll_mouse_idle");
    }
  g_object_unref (x11_device);
  return moved;
}

static gboolean
poll_mouse_idle (gpointer data)
{
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (data);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  gboolean moved;

  /* Callbacks run from here may drop the last reference, or disable the
   * monitor, which destroys this source */
  g_object_ref (x11_device);
  moved = poll_mouse_moved (x11_device);
  if (moved && !g_source_is_destroyed (g_main_current_source ()))
    {
      priv->pointer_monitor_source = g_timeout_add (20, poll_mouse_moving, data);
      g_source_set_name_by_id (priv->pointer_monitor_source, "[at-spi2-core] poll_mouse_moving");
    }
  g_object_unref (x11_device);
  return !moved;
}

static void
enable_pointer_monitor (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);
  Window root_return, child_return;
  int win_x_return, win_y_return;
  unsigned int mask_return;

  priv->pointer_monitor_enabled = TRUE;

  XQueryPointer (priv->display, priv->root_window,
                 &root_return, &child_return,
                 &priv->last_mouse_pos.x, &priv->last_mouse_pos.y,
                 &win_x_return, &win_y_return, &mask_return);

  priv->pointer_monitor_source = g_timeout_add (100, poll_mouse_idle, x11_device);
  g_source_set_name_by_id (priv->pointer_monitor_source, "[at-spi2-core] poll_mouse_idle");
}

static void
disable_pointer_monitor (AtspiDeviceX11 *x11_device)
{
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  priv->pointer_monitor_enabled = FALSE;
  g_clear_handle_id (&priv->pointer_monitor_source, g_source_remove);
}
#endif

static AtspiDeviceCapability
atspi_device_x11_set_capabilities (AtspiDevice *device, AtspiDeviceCapability capabilities)
{
#ifdef HAVE_XRES
  AtspiDeviceX11 *x11_device = ATSPI_DEVICE_X11 (device);
  AtspiDeviceX11Private *priv = atspi_device_x11_get_instance_private (x11_device);

  if (capabilities & ATSPI_DEVICE_CAP_POINTER_MONITOR && !priv->pointer_monitor_enabled)
    enable_pointer_monitor (x11_device);
  else if (!(capabilities & ATSPI_DEVICE_CAP_POINTER_MONITOR) && priv->pointer_monitor_enabled)
    disable_pointer_monitor (x11_device);
#else
  if (capabilities & ATSPI_DEVICE_CAP_POINTER_MONITOR)
    g_warning ("Attempt to enable ATSPI_DEVICE_CAP_POINTER_MONITOR, but at-spi2-core was built without libXRes");
#endif

  return atspi_device_x11_get_capabilities (device);
}

static void
atspi_device_x11_class_init (AtspiDeviceX11Class *klass)
{
  AtspiDeviceClass *device_class = ATSPI_DEVICE_CLASS (klass);
  GObjectClass *object_class = (GObjectClass *) klass;

  device_x11_parent_class = g_type_class_peek_parent (klass);
  device_class->add_key_grab = atspi_device_x11_add_key_grab;
  device_class->map_modifier = atspi_device_x11_map_modifier;
  device_class->unmap_modifier = atspi_device_x11_unmap_modifier;
  device_class->get_modifier = atspi_device_x11_get_modifier;
  device_class->remove_key_grab = atspi_device_x11_remove_key_grab;
  device_class->get_locked_modifiers = atspi_device_x11_get_locked_modifiers;
  device_class->grab_keyboard = atspi_device_x11_grab_keyboard;
  device_class->ungrab_keyboard = atspi_device_x11_ungrab_keyboard;
  device_class->generate_mouse_event = atspi_device_x11_generate_mouse_event;
  device_class->map_keysym_modifier = atspi_device_x11_map_keysym_modifier;
  device_class->unmap_keysym_modifier = atspi_device_x11_unmap_keysym_modifier;
  device_class->get_keysym_modifier = atspi_device_x11_get_keysym_modifier;
  device_class->get_capabilities = atspi_device_x11_get_capabilities;
  device_class->set_capabilities = atspi_device_x11_set_capabilities;
  object_class->finalize = atspi_device_x11_finalize;
}

/**
 * atspi_device_x11_new_full:
 * @app_id: (nullable): the application id.
 *
 * Creates a new #AtspiDeviceX11 with the given app id.
 *
 * Returns: (transfer full): a pointer to a newly-created #AtspiDeviceX11.
 *
 * Since: 2.55
 */
AtspiDeviceX11 *
atspi_device_x11_new_full (const gchar *app_id)
{
  AtspiDeviceX11 *device = g_object_new (atspi_device_x11_get_type (), "app-id", app_id, NULL);

  return device;
}

/**
 * atspi_device_x11_new:
 *
 * Creates a new #AtspiDeviceX11.
 *
 * Returns: (transfer full): a pointer to a newly-created #AtspiDeviceX11.
 *
 **/
AtspiDeviceX11 *
atspi_device_x11_new ()
{
  return atspi_device_x11_new_full (NULL);
}
